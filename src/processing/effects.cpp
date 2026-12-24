#include "effects.hpp"

#pragma warning(push)
#pragma warning(disable : 4324) // Vendor constant buffer is over-aligned on purpose.
#include "../../third_party/nvidia_nis/NIS_Config.h"
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <execution>
#include <numeric>
#include <optional>
#include <thread>

namespace okuflow::processing {
namespace {

using std::uint32_t;
using std::uint8_t;

// Mirrors effects.hlsl.
enum Op : uint32_t {
    kPoint,         // per-pixel stages selected by PointFlag
    kBlur,          // 4 radius; table = weights; flag 1 = vertical
    kBoxHorizontal, // 4 radius; flag 1 = odd columns hold spread
    kFlatten,       // 4 radius, 5 target, 6 strength, 7 glare strength
    kInkMask,       // 4 radius, 5 Sauvola k, 6 softness; flag 1 = light text
    kInkComposite,  // 4 stroke radius, 5/6 colors, 7 hysteresis, 8/9 shown colors;
                    // flag 1 = dilate, flag 2 = hysteresis
    kBilateral,
    kTextSharpen,   // 5 amount; flag 1 = weight by local ink range
    kClahe,         // table = packed tile curves
    kNis,           // 5.. NisFilter
    kRcas,          // 5 sharpness
};

enum PointFlag : uint32_t {
    kBlackWhite = 1, // 4 luma threshold x1000
    kTone = 2,       // table top bytes and kToneLow = 16-bit tone curve
    kLut = 4,        // table colors, indexed by toned luma
    kTemporal = 8,   // 5 weight of the current frame, 65536 = 1
    kMarker = 16,    // 6/7 center, 8/9 squared outer and inner radii
};

enum Word : std::size_t { kWidth, kHeight, kOp, kFlags, kArgument, kTable = 64, kToneLow = 320 };

constexpr int kMaxBlurRadius = 50;
constexpr int kMinBoxRadius = 8; // The shader's shared window core needs 8..128.
constexpr int kMaxBoxRadius = 128;
constexpr int kClaheTiles = 8;

float Real(const Pass& pass, std::size_t word) { return std::bit_cast<float>(pass.words[word]); }
void SetReal(Pass& pass, std::size_t word, double value) {
    pass.words[word] = std::bit_cast<uint32_t>(static_cast<float>(value));
}

double Bounded(float value, double low, double high, double fallback) {
    return std::isfinite(value) ? std::clamp(static_cast<double>(value), low, high) : fallback;
}
double Unit(float value) { return Bounded(value, 0.0, 1.0, 0.0); }
float Saturate(float value) { return std::min(std::max(value, 0.0f), 1.0f); }

uint32_t Channel(uint32_t pixel, int index) { return (pixel >> (index * 8)) & 255u; }
uint32_t Pack(uint32_t b, uint32_t g, uint32_t r, uint32_t top) {
    return b | (g << 8) | (r << 16) | (top << 24);
}
uint32_t Round(float value) {
    return static_cast<uint32_t>(std::min(std::max(value, 0.0f), 255.0f) + 0.5f);
}
uint32_t Luma1000(uint32_t b, uint32_t g, uint32_t r) { return 114u * b + 587u * g + 299u * r; }
uint32_t Luma1000(uint32_t pixel) {
    return Luma1000(Channel(pixel, 0), Channel(pixel, 1), Channel(pixel, 2));
}
uint32_t LumaByte(uint32_t pixel) { return (Luma1000(pixel) + 500u) / 1000u; }

uint32_t LoadPixel(const uint8_t* bytes, std::size_t index) {
    uint32_t pixel;
    std::memcpy(&pixel, bytes + index * sizeof(pixel), sizeof(pixel));
    return pixel;
}

// ---- CPU executor -------------------------------------------------------

struct Frame {
    int width{};
    int height{};
    const uint32_t* source{};
    const uint8_t* history{};
    uint32_t* target{};

    std::size_t Offset(int y) const {
        return static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    }
    // Rows repeat past the top and bottom edges.
    const uint32_t* Row(int y) const { return source + Offset(std::clamp(y, 0, height - 1)); }
    uint32_t* Output(int y) const { return target + Offset(y); }
    uint32_t Previous(int x, int y) const {
        return LoadPixel(history, Offset(y) + static_cast<std::size_t>(x));
    }
};

// Runs body(firstRow, lastRow) on contiguous bands using the system pool.
template <class Body>
void ParallelRows(int height, const Body& body) {
    const int cores = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    const int bands = std::clamp(height / 32, 1, cores);
    if (bands == 1) {
        body(0, height);
        return;
    }
    std::vector<int> index(static_cast<std::size_t>(bands));
    std::iota(index.begin(), index.end(), 0);
    std::for_each(std::execution::par, index.begin(), index.end(), [&](int band) {
        body(static_cast<int>(static_cast<std::int64_t>(height) * band / bands),
             static_cast<int>(static_cast<std::int64_t>(height) * (band + 1) / bands));
    });
}

void RunPoint(const Pass& pass, const Frame& frame) {
    const uint32_t flags = pass.words[kFlags];
    const uint32_t threshold = pass.words[4], weight = pass.words[5];
    const float centerX = Real(pass, 6), centerY = Real(pass, 7);
    const float outer = Real(pass, 8), inner = Real(pass, 9);
    std::array<uint32_t, 256> tone{};
    if (flags & kTone) {
        for (std::size_t i = 0; i < tone.size(); ++i) {
            tone[i] = ((pass.words[kTable + i] >> 24) << 8) |
                      ((pass.words[kToneLow + i / 4] >> ((i % 4) * 8)) & 255u);
        }
    }
    ParallelRows(frame.height, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const uint32_t* in = frame.Row(y);
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < frame.width; ++x) {
                uint32_t pixel = in[x];
                const uint32_t alpha = pixel & 0xff000000u;
                if (flags & kBlackWhite) {
                    pixel = alpha | (Luma1000(pixel) >= threshold ? 0xffffffu : 0u);
                }
                if (flags & kTone) {
                    const uint32_t b = tone[Channel(pixel, 0)], g = tone[Channel(pixel, 1)],
                                   r = tone[Channel(pixel, 2)];
                    // Tones span 0..65535 = 255 * 257.
                    pixel = alpha | (flags & kLut
                        ? pass.words[kTable + Luma1000(b, g, r) / 257000u] & 0xffffffu
                        : Pack(b / 257u, g / 257u, r / 257u, 0u));
                }
                if (flags & kTemporal) {
                    const uint32_t previous = frame.Previous(x, y);
                    uint32_t blended = 0xff000000u;
                    for (int c = 0; c < 3; ++c) {
                        const uint32_t now = Channel(pixel, c), before = Channel(previous, c);
                        uint32_t value = (weight * now + (65536u - weight) * before + 32768u) >> 16;
                        // Byte history would stall short of the target; always
                        // advance at least one level.
                        if (value == before && weight) {
                            value = value + (now > before ? 1u : 0u) - (now < before ? 1u : 0u);
                        }
                        blended |= value << (c * 8);
                    }
                    pixel = blended;
                }
                if (flags & kMarker) {
                    const float dx = static_cast<float>(x) - centerX;
                    const float dy = static_cast<float>(y) - centerY;
                    const float distance = dx * dx + dy * dy;
                    if (distance <= outer) pixel = distance <= inner ? 0xffffffffu : 0xffff0000u;
                }
                out[x] = pixel;
            }
        }
    });
}

// Integer weights summing to 65536 keep every partial sum exact in a float.
void AddWeighted(float* sum, const uint8_t* a, const uint8_t* b, float weight, int count) {
    for (int i = 0; i < count; ++i) {
        sum[i] += weight * static_cast<float>(static_cast<int>(a[i]) + static_cast<int>(b[i]));
    }
}

void RunBlur(const Pass& pass, const Frame& frame) {
    const bool vertical = (pass.words[kFlags] & 1u) != 0u;
    const int radius = std::min(static_cast<int>(pass.words[kArgument]), kMaxBlurRadius);
    const int width = frame.width, bytes = width * 4;
    ParallelRows(frame.height, [&](int begin, int end) {
        std::vector<float> sum(static_cast<std::size_t>(bytes));
        std::vector<uint32_t> padded(vertical ? 0u : static_cast<std::size_t>(width + 2 * radius));
        for (int y = begin; y < end; ++y) {
            const uint32_t* middle = frame.Row(y);
            if (!vertical) {
                std::fill_n(padded.begin(), radius, middle[0]);
                std::copy_n(middle, width, padded.begin() + radius);
                std::fill_n(padded.begin() + radius + width, radius, middle[width - 1]);
                middle = padded.data() + radius;
            }
            const auto tap = [&](int offset) {
                return reinterpret_cast<const uint8_t*>(vertical ? frame.Row(y + offset)
                                                                 : middle + offset);
            };
            float* total = sum.data();
            const uint8_t* center = tap(0);
            const float centerWeight = static_cast<float>(pass.words[kTable]);
            for (int i = 0; i < bytes; ++i) total[i] = centerWeight * static_cast<float>(center[i]);
            for (int k = 1; k <= radius; ++k) {
                const uint32_t weight = pass.words[kTable + static_cast<std::size_t>(k)];
                AddWeighted(total, tap(-k), tap(k), static_cast<float>(weight), bytes);
            }
            uint8_t* out = reinterpret_cast<uint8_t*>(frame.Output(y));
            for (int i = 0; i < bytes; ++i) {
                out[i] = static_cast<uint8_t>((static_cast<int>(total[i]) + 32768) >> 16);
            }
        }
    });
}

void RunBoxHorizontal(const Pass& pass, const Frame& frame) {
    const int radius = static_cast<int>(pass.words[kArgument]), width = frame.width;
    const bool spread = (pass.words[kFlags] & 1u) != 0u;
    ParallelRows(frame.height, [&](int begin, int end) {
        std::vector<uint32_t> values(static_cast<std::size_t>(width));
        uint32_t* luma = values.data();
        for (int y = begin; y < end; ++y) {
            const uint32_t* in = frame.Row(y);
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < width; ++x) luma[x] = LumaByte(in[x]);
            uint32_t sum = 0, squares = 0, count = 0;
            const auto add = [&](int x) {
                sum += luma[x];
                squares += luma[x] * luma[x];
                ++count;
            };
            for (int x = 0; x < std::min(radius, width); ++x) add(x);
            for (int x = 0; x < width; ++x) {
                if (x + radius < width) add(x + radius);
                if (x > radius) {
                    const uint32_t value = luma[x - radius - 1];
                    sum -= value;
                    squares -= value * value;
                    --count;
                }
                uint32_t auxiliary = (sum + count / 2u) / count;
                if (spread && (x & 1)) {
                    const float scatter = static_cast<float>(count * squares - sum * sum);
                    auxiliary = std::min(static_cast<uint32_t>(
                        2.0f * std::sqrt(scatter) / static_cast<float>(count) + 0.5f), 255u);
                }
                out[x] = (in[x] & 0xffffffu) | (auxiliary << 24);
            }
        }
    });
}

// Slides a vertical window over the auxiliary byte. row(y, count, sums,
// squares) receives the per-column totals.
template <class RowBody>
void BoxVertical(const Pass& pass, const Frame& frame, const RowBody& row) {
    const int radius = static_cast<int>(pass.words[kArgument]), height = frame.height;
    ParallelRows(height, [&](int begin, int end) {
        std::vector<uint32_t> sumRow(static_cast<std::size_t>(frame.width));
        std::vector<uint32_t> squareRow(sumRow.size());
        uint32_t *sums = sumRow.data(), *squares = squareRow.data();
        uint32_t count = 0;
        const auto add = [&](int y) {
            const uint32_t* in = frame.Row(y);
            for (int x = 0; x < frame.width; ++x) {
                const uint32_t value = in[x] >> 24;
                sums[x] += value;
                squares[x] += value * value;
            }
            ++count;
        };
        const auto remove = [&](int y) {
            const uint32_t* in = frame.Row(y);
            for (int x = 0; x < frame.width; ++x) {
                const uint32_t value = in[x] >> 24;
                sums[x] -= value;
                squares[x] -= value * value;
            }
            --count;
        };
        for (int y = std::max(begin - radius, 0); y < std::min(begin + radius, height); ++y) add(y);
        for (int y = begin; y < end; ++y) {
            if (y + radius < height) add(y + radius);
            if (y > begin && y > radius) remove(y - radius - 1);
            row(y, count, sums, squares);
        }
    });
}

void RunFlatten(const Pass& pass, const Frame& frame) {
    const float target = Real(pass, 5), strength = Real(pass, 6), glareStrength = Real(pass, 7);
    BoxVertical(pass, frame, [&](int y, uint32_t count, const uint32_t* sums, const uint32_t*) {
        const uint32_t* in = frame.Row(y);
        uint32_t* out = frame.Output(y);
        const float scale = 255.0f * static_cast<float>(count);
        for (int x = 0; x < frame.width; ++x) {
            const float background = static_cast<float>(sums[x]) / scale;
            const float luma = static_cast<float>(Luma1000(in[x])) / 255000.0f;
            float corrected = Saturate(luma + strength * (target - background));
            if (luma > 0.94f && background < 0.91f) {
                const float glare = Saturate((luma - 0.94f) / 0.06f) * glareStrength;
                corrected += glare * (std::min(background + 0.08f, 0.94f) - corrected);
            }
            const float delta = (corrected - luma) * 255.0f;
            const auto shift = [&](int c) {
                return Round(static_cast<float>(Channel(in[x], c)) + delta);
            };
            out[x] = Pack(shift(0), shift(1), shift(2), 255u);
        }
    });
}

void RunInkMask(const Pass& pass, const Frame& frame) {
    const float k = Real(pass, 5), softness = Real(pass, 6);
    const bool lightText = (pass.words[kFlags] & 1u) != 0u;
    BoxVertical(pass, frame, [&](int y, uint32_t count, const uint32_t* sums,
                                 const uint32_t* squares) {
        const uint32_t* in = frame.Row(y);
        uint32_t* out = frame.Output(y);
        const float samples = static_cast<float>(count);
        for (int x = 0; x < frame.width; ++x) {
            const int even = x & ~1;
            // An odd width leaves the last even column without its partner.
            const int odd = (x | 1) < frame.width ? x | 1 : frame.width - 2;
            const uint32_t sum = sums[even];
            // Total variance = variance of row means + mean of row variances.
            const float variance =
                static_cast<float>(count * squares[even] - sum * sum) / (samples * samples) +
                (odd < 0 ? 0.0f : static_cast<float>(squares[odd]) / (4.0f * samples));
            float luma = static_cast<float>(Luma1000(in[x])) / 255000.0f;
            float mean = static_cast<float>(sum) / (255.0f * samples);
            if (lightText) { // Treat the inverted image as dark ink.
                luma = 1.0f - luma;
                mean = 1.0f - mean;
            }
            const float threshold = mean * (1.0f + k * (std::sqrt(variance) / 127.5f - 1.0f));
            const float edge = Saturate((luma - threshold + softness) / (2.0f * softness));
            const float ink = 1.0f - edge * edge * (3.0f - 2.0f * edge);
            out[x] = (in[x] & 0xffffffu) | (static_cast<uint32_t>(ink * 255.0f + 0.5f) << 24);
        }
    });
}

void RunInkComposite(const Pass& pass, const Frame& frame) {
    const int radius = std::min(static_cast<int>(pass.words[kArgument]), 3);
    const bool dilate = (pass.words[kFlags] & 1u) != 0u;
    const bool hysteresis = (pass.words[kFlags] & 2u) != 0u;
    const uint32_t foreground = pass.words[5], background = pass.words[6];
    const float strength = Real(pass, 7);
    std::array<float, 3> paper{}, span{};
    float length = 0.0f;
    for (int c = 0; c < 3; ++c) {
        const auto i = static_cast<std::size_t>(c);
        paper[i] = static_cast<float>(Channel(pass.words[9], c));
        span[i] = static_cast<float>(Channel(pass.words[8], c)) - paper[i];
        length += span[i] * span[i];
    }
    std::array<uint32_t, 256> colors{};
    for (uint32_t ink = 0; ink < 256u; ++ink) {
        const auto mix = [&](int c) {
            return (Channel(foreground, c) * ink + Channel(background, c) * (255u - ink) + 127u) / 255u;
        };
        colors[ink] = Pack(mix(0), mix(1), mix(2), 255u);
    }
    const auto widen = [dilate](uint32_t a, uint32_t b) {
        return dilate ? std::max(a, b) : std::min(a, b);
    };
    ParallelRows(frame.height, [&](int begin, int end) {
        std::vector<uint32_t> column(static_cast<std::size_t>(frame.width));
        uint32_t* extreme = column.data();
        for (int y = begin; y < end; ++y) {
            const uint32_t* in = frame.Row(y);
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < frame.width; ++x) extreme[x] = in[x] >> 24;
            for (int j = 1; j <= radius; ++j) {
                const uint32_t *above = frame.Row(y - j), *below = frame.Row(y + j);
                for (int x = 0; x < frame.width; ++x) {
                    extreme[x] = widen(extreme[x], widen(above[x] >> 24, below[x] >> 24));
                }
            }
            for (int x = 0; x < frame.width; ++x) {
                uint32_t ink = extreme[x];
                for (int i = 1; i <= radius; ++i) {
                    ink = widen(ink, widen(extreme[std::max(x - i, 0)],
                                           extreme[std::min(x + i, frame.width - 1)]));
                }
                if (hysteresis && std::abs(static_cast<float>(ink) / 255.0f - 0.5f) < strength) {
                    // The previous output lies on the line between the shown
                    // text colors; projecting onto it recovers its ink.
                    const uint32_t previous = frame.Previous(x, y);
                    float along = 0.0f;
                    for (int c = 0; c < 3; ++c) {
                        const auto i = static_cast<std::size_t>(c);
                        along += (static_cast<float>(Channel(previous, c)) - paper[i]) * span[i];
                    }
                    ink = static_cast<uint32_t>(Saturate(along / length) * 255.0f + 0.5f);
                }
                out[x] = colors[ink];
            }
        }
    });
}

void RunBilateral(const Frame& frame) {
    // Range weights by squared color distance; beyond the table they are nil.
    static const std::vector<float> range = [] {
        std::vector<float> weights(24000);
        for (std::size_t i = 0; i < weights.size(); ++i) {
            weights[i] = std::exp(-static_cast<float>(i) / 2352.0f);
        }
        return weights;
    }();
    ParallelRows(frame.height, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const std::array rows{frame.Row(y - 1), frame.Row(y), frame.Row(y + 1)};
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < frame.width; ++x) {
                const std::array columns{std::max(x - 1, 0), x, std::min(x + 1, frame.width - 1)};
                const uint32_t center = rows[1][x];
                const int centerB = static_cast<int>(Channel(center, 0));
                const int centerG = static_cast<int>(Channel(center, 1));
                const int centerR = static_cast<int>(Channel(center, 2));
                float sumB = 0.0f, sumG = 0.0f, sumR = 0.0f, weights = 0.0f;
                for (std::size_t j = 0; j < 3; ++j) {
                    for (std::size_t i = 0; i < 3; ++i) {
                        const uint32_t color = rows[j][columns[i]];
                        const int b = static_cast<int>(Channel(color, 0));
                        const int g = static_cast<int>(Channel(color, 1));
                        const int r = static_cast<int>(Channel(color, 2));
                        const auto distance = static_cast<std::size_t>(
                            (b - centerB) * (b - centerB) + (g - centerG) * (g - centerG) +
                            (r - centerR) * (r - centerR));
                        if (distance >= range.size()) continue;
                        const float spatial =
                            i == 1 && j == 1 ? 1.0f : i == 1 || j == 1 ? 0.78f : 0.61f;
                        const float weight = spatial * range[distance];
                        sumB += weight * static_cast<float>(b);
                        sumG += weight * static_cast<float>(g);
                        sumR += weight * static_cast<float>(r);
                        weights += weight;
                    }
                }
                out[x] = Pack(Round(sumB / weights), Round(sumG / weights), Round(sumR / weights),
                              center >> 24);
            }
        }
    });
}

void RunTextSharpen(const Pass& pass, const Frame& frame) {
    const float amount = Real(pass, 5);
    const bool selective = (pass.words[kFlags] & 1u) != 0u;
    ParallelRows(frame.height, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const std::array rows{frame.Row(y - 1), frame.Row(y), frame.Row(y + 1)};
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < frame.width; ++x) {
                const std::array columns{std::max(x - 1, 0), x, std::min(x + 1, frame.width - 1)};
                std::array<uint32_t, 3> sum{};
                uint32_t low = 255u, high = 0u;
                for (const uint32_t* row : rows) {
                    for (const int column : columns) {
                        const uint32_t color = row[column];
                        sum[0] += Channel(color, 0);
                        sum[1] += Channel(color, 1);
                        sum[2] += Channel(color, 2);
                        low = std::min(low, color >> 24);
                        high = std::max(high, color >> 24);
                    }
                }
                const float factor =
                    selective ? amount * (static_cast<float>(high - low) / 255.0f) : amount;
                const auto sharpen = [&](int c) {
                    const float center = static_cast<float>(Channel(rows[1][x], c));
                    const float blurred = static_cast<float>(sum[static_cast<std::size_t>(c)]) / 9.0f;
                    return Round(center + std::clamp((center - blurred) * factor, -28.0f, 28.0f));
                };
                out[x] = Pack(sharpen(0), sharpen(1), sharpen(2), 255u);
            }
        }
    });
}

void RunClahe(const Pass& pass, const Frame& frame) {
    constexpr std::size_t kTiles = kClaheTiles;
    std::array<std::array<float, 17>, kTiles * kTiles> curves{};
    for (std::size_t tile = 0; tile < curves.size(); ++tile) {
        for (std::size_t knot = 1; knot < 16; ++knot) {
            const std::size_t index = tile * 15 + knot - 1;
            curves[tile][knot] = static_cast<float>(
                (pass.words[kTable + index / 3] >> ((index % 3) * 10)) & 1023u) / 1023.0f;
        }
        curves[tile][16] = 1.0f;
    }
    struct Cell {
        std::size_t low, high;
        float blend;
    };
    const auto locate = [](int position, int extent) {
        const float grid = (static_cast<float>(position) + 0.5f) * static_cast<float>(kClaheTiles) /
                           static_cast<float>(extent) - 0.5f;
        const float base = std::floor(grid);
        const int tile = static_cast<int>(base);
        return Cell{static_cast<std::size_t>(std::clamp(tile, 0, kClaheTiles - 1)),
                    static_cast<std::size_t>(std::clamp(tile + 1, 0, kClaheTiles - 1)), grid - base};
    };
    const auto mix = [](float a, float b, float t) { return a + t * (b - a); };
    ParallelRows(frame.height, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const uint32_t* in = frame.Row(y);
            uint32_t* out = frame.Output(y);
            const Cell row = locate(y, frame.height);
            for (int x = 0; x < frame.width; ++x) {
                const Cell column = locate(x, frame.width);
                const float luma = static_cast<float>(Luma1000(in[x])) / 1000.0f;
                const float level = (luma + 1.0f) / 16.0f;
                const std::size_t segment =
                    std::min(static_cast<std::size_t>(level), std::size_t{15});
                const float fraction = level - static_cast<float>(segment);
                const auto curve = [&](std::size_t tileX, std::size_t tileY) {
                    const auto& knots = curves[tileY * kTiles + tileX];
                    return mix(knots[segment], knots[segment + 1], fraction);
                };
                const float mapped =
                    mix(mix(curve(column.low, row.low), curve(column.high, row.low), column.blend),
                        mix(curve(column.low, row.high), curve(column.high, row.high), column.blend),
                        row.blend);
                const float delta = mapped * 255.0f - luma;
                const auto shift = [&](int c) {
                    return Round(static_cast<float>(Channel(in[x], c)) + delta);
                };
                out[x] = Pack(shift(0), shift(1), shift(2), 255u);
            }
        }
    });
}

// Rec. 709 luma in units of 1/2550000: whole numbers, so gradients are exact
// and every backend resolves equal gradients to the same edge direction.
constexpr float kNisUnit = 2550000.0f;

// NVScaler's directional filter at phase 0: its scaler tap is the center
// sample, leaving only the adaptive unsharp term. Stored in the pass verbatim.
struct NisFilter {
    float detectRatio, detectThreshold, minContrast, ratioNorm, boost, epsilon, startY, scaleY,
        strengthMin, strengthScale, limitMin, limitScale, side, middle;

    float operator()(float a, float b, float center, float d, float e) const {
        a /= kNisUnit;
        b /= kNisUnit;
        center /= kNisUnit;
        d /= kNisUnit;
        e /= kNisUnit;
        const float falloff = 1.0f - Saturate((center - startY) * scaleY);
        const float limit = (falloff * limitScale + limitMin) * center;
        const float unsharp = std::min(std::max((side * (b + d) + middle * center) *
            (falloff * strengthScale + strengthMin), -limit), limit);
        const float before = std::max({a, b, center}) - std::min({a, b, center});
        const float after = std::max({d, e, center}) - std::min({d, e, center});
        const float ratio = std::max(before, after) / (std::min(before, after) + epsilon);
        return unsharp * (1.0f - Saturate((ratio - minContrast) * ratioNorm)) * boost;
    }
};
static_assert(sizeof(NisFilter) == 14 * sizeof(float));

void RunNis(const Pass& pass, const Frame& frame) {
    NisFilter filter;
    std::memcpy(&filter, &pass.words[5], sizeof(filter));
    const float threshold = filter.detectThreshold * kNisUnit;
    std::vector<float> luma(frame.Offset(frame.height));
    ParallelRows(frame.height, [&](int begin, int end) {
        for (std::size_t i = frame.Offset(begin); i < frame.Offset(end); ++i) {
            const uint32_t pixel = frame.source[i];
            luma[i] = static_cast<float>(722u * Channel(pixel, 0) + 7152u * Channel(pixel, 1) +
                                         2126u * Channel(pixel, 2));
        }
    });
    ParallelRows(frame.height, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const auto row = [&](int offset) {
                return luma.data() + frame.Offset(std::clamp(y + offset, 0, frame.height - 1));
            };
            const float *above2 = row(-2), *above = row(-1), *middle = row(0), *below = row(1),
                        *below2 = row(2);
            const uint32_t* in = frame.Row(y);
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < frame.width; ++x) {
                const int left = std::max(x - 1, 0), right = std::min(x + 1, frame.width - 1);
                const float nw = above[left], n = above[x], ne = above[right];
                const float w = middle[left], c = middle[x], e = middle[right];
                const float sw = below[left], s = below[x], se = below[right];
                const float g0 = std::abs(nw + n + ne - sw - s - se);
                const float g45 = std::abs(w + nw + n - s - se - e);
                const float g90 = std::abs(nw + w + sw - ne - e - se);
                const float g135 = std::abs(w + sw + s - n - ne - e);
                const float straight = std::max(g0, g90), straightLow = std::min(g0, g90);
                const float diagonal = std::max(g45, g135), diagonalLow = std::min(g45, g135);
                const bool useStraight = straight > straightLow * filter.detectRatio &&
                    straight > threshold && straight > diagonalLow;
                const bool useDiagonal = diagonal > diagonalLow * filter.detectRatio &&
                    diagonal > threshold && diagonal > straightLow;
                const float share =
                    useStraight && useDiagonal ? straight / (straight + diagonal) : 1.0f;
                float correction = 0.0f;
                if (useStraight) {
                    correction += share * (straight == g0
                        ? filter(above2[x], n, c, s, below2[x])
                        : filter(middle[std::max(x - 2, 0)], w, c, e,
                                 middle[std::min(x + 2, frame.width - 1)]));
                }
                if (useDiagonal) {
                    correction += (useStraight ? 1.0f - share : 1.0f) * (diagonal == g45
                        ? filter(nw, (w + n) * 0.5f, c, (s + e) * 0.5f, se)
                        : filter(sw, (s + w) * 0.5f, c, (e + n) * 0.5f, ne));
                }
                const auto shift = [&](int channel) {
                    return Round(static_cast<float>(Channel(in[x], channel)) + correction * 255.0f);
                };
                out[x] = Pack(shift(0), shift(1), shift(2), 255u);
            }
        }
    });
}

void RunRcas(const Pass& pass, const Frame& frame) {
    const float sharpness = Real(pass, 5);
    std::array<float, 256> units{};
    for (std::size_t i = 0; i < units.size(); ++i) units[i] = static_cast<float>(i) / 255.0f;
    const auto reciprocal = [](float value) {
        return 1.0f / (std::abs(value) < 1.0e-8f ? (value < 0.0f ? -1.0e-8f : 1.0e-8f) : value);
    };
    ParallelRows(frame.height, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const uint32_t *above = frame.Row(y - 1), *in = frame.Row(y), *below = frame.Row(y + 1);
            uint32_t* out = frame.Output(y);
            for (int x = 0; x < frame.width; ++x) {
                const int left = std::max(x - 1, 0), right = std::min(x + 1, frame.width - 1);
                std::array<float, 3> center{}, ring{};
                float lobe = -1.0f;
                for (int c = 0; c < 3; ++c) {
                    const auto unit = [&](uint32_t pixel) { return units[Channel(pixel, c)]; };
                    const float n = unit(above[x]), w = unit(in[left]), e = unit(in[right]),
                                s = unit(below[x]), middle = unit(in[x]);
                    const float low = std::min(std::min(n, w), std::min(e, s));
                    const float high = std::max(std::max(n, w), std::max(e, s));
                    const float dark = -std::min(low, middle) * reciprocal(4.0f * high);
                    const float bright = (1.0f - std::max(high, middle)) * reciprocal(4.0f * low - 4.0f);
                    lobe = std::max(lobe, std::max(dark, bright));
                    center[static_cast<std::size_t>(c)] = middle;
                    ring[static_cast<std::size_t>(c)] = n + w + e + s;
                }
                lobe = std::clamp(lobe, -0.1875f, 0.0f) * sharpness;
                const auto resolve = [&](std::size_t c) {
                    return Round((center[c] + ring[c] * lobe) / (4.0f * lobe + 1.0f) * 255.0f);
                };
                out[x] = Pack(resolve(0), resolve(1), resolve(2), 255u);
            }
        }
    });
}

bool RunPass(const Pass& pass, const Frame& frame) {
    switch (pass.words[kOp]) {
    case kPoint: RunPoint(pass, frame); return true;
    case kBlur: RunBlur(pass, frame); return true;
    case kBoxHorizontal: RunBoxHorizontal(pass, frame); return true;
    case kFlatten: RunFlatten(pass, frame); return true;
    case kInkMask: RunInkMask(pass, frame); return true;
    case kInkComposite: RunInkComposite(pass, frame); return true;
    case kBilateral: RunBilateral(frame); return true;
    case kTextSharpen: RunTextSharpen(pass, frame); return true;
    case kClahe: RunClahe(pass, frame); return true;
    case kNis: RunNis(pass, frame); return true;
    case kRcas: RunRcas(pass, frame); return true;
    default: return false;
    }
}

// Byte size of a packed frame, or zero when the kernels cannot index it.
std::size_t FrameBytes(unsigned width, unsigned height) {
    constexpr std::uint64_t kMaxPixels = std::uint64_t{1} << 29;
    const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
    return width <= 65536u && height <= 65536u && pixels <= kMaxPixels
        ? static_cast<std::size_t>(pixels * 4u) : 0u;
}

class CpuCompute final : public Compute {
public:
    bool Run(unsigned width, unsigned height, std::span<const uint8_t> bgra,
             std::span<const uint8_t> history, std::span<const Pass> passes,
             std::span<uint8_t> output) override {
        const std::size_t bytes = FrameBytes(width, height);
        if (history.empty()) history = bgra; // First frame of a stream.
        if (!bytes || bgra.size() < bytes || history.size() < bytes || output.size() < bytes) {
            return false;
        }
        for (const Pass& pass : passes) {
            if (pass.words[kWidth] != width || pass.words[kHeight] != height) return false;
        }
        current_.resize(bytes / 4u);
        next_.resize(bytes / 4u);
        std::memcpy(current_.data(), bgra.data(), bytes);
        for (const Pass& pass : passes) {
            if (!RunPass(pass, {static_cast<int>(width), static_cast<int>(height), current_.data(),
                                history.data(), next_.data()})) {
                return false;
            }
            current_.swap(next_);
        }
        // Written last, so output may be the same memory as input or history.
        std::memcpy(output.data(), current_.data(), bytes);
        return true;
    }

private:
    std::vector<uint32_t> current_, next_;
};

// ---- Pass construction --------------------------------------------------

// A bounded point sample of the frame. Unlike an averaged thumbnail it keeps
// the luma distribution, and applying the tone-changing passes to it shows
// later measurements the image they will really receive.
class Sample {
public:
    Sample(unsigned sourceWidth, unsigned sourceHeight, const uint8_t* bgra) {
        constexpr double kPixels = 512.0 * 512.0;
        step_ = std::max(1u, static_cast<unsigned>(std::ceil(
            std::sqrt(static_cast<double>(sourceWidth) * sourceHeight / kPixels))));
        width = static_cast<int>((sourceWidth + step_ - 1) / step_);
        height = static_cast<int>((sourceHeight + step_ - 1) / step_);
        pixels.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        for (unsigned top = 0; top < sourceHeight; top += step_) {
            const std::size_t row =
                static_cast<std::size_t>(std::min(top + step_ / 2, sourceHeight - 1)) * sourceWidth;
            for (unsigned left = 0; left < sourceWidth; left += step_) {
                pixels.push_back(LoadPixel(bgra, row + std::min(left + step_ / 2, sourceWidth - 1)));
            }
        }
        scratch_.resize(pixels.size());
    }

    // Distances shrink with the sample; strokes become too thin to matter.
    void Apply(Pass pass) {
        pass.words[kWidth] = static_cast<uint32_t>(width);
        pass.words[kHeight] = static_cast<uint32_t>(height);
        switch (pass.words[kOp]) {
        case kBoxHorizontal:
        case kFlatten:
        case kInkMask: pass.words[kArgument] = std::max(1u, pass.words[kArgument] / step_); break;
        case kInkComposite: pass.words[kArgument] = 0; break;
        default: break;
        }
        RunPass(pass, {width, height, pixels.data(), nullptr, scratch_.data()});
        pixels.swap(scratch_);
    }

    std::array<uint32_t, 256> Histogram() const {
        std::array<uint32_t, 256> bins{};
        for (const uint32_t pixel : pixels) ++bins[LumaByte(pixel)];
        return bins;
    }

    int width{}, height{};
    std::vector<uint32_t> pixels;

private:
    unsigned step_{1};
    std::vector<uint32_t> scratch_;
};

struct Scene {
    bool lightText{};
    double backgroundTarget{};
};

// Text polarity from histogram skew, and the background level to flatten to.
Scene AnalyzeScene(const Sample& sample) {
    const auto bins = sample.Histogram();
    const double total = static_cast<double>(sample.pixels.size());
    double mean = 0.0, skew = 0.0;
    for (std::size_t i = 0; i < bins.size(); ++i) mean += bins[i] * (static_cast<double>(i) / 255.0);
    mean /= total;
    for (std::size_t i = 0; i < bins.size(); ++i) {
        const double centered = static_cast<double>(i) / 255.0 - mean;
        skew += bins[i] * centered * centered * centered;
    }
    skew /= total;
    return {std::abs(skew) > 1.0e-5 ? skew > 0.0 : mean < 0.46,
            mean > 0.62 ? 0.78 : mean < 0.34 ? 0.28 : 0.55};
}

struct Levels {
    double low, high;
};

// 2nd and 98th luma percentiles.
Levels MeasureLevels(const Sample& sample) {
    const auto bins = sample.Histogram();
    const std::size_t lowTarget = sample.pixels.size() * 2 / 100;
    const std::size_t highTarget = sample.pixels.size() * 98 / 100;
    int low = -1, high = 255;
    std::size_t cumulative = 0;
    for (int bin = 0; bin < 256; ++bin) {
        cumulative += bins[static_cast<std::size_t>(bin)];
        if (low < 0 && cumulative > lowTarget) low = bin;
        if (cumulative >= highTarget) {
            high = bin;
            break;
        }
    }
    low = std::max(low, 0);
    if (high <= low) high = std::min(low + 1, 255);
    return {low / 255.0, high / 255.0};
}

void SetClaheCurves(Pass& pass, const Sample& sample, double clipLimit) {
    std::vector<std::array<uint32_t, 256>> tiles(kClaheTiles * kClaheTiles);
    std::size_t index = 0;
    for (int y = 0; y < sample.height; ++y) {
        const int row = y * kClaheTiles / sample.height * kClaheTiles;
        for (int x = 0; x < sample.width; ++x) {
            const int tile = row + x * kClaheTiles / sample.width;
            ++tiles[static_cast<std::size_t>(tile)][Luma1000(sample.pixels[index++]) / 1000u];
        }
    }
    const int tilePixels = ((sample.width + 7) / 8) * ((sample.height + 7) / 8);
    const uint32_t clip = std::max(1u, static_cast<uint32_t>(clipLimit * tilePixels / 256.0));
    for (std::size_t tile = 0; tile < tiles.size(); ++tile) {
        uint32_t excess = 0, total = 0;
        for (uint32_t& count : tiles[tile]) {
            total += count;
            excess += count - std::min(count, clip);
            count = std::min(count, clip);
        }
        uint32_t cumulative = 0;
        for (uint32_t bin = 0; bin < 240u; ++bin) {
            cumulative += tiles[tile][bin] + excess / 256u + (bin < excess % 256u ? 1u : 0u);
            if (bin % 16u != 15u) continue;
            // Tiles too small to receive a sample keep an identity curve.
            const uint32_t knot =
                total ? (cumulative * 1023u + total / 2u) / total : (bin + 1u) * 4u;
            const std::size_t slot = tile * 15u + bin / 16u;
            pass.words[kTable + slot / 3u] |= knot << ((slot % 3u) * 10u);
        }
    }
}

// Laplacian variance of luma on a quarter-resolution grid.
float MeasureFocus(unsigned width, unsigned height, const uint8_t* bgra) {
    const auto luma = [&](unsigned x, unsigned y) {
        return Luma1000(LoadPixel(bgra, static_cast<std::size_t>(y) * width + x)) / 255000.0;
    };
    double sum = 0.0, squares = 0.0;
    for (unsigned y = 2; y + 1 < height; y += 4) {
        for (unsigned x = 2; x + 1 < width; x += 4) {
            const double value = luma(x - 1, y) + luma(x + 1, y) + luma(x, y - 1) +
                                 luma(x, y + 1) - 4.0 * luma(x, y);
            sum += value;
            squares += value * value;
        }
    }
    const double count = std::max((width / 4u) * (height / 4u), 1u);
    return static_cast<float>(std::max(squares / count - (sum / count) * (sum / count), 0.0));
}

void SetToneCurve(Pass& pass, const ProcessingSettings& settings, const Levels* levels,
                  DisplayColorTransform transform) {
    const double strength = Unit(settings.autoContrastStrength);
    const double contrast = Bounded(settings.contrast, 0.25, 4.0, 1.0);
    const double brightness = Bounded(settings.brightness, -1.0, 1.0, 0.0);
    const bool lut = transform == DisplayColorTransform::kLumaLut;
    pass.words[kFlags] |= kTone | (lut ? kLut : 0u);
    for (std::size_t i = 0; i < 256; ++i) {
        double value = static_cast<double>(i) / 255.0;
        if (levels) {
            // The range floor keeps nearly flat frames from being blown up.
            const double range = std::max(levels->high - levels->low, 16.0 / 255.0);
            value += strength * (std::clamp((value - levels->low) / range, 0.0, 1.0) - value);
        }
        value = std::clamp((value - 0.5) * contrast + 0.5 + brightness, 0.0, 1.0);
        if (transform == DisplayColorTransform::kInvert) value = 1.0 - value;
        const auto tone = static_cast<uint32_t>(value * 65535.0 + 0.5);
        pass.words[kTable + i] =
            ((tone >> 8) << 24) | (lut ? settings.displayColorLut[i] & 0xffffffu : 0u);
        pass.words[kToneLow + i / 4] |= (tone & 255u) << ((i % 4) * 8);
    }
}

// The color a flat area of `color` reaches after the final tone stage.
uint32_t Graded(Pass point, uint32_t color) {
    point.words[kFlags] &= kTone | kLut;
    uint32_t result = color;
    RunPoint(point, {1, 1, &color, nullptr, &result});
    return result;
}

void SetBlurWeights(Pass& pass, int radius, float sigma) {
    const double width = std::max(static_cast<double>(sigma), 0.001);
    std::array<double, kMaxBlurRadius + 1> weights{};
    double total = 0.0;
    for (int k = 0; k <= radius; ++k) {
        const double weight = std::exp(-(k * k) / (2.0 * width * width));
        weights[static_cast<std::size_t>(k)] = weight;
        total += k ? 2.0 * weight : weight;
    }
    uint32_t sides = 0, used = 0;
    for (uint32_t k = 1; k <= static_cast<uint32_t>(radius); ++k) {
        const auto weight = static_cast<uint32_t>(weights[k] / total * 65536.0 + 0.5);
        if (!weight) break; // Taps this far out cannot change a byte.
        pass.words[kTable + k] = weight;
        sides += 2u * weight;
        used = k;
    }
    pass.words[kTable] = 65536u - sides;
    pass.words[kArgument] = used;
}

} // namespace

std::unique_ptr<Compute> CreateCpuCompute() { return std::make_unique<CpuCompute>(); }

std::vector<Pass> BuildPasses(const ProcessingSettings& requested, unsigned width, unsigned height,
                              std::span<const uint8_t> bgra, bool hasHistory, EffectState* state) {
    std::vector<Pass> passes;
    const std::size_t bytes = FrameBytes(width, height);
    if (!bytes || bgra.size() < bytes) return passes;

    ProcessingSettings settings = requested;
    settings.ApplyTextClarityMaster();
    const auto text = settings.TextClarityStages();
    const bool flatten = text.background || text.glare;
    // Adaptive text replaces the image with its mask, so sharpening it is moot.
    const bool sharpenText = text.smartSharpen && !text.adaptive;
    const bool selective = sharpenText && text.selectiveSharpen;
    const bool needsMask = text.adaptive || selective;
    const bool autoContrast = settings.enableAutoContrast && settings.autoContrastStrength > 0.0f;

    const auto make = [&](Op op, uint32_t flags = 0, uint32_t argument = 0) {
        Pass pass;
        pass.words[kWidth] = width;
        pass.words[kHeight] = height;
        pass.words[kOp] = op;
        pass.words[kFlags] = flags;
        pass.words[kArgument] = argument;
        return pass;
    };

    std::optional<Sample> sample;
    if (flatten || needsMask || text.clahe || autoContrast) {
        sample.emplace(width, height, bgra.data());
    }
    // Adds a pass; `measured` when a later stage samples the image it produces.
    const auto add = [&](const Pass& pass, bool measured = false) {
        if (measured) sample->Apply(pass);
        passes.push_back(pass);
    };

    if (state) {
        if (!text.focus) {
            state->focusScore = -1.0f;
            state->focusDelay = 0;
        } else if (state->focusDelay == 0) {
            state->focusScore = MeasureFocus(width, height, bgra.data());
            state->focusDelay = 14;
        } else {
            --state->focusDelay;
        }
    }

    // Text clarity.
    const auto radius = static_cast<uint32_t>(
        std::clamp(static_cast<int>(width / 32u), kMinBoxRadius, kMaxBoxRadius));
    const Scene scene = flatten || needsMask ? AnalyzeScene(*sample) : Scene{};
    std::size_t composite = 0;
    if (flatten) {
        const bool measured = text.clahe || autoContrast;
        Pass pass = make(kFlatten, 0, radius);
        SetReal(pass, 5, scene.backgroundTarget);
        SetReal(pass, 6, Unit(settings.backgroundFlattenStrength));
        SetReal(pass, 7, text.glare ? Unit(settings.glareSuppressionStrength) : 0.0);
        add(make(kBoxHorizontal, 0, radius), measured);
        add(pass, measured);
    }
    if (text.clahe) {
        Pass pass = make(kClahe);
        SetClaheCurves(pass, *sample, Bounded(settings.claheClipLimit, 1.0, 8.0, 1.0));
        add(pass, autoContrast);
    }
    if (needsMask) {
        const bool measured = text.adaptive && autoContrast;
        const bool lightText = settings.textPolarityMode == 2 ||
                               (settings.textPolarityMode != 1 && scene.lightText);
        Pass pass = make(kInkMask, lightText ? 1u : 0u, radius);
        SetReal(pass, 5, Bounded(settings.sauvolaStrength, 0.1, 0.5, 0.28));
        SetReal(pass, 6, Bounded(settings.binarizationSoftness, 0.002, 0.25, 0.06));
        add(make(kBoxHorizontal, 1u, radius), measured);
        add(pass, measured);
    }
    if (text.adaptive) {
        const int stroke = std::clamp(settings.strokeWeight, -3, 3);
        Pass pass = make(kInkComposite, stroke > 0 ? 1u : 0u,
                         static_cast<uint32_t>(std::abs(stroke)));
        pass.words[5] = text.twoColor ? settings.textForegroundBgra : 0xff000000u;
        pass.words[6] = text.twoColor ? settings.textBackgroundBgra : 0xffffffffu;
        composite = passes.size();
        add(pass, autoContrast);
    } else if (sharpenText) {
        // Sharpening and blur barely move the luma percentiles and would be
        // wrong at the sample's scale, so measurements skip them.
        Pass pass = make(kTextSharpen, selective ? 1u : 0u);
        SetReal(pass, 5, Unit(settings.smartSharpenStrength) * 1.6);
        add(make(kBilateral));
        add(pass);
    }

    // Black/white joins the final per-pixel pass unless a spatial stage follows.
    const bool blur = settings.enableBlur && settings.blurRadius > 0 && settings.blurSigma > 0.0f;
    Pass point = make(kPoint);
    if (settings.enableBlackWhite && !text.adaptive) {
        const float threshold = static_cast<float>(Unit(settings.blackWhiteThreshold));
        uint32_t level = 0;
        while (static_cast<float>(level) / 255.0f < threshold) ++level;
        point.words[kFlags] = kBlackWhite;
        point.words[4] = level * 1000u;
        if (autoContrast) sample->Apply(point);
        if (blur || settings.enableSpatialSharpen) {
            add(point);
            point = make(kPoint);
        }
    }

    if (settings.enableSpatialSharpen) {
        const float sharpness = static_cast<float>(Unit(settings.spatialSharpness));
        if (settings.spatialUpscaler == SpatialUpscaler::kNis) {
            NISConfig config{};
            NVScalerUpdateConfig(config, sharpness, 0, 0, width, height, width, height,
                                 0, 0, width, height, width, height, NISHDRMode::None);
            const NisFilter filter{
                config.kDetectRatio, config.kDetectThres, config.kMinContrastRatio,
                config.kRatioNorm, config.kContrastBoost, config.kEps, config.kSharpStartY,
                config.kSharpScaleY, config.kSharpStrengthMin, config.kSharpStrengthScale,
                config.kSharpLimitMin, config.kSharpLimitScale, coef_usm[0][1], coef_usm[0][2]};
            Pass pass = make(kNis);
            std::memcpy(&pass.words[5], &filter, sizeof(filter));
            add(pass);
        } else {
            // EASU is the resampling half of FSR; native scale needs only RCAS.
            Pass pass = make(kRcas);
            SetReal(pass, 5, sharpness);
            add(pass);
        }
    }

    if (blur) {
        Pass pass = make(kBlur);
        SetBlurWeights(pass, std::min(settings.blurRadius, kMaxBlurRadius), settings.blurSigma);
        if (pass.words[kArgument]) {
            add(pass);
            pass.words[kFlags] = 1u;
            add(pass);
        }
    }

    // Final per-pixel pass.
    Levels levels{};
    if (autoContrast) {
        levels = MeasureLevels(*sample);
        if (state) {
            // Ease toward new levels so scene changes do not flash.
            if (state->levelsValid) {
                levels.low = state->low + 0.1 * (levels.low - state->low);
                levels.high = state->high + 0.1 * (levels.high - state->high);
            }
            state->low = levels.low;
            state->high = levels.high;
        }
    }
    if (state) state->levelsValid = autoContrast;

    DisplayColorTransform transform = settings.displayColorTransform;
    if ((text.adaptive && text.twoColor) ||
        (transform == DisplayColorTransform::kLumaLut && !settings.displayColorLut)) {
        transform = DisplayColorTransform::kNone;
    }
    if (transform != DisplayColorTransform::kNone || settings.contrast != 1.0f ||
        settings.brightness != 0.0f || autoContrast) {
        SetToneCurve(point, settings, autoContrast ? &levels : nullptr, transform);
    }

    if (hasHistory && text.adaptive && text.hysteresis) {
        Pass& pass = passes[composite];
        pass.words[8] = Graded(point, pass.words[5]);
        pass.words[9] = Graded(point, pass.words[6]);
        int distance = 0;
        for (int c = 0; c < 3; ++c) {
            const int d = static_cast<int>(Channel(pass.words[8], c)) -
                          static_cast<int>(Channel(pass.words[9], c));
            distance += d * d;
        }
        // Nearly identical shown colors cannot encode the previous ink.
        if (distance >= 256) {
            pass.words[kFlags] |= 2u;
            SetReal(pass, 7, Bounded(settings.textHysteresisStrength, 0.0, 0.25, 0.0));
        }
    }

    // History is the final output, so temporal blending follows the tone stage.
    if (settings.enableTemporalSmoothing && hasHistory) {
        point.words[kFlags] |= kTemporal;
        point.words[5] = static_cast<uint32_t>(
            Bounded(settings.temporalSmoothingAlpha, 0.0, 1.0, 1.0) * 65536.0 + 0.5);
    }
    if (settings.drawFocusMarker) {
        const double outer = std::max(6.0, std::min(width, height) * 0.03);
        const double inner = outer * 0.35;
        point.words[kFlags] |= kMarker;
        SetReal(point, 6, Unit(settings.zoomCenterX) * (width - 1.0));
        SetReal(point, 7, Unit(settings.zoomCenterY) * (height - 1.0));
        SetReal(point, 8, outer * outer);
        SetReal(point, 9, inner * inner);
    }
    if (point.words[kFlags]) add(point);
    return passes;
}

} // namespace okuflow::processing
