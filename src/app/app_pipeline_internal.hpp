#pragma once
#ifdef _WIN32

#include "app_internal.hpp"
#include "okuflow/app/agent/app_control_target.hpp"
#include "okuflow/capture/capture_buffer.hpp"
#include "okuflow/capture/phone_camera.hpp"
#include "okuflow/common/video_playback.hpp"

#include <QAccessible>
#include <QLockFile>
#include <QMetaObject>
#include <QPointer>
#include <QScopeGuard>
#include <QThreadPool>

#include <set>
#include <bit>
#include <cstring>
#include <limits>
#include <tuple>
#include <utility>


namespace okuflow::pipeline_internal {

inline void RetainOriginalForPresentation(PresentedOriginalCache& cache,
                                  const CapturedFrame* original,
                                  const QString& retentionId,
                                  std::uint64_t cameraEpoch, int rotation,
                                  const PresentedOriginalCache::ViewRecipe& recipe)
{
    if (!original || retentionId.isEmpty()) return;
    try {
        cache.Stage(*original, retentionId, cameraEpoch, rotation, recipe);
    } catch (const std::bad_alloc&) {
        // Pause retention cannot revoke the independently admitted recording.
        // A later successful unretained receipt invalidates the old hold.
    }
}

inline uct::SharedPixels PrepareMediaScene(const uint8_t* data, UINT width, UINT height,
                                   UINT stride, int turns, bool blackWhite,
                                   float threshold, int colorTransform,
                                   const color_schemes::ColorLut& lut,
                                   float contrast, float brightness)
{
    if (!data || !MediaFrameLayoutFits(width, height, stride)) return {};
    auto result = std::make_shared<uct::PixelBuffer>();
    turns = ((turns % 4) + 4) % 4;
    result->width = (turns & 1) ? height : width;
    result->height = (turns & 1) ? width : height;
    result->strideBytes = result->width * 4;
    result->bytes.resize(static_cast<std::size_t>(result->strideBytes) * result->height);
    const auto grade = [contrast, brightness](uint8_t value) {
        return std::clamp((static_cast<float>(value) / 255.0f - 0.5f) * contrast +
                              0.5f + brightness,
                          0.0f, 1.0f);
    };
    const auto byte = [](float value) {
        return static_cast<uint8_t>(std::clamp(std::lround(value * 255.0f), 0l, 255l));
    };
    for (UINT y = 0; y < static_cast<UINT>(result->height); ++y) {
        for (UINT x = 0; x < static_cast<UINT>(result->width); ++x) {
            const UINT sx = turns == 1 ? y : turns == 2 ? width - 1 - x :
                            turns == 3 ? width - 1 - y : x;
            const UINT sy = turns == 1 ? height - 1 - x : turns == 2 ? height - 1 - y :
                            turns == 3 ? x : y;
            const auto* source = data + static_cast<std::size_t>(sy) * stride + sx * 4;
            auto* target = result->bytes.data() +
                static_cast<std::size_t>(y) * result->strideBytes + x * 4;
            uint8_t b = source[0], g = source[1], r = source[2];
            if (blackWhite) {
                const auto luma = byte(0.114f * (b / 255.0f) + 0.587f * (g / 255.0f) +
                                       0.299f * (r / 255.0f));
                b = g = r = (static_cast<float>(luma) / 255.0f) >=
                                    std::clamp(threshold, 0.0f, 1.0f) ? 255 : 0;
            }
            float gb = grade(b), gg = grade(g), gr = grade(r);
            if (colorTransform == 1) {
                gb = 1.0f - gb; gg = 1.0f - gg; gr = 1.0f - gr;
            }
            if (colorTransform == 2) {
                const auto mapped = lut[byte(0.114f * gb + 0.587f * gg + 0.299f * gr)];
                target[0] = static_cast<uint8_t>(mapped);
                target[1] = static_cast<uint8_t>(mapped >> 8);
                target[2] = static_cast<uint8_t>(mapped >> 16);
            } else {
                target[0] = byte(gb); target[1] = byte(gg); target[2] = byte(gr);
            }
            target[3] = source[3];
        }
    }
    return result;
}

float MeasureCaptureToPresentLatency(std::int64_t captureClock100ns);

struct SuperResCacheExtent {
    UINT width{};
    UINT height{};
};

inline SuperResCacheExtent ComputeSuperResCacheExtent(UINT sceneWidth,
                                               UINT sceneHeight,
                                               bool ultra1440p) {
    SuperResCacheExtent extent{sceneWidth, sceneHeight};
    if (!ultra1440p || sceneWidth == 0 || sceneHeight == 0) {
        return extent;
    }

    const UINT maxWidth = sceneWidth >= sceneHeight ? 2560u : 1440u;
    const UINT maxHeight = sceneWidth >= sceneHeight ? 1440u : 2560u;
    struct Scale {
        UINT numerator;
        UINT denominator;
    };
    constexpr Scale kScales[] = {
        {4u, 1u}, {3u, 1u}, {2u, 1u}, {3u, 2u}, {4u, 3u}};
    for (const Scale scale : kScales) {
        const std::uint64_t scaledWidth =
            static_cast<std::uint64_t>(sceneWidth) * scale.numerator;
        const std::uint64_t scaledHeight =
            static_cast<std::uint64_t>(sceneHeight) * scale.numerator;
        if (scaledWidth % scale.denominator != 0u ||
            scaledHeight % scale.denominator != 0u) {
            continue;
        }
        const std::uint64_t candidateWidth =
            scaledWidth / scale.denominator;
        const std::uint64_t candidateHeight =
            scaledHeight / scale.denominator;
        if (candidateWidth <= maxWidth && candidateHeight <= maxHeight) {
            extent = {static_cast<UINT>(candidateWidth),
                      static_cast<UINT>(candidateHeight)};
            break;
        }
    }
    return extent;
}

} // namespace okuflow::pipeline_internal

#endif // _WIN32
