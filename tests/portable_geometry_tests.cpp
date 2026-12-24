#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../src/processing/geometry.hpp"

#include "okuflow/common/processing_settings.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <utility>
#include <vector>

namespace {

using okuflow::ProcessingSettings;
using okuflow::processing::Geometry;
using Image = std::vector<std::uint8_t>;

int failures = 0;

void Require(bool valid, const char* message) {
    if (valid) return;
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
}

// Overlapping random blocks on a canvas larger than the frame, so a moved
// camera sees real new content at its edges.
class Scene {
public:
    Scene(int width, int height, unsigned seed)
        : width_(width), height_(height), canvasWidth_(width + 2 * kMargin),
          canvasHeight_(height + 2 * kMargin),
          canvas_(static_cast<std::size_t>(canvasWidth_) * canvasHeight_, 128.0f) {
        std::mt19937 random(seed);
        const auto pick = [&](int low, int high) {
            return low + static_cast<int>(random() % static_cast<unsigned>(high - low));
        };
        const int blocks = canvasWidth_ * canvasHeight_ / 250;
        for (int block = 0; block < blocks; ++block) {
            const int left = pick(0, canvasWidth_), top = pick(0, canvasHeight_);
            const int right = std::min(left + pick(4, 26), canvasWidth_);
            const int bottom = std::min(top + pick(4, 26), canvasHeight_);
            const float value = static_cast<float>(pick(20, 220));
            for (int y = top; y < bottom; ++y)
                for (int x = left; x < right; ++x) At(x, y) = value;
        }
        for (int pass = 0; pass < 2; ++pass) {
            const std::vector<float> source = canvas_;
            for (int y = 1; y + 1 < canvasHeight_; ++y)
                for (int x = 1; x + 1 < canvasWidth_; ++x) {
                    float sum = 0.0f;
                    for (int row = -1; row <= 1; ++row)
                        for (int column = -1; column <= 1; ++column)
                            sum += source[static_cast<std::size_t>(y + row) * canvasWidth_ + x + column];
                    At(x, y) = sum / 9.0f;
                }
        }
    }

    // Camera picture whose content moved by (dx, dy) pixels.
    Image Frame(float dx, float dy, float exposure = 0.0f) const {
        Image image(static_cast<std::size_t>(width_) * height_ * 4);
        const float originX = static_cast<float>(kMargin) - dx, originY = static_cast<float>(kMargin) - dy;
        const int left = static_cast<int>(originX), top = static_cast<int>(originY);
        const float tx = originX - static_cast<float>(left), ty = originY - static_cast<float>(top);
        std::size_t byte = 0;
        for (int y = 0; y < height_; ++y) {
            const float* a = &canvas_[static_cast<std::size_t>(top + y) * canvasWidth_ + left];
            const float* b = a + canvasWidth_;
            for (int x = 0; x < width_; ++x) {
                const float upper = a[x] + tx * (a[x + 1] - a[x]);
                const float lower = b[x] + tx * (b[x + 1] - b[x]);
                const float value = std::clamp(upper + ty * (lower - upper) + exposure, 0.0f, 255.0f);
                image[byte] = image[byte + 1] = image[byte + 2] = static_cast<std::uint8_t>(value + 0.5f);
                image[byte + 3] = 255;
                byte += 4;
            }
        }
        return image;
    }

private:
    static constexpr int kMargin = 200;
    float& At(int x, int y) { return canvas_[static_cast<std::size_t>(y) * canvasWidth_ + x]; }

    int width_, height_, canvasWidth_, canvasHeight_;
    std::vector<float> canvas_;
};

// Feeds frames and keeps what the user would see.
struct Viewer {
    int width, height;
    ProcessingSettings settings{};
    Geometry geometry{};
    Image output{}, shown{};
    bool changed{};

    void Show(const Image& frame, int count = 1) {
        for (int index = 0; index < count; ++index)
            changed = geometry.Apply(static_cast<unsigned>(width), static_cast<unsigned>(height), frame,
                                     settings, output);
        shown = changed ? output : frame;
    }
};

float Difference(const Image& a, const Image& b, int width, int height, int margin) {
    if (a.size() != b.size()) return 255.0f;
    double sum = 0.0;
    std::size_t count = 0;
    for (int y = margin; y < height - margin; ++y)
        for (int x = margin; x < width - margin; ++x) {
            const std::size_t pixel = (static_cast<std::size_t>(y) * width + x) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel, ++count)
                sum += std::abs(static_cast<int>(a[pixel + channel]) - static_cast<int>(b[pixel + channel]));
        }
    return count == 0 ? 255.0f : static_cast<float>(sum / static_cast<double>(count));
}

Image Defocus(const Image& source, int width, int height) {
    constexpr int radius = 5;
    Image image = source;
    for (int pass = 0; pass < 2; ++pass) {
        const Image input = image;
        const std::ptrdiff_t stride = pass == 0 ? 4 : static_cast<std::ptrdiff_t>(width) * 4;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const int position = pass == 0 ? x : y;
                const int limit = (pass == 0 ? width : height) - 1;
                const std::ptrdiff_t pixel = (static_cast<std::ptrdiff_t>(y) * width + x) * 4;
                int sum = 0;
                for (int offset = -radius; offset <= radius; ++offset)
                    sum += input[static_cast<std::size_t>(
                        pixel + (std::clamp(position + offset, 0, limit) - position) * stride)];
                const auto value = static_cast<std::uint8_t>(sum / (2 * radius + 1));
                for (std::ptrdiff_t channel = 0; channel < 3; ++channel)
                    image[static_cast<std::size_t>(pixel + channel)] = value;
            }
    }
    return image;
}

Image Gray(int width, int height, std::uint8_t value) {
    Image image(static_cast<std::size_t>(width) * height * 4, value);
    for (std::size_t index = 3; index < image.size(); index += 4) image[index] = 255;
    return image;
}

void SetGray(Image& image, int width, int x, int y, std::uint8_t value) {
    const std::size_t pixel = (static_cast<std::size_t>(y) * width + x) * 4;
    image[pixel] = image[pixel + 1] = image[pixel + 2] = value;
}

std::uint8_t GrayAt(const Image& image, int width, int x, int y) {
    return image[(static_cast<std::size_t>(y) * width + x) * 4];
}

void TestUnchangedInputs() {
    const Image frame = Gray(64, 48, 90);
    Geometry geometry;
    ProcessingSettings settings;
    Image output;
    Require(!geometry.Apply(64, 48, frame, settings, output), "Disabled stages must not produce output");
    settings.enableBumpHold = true;
    Require(!geometry.Apply(64, 48, frame, settings, output) && !geometry.Held(),
            "Extra Stable needs stabilization");
    settings.enableStabilization = settings.enableKeystone = true;
    Require(!geometry.Apply(0, 48, frame, settings, output), "Zero width must be refused");
    Require(!geometry.Apply(64, 49, frame, settings, output), "A short frame must be refused");
    Require(!geometry.Apply(100000, 100000, frame, settings, output), "Huge dimensions must be refused");
    Require(!geometry.Held(), "Refused input must not report a hold");
}

void TestStabilization(int width, int height) {
    const Scene scene(width, height, 7);
    const Image base = scene.Frame(0, 0);
    Viewer viewer{width, height};
    viewer.settings.enableStabilization = true;
    viewer.Show(base, 8);
    Require(!viewer.changed, "A still camera must not be resampled");

    const std::pair<float, float> motions[] = {{7, -4}, {7.5f, -4.25f}, {-3, 6}, {12, 9}};
    for (const auto& [dx, dy] : motions) {
        const Image moved = scene.Frame(dx, dy);
        viewer.Show(moved);
        const float before = Difference(moved, base, width, height, 40);
        const float after = Difference(viewer.shown, base, width, height, 40);
        Require(viewer.changed && after < 3.0f && after < 0.25f * before,
                "A camera shake must be cancelled against the fixed reference");
    }

    viewer.Show(scene.Frame(12, 9, 15));
    Require(Difference(viewer.shown, scene.Frame(0, 0, 15), width, height, 40) < 3.0f,
            "An exposure change must not break the lock");

    viewer.Show(scene.Frame(60, 30), 3);
    Require(Difference(viewer.shown, base, width, height, 80) < 3.0f,
            "A large jump must be found again");
    viewer.Show(base, 3);
    Require(Difference(viewer.shown, base, width, height, 40) < 2.0f,
            "Returning home must not leave drift");

    viewer.Show(scene.Frame(7, -4));
    Require(viewer.changed, "The correction must be active before a reset");
    viewer.geometry.Reset();
    viewer.Show(scene.Frame(7, -4));
    Require(!viewer.changed, "Reset must forget the old reference");
}

void TestBumpHold() {
    constexpr int width = 640, height = 360;
    const Scene scene(width, height, 11);
    const Image base = scene.Frame(0, 0);
    const Image blurred = Defocus(base, width, height);
    Viewer viewer{width, height};
    viewer.settings.enableStabilization = viewer.settings.enableBumpHold = true;

    viewer.Show(base, 8);
    Require(!viewer.geometry.Held(), "A settled picture must stay live");
    viewer.Show(blurred);
    Require(viewer.geometry.Held() && viewer.changed && viewer.shown == base,
            "A blurred bump must keep the last sharp picture");

    const Image moved = scene.Frame(12, 9);
    viewer.Show(moved);
    Require(viewer.geometry.Held() && viewer.shown == base, "One sharp frame must not end the hold");
    viewer.Show(moved, 20);
    Require(!viewer.geometry.Held(), "A settled camera must become live again");
    Require(Difference(viewer.shown, base, width, height, 40) < 3.0f,
            "The live picture must return in the same place");

    viewer.Show(blurred);
    Require(viewer.geometry.Held(), "A second bump must hold again");
    viewer.settings.enableBumpHold = false;
    viewer.Show(blurred);
    Require(!viewer.geometry.Held(), "Switching Extra Stable off must release the hold");

    // A lasting change may not freeze the view for good.
    viewer.settings.enableBumpHold = true;
    viewer.geometry.Reset();
    viewer.Show(base, 8);
    viewer.Show(blurred, 150);
    Require(!viewer.geometry.Held(), "A permanent focus change must become live");

    viewer.geometry.Reset();
    viewer.Show(base, 8);
    const Image other = Scene(width, height, 12).Frame(0, 0);
    viewer.Show(other);
    Require(viewer.geometry.Held(), "A sudden new scene must first be held");
    viewer.Show(other, 150);
    Require(!viewer.geometry.Held(), "A new scene must become live");
    Require(Difference(viewer.shown, other, width, height, 40) < 3.0f, "The new scene must be shown");
}

void TestKeystone() {
    constexpr int width = 320, height = 180;
    constexpr int corners[4][2] = {{30, 20}, {285, 8}, {300, 165}, {15, 150}};
    Image slide = Gray(width, height, 20);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            bool inside = true;
            for (int side = 0; side < 4; ++side) {
                const int* a = corners[side];
                const int* b = corners[(side + 1) & 3];
                inside = inside && (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]) >= 0;
            }
            if (inside) SetGray(slide, width, x, y, 220);
        }

    Viewer viewer{width, height};
    viewer.settings.enableKeystone = true;
    viewer.Show(slide);
    Require(!viewer.changed, "Keystone must start from the plain view");
    viewer.Show(slide, 600);
    Require(viewer.changed && viewer.shown.size() == slide.size(), "A tilted slide must be corrected");
    const int points[4][2] = {{10, 10}, {width - 11, 6}, {width - 7, height - 7}, {8, height - 11}};
    for (const auto& point : points) {
        Require(GrayAt(slide, width, point[0], point[1]) < 60, "The test point must start outside the slide");
        Require(GrayAt(viewer.shown, width, point[0], point[1]) > 180, "The slide must fill the frame corners");
    }
    Require(!viewer.geometry.Held(), "Keystone alone must not report a hold");

    // Scattered small lights contain no screen.
    Image lights = Gray(width, height, 20);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            if (x % 8 < 4 && y % 8 < 4) SetGray(lights, width, x, y, 220);
    viewer.Show(lights, 450);
    Require(!viewer.changed, "A lost slide must ease back to the plain view");

    Viewer page{640, 360};
    page.settings.enableKeystone = true;
    page.Show(Gray(640, 360, 230), 95);
    Require(!page.changed, "A page that fills the view must not be resampled");
}

void TestCombinedAndSmallFrames() {
    constexpr int sizes[][2] = {{1, 1}, {2, 1}, {1, 9}, {3, 2}, {17, 5}, {64, 48}, {641, 37}, {37, 361}};
    Viewer viewer{1, 1};
    viewer.settings.enableStabilization = viewer.settings.enableBumpHold = true;
    viewer.settings.enableKeystone = true;
    viewer.settings.zoomAmount = 16.0f;
    viewer.settings.zoomCenterX = std::nanf("");
    std::mt19937 random(3);
    for (const auto& size : sizes) {
        // One instance sees every size, so a dimension change is covered too.
        viewer.width = size[0];
        viewer.height = size[1];
        Image frame(static_cast<std::size_t>(size[0]) * size[1] * 4);
        bool valid = true;
        for (int index = 0; index < 100; ++index) {
            if (index % 7 == 0)
                for (std::uint8_t& value : frame) value = static_cast<std::uint8_t>(random());
            viewer.Show(frame);
            if (!viewer.changed) continue;
            valid = valid && viewer.output.size() == frame.size();
            for (std::size_t alpha = 3; valid && alpha < viewer.output.size(); alpha += 4)
                valid = viewer.output[alpha] == 255;
        }
        Require(valid, "Corrected frames must be tightly packed and opaque at every size");
    }
}

} // namespace

int main() {
    TestUnchangedInputs();
    TestStabilization(640, 360);
    TestStabilization(1280, 720);
    TestBumpHold();
    TestKeystone();
    TestCombinedAndSmallFrames();
    if (failures == 0) std::cout << "Portable geometry checks passed\n";
    return failures == 0 ? 0 : 1;
}
