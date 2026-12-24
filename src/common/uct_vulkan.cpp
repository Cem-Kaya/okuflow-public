#include "uct_portable.hpp"

#include <stdexcept>

#if OKUFLOW_UCT_NCNN
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

// ncnn carries its own Vulkan declarations. Never include <vulkan/vulkan.h> here.
#include <ncnn/allocator.h>
#include <ncnn/command.h>
#include <ncnn/datareader.h>
#include <ncnn/gpu.h>
#include <ncnn/layer.h>
#include <ncnn/net.h>

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#endif

namespace okuflow::uct
{
#if OKUFLOW_UCT_NCNN
namespace
{
#if !NCNN_VULKAN
#error "The Vulkan OCR adapter needs ncnn built with Vulkan support."
#endif
// DropHeight below depends on this release's VkMat layout.
static_assert(NCNN_VERSION_NUMBER == 20261020);

constexpr int kOutOfMemory = -100; // ncnn's own status value
constexpr std::size_t kMaxOutputElements = 64ull * 1024 * 1024;

struct FilePin
{
    qint64 bytes;
    const char* sha256;
};
struct ModelPin
{
    const char* directory;
    FilePin param, weights;
};
// Converted from the medium ONNX graphs pinned in uct_model_pins.hpp.
constexpr ModelPin kDetector{"vulkan/det/medium",
    {23188, "d46a9d2de32c18a59eeb6d69acd3cd78744181fefd0712454fdca2d9dbfe0ce7"},
    {61949808, "5f9d92b421b07a5351a30e168df6544a520d340deb5474affa5b956759e805c3"}};
constexpr ModelPin kRecognizer{"vulkan/rec/medium",
    {14868, "da15a91fcdd683bf74a7312fdaf726d901d6374dc51db89e30a0ca8e5f3e47cb"},
    {76454040, "069827485f92fa65addd0f17e00d90c3a89a43cbd3ca91edc7d6eb6f0211fbe5"}};

// Returns the bytes that were hashed. The path is never reopened.
QByteArray ReadPinned(const QString& path, const FilePin& pin)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() != pin.bytes)
        throw std::runtime_error("Pinned Vulkan OCR model files are missing or changed.");
    QByteArray bytes = file.read(pin.bytes + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() != pin.bytes ||
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != pin.sha256)
        throw std::runtime_error("Pinned Vulkan OCR model files are missing or changed.");
    return bytes;
}

// A short read makes ncnn reject the layer instead of reading past the end.
class WeightReader final : public ncnn::DataReader
{
  public:
    explicit WeightReader(const QByteArray& bytes) : bytes_(bytes) {}
    std::size_t read(void* buffer, std::size_t size) const override
    {
        const auto count = std::min(size, static_cast<std::size_t>(bytes_.size()) - position_);
        if (count) std::memcpy(buffer, bytes_.constData() + position_, count);
        position_ += count;
        return count;
    }

  private:
    const QByteArray& bytes_;
    mutable std::size_t position_{};
};

// If ncnn cannot open the loader it is given, it searches for other driver
// libraries by bare name. Open and keep the system loader first, so that search
// never runs. Libraries stay loaded for the life of the process.
#if defined(_WIN32)
std::string LoadSystemLibrary(const char* name, const char* symbol)
{
    char directory[MAX_PATH]{};
    const UINT length = GetSystemDirectoryA(directory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    std::string path = std::string(directory, length) + '\\' + name;
    const HMODULE module = LoadLibraryExA(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module || (symbol && !GetProcAddress(module, symbol))) return {};
    return path;
}
#endif

// Must succeed before any ncnn object exists: even ncnn::Option can reach
// OpenMP, and a missing delay-loaded DLL raises a structured exception.
const std::string& SystemVulkanLoader()
{
    static const std::string path = [] {
#if defined(_WIN32)
        if (LoadSystemLibrary("vcomp140.dll", nullptr).empty())
            throw std::runtime_error("The Microsoft OpenMP runtime (vcomp140.dll) is not installed.");
        auto loader = LoadSystemLibrary("vulkan-1.dll", "vkGetInstanceProcAddr");
#else
        std::string loader = "libvulkan.so.1";
        void* const library = dlopen(loader.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!library || !dlsym(library, "vkGetInstanceProcAddr")) loader.clear();
#endif
        if (loader.empty()) throw std::runtime_error("No system Vulkan loader is installed.");
        return loader;
    }();
    return path;
}

// Discrete, then integrated, then virtual GPUs. Software rasterizers are never
// used: the CPU backend serves those systems. A native driver wins over the
// same GPU seen through Mesa's Direct3D 12 layer.
int SelectGpu()
{
    int selected = -1, best = 0;
    for (int index = 0; index < ncnn::get_gpu_count(); ++index) {
        const auto& info = ncnn::get_gpu_info(index);
        const int type = static_cast<int>(info.type());
        std::string name = info.device_name();
        std::ranges::transform(name, name.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const auto named = [&](std::string_view text) { return name.find(text) != std::string::npos; };
        if (type < 0 || type > 2 || named("llvmpipe") || named("swiftshader") || named("basic render"))
            continue;
        const int rank = type * 2 + (named("direct3d12") ? 1 : 0);
        if (selected < 0 || rank < best) {
            selected = index;
            best = rank;
        }
    }
    if (selected < 0) throw std::runtime_error("No hardware Vulkan device is available.");
    return selected;
}

// ncnn has one process-wide VkInstance. Every session holds a lease on it and
// all of them share one device. The lock covers creation and destruction, so a
// setup that starts while the last session closes gets a complete new instance.
class DeviceLease
{
  public:
    DeviceLease()
    {
        const auto& loader = SystemVulkanLoader();
        auto& shared = State();
        const std::lock_guard lock(shared.mutex);
        const bool first = shared.leases == 0;
        try {
            if (first && ncnn::create_gpu_instance(loader.c_str()) != 0)
                throw std::runtime_error("The Vulkan driver could not start.");
            if (!shared.device) {
                auto device = std::make_shared<ncnn::VulkanDevice>(SelectGpu());
                if (!device->is_valid())
                    throw std::runtime_error("The Vulkan device could not be created.");
                shared.device = std::move(device);
            }
            device_ = shared.device;
        } catch (...) {
            // Also clears ncnn's record of a failed attempt, so a retry is real.
            if (first) ncnn::destroy_gpu_instance();
            throw;
        }
        ++shared.leases;
    }
    ~DeviceLease()
    {
        auto& shared = State();
        const std::lock_guard lock(shared.mutex);
        device_.reset();
        if (--shared.leases == 0) {
            shared.device.reset();
            ncnn::destroy_gpu_instance();
        }
    }
    DeviceLease(const DeviceLease&) = delete;
    DeviceLease& operator=(const DeviceLease&) = delete;

    const ncnn::VulkanDevice* Device() const { return device_.get(); }
    // Later sessions get a new device. Current holders keep this one alive.
    void Abandon()
    {
        auto& shared = State();
        const std::lock_guard lock(shared.mutex);
        if (shared.device == device_) shared.device.reset();
    }

  private:
    struct Shared
    {
        std::mutex mutex;
        int leases{};
        std::shared_ptr<ncnn::VulkanDevice> device;
    };
    // Never destroyed: a detached worker may still hold a lease at exit.
    static Shared& State()
    {
        static auto* const shared = new Shared;
        return *shared;
    }
    std::shared_ptr<ncnn::VulkanDevice> device_;
};

// ncnn has no Vulkan Squeeze, so the recognizer's one would copy the tensor to
// the CPU and back in the middle of the graph. Removing a height of one changes
// only the shape: unpadded [c, 1, w] and [c, w] have the same bytes.
constexpr const char* kDropHeight = "OkuFlowDropHeight";
class DropHeight final : public ncnn::Layer
{
  public:
    DropHeight()
    {
        one_blob_only = true;
        support_inplace = false;
        support_vulkan = true;
        support_vulkan_packing = true;
        support_vulkan_any_packing = true;
    }
    using ncnn::Layer::forward;
    int forward(const ncnn::VkMat& input, ncnn::VkMat& output, ncnn::VkCompute&,
                const ncnn::Option&) const override
    {
        const std::size_t bytes = static_cast<std::size_t>(input.w) *
                                  static_cast<std::size_t>(input.c) * input.elemsize;
        if (input.dims != 3 || input.h != 1 ||
            input.cstep != static_cast<std::size_t>(input.w) || bytes % 16 != 0)
            return -1;
        output = input; // shares the allocation
        output.dims = 2;
        output.h = input.c;
        output.c = 1;
        output.cstep = bytes / input.elemsize;
#if NCNN_BATCH
        output.nstep = output.total();
#endif
        return 0;
    }
};
ncnn::Layer* CreateDropHeight(void*) { return new DropHeight; }

class VulkanSession final : public PaddleInferenceSession
{
  public:
    VulkanSession(const QByteArray& param, const QByteArray& weights, bool detector)
        : detector_(detector), blobs_(lease_.Device()), staging_(lease_.Device())
    {
        try {
            Load(param, weights);
        } catch (...) {
            lease_.Abandon();
            throw;
        }
    }

    PaddleTensor Run(std::span<const float> data, std::span<const std::int64_t> shape) override
    {
        if (failed_) throw std::runtime_error("The Vulkan OCR session has already failed.");
        const auto side = [](std::int64_t value) {
            return value >= 32 && value <= 960 && value % 32 == 0;
        };
        if (shape.size() != 4 || shape[0] != 1 || shape[1] != 3 ||
            !(detector_ ? side(shape[2]) && side(shape[3]) : shape[2] == 48 && shape[3] == 1024))
            throw std::runtime_error("Unsupported Vulkan OCR input shape.");
        const int height = static_cast<int>(shape[2]), width = static_cast<int>(shape[3]);
        const std::size_t plane = static_cast<std::size_t>(height) * static_cast<std::size_t>(width);
        if (data.size() != 3 * plane)
            throw std::runtime_error("The Vulkan OCR input does not match its shape.");

        TrimScratch(height, width);
        ncnn::Mat input(width, height, 3);
        if (input.empty()) throw std::bad_alloc{};
        for (std::size_t channel = 0; channel < 3; ++channel) // channels may be padded
            std::memcpy(static_cast<float*>(input.data) + channel * input.cstep,
                        data.data() + channel * plane, plane * sizeof(float));

        ncnn::Mat output;
        {
            auto extractor = net_.create_extractor();
            extractor.set_blob_vkallocator(&blobs_);
            extractor.set_workspace_vkallocator(&blobs_);
            extractor.set_staging_vkallocator(&staging_);
            if (extractor.input("in0", input) != 0)
                throw std::runtime_error("The Vulkan OCR input could not be bound.");
            const int status = extractor.extract("out0", output);
            if (status == kOutOfMemory || (status == 0 && output.empty()))
                throw std::runtime_error("Vulkan OCR ran out of memory.");
            if (status != 0) {
                // Usually a lost device. Nothing later on it can be trusted.
                failed_ = true;
                lease_.Abandon();
                throw std::runtime_error("Vulkan OCR inference failed.");
            }
        }
        return Copy(output, height, width);
    }

  private:
    void Load(const QByteArray& param, const QByteArray& weights)
    {
        net_.opt.num_threads = 2;
        net_.opt.use_vulkan_compute = true;
        // Half-precision storage with full-precision arithmetic. ncnn turns
        // off whatever this device lacks when it loads the graph.
        net_.opt.use_fp16_packed = true;
        net_.opt.use_fp16_storage = true;
        net_.opt.use_fp16_arithmetic = false;
        net_.opt.use_bf16_storage = false;
        net_.set_vulkan_device(lease_.Device());

        std::string graph(param.constData(), static_cast<std::size_t>(param.size()));
        if (!detector_) {
            // The pinned graph has exactly one Squeeze, of the height axis.
            constexpr std::string_view squeeze = "\nSqueeze ";
            const auto position = graph.find(squeeze);
            if (position == std::string::npos ||
                net_.register_custom_layer(kDropHeight, CreateDropHeight) != 0)
                throw std::runtime_error("The Vulkan OCR graph could not be prepared.");
            graph.replace(position + 1, squeeze.size() - 2, kDropHeight);
        }
        if (net_.load_param_mem(graph.c_str()) != 0)
            throw std::runtime_error("The Vulkan OCR graph could not be read.");
        const WeightReader reader(weights);
        if (net_.load_model(reader) != 0)
            throw std::runtime_error("The Vulkan OCR model could not be loaded on this device.");
        // ncnn would silently run such a layer on the CPU.
        for (const auto* layer : net_.layers())
            if (!layer || (!layer->bottoms.empty() && !layer->support_vulkan))
                throw std::runtime_error("A Vulkan OCR layer has no GPU implementation.");
    }

    // The allocators keep freed buffers for reuse. Repeated shapes stay fast,
    // but a long run of different detector shapes must not collect buffers.
    void TrimScratch(int height, int width)
    {
        constexpr int kShapeChanges = 8;
        if (height == height_ && width == width_) return;
        height_ = height;
        width_ = width;
        if (++shapeChanges_ <= kShapeChanges) return;
        blobs_.clear();
        staging_.clear();
        shapeChanges_ = 0;
    }

    // Matches the ONNX graphs: [1, 1, H, W] or [1, steps, classes].
    PaddleTensor Copy(const ncnn::Mat& output, int height, int width) const
    {
        const bool expected = detector_
            ? output.dims == 3 && output.c == 1 && output.h == height && output.w == width
            : output.dims == 2 && output.h >= 1 && output.h <= width && output.w >= 1;
        const std::size_t count = expected
            ? static_cast<std::size_t>(output.h) * static_cast<std::size_t>(output.w) : 0;
        if (count == 0 || count > kMaxOutputElements || output.elempack != 1 ||
            output.elemsize != sizeof(float))
            throw std::runtime_error("Unexpected Vulkan OCR output dimensions.");

        PaddleTensor result;
        const auto* const values = static_cast<const float*>(output.data);
        result.data.assign(values, values + count); // one channel, so no padding
        // Both graphs end in probabilities. This also rejects NaN and infinity
        // from a faulty driver, which would otherwise read as blank or as text.
        unsigned invalid = 0;
        for (const float value : result.data)
            invalid |= static_cast<unsigned>(!(value >= -0.01f)) |
                       static_cast<unsigned>(!(value <= 1.01f));
        if (invalid) throw std::runtime_error("Vulkan OCR returned invalid values.");
        if (detector_)
            result.shape = {1, 1, output.h, output.w};
        else
            result.shape = {1, output.h, output.w};
        return result;
    }

    // Destroyed in reverse order: the graph, its scratch memory, the device.
    DeviceLease lease_;
    bool detector_;
    ncnn::VkBlobAllocator blobs_;
    ncnn::VkStagingAllocator staging_;
    ncnn::Net net_;
    int height_{}, width_{}, shapeChanges_{};
    bool failed_{};
};
} // namespace
#endif

std::unique_ptr<PaddleInferenceSession> OpenVulkanSession(const QString& root, bool detector)
{
#if OKUFLOW_UCT_NCNN
    const auto& pin = detector ? kDetector : kRecognizer;
    const QDir directory(QDir(root).filePath(QString::fromLatin1(pin.directory)));
    // Verify before starting Vulkan. Both buffers are freed after loading.
    const auto param = ReadPinned(directory.filePath("model.ncnn.param"), pin.param);
    const auto weights = ReadPinned(directory.filePath("model.ncnn.bin"), pin.weights);
    return std::make_unique<VulkanSession>(param, weights, detector);
#else
    Q_UNUSED(root);
    Q_UNUSED(detector);
    throw std::runtime_error("This build has no Vulkan OCR adapter.");
#endif
}
} // namespace okuflow::uct
