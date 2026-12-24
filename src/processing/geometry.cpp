#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "geometry.hpp"

#include "okuflow/common/processing_settings.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <execution>
#include <limits>
#include <numeric>
#include <utility>

namespace okuflow::processing {
namespace {

// Values shared with the CUDA path (cuda_interop_internal.hpp and
// cuda_kernels_stabilization.cu) keep the two paths behaving alike.
constexpr unsigned kMaximumExtent = 16384;
constexpr int kSelectionFrames = 5;
constexpr int kMinimumInliers = 12;
constexpr int kHypotheses = 50;
constexpr int kReacquireRadius = 96;
constexpr float kCorrectionFraction = 0.45f;
constexpr float kRelativeFraction = 0.035f;
constexpr float kDeadbandPixels = 0.10f;
constexpr float kMaximumStepPixels = 96.0f;
constexpr float kMotionEnter = 1.50f;
constexpr float kMotionExit = 0.55f;
constexpr float kBlurEnter = 0.72f;
constexpr float kBlurExit = 0.82f;
constexpr int kStableFrames = 5;
constexpr int kCrossfadeFrames = 4;
constexpr int kKeystonePeriod = 30;
constexpr int kKeystoneStaleFrames = 150;
constexpr float kKeystoneLerp = 0.15f;
constexpr float kKeystoneReturnLerp = 0.03f;
constexpr float kKeystoneEpsilon = 0.75f;

// Host-only bounds. The feature cap limits per-frame work. The frame limits
// replace the CUDA recovery keyframes: a permanently changed scene or focus
// gets a new reference instead of freezing the picture.
constexpr std::size_t kMaximumFeatures = 320;
constexpr int kRelockFrames = 60;
constexpr int kMaximumHeldFrames = 60;

constexpr int kCell = 16;
constexpr int kFeatureMargin = 24;
constexpr int kPatch = 9;
constexpr int kPatchPixels = kPatch * kPatch;

struct Point {
    float x{}, y{};
};

float Distance(Point a, Point b) { return std::hypot(a.x - b.x, a.y - b.y); }

Point Lerp(Point a, Point b, float t) { return {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)}; }

struct Plane {
    int width{}, height{};
    std::vector<float> values;

    void Resize(int newWidth, int newHeight) {
        width = newWidth;
        height = newHeight;
        values.resize(static_cast<std::size_t>(width) * height);
    }
    float* Row(int y) { return values.data() + static_cast<std::size_t>(y) * width; }
    const float* Row(int y) const { return values.data() + static_cast<std::size_t>(y) * width; }
};

using Pyramid = std::array<Plane, 3>;

struct Patch {
    // Template and gradients have zero mean, so exposure offsets cancel.
    std::array<float, kPatchPixels> value{}, gradientX{}, gradientY{};
    float inverseXx{}, inverseXy{}, inverseYy{};
};

struct Feature {
    float x{}, y{}, deviation{};
    std::array<Patch, 3> levels;
};

struct Candidate {
    float score{};
    int x{}, y{}, rank{};
};

struct Pair {
    Point position, motion; // full-resolution pixels
};

// Rows are independent, so banding never changes the result.
template <typename Body>
void ForRowBands(int rows, int minimumRows, const Body& body) {
    std::array<int, 8> bands{};
    const int count = std::clamp(rows / minimumRows, 1, static_cast<int>(bands.size()));
    if (count == 1) {
        body(0, rows);
        return;
    }
    std::iota(bands.begin(), bands.end(), 0);
    std::for_each(std::execution::par, bands.begin(), bands.begin() + count, [&](int band) {
        body(rows * band / count, rows * (band + 1) / count);
    });
}

// Integer box average into at most targetWidth x targetHeight luma cells.
void Downsample(const std::uint8_t* bgra, int width, int height, int targetWidth, int targetHeight,
                Plane& luma, int& factorX, int& factorY) {
    factorX = (width + targetWidth - 1) / targetWidth;
    factorY = (height + targetHeight - 1) / targetHeight;
    luma.Resize((width + factorX - 1) / factorX, (height + factorY - 1) / factorY);
    ForRowBands(luma.height, 32, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const int top = y * factorY;
            const int bottom = std::min(top + factorY, height);
            float* row = luma.Row(y);
            for (int x = 0; x < luma.width; ++x) {
                const int left = x * factorX;
                const int right = std::min(left + factorX, width);
                std::uint32_t sum = 0;
                for (int sourceY = top; sourceY < bottom; ++sourceY) {
                    const std::uint8_t* pixel =
                        bgra + (static_cast<std::size_t>(sourceY) * width + left) * 4;
                    for (int sourceX = left; sourceX < right; ++sourceX, pixel += 4)
                        sum += 29u * pixel[0] + 150u * pixel[1] + 77u * pixel[2];
                }
                row[x] = static_cast<float>(sum) /
                         static_cast<float>(256 * (right - left) * (bottom - top));
            }
        }
    });
}

// Separable 5-tap binomial filter followed by 2:1 subsampling.
void Reduce(const Plane& source, Plane& destination, Plane& scratch) {
    const int width = (source.width + 1) / 2;
    const int height = (source.height + 1) / 2;
    scratch.Resize(width, source.height);
    destination.Resize(width, height);
    for (int y = 0; y < source.height; ++y) {
        const float* input = source.Row(y);
        float* row = scratch.Row(y);
        const auto at = [&](int x) { return input[std::clamp(x, 0, source.width - 1)]; };
        for (int x = 0; x < width; ++x) {
            const int center = x * 2;
            row[x] = (at(center - 2) + at(center + 2) + 4.0f * (at(center - 1) + at(center + 1)) +
                      6.0f * at(center)) / 16.0f;
        }
    }
    for (int y = 0; y < height; ++y) {
        const auto at = [&](int offset) {
            return scratch.Row(std::clamp(y * 2 + offset, 0, source.height - 1));
        };
        const float *a = at(-2), *b = at(-1), *c = at(0), *d = at(1), *e = at(2);
        float* row = destination.Row(y);
        for (int x = 0; x < width; ++x)
            row[x] = (a[x] + e[x] + 4.0f * (b[x] + d[x]) + 6.0f * c[x]) / 16.0f;
    }
}

float FocusScore(const Plane& luma) {
    double score = 0.0;
    for (int y = 1; y + 1 < luma.height; ++y) {
        const float *above = luma.Row(y - 1), *row = luma.Row(y), *below = luma.Row(y + 1);
        float rowScore = 0.0f;
        for (int x = 1; x + 1 < luma.width; ++x) {
            const float laplacian = row[x - 1] + row[x + 1] + above[x] + below[x] - 4.0f * row[x];
            rowScore += laplacian * laplacian;
        }
        score += rowScore;
    }
    return static_cast<float>(score);
}

// Bilinear Size x Size grid centered on (x, y). Refuses any grid that would
// read outside the plane, including non-finite positions.
template <int Size>
bool SampleGrid(const Plane& plane, float x, float y, std::array<float, Size * Size>& output) {
    constexpr int half = Size / 2;
    if (!(x >= half && y >= half && x < static_cast<float>(plane.width - half - 1) &&
          y < static_cast<float>(plane.height - half - 1)))
        return false;
    const int left = static_cast<int>(x) - half;
    const int top = static_cast<int>(y) - half;
    const float tx = x - std::floor(x);
    const float ty = y - std::floor(y);
    const float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty);
    const float w01 = (1.0f - tx) * ty, w11 = tx * ty;
    for (int row = 0; row < Size; ++row) {
        const float* a = plane.Row(top + row) + left;
        const float* b = plane.Row(top + row + 1) + left;
        for (int column = 0; column < Size; ++column)
            output[row * Size + column] = w00 * a[column] + w10 * a[column + 1] +
                                          w01 * b[column] + w11 * b[column + 1];
    }
    return true;
}

void RemoveMean(std::array<float, kPatchPixels>& values) {
    const float mean = std::accumulate(values.begin(), values.end(), 0.0f) / kPatchPixels;
    for (float& value : values) value -= mean;
}

float MeanMagnitude(const std::array<float, kPatchPixels>& values) {
    float sum = 0.0f;
    for (float value : values) sum += std::abs(value);
    return sum / kPatchPixels;
}

bool PreparePatch(const Plane& plane, float x, float y, Patch& patch) {
    constexpr int border = kPatch + 2;
    std::array<float, border * border> samples{};
    if (!SampleGrid<border>(plane, x, y, samples)) return false;
    for (int row = 0; row < kPatch; ++row) {
        for (int column = 0; column < kPatch; ++column) {
            const int source = (row + 1) * border + column + 1;
            const int index = row * kPatch + column;
            patch.value[index] = samples[source];
            patch.gradientX[index] = 0.5f * (samples[source + 1] - samples[source - 1]);
            patch.gradientY[index] = 0.5f * (samples[source + border] - samples[source - border]);
        }
    }
    RemoveMean(patch.value);
    RemoveMean(patch.gradientX);
    RemoveMean(patch.gradientY);
    float xx = 0.0f, xy = 0.0f, yy = 0.0f;
    for (int index = 0; index < kPatchPixels; ++index) {
        xx += patch.gradientX[index] * patch.gradientX[index];
        xy += patch.gradientX[index] * patch.gradientY[index];
        yy += patch.gradientY[index] * patch.gradientY[index];
    }
    const float determinant = xx * yy - xy * xy;
    const float trace = xx + yy;
    if (!(trace >= 1.0f && determinant >= 1.0e-4f * trace * trace)) return false;
    patch.inverseXx = yy / determinant;
    patch.inverseXy = -xy / determinant;
    patch.inverseYy = xx / determinant;
    return true;
}

float CornerScore(const Plane& luma, int x, int y) {
    float xx = 0.0f, xy = 0.0f, yy = 0.0f;
    for (int row = y - 1; row <= y + 1; ++row) {
        const float *above = luma.Row(row - 1), *line = luma.Row(row), *below = luma.Row(row + 1);
        for (int column = x - 1; column <= x + 1; ++column) {
            const float gx = 0.5f * (line[column + 1] - line[column - 1]);
            const float gy = 0.5f * (below[column] - above[column]);
            xx += gx * gx;
            xy += gx * gy;
            yy += gy * gy;
        }
    }
    const float trace = xx + yy;
    return xx * yy - xy * xy - 0.04f * trace * trace;
}

// Strongest corner per 16x16 cell. When the cap applies, the best cell of
// every 2x2 group goes first so the features still cover the frame.
void PrepareFeatures(const Pyramid& pyramid, std::vector<Candidate>& candidates,
                     std::vector<Feature>& features) {
    const Plane& luma = pyramid[0];
    const int columns = (luma.width + kCell - 1) / kCell;
    const int rows = (luma.height + kCell - 1) / kCell;
    candidates.assign(static_cast<std::size_t>(columns) * rows, Candidate{});
    ForRowBands(rows, 4, [&](int begin, int end) {
        for (int row = begin; row < end; ++row) {
            const int bottom = std::min((row + 1) * kCell, luma.height - kFeatureMargin);
            for (int column = 0; column < columns; ++column) {
                Candidate& best = candidates[static_cast<std::size_t>(row) * columns + column];
                const int right = std::min((column + 1) * kCell, luma.width - kFeatureMargin);
                for (int y = std::max(row * kCell, kFeatureMargin); y < bottom; ++y) {
                    for (int x = std::max(column * kCell, kFeatureMargin); x < right; ++x) {
                        const float score = CornerScore(luma, x, y);
                        if (score > best.score) best = Candidate{score, x, y, 0};
                    }
                }
            }
        }
    });
    for (int row = 0; row < rows; ++row) {
        for (int column = 0; column < columns; ++column) {
            Candidate& cell = candidates[static_cast<std::size_t>(row) * columns + column];
            const int groupRow = row & ~1, groupColumn = column & ~1;
            for (int y = groupRow; y < std::min(groupRow + 2, rows); ++y)
                for (int x = groupColumn; x < std::min(groupColumn + 2, columns); ++x)
                    if (candidates[static_cast<std::size_t>(y) * columns + x].score > cell.score)
                        ++cell.rank;
        }
    }
    std::erase_if(candidates, [](const Candidate& cell) { return !(cell.score > 0.0f); });
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.score != b.score) return a.score > b.score;
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });

    features.clear();
    features.reserve(kMaximumFeatures);
    for (const Candidate& cell : candidates) {
        if (features.size() == kMaximumFeatures) break;
        Feature& feature = features.emplace_back();
        feature.x = static_cast<float>(cell.x);
        feature.y = static_cast<float>(cell.y);
        bool usable = true;
        for (int level = 0; usable && level < 3; ++level) {
            const float scale = static_cast<float>(1 << level);
            usable = PreparePatch(pyramid[level], feature.x / scale, feature.y / scale,
                                  feature.levels[level]);
        }
        feature.deviation = MeanMagnitude(feature.levels[0].value);
        // A flatter patch could not be told apart from an empty page.
        if (!usable || feature.deviation < 3.0f) features.pop_back();
    }
}

// Coarse-to-fine inverse-compositional Lucas-Kanade. motion carries the seed
// in and the result out, both in analysis pixels.
bool TrackFeature(const Feature& feature, const Pyramid& current, Point& motion) {
    std::array<float, kPatchPixels> samples{};
    float dx = motion.x * 0.25f, dy = motion.y * 0.25f;
    for (int level = 2; level >= 0; --level) {
        if (level < 2) {
            dx *= 2.0f;
            dy *= 2.0f;
        }
        const Patch& patch = feature.levels[level];
        const float scale = static_cast<float>(1 << level);
        for (int iteration = 0; iteration < 8; ++iteration) {
            if (!SampleGrid<kPatch>(current[level], feature.x / scale + dx, feature.y / scale + dy,
                                    samples))
                return false;
            float bx = 0.0f, by = 0.0f;
            for (int index = 0; index < kPatchPixels; ++index) {
                const float error = samples[index] - patch.value[index];
                bx += patch.gradientX[index] * error;
                by += patch.gradientY[index] * error;
            }
            const float stepX = std::clamp(-(patch.inverseXx * bx + patch.inverseXy * by), -2.5f, 2.5f);
            const float stepY = std::clamp(-(patch.inverseXy * bx + patch.inverseYy * by), -2.5f, 2.5f);
            dx += stepX;
            dy += stepY;
            if (stepX * stepX + stepY * stepY < 0.0004f) break;
        }
    }
    if (!SampleGrid<kPatch>(current[0], feature.x + dx, feature.y + dy, samples)) return false;
    RemoveMean(samples);
    for (int index = 0; index < kPatchPixels; ++index) samples[index] -= feature.levels[0].value[index];
    if (!(MeanMagnitude(samples) <= 0.6f * feature.deviation + 1.2f)) return false;
    motion = {dx, dy};
    return std::hypot(dx, dy) <=
           0.48f * static_cast<float>(std::max(current[0].width, current[0].height));
}

// Deterministic one-pair translation RANSAC with an inlier refit. Rotation and
// scale are left out on purpose: fitting them to noise makes still text swim.
bool FitTranslation(std::span<const Pair> pairs, float threshold, float minimumRatio, int width,
                    int height, Point& motion) {
    if (pairs.size() < static_cast<std::size_t>(kMinimumInliers)) return false;
    const float limit = threshold * threshold;
    const auto residual = [](const Pair& pair, Point model) {
        const float x = pair.motion.x - model.x, y = pair.motion.y - model.y;
        return x * x + y * y;
    };
    int bestInliers = 0;
    float bestError = std::numeric_limits<float>::max();
    Point best;
    for (std::uint32_t hypothesis = 0; hypothesis < static_cast<std::uint32_t>(kHypotheses);
         ++hypothesis) {
        const Point model = pairs[(hypothesis * 2654435761u + 17u) % pairs.size()].motion;
        int inliers = 0;
        float error = 0.0f;
        for (const Pair& pair : pairs) {
            const float value = residual(pair, model);
            if (value <= limit) {
                ++inliers;
                error += value;
            }
        }
        if (inliers > bestInliers || (inliers == bestInliers && error < bestError)) {
            bestInliers = inliers;
            bestError = error;
            best = model;
        }
    }
    if (bestInliers < kMinimumInliers ||
        static_cast<float>(bestInliers) < minimumRatio * static_cast<float>(pairs.size()))
        return false;

    Point sum, high;
    Point low{std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    for (const Pair& pair : pairs) {
        if (residual(pair, best) > limit) continue;
        sum.x += pair.motion.x;
        sum.y += pair.motion.y;
        low = {std::min(low.x, pair.position.x), std::min(low.y, pair.position.y)};
        high = {std::max(high.x, pair.position.x), std::max(high.y, pair.position.y)};
    }
    if ((high.x - low.x) * (high.y - low.y) <
        0.0015f * static_cast<float>(width) * static_cast<float>(height))
        return false;
    const float inverse = 1.0f / static_cast<float>(bestInliers);
    motion = {sum.x * inverse, sum.y * inverse};
    return std::isfinite(motion.x) && std::isfinite(motion.y);
}

struct Profiles {
    std::vector<float> columns, rows;
};

void Project(const Plane& luma, Profiles& profiles) {
    profiles.columns.assign(static_cast<std::size_t>(luma.width), 0.0f);
    profiles.rows.assign(static_cast<std::size_t>(luma.height), 0.0f);
    for (int y = 0; y < luma.height; ++y) {
        const float* row = luma.Row(y);
        float sum = 0.0f;
        for (int x = 0; x < luma.width; ++x) {
            profiles.columns[x] += row[x];
            sum += row[x];
        }
        profiles.rows[y] = sum;
    }
}

// Shift of current against reference with the lowest zero-mean difference. At
// least half of the profile always overlaps.
float ProfileShift(const std::vector<float>& current, const std::vector<float>& reference) {
    const int length = static_cast<int>(current.size());
    const int radius = std::min(kReacquireRadius, length / 2);
    int best = 0;
    float bestError = std::numeric_limits<float>::max();
    for (int shift = -radius; shift <= radius; ++shift) {
        const int begin = std::max(shift, 0), end = std::min(length, length + shift);
        const float inverse = 1.0f / static_cast<float>(end - begin);
        float mean = 0.0f;
        for (int index = begin; index < end; ++index) mean += current[index] - reference[index - shift];
        mean *= inverse;
        float error = 0.0f;
        for (int index = begin; index < end; ++index)
            error += std::abs(current[index] - reference[index - shift] - mean);
        error *= inverse;
        if (error < bestError) {
            bestError = error;
            best = shift;
        }
    }
    return static_cast<float>(best);
}

// Constant-fraction bilinear shift. offset is the source position minus the
// output position in 1/256 pixels. Outside samples repeat the nearest edge.
void WarpTranslation(const std::uint8_t* source, int width, int height, int offsetX, int offsetY,
                     std::uint8_t* destination) {
    const int shiftX = offsetX >> 8, shiftY = offsetY >> 8;
    const std::uint32_t fx = static_cast<std::uint32_t>(offsetX & 255);
    const std::uint32_t fy = static_cast<std::uint32_t>(offsetY & 255);
    const std::uint32_t w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy);
    const std::uint32_t w01 = (256 - fx) * fy, w11 = fx * fy;
    const int first = std::clamp(-shiftX, 0, width);
    const int last = std::clamp(width - 1 - shiftX, first, width);
    const std::size_t pitch = static_cast<std::size_t>(width) * 4;
    ForRowBands(height, 64, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const std::uint8_t* a = source + std::clamp(y + shiftY, 0, height - 1) * pitch;
            const std::uint8_t* b = source + std::clamp(y + shiftY + 1, 0, height - 1) * pitch;
            std::uint8_t* row = destination + y * pitch;
            const auto edge = [&](int from, int to) {
                for (int x = from; x < to; ++x) {
                    const int left = std::clamp(x + shiftX, 0, width - 1) * 4;
                    const int right = std::clamp(x + shiftX + 1, 0, width - 1) * 4;
                    for (int channel = 0; channel < 3; ++channel)
                        row[x * 4 + channel] = static_cast<std::uint8_t>(
                            (a[left + channel] * w00 + a[right + channel] * w10 +
                             b[left + channel] * w01 + b[right + channel] * w11 + 32768u) >> 16);
                }
            };
            edge(0, first);
            if (first < last) {
                const std::uint8_t* top = a + static_cast<std::ptrdiff_t>(first + shiftX) * 4;
                const std::uint8_t* bottom = b + static_cast<std::ptrdiff_t>(first + shiftX) * 4;
                std::uint8_t* target = row + static_cast<std::ptrdiff_t>(first) * 4;
                const int bytes = (last - first) * 4;
                for (int index = 0; index < bytes; ++index)
                    target[index] = static_cast<std::uint8_t>(
                        (top[index] * w00 + top[index + 4] * w10 + bottom[index] * w01 +
                         bottom[index + 4] * w11 + 32768u) >> 16);
            }
            edge(last, width);
            for (int x = 0; x < width; ++x) row[x * 4 + 3] = 255;
        }
    });
}

using Quad = std::array<Point, 4>; // top left, top right, bottom right, bottom left

Quad FrameCorners(int width, int height) {
    const float right = static_cast<float>(width - 1), bottom = static_cast<float>(height - 1);
    return {Point{0.0f, 0.0f}, Point{right, 0.0f}, Point{right, bottom}, Point{0.0f, bottom}};
}

// Same segmentation and acceptance rules as the CUDA host detector: largest
// bright 4-connected region, corners at its x+y and x-y extremes.
bool DetectQuad(const Plane& luma, std::vector<std::uint8_t>& bright, std::vector<int>& stack,
                Quad& corners) {
    const int count = luma.width * luma.height;
    double sum = 0.0, squares = 0.0;
    for (float value : luma.values) {
        sum += value;
        squares += static_cast<double>(value) * value;
    }
    const double mean = sum / count;
    const double sigma = std::sqrt(std::max(squares / count - mean * mean, 0.0));
    const float threshold = static_cast<float>(std::min(mean + 0.5 * sigma, 250.0));
    bright.resize(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index)
        bright[index] = luma.values[index] >= threshold ? 1 : 0;

    int bestArea = 0;
    for (int seed = 0; seed < count; ++seed) {
        if (!bright[seed]) continue;
        int area = 0;
        int minimumSum = std::numeric_limits<int>::max(), maximumSum = -1;
        int minimumDifference = std::numeric_limits<int>::max();
        int maximumDifference = std::numeric_limits<int>::min();
        Quad region{};
        const auto visit = [&](int index) {
            if (!bright[index]) return;
            bright[index] = 0;
            stack.push_back(index);
        };
        stack.clear();
        visit(seed);
        while (!stack.empty()) {
            const int index = stack.back();
            stack.pop_back();
            const int x = index % luma.width, y = index / luma.width;
            const Point point{static_cast<float>(x), static_cast<float>(y)};
            ++area;
            if (x + y < minimumSum) { minimumSum = x + y; region[0] = point; }
            if (x - y > maximumDifference) { maximumDifference = x - y; region[1] = point; }
            if (x + y > maximumSum) { maximumSum = x + y; region[2] = point; }
            if (x - y < minimumDifference) { minimumDifference = x - y; region[3] = point; }
            if (x > 0) visit(index - 1);
            if (x + 1 < luma.width) visit(index + 1);
            if (y > 0) visit(index - luma.width);
            if (y + 1 < luma.height) visit(index + luma.width);
        }
        if (area > bestArea) {
            bestArea = area;
            corners = region;
        }
    }

    if (bestArea < static_cast<int>(0.15f * static_cast<float>(count))) return false;
    for (std::size_t index = 0; index < 4; ++index) {
        const Point a = corners[index], b = corners[(index + 1) & 3], c = corners[(index + 2) & 3];
        if ((b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x) <= 1.0f) return false;
    }
    const float width = 0.5f * (Distance(corners[0], corners[1]) + Distance(corners[3], corners[2]));
    const float height = 0.5f * (Distance(corners[0], corners[3]) + Distance(corners[1], corners[2]));
    const float aspect = width / std::max(height, 1.0f);
    return width >= 0.25f * static_cast<float>(luma.width) &&
           height >= 0.25f * static_cast<float>(luma.height) && aspect >= 0.3f && aspect <= 4.0f;
}

// Projective map from output pixels to the source quad, row major.
bool RectangleToQuad(int width, int height, const Quad& quad, std::array<float, 9>& map) {
    if (width < 2 || height < 2) return false;
    const double x0 = quad[0].x, y0 = quad[0].y, x1 = quad[1].x, y1 = quad[1].y;
    const double x2 = quad[2].x, y2 = quad[2].y, x3 = quad[3].x, y3 = quad[3].y;
    const double ax = x1 - x2, ay = y1 - y2, bx = x3 - x2, by = y3 - y2;
    const double sx = x0 - x1 + x2 - x3, sy = y0 - y1 + y2 - y3;
    const double determinant = ax * by - bx * ay;
    if (!(std::abs(determinant) > 1.0e-6)) return false;
    const double g = (sx * by - bx * sy) / determinant;
    const double h = (ax * sy - sx * ay) / determinant;
    const double u = 1.0 / (width - 1), v = 1.0 / (height - 1);
    const std::array<double, 9> values{(x1 - x0 + g * x1) * u, (x3 - x0 + h * x3) * v, x0,
                                       (y1 - y0 + g * y1) * u, (y3 - y0 + h * y3) * v, y0,
                                       g * u,                  h * v,                  1.0};
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (!std::isfinite(values[index])) return false;
        map[index] = static_cast<float>(values[index]);
    }
    return true;
}

void WarpProjective(const std::uint8_t* source, int width, int height,
                    const std::array<float, 9>& map, std::uint8_t* destination) {
    const std::size_t pitch = static_cast<std::size_t>(width) * 4;
    const float right = static_cast<float>(width - 1), bottom = static_cast<float>(height - 1);
    ForRowBands(height, 64, [&](int begin, int end) {
        for (int y = begin; y < end; ++y) {
            const float line = static_cast<float>(y);
            const float rowX = map[1] * line + map[2];
            const float rowY = map[4] * line + map[5];
            const float rowW = map[7] * line + map[8];
            std::uint8_t* pixel = destination + y * pitch;
            for (int x = 0; x < width; ++x, pixel += 4) {
                const float column = static_cast<float>(x);
                const float inverse = 1.0f / (map[6] * column + rowW);
                const float sampleX = (map[0] * column + rowX) * inverse;
                const float sampleY = (map[3] * column + rowY) * inverse;
                pixel[3] = 255;
                // Written so that a NaN from a zero denominator is refused too.
                if (!(sampleX >= 0.0f && sampleY >= 0.0f && sampleX <= right && sampleY <= bottom)) {
                    pixel[0] = pixel[1] = pixel[2] = 0;
                    continue;
                }
                const int left = static_cast<int>(sampleX), top = static_cast<int>(sampleY);
                const auto fx = static_cast<std::uint32_t>((sampleX - static_cast<float>(left)) * 256.0f);
                const auto fy = static_cast<std::uint32_t>((sampleY - static_cast<float>(top)) * 256.0f);
                const std::uint8_t* a = source + top * pitch + static_cast<std::size_t>(left) * 4;
                const std::uint8_t* b = top + 1 < height ? a + pitch : a;
                const int next = left + 1 < width ? 4 : 0;
                for (int channel = 0; channel < 3; ++channel) {
                    const std::uint32_t upper = a[channel] * (256 - fx) + a[next + channel] * fx;
                    const std::uint32_t lower = b[channel] * (256 - fx) + b[next + channel] * fx;
                    pixel[channel] = static_cast<std::uint8_t>(
                        (upper * (256 - fy) + lower * fy + 32768u) >> 16);
                }
            }
        }
    });
}

enum class HoldMode { Live, Held, Recovering };

struct TrackingState {
    bool locked{}, previousValid{}, modelValid{};
    int selectionFrames{}, rejectedFrames{};
    float referenceFocus{}, focus{}, step{};
    Point origin;     // motion of the reference frame itself, nonzero after a re-lock
    Point lastMotion; // last accepted absolute motion, used as the next seed
    Point measured;   // absolute motion, continued by the pairwise bridge
    Point correction, absoluteCorrection, relative;
};

struct HoldState {
    HoldMode mode{HoldMode::Live};
    bool valid{}, capture{};
    int stableFrames{}, recoveryFrame{}, heldFrames{};
};

struct KeystoneState {
    bool started{};
    int frame{}, sinceDetection{};
    Quad corners{};
};

} // namespace

struct Geometry::Impl {
    int width{}, height{};
    TrackingState tracking;
    HoldState hold;
    KeystoneState keystone;

    // Reused storage; the states above decide whether contents are valid.
    int factorX{1}, factorY{1};
    Pyramid current, previous, reference;
    Plane scratch, keystoneLuma;
    std::vector<Candidate> candidates;
    std::vector<Feature> referenceFeatures, bridgeFeatures;
    std::vector<Pair> pairs, visiblePairs;
    Profiles currentProfiles, referenceProfiles;
    std::vector<std::uint8_t> held, stage, bright;
    std::vector<int> stack;

    void Reset() {
        tracking = TrackingState{};
        hold = HoldState{};
        keystone = KeystoneState{};
    }

    void Relock() {
        // Keep the picture where it is: the new reference inherits the motion
        // that the present correction cancels.
        const Point correction = tracking.correction;
        tracking = TrackingState{};
        tracking.correction = tracking.absoluteCorrection = correction;
        tracking.origin = {-correction.x, -correction.y};
        hold = HoldState{};
    }

    Point ClampCorrection(Point value) const {
        const float x = kCorrectionFraction * static_cast<float>(width);
        const float y = kCorrectionFraction * static_cast<float>(height);
        return {std::clamp(value.x, -x, x), std::clamp(value.y, -y, y)};
    }

    float AnalysisScale() const { return static_cast<float>(std::max(factorX, factorY)); }

    void SelectReference() {
        if (tracking.selectionFrames == 0 || tracking.focus > tracking.referenceFocus) {
            reference = current;
            tracking.referenceFocus = tracking.focus;
        }
        if (++tracking.selectionFrames < kSelectionFrames) return;
        PrepareFeatures(reference, candidates, referenceFeatures);
        Project(reference[0], referenceProfiles);
        tracking.locked = true;
        tracking.lastMotion = tracking.measured = tracking.origin;
    }

    void CollectPairs(const std::vector<Feature>& features, Point seed) {
        const float scaleX = static_cast<float>(factorX), scaleY = static_cast<float>(factorY);
        pairs.clear();
        for (const Feature& feature : features) {
            Point motion = seed;
            if (TrackFeature(feature, current, motion))
                pairs.push_back(Pair{{feature.x * scaleX, feature.y * scaleY},
                                     {motion.x * scaleX, motion.y * scaleY}});
        }
    }

    bool MatchReference(const ProcessingSettings& settings, float zoom, Point seed, Point& motion) {
        CollectPairs(referenceFeatures, seed);
        // At high magnification, stabilize what the user is reading. Fall back
        // to the whole frame when the visible part has too little structure.
        const float span = std::clamp(1.0f / zoom, 0.15f, 0.5f);
        const auto center = [](float value) {
            return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.5f;
        };
        const Point focus{center(settings.zoomCenterX), center(settings.zoomCenterY)};
        visiblePairs.clear();
        for (const Pair& pair : pairs) {
            const float x = (pair.position.x - tracking.origin.x) / static_cast<float>(width);
            const float y = (pair.position.y - tracking.origin.y) / static_cast<float>(height);
            if (std::abs(x - focus.x) <= span && std::abs(y - focus.y) <= span)
                visiblePairs.push_back(pair);
        }
        const bool enoughVisible = visiblePairs.size() >= static_cast<std::size_t>(kMinimumInliers);
        if (!FitTranslation(enoughVisible ? visiblePairs : pairs,
                            std::max(2.0f, AnalysisScale() / zoom), 0.08f, width, height, motion))
            return false;
        motion.x += tracking.origin.x;
        motion.y += tracking.origin.y;
        return true;
    }

    bool TrackReference(const ProcessingSettings& settings, float zoom, Point& motion) {
        if (referenceFeatures.size() < static_cast<std::size_t>(kMinimumInliers)) return false;
        const Point seed{(tracking.lastMotion.x - tracking.origin.x) / static_cast<float>(factorX),
                         (tracking.lastMotion.y - tracking.origin.y) / static_cast<float>(factorY)};
        if (MatchReference(settings, zoom, seed, motion)) return true;
        Project(current[0], currentProfiles);
        return MatchReference(settings, zoom,
                              {ProfileShift(currentProfiles.columns, referenceProfiles.columns),
                               ProfileShift(currentProfiles.rows, referenceProfiles.rows)},
                              motion);
    }

    void FollowReference(Point motion, float zoom) {
        tracking.step = Distance(motion, tracking.measured);
        tracking.lastMotion = tracking.measured = motion;
        tracking.rejectedFrames = 0;
        tracking.relative = {};
        // The deadband keeps measurement noise from moving still text.
        const Point target = ClampCorrection({-motion.x, -motion.y});
        const float distance = Distance(target, tracking.correction);
        const float deadband = kDeadbandPixels / zoom;
        if (distance > deadband)
            tracking.correction =
                Lerp(tracking.correction, target,
                     std::min(distance - deadband, kMaximumStepPixels / zoom) / distance);
        tracking.absoluteCorrection = tracking.correction;
    }

    // Short pairwise bridge while the reference is hidden. It is bounded and
    // dropped by the next accepted reference match, so it cannot drift away.
    bool BridgePrevious() {
        if (!tracking.previousValid) return false;
        PrepareFeatures(previous, candidates, bridgeFeatures);
        CollectPairs(bridgeFeatures, {});
        Point motion;
        if (!FitTranslation(pairs, 1.5f * AnalysisScale(), 0.12f, width, height, motion)) return false;
        const float x = kRelativeFraction * static_cast<float>(width);
        const float y = kRelativeFraction * static_cast<float>(height);
        tracking.step = std::hypot(motion.x, motion.y);
        tracking.measured = {tracking.measured.x + motion.x, tracking.measured.y + motion.y};
        tracking.relative = {std::clamp(tracking.relative.x + motion.x, -x, x),
                             std::clamp(tracking.relative.y + motion.y, -y, y)};
        tracking.correction =
            ClampCorrection({tracking.absoluteCorrection.x - tracking.relative.x,
                             tracking.absoluteCorrection.y - tracking.relative.y});
        return true;
    }

    void Track(const std::uint8_t* image, const ProcessingSettings& settings) {
        Downsample(image, width, height, 640, 360, current[0], factorX, factorY);
        Reduce(current[0], current[1], scratch);
        Reduce(current[1], current[2], scratch);
        tracking.focus = FocusScore(current[0]);
        tracking.modelValid = false;
        tracking.step = 0.0f;
        if (!tracking.locked) {
            SelectReference();
        } else {
            const float zoom = settings.EffectiveViewingMagnification();
            Point motion;
            if (TrackReference(settings, zoom, motion)) {
                FollowReference(motion, zoom);
                tracking.modelValid = true;
            } else {
                // A rejected frame keeps the last good correction.
                tracking.modelValid = BridgePrevious();
                if (++tracking.rejectedFrames >= kRelockFrames) Relock();
            }
        }
        std::swap(previous, current);
        tracking.previousValid = true;
    }

    // Returns the live share of the picture: 1 is live, 0 is the held frame.
    float UpdateHold() {
        hold.capture = false;
        if (!tracking.locked) {
            hold = HoldState{};
            return 1.0f;
        }
        const float ratio = tracking.focus / std::max(tracking.referenceFocus, 1.0e-6f);
        const bool disturbed = !tracking.modelValid || ratio < kBlurEnter ||
                               tracking.step > kMotionEnter * AnalysisScale();
        const bool settled = tracking.modelValid && ratio >= kBlurExit &&
                             tracking.step <= kMotionExit * AnalysisScale();
        if (!hold.valid) {
            // Only a sharp, settled picture may become the retained one.
            hold.valid = hold.capture = settled;
            return 1.0f;
        }
        if (hold.mode == HoldMode::Live && !disturbed) {
            hold.capture = true;
            return 1.0f;
        }
        if (++hold.heldFrames > kMaximumHeldFrames) {
            Relock();
            return 1.0f;
        }
        if (hold.mode != HoldMode::Held && disturbed) {
            hold.mode = HoldMode::Held;
            hold.stableFrames = hold.recoveryFrame = 0;
            return 0.0f;
        }
        if (hold.mode == HoldMode::Held) {
            hold.stableFrames = settled ? hold.stableFrames + 1 : 0;
            if (hold.stableFrames >= kStableFrames) {
                hold.mode = HoldMode::Recovering;
                hold.recoveryFrame = 0;
            }
            return 0.0f;
        }
        if (++hold.recoveryFrame < kCrossfadeFrames)
            return static_cast<float>(hold.recoveryFrame) / static_cast<float>(kCrossfadeFrames);
        hold = HoldState{};
        hold.valid = hold.capture = true;
        return 1.0f;
    }

    void DetectKeystone(const std::uint8_t* image) {
        const Quad frame = FrameCorners(width, height);
        if (!keystone.started) {
            keystone.started = true;
            keystone.corners = frame;
        }
        if (++keystone.frame >= kKeystonePeriod) {
            keystone.frame = 0;
            int cellX = 1, cellY = 1;
            Downsample(image, width, height, 320, 180, keystoneLuma, cellX, cellY);
            Quad detected{};
            if (DetectQuad(keystoneLuma, bright, stack, detected)) {
                // Border cells mean the frame edge, so a page that already
                // fills the view is not resampled by half a cell.
                const auto full = [](float cell, int cells, int factor, int extent) {
                    if (cell <= 0.0f) return 0.0f;
                    if (cell >= static_cast<float>(cells - 1)) return static_cast<float>(extent - 1);
                    return (cell + 0.5f) * static_cast<float>(factor);
                };
                for (std::size_t index = 0; index < detected.size(); ++index)
                    keystone.corners[index] =
                        Lerp(keystone.corners[index],
                             {full(detected[index].x, keystoneLuma.width, cellX, width),
                              full(detected[index].y, keystoneLuma.height, cellY, height)},
                             kKeystoneLerp);
                keystone.sinceDetection = 0;
            }
        }
        // A lost screen eases back to the plain view.
        if (keystone.sinceDetection < kKeystoneStaleFrames) {
            ++keystone.sinceDetection;
        } else {
            for (std::size_t index = 0; index < frame.size(); ++index)
                keystone.corners[index] =
                    Lerp(keystone.corners[index], frame[index], kKeystoneReturnLerp);
        }
    }

    bool KeystoneMap(std::array<float, 9>& map) const {
        const Quad frame = FrameCorners(width, height);
        float deviation = 0.0f;
        for (std::size_t index = 0; index < frame.size(); ++index)
            deviation = std::max(deviation, Distance(keystone.corners[index], frame[index]));
        return deviation >= kKeystoneEpsilon && RectangleToQuad(width, height, keystone.corners, map);
    }
};

Geometry::Geometry() : impl_(std::make_unique<Impl>()) {}
Geometry::~Geometry() = default;

void Geometry::Reset() { impl_->Reset(); }

bool Geometry::Held() const { return impl_->hold.mode != HoldMode::Live; }

bool Geometry::Apply(unsigned width, unsigned height, std::span<const std::uint8_t> bgra,
                     const ProcessingSettings& settings, std::vector<std::uint8_t>& output) {
    Impl& state = *impl_;
    const std::size_t bytes = static_cast<std::size_t>(width) * height * 4;
    if (width == 0 || height == 0 || width > kMaximumExtent || height > kMaximumExtent ||
        bgra.size() < bytes) {
        state.Reset();
        return false;
    }
    if (state.width != static_cast<int>(width) || state.height != static_cast<int>(height)) {
        state.Reset();
        state.width = static_cast<int>(width);
        state.height = static_cast<int>(height);
    }

    const std::uint8_t* image = bgra.data();
    bool changed = false;
    if (settings.enableStabilization) {
        state.Track(image, settings);
        const int offsetX = static_cast<int>(std::lround(-state.tracking.correction.x * 256.0f));
        const int offsetY = static_cast<int>(std::lround(-state.tracking.correction.y * 256.0f));
        if (offsetX != 0 || offsetY != 0) {
            output.resize(bytes);
            WarpTranslation(image, state.width, state.height, offsetX, offsetY, output.data());
            image = output.data();
            changed = true;
        }
        if (settings.enableBumpHold) {
            const float live = state.UpdateHold();
            if (state.hold.capture) {
                state.held.assign(image, image + bytes);
                for (std::size_t index = 3; index < bytes; index += 4) state.held[index] = 255;
            } else if (live < 1.0f && state.held.size() == bytes) {
                output.resize(bytes);
                const std::uint32_t weight = static_cast<std::uint32_t>(live * 256.0f);
                if (weight == 0) {
                    std::copy(state.held.begin(), state.held.end(), output.begin());
                } else {
                    for (std::size_t index = 0; index < bytes; ++index)
                        output[index] = static_cast<std::uint8_t>(
                            (state.held[index] * (256 - weight) + image[index] * weight + 128u) >> 8);
                    for (std::size_t index = 3; index < bytes; index += 4) output[index] = 255;
                }
                image = output.data();
                changed = true;
            }
        } else {
            state.hold = HoldState{};
        }
    } else {
        state.tracking = TrackingState{};
        state.hold = HoldState{};
    }

    // Keystone sees the stabilized picture, so the detected quad does not jitter.
    if (settings.enableKeystone) {
        state.DetectKeystone(image);
        std::array<float, 9> map{};
        if (state.KeystoneMap(map)) {
            if (changed) {
                state.stage.swap(output);
                image = state.stage.data();
            }
            output.resize(bytes);
            WarpProjective(image, state.width, state.height, map, output.data());
            changed = true;
        }
    } else {
        state.keystone = KeystoneState{};
    }
    return changed;
}

} // namespace okuflow::processing
