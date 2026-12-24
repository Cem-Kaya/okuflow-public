#include "compute.hpp"

#if OKUFLOW_VULKAN

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define VK_NO_PROTOTYPES
#endif

#include <vulkan/vulkan.h>

#include "effects_spv.hpp"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace okuflow::processing {
namespace {

constexpr unsigned kMaximumExtent = 16384;
constexpr unsigned kGroupSize = 16;
constexpr std::size_t kMaximumPasses = 128;
constexpr VkDeviceSize kAllocationStep = VkDeviceSize{1} << 20;
// Longer than the Windows GPU watchdog, so a hang normally resolves to device
// loss (known completion) before this turns it into an unknown one.
constexpr std::uint64_t kFrameTimeoutNs = 5'000'000'000ull;

static_assert(sizeof(kEffectsSpv) > 5 * sizeof(std::uint32_t) && kEffectsSpv[0] == 0x07230203u);

// The oldest Vulkan version that must accept the embedded module.
constexpr std::uint32_t RequiredApiVersion() {
    const auto minor = (kEffectsSpv[1] >> 8) & 0xffu;
    return minor == 0 ? VK_API_VERSION_1_0 : minor <= 3 ? VK_API_VERSION_1_1 :
           minor <= 5 ? VK_API_VERSION_1_2 : VK_API_VERSION_1_3;
}

#ifdef _WIN32
// Only core entry points used below. A missing loader or export leaves the
// entire backend unavailable before any Vulkan calls, including cleanup.
#define OKUFLOW_VK_ENTRY_POINTS(X) \
    X(vkAllocateCommandBuffers) \
    X(vkAllocateDescriptorSets) \
    X(vkAllocateMemory) \
    X(vkBeginCommandBuffer) \
    X(vkBindBufferMemory) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindPipeline) \
    X(vkCmdCopyBuffer) \
    X(vkCmdDispatch) \
    X(vkCmdPipelineBarrier) \
    X(vkCreateBuffer) \
    X(vkCreateCommandPool) \
    X(vkCreateComputePipelines) \
    X(vkCreateDescriptorPool) \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreateDevice) \
    X(vkCreateFence) \
    X(vkCreateInstance) \
    X(vkCreatePipelineLayout) \
    X(vkCreateShaderModule) \
    X(vkDestroyBuffer) \
    X(vkDestroyCommandPool) \
    X(vkDestroyDescriptorPool) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkDestroyDevice) \
    X(vkDestroyFence) \
    X(vkDestroyInstance) \
    X(vkDestroyPipeline) \
    X(vkDestroyPipelineLayout) \
    X(vkDestroyShaderModule) \
    X(vkEndCommandBuffer) \
    X(vkEnumeratePhysicalDevices) \
    X(vkFreeMemory) \
    X(vkGetBufferMemoryRequirements) \
    X(vkGetDeviceQueue) \
    X(vkGetFenceStatus) \
    X(vkGetInstanceProcAddr) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkMapMemory) \
    X(vkQueueSubmit) \
    X(vkResetCommandPool) \
    X(vkResetFences) \
    X(vkUpdateDescriptorSets) \
    X(vkWaitForFences)
#define DECLARE_ENTRY(name) PFN_##name name{};
OKUFLOW_VK_ENTRY_POINTS(DECLARE_ENTRY)
#undef DECLARE_ENTRY
#endif

bool LoaderAvailable() {
#ifdef _WIN32
    static const bool loaded = [] {
        const auto module = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module || GetModuleHandleW(L"vulkan-1.dll") != module) return false;
#define LOAD_ENTRY(name) if (!(name = reinterpret_cast<PFN_##name>(GetProcAddress(module, #name)))) return false;
        OKUFLOW_VK_ENTRY_POINTS(LOAD_ENTRY)
#undef LOAD_ENTRY
#undef OKUFLOW_VK_ENTRY_POINTS
        return true;
    }();
    return loaded;
#else
    return true;
#endif
}

struct MemoryChoice {
    VkMemoryPropertyFlags required{};
    VkMemoryPropertyFlags avoided{};
};
using MemoryChoices = std::initializer_list<MemoryChoice>;

constexpr VkMemoryPropertyFlags kLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
constexpr VkMemoryPropertyFlags kVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
constexpr VkMemoryPropertyFlags kCoherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
constexpr VkMemoryPropertyFlags kCached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

struct Buffer {
    VkBuffer handle{};
    VkDeviceMemory memory{};
    VkDeviceSize capacity{};
    std::uint8_t* mapped{};
    bool coherent{};
};

// Every Vulkan object of one executor. Destroy only with no work in flight.
struct State {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkPhysicalDeviceLimits limits{};
    VkPhysicalDeviceMemoryProperties memory{};
    bool integrated{};

    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout pipelineLayout{};
    VkPipeline pipeline{};
    VkDescriptorPool descriptorPool{};
    // [history supplied][first pass, first -> second, second -> first]
    std::array<std::array<VkDescriptorSet, 3>, 2> sets{};
    VkCommandPool commandPool{};
    VkCommandBuffer commands{};
    VkFence fence{};

    Buffer source, history, upload, parameters, readback;
    std::array<Buffer, 2> work;
    VkDeviceSize parameterStride{};
    VkDeviceSize boundBytes{}; // zero when descriptors must be rewritten

    State* nextQuarantined{};

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State() {
        CloseDevice();
        if (instance) vkDestroyInstance(instance, nullptr);
    }

    void Release(Buffer& buffer) {
        if (buffer.handle) vkDestroyBuffer(device, buffer.handle, nullptr);
        if (buffer.memory) vkFreeMemory(device, buffer.memory, nullptr); // also unmaps
        buffer = {};
    }

    void CloseDevice() {
        if (!device) return;
        for (auto* buffer : {&source, &history, &upload, &parameters, &readback, &work[0], &work[1]})
            Release(*buffer);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, commandPool, nullptr);
        vkDestroyDescriptorPool(device, descriptorPool, nullptr);
        vkDestroyPipeline(device, pipeline, nullptr);
        vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
        vkDestroyDevice(device, nullptr);
        fence = {};
        commandPool = {};
        commands = {};
        descriptorPool = {};
        sets = {};
        pipeline = {};
        pipelineLayout = {};
        setLayout = {};
        queue = {};
        device = {};
        boundBytes = 0;
    }

    // Grow-only. The caller guarantees that no submitted work uses the buffer.
    bool Reserve(Buffer& buffer, VkDeviceSize bytes, VkBufferUsageFlags usage, bool map,
                 MemoryChoices choices) {
        if (buffer.capacity >= bytes) return true;
        boundBytes = 0;
        Release(buffer);

        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = (bytes + kAllocationStep - 1) / kAllocationStep * kAllocationStep;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &info, nullptr, &buffer.handle) != VK_SUCCESS) {
            buffer = {};
            return false;
        }
        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(device, buffer.handle, &needs);

        for (const auto& choice : choices) {
            for (std::uint32_t type = 0; type < memory.memoryTypeCount; ++type) {
                const auto flags = memory.memoryTypes[type].propertyFlags;
                // Other property bits (protected, lazy, vendor) need opt-in features.
                if (!(needs.memoryTypeBits & (1u << type)) ||
                    (flags & ~(kLocal | kVisible | kCoherent | kCached)) ||
                    (flags & choice.required) != choice.required || (flags & choice.avoided) ||
                    needs.size > memory.memoryHeaps[memory.memoryTypes[type].heapIndex].size)
                    continue;
                VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                allocate.allocationSize = needs.size;
                allocate.memoryTypeIndex = type;
                VkDeviceMemory candidate{};
                if (vkAllocateMemory(device, &allocate, nullptr, &candidate) != VK_SUCCESS) continue;
                void* pointer{};
                if (map && vkMapMemory(device, candidate, 0, VK_WHOLE_SIZE, 0, &pointer) != VK_SUCCESS) {
                    vkFreeMemory(device, candidate, nullptr);
                    continue;
                }
                buffer.memory = candidate;
                if (vkBindBufferMemory(device, buffer.handle, candidate, 0) != VK_SUCCESS) {
                    // A buffer whose bind failed cannot be bound again.
                    Release(buffer);
                    return false;
                }
                buffer.capacity = info.size;
                buffer.mapped = static_cast<std::uint8_t*>(pointer);
                buffer.coherent = (flags & kCoherent) != 0;
                return true;
            }
        }
        Release(buffer);
        return false;
    }

    // Shared memory lets integrated GPUs read the frame without an upload copy.
    bool ReserveInput(Buffer& buffer, VkDeviceSize bytes) {
        constexpr VkBufferUsageFlags usage =
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (integrated &&
            Reserve(buffer, bytes, usage, true,
                    {{kLocal | kVisible | kCoherent, kCached}, {kLocal | kVisible | kCoherent, 0}}))
            return true;
        return Reserve(buffer, bytes, usage, false, {{kLocal, kVisible}, {kLocal, 0}});
    }

    bool ReserveFrame(VkDeviceSize bytes, bool hasHistory, bool pingPong) {
        if (!ReserveInput(source, bytes) || (hasHistory && !ReserveInput(history, bytes)))
            return false;
        for (std::size_t i = 0; i < (pingPong ? 2u : 1u); ++i) {
            if (!Reserve(work[i], bytes,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false,
                         {{kLocal, kVisible}, {kLocal, 0}}))
                return false;
        }
        const VkDeviceSize staged =
            (source.mapped ? 0 : bytes) + (hasHistory && !history.mapped ? bytes : 0);
        if (staged && !Reserve(upload, staged, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true,
                               {{kVisible | kCoherent, kLocal | kCached}, {kVisible | kCoherent, 0}}))
            return false;
        // Cached memory matters here: CPU reads from write-combined memory are slow.
        return Reserve(readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                       {{kVisible | kCoherent | kCached, 0}, {kVisible | kCached, 0},
                        {kVisible | kCoherent, 0}});
    }

    void BindFrame(VkDeviceSize bytes) {
        if (boundBytes == bytes) return;
        for (std::size_t withHistory = 0; withHistory < 2; ++withHistory) {
            const Buffer& previous = withHistory ? history : source;
            const std::array<std::array<const Buffer*, 3>, 3> routes{{
                {&source, &previous, &work[0]},
                {&work[0], &previous, &work[1]},
                {&work[1], &previous, &work[0]},
            }};
            for (std::size_t route = 0; route < routes.size(); ++route) {
                // Routes this frame cannot use may still lack a large enough
                // buffer. Reserving it later forces another rewrite.
                if (std::any_of(routes[route].begin(), routes[route].end(),
                                [&](const Buffer* buffer) { return buffer->capacity < bytes; }))
                    continue;
                std::array<VkDescriptorBufferInfo, 4> buffers{};
                std::array<VkWriteDescriptorSet, 4> writes{};
                for (std::uint32_t binding = 0; binding < 4; ++binding) {
                    buffers[binding] = binding < 3
                        ? VkDescriptorBufferInfo{routes[route][binding]->handle, 0, bytes}
                        : VkDescriptorBufferInfo{parameters.handle, 0, sizeof(Pass)};
                    writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    writes[binding].dstSet = sets[withHistory][route];
                    writes[binding].dstBinding = binding;
                    writes[binding].descriptorCount = 1;
                    writes[binding].descriptorType = binding < 3
                        ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                    writes[binding].pBufferInfo = &buffers[binding];
                }
                vkUpdateDescriptorSets(device, static_cast<std::uint32_t>(writes.size()), writes.data(),
                                       0, nullptr);
            }
        }
        boundBytes = bytes;
    }

    bool OpenDevice(VkPhysicalDevice candidate, std::uint32_t family) {
        physical = candidate;
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        limits = properties.limits;
        integrated = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        // Mandatory core feature. Matches D3D's bounds-checked buffer access.
        VkPhysicalDeviceFeatures supported{};
        vkGetPhysicalDeviceFeatures(physical, &supported);
        if (!supported.robustBufferAccess) return false;
        VkPhysicalDeviceFeatures features{};
        features.robustBufferAccess = VK_TRUE;
        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.pEnabledFeatures = &features;
        if (vkCreateDevice(physical, &deviceInfo, nullptr, &device) != VK_SUCCESS) {
            device = {};
            return false;
        }
        vkGetDeviceQueue(device, family, 0, &queue);
        if (CreatePipeline() && CreateFrameObjects(family)) return true;
        CloseDevice();
        return false;
    }

    bool CreatePipeline() {
        std::array<VkDescriptorSetLayoutBinding, 4> bindings{};
        for (std::uint32_t i = 0; i < bindings.size(); ++i) {
            bindings[i].binding = i;
            // A dynamic offset lets all passes share one parameter buffer and set.
            bindings[i].descriptorType =
                i < 3 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
        setInfo.pBindings = bindings.data();
        if (vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout) != VK_SUCCESS) {
            setLayout = {};
            return false;
        }
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &setLayout;
        if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS) {
            pipelineLayout = {};
            return false;
        }
        VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = sizeof(kEffectsSpv);
        moduleInfo.pCode = kEffectsSpv;
        VkShaderModule shader{};
        if (vkCreateShaderModule(device, &moduleInfo, nullptr, &shader) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = shader;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = pipelineLayout;
        pipelineInfo.basePipelineIndex = -1;
        const auto result =
            vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
        vkDestroyShaderModule(device, shader, nullptr);
        if (result != VK_SUCCESS) pipeline = {};
        return result == VK_SUCCESS;
    }

    bool CreateFrameObjects(std::uint32_t family) {
        constexpr std::uint32_t setCount = 6;
        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, setCount * 3},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, setCount},
        }};
        VkDescriptorPoolCreateInfo descriptorInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        descriptorInfo.maxSets = setCount;
        descriptorInfo.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
        descriptorInfo.pPoolSizes = sizes.data();
        if (vkCreateDescriptorPool(device, &descriptorInfo, nullptr, &descriptorPool) != VK_SUCCESS) {
            descriptorPool = {};
            return false;
        }
        const std::array<VkDescriptorSetLayout, 3> layouts{setLayout, setLayout, setLayout};
        for (auto& group : sets) {
            VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            allocate.descriptorPool = descriptorPool;
            allocate.descriptorSetCount = static_cast<std::uint32_t>(layouts.size());
            allocate.pSetLayouts = layouts.data();
            if (vkAllocateDescriptorSets(device, &allocate, group.data()) != VK_SUCCESS) return false;
        }

        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = family;
        if (vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool) != VK_SUCCESS) {
            commandPool = {};
            return false;
        }
        VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commandInfo.commandPool = commandPool;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &commandInfo, &commands) != VK_SUCCESS) return false;
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
            fence = {};
            return false;
        }

        const auto alignment = std::max<VkDeviceSize>(limits.minUniformBufferOffsetAlignment, 1);
        parameterStride = (sizeof(Pass) + alignment - 1) / alignment * alignment;
        return Reserve(parameters, parameterStride * kMaximumPasses, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                       true, {{kLocal | kVisible | kCoherent, 0}, {kVisible | kCoherent, 0}});
    }

    void Barrier(VkPipelineStageFlags before, VkAccessFlags written, VkPipelineStageFlags after,
                 VkAccessFlags used) {
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        barrier.srcAccessMask = written;
        barrier.dstAccessMask = used;
        vkCmdPipelineBarrier(commands, before, after, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    }

    // Copies the caller's pixels and parameters, then records the whole frame.
    bool Record(unsigned width, unsigned height, VkDeviceSize bytes,
                std::span<const std::uint8_t> bgra, std::span<const std::uint8_t> previous,
                std::span<const Pass> passes) {
        if (vkResetCommandPool(device, commandPool, 0) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(commands, &begin) != VK_SUCCESS) return false;

        // Submission makes earlier writes to coherent mappings visible.
        VkDeviceSize staged = 0;
        const auto supply = [&](const Buffer& target, std::span<const std::uint8_t> pixels) {
            const auto size = static_cast<std::size_t>(bytes);
            if (target.mapped) {
                std::memcpy(target.mapped, pixels.data(), size);
                return;
            }
            std::memcpy(upload.mapped + staged, pixels.data(), size);
            const VkBufferCopy region{staged, 0, bytes};
            vkCmdCopyBuffer(commands, upload.handle, target.handle, 1, &region);
            staged += bytes;
        };
        supply(source, bgra);
        if (!previous.empty()) supply(history, previous);
        for (std::size_t i = 0; i < passes.size(); ++i)
            std::memcpy(parameters.mapped + i * parameterStride, passes[i].words.data(), sizeof(Pass));

        if (staged)
            Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        const auto& group = sets[previous.empty() ? 0 : 1];
        for (std::size_t i = 0; i < passes.size(); ++i) {
            if (i)
                Barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            const auto set = group[i == 0 ? 0 : i % 2 ? 1 : 2];
            const auto offset = static_cast<std::uint32_t>(i * parameterStride);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set,
                                    1, &offset);
            // At most 1024 groups per axis. Vulkan guarantees 65535.
            vkCmdDispatch(commands, (width + kGroupSize - 1) / kGroupSize,
                          (height + kGroupSize - 1) / kGroupSize, 1);
        }

        Barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy region{0, 0, bytes};
        vkCmdCopyBuffer(commands, work[(passes.size() - 1) % 2].handle, readback.handle, 1, &region);
        Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_HOST_READ_BIT);
        return vkEndCommandBuffer(commands) == VK_SUCCESS;
    }
};

// Executors whose submission never provably completed. The driver may still
// touch their memory, so they stay whole until the fence resolves or the
// process exits. Raw pointers keep static destruction away from the driver.
std::mutex quarantineMutex;
State* quarantined{};

void Quarantine(std::unique_ptr<State> state) noexcept {
    const std::scoped_lock lock(quarantineMutex);
    state->nextQuarantined = quarantined;
    quarantined = state.release();
}

// Frees entries that finished late. Returns false while any remain unknown.
bool ResolveQuarantine() {
    const std::scoped_lock lock(quarantineMutex);
    for (auto** link = &quarantined; *link;) {
        auto* state = *link;
        const auto status = vkGetFenceStatus(state->device, state->fence);
        if (status == VK_SUCCESS || status == VK_ERROR_DEVICE_LOST) {
            *link = state->nextQuarantined;
            delete state;
        } else {
            link = &state->nextQuarantined;
        }
    }
    return quarantined == nullptr;
}

struct Candidate {
    VkPhysicalDevice device{};
    std::uint32_t family{};
    std::tuple<bool, bool, VkDeviceSize> rank; // native driver, discrete, local memory
};

std::vector<Candidate> HardwareCandidates(VkInstance instance) {
    std::uint32_t count{};
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || !count) return {};
    std::vector<VkPhysicalDevice> devices(count);
    const auto listed = vkEnumeratePhysicalDevices(instance, &count, devices.data());
    if (listed != VK_SUCCESS && listed != VK_INCOMPLETE) return {};
    devices.resize(count);

    std::vector<Candidate> candidates;
    for (const auto device : devices) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);
        const bool discrete = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        const auto& limits = properties.limits;
        // Excludes software rasterizers. Vulkan only guarantees 128 invocations,
        // while the shader's groups need 256.
        if ((!discrete && properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ||
            (properties.vendorID == 0x1414 && properties.deviceID == 0x8c) ||
            properties.apiVersion < RequiredApiVersion() ||
            limits.maxComputeWorkGroupInvocations < kGroupSize * kGroupSize ||
            limits.maxComputeWorkGroupSize[0] < kGroupSize ||
            limits.maxComputeWorkGroupSize[1] < kGroupSize)
            continue;

        std::uint32_t familyCount{};
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());
        // A compute-only family avoids queueing behind graphics work.
        auto family = familyCount;
        for (std::uint32_t i = 0; i < familyCount; ++i) {
            const auto flags = families[i].queueFlags;
            if (!families[i].queueCount || !(flags & VK_QUEUE_COMPUTE_BIT)) continue;
            if (!(flags & VK_QUEUE_GRAPHICS_BIT)) {
                family = i;
                break;
            }
            if (family == familyCount) family = i;
        }
        if (family == familyCount) continue;

        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(device, &memory);
        VkDeviceSize local{};
        for (std::uint32_t i = 0; i < memory.memoryHeapCount; ++i)
            if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                local = std::max(local, memory.memoryHeaps[i].size);
        // Mesa's D3D12 translation driver lists the same GPU a second time.
        const bool native =
            !std::string_view(properties.deviceName).starts_with("Microsoft Direct3D12");
        candidates.push_back({device, family, {native, discrete, local}});
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& a, const Candidate& b) { return a.rank > b.rank; });
    return candidates;
}

std::unique_ptr<State> OpenState() {
    // Missing from 1.0 loaders, so it must not be a static import.
    const auto enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    std::uint32_t available = VK_API_VERSION_1_0;
    if (enumerateVersion && enumerateVersion(&available) != VK_SUCCESS) return {};
    if (available < RequiredApiVersion()) return {};

    auto state = std::make_unique<State>();
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "OkuFlow";
    application.apiVersion = RequiredApiVersion();
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &application;
    if (vkCreateInstance(&info, nullptr, &state->instance) != VK_SUCCESS) {
        state->instance = {};
        return {};
    }
    for (const auto& candidate : HardwareCandidates(state->instance))
        if (state->OpenDevice(candidate.device, candidate.family)) return state;
    return {};
}

// Confined to its owner's worker thread. Run blocks until the frame finishes,
// so between calls the GPU never holds a reference to this executor.
class VulkanCompute final : public Compute {
public:
    explicit VulkanCompute(std::unique_ptr<State> state) : state_(std::move(state)) {}

    bool Run(unsigned width, unsigned height, std::span<const std::uint8_t> bgra,
             std::span<const std::uint8_t> history, std::span<const Pass> passes,
             std::span<std::uint8_t> output) override {
        if (!state_ || !width || !height || width > kMaximumExtent || height > kMaximumExtent ||
            passes.size() > kMaximumPasses)
            return false;
        const auto bytes = VkDeviceSize{width} * height * 4;
        if (bytes > state_->limits.maxStorageBufferRange || bgra.size() != bytes ||
            (!history.empty() && history.size() != bytes) || output.size() < bytes)
            return false;
        if (passes.empty()) {
            std::memmove(output.data(), bgra.data(), bgra.size());
            return true;
        }
        // The input already serves as history when both are the same pixels.
        if (history.data() == bgra.data()) history = {};

        auto& state = *state_;
        if (!state.ReserveFrame(bytes, !history.empty(), passes.size() > 1)) return false;
        state.BindFrame(bytes);
        if (!state.Record(width, height, bytes, bgra, history, passes) ||
            vkResetFences(state.device, 1, &state.fence) != VK_SUCCESS)
            return false;

        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &state.commands;
        const auto submitted = vkQueueSubmit(state.queue, 1, &submit, state.fence);
        if (submitted != VK_SUCCESS) {
            // Out-of-memory submissions never start and a lost device is
            // finished. Any other error leaves the submission unknown.
            if (submitted == VK_ERROR_DEVICE_LOST)
                state_.reset();
            else if (submitted != VK_ERROR_OUT_OF_HOST_MEMORY &&
                     submitted != VK_ERROR_OUT_OF_DEVICE_MEMORY)
                Quarantine(std::move(state_));
            return false;
        }
        const auto waited = vkWaitForFences(state.device, 1, &state.fence, VK_TRUE, kFrameTimeoutNs);
        if (waited == VK_ERROR_DEVICE_LOST) {
            state_.reset();
            return false;
        }
        if (waited != VK_SUCCESS) {
            Quarantine(std::move(state_));
            return false;
        }

        if (!state.readback.coherent) {
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = state.readback.memory;
            range.size = VK_WHOLE_SIZE;
            if (vkInvalidateMappedMemoryRanges(state.device, 1, &range) != VK_SUCCESS) return false;
        }
        std::memcpy(output.data(), state.readback.mapped, static_cast<std::size_t>(bytes));
        return true;
    }

private:
    std::unique_ptr<State> state_; // empty after device loss or quarantine
};

} // namespace

std::unique_ptr<Compute> CreateVulkanCompute() {
    try {
        if (!LoaderAvailable() || !ResolveQuarantine()) return {};
        auto state = OpenState();
        if (!state) return {};
        return std::make_unique<VulkanCompute>(std::move(state));
    } catch (...) {
        return {};
    }
}

} // namespace okuflow::processing

#else

namespace okuflow::processing {

std::unique_ptr<Compute> CreateVulkanCompute() { return {}; }

} // namespace okuflow::processing

#endif
