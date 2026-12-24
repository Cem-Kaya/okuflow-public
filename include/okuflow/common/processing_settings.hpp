#pragma once

#include "okuflow/common/control_diagnostics.hpp"
#include "okuflow/common/view_transform.hpp"
#include <cmath>
#include <cstdint>

namespace okuflow {

enum class SpatialUpscaler : int {
    kFsrEasuRcas = 0,
    kNis = 1,
};

enum class CudaBufferFormat : int {
    kRgba8 = 0,
    kRgba16F = 1,
};

enum class DisplayColorTransform : int {
    kNone = 0,
    kInvert = 1,
    kLumaLut = 2,
};

struct ProcessingSettings {
    struct TextStageActivity {
        bool background{}, adaptive{}, smartSharpen{}, clahe{}, twoColor{};
        bool hysteresis{}, selectiveSharpen{}, focus{}, glare{};
        bool pipeline{};
    };
    ControlFrameIdentity controlFrame;
    bool enableBlackWhite{false};
    float blackWhiteThreshold{0.5f};
    bool enableZoom{false};             // Apply legacy image zoom in CUDA.
    // Viewing magnification also drives stabilization and the SuperRes ROI
    // when presentation owns zoom and enableZoom is false.
    float zoomAmount{1.0f};
    float zoomCenterX{0.5f};
    float zoomCenterY{0.5f};
    bool enableBlur{false};
    int blurRadius{3};
    float blurSigma{1.0f};
    bool drawFocusMarker{false};
    bool enableSpatialSharpen{false};
    SpatialUpscaler spatialUpscaler{SpatialUpscaler::kNis};
    float spatialSharpness{0.2f};
    ViewTransform spatialViewTransform{};
    unsigned int spatialViewportWidth{};
    unsigned int spatialViewportHeight{};
    CudaBufferFormat stagingFormat{CudaBufferFormat::kRgba8};
    bool enableTemporalSmoothing{false};
    float temporalSmoothingAlpha{0.25f};
    bool enableStabilization{false};
    bool enableBumpHold{false};           // Extra Stable hold-last-sharp-frame policy
    DisplayColorTransform displayColorTransform{DisplayColorTransform::kNone};
    const std::uint32_t* displayColorLut{}; // host-owned 256-entry BGRA LUT
    std::uint64_t displayColorLutGeneration{};
    std::uint32_t textForegroundBgra{0xffffffffu};
    std::uint32_t textBackgroundBgra{0xff000000u};
    float contrast{1.0f};                // 0.25..4.0, 1 = neutral
    float brightness{0.0f};              // -1..1, 0 = neutral
    bool enableKeystone{false};          // auto-detect projected slide quad, warp fronto-parallel
    bool enableAutoContrast{false};      // percentile-based level stretch before contrast/brightness
    float autoContrastStrength{0.7f};    // 0..1, blend toward full stretch
    bool enableAutoTextClarity{false}; // Entire text-effects family master; child preferences may remain dormant.
    bool enableBackgroundFlatten{false};
    float backgroundFlattenStrength{0.8f};
    bool enableAdaptiveBinarization{false};
    float sauvolaStrength{0.28f};
    float binarizationSoftness{0.06f};
    int textPolarityMode{0};             // 0=auto, 1=dark-on-light, 2=light-on-dark
    int strokeWeight{0};                 // -3=thin through +3=bold
    bool enableSmartSharpen{false};
    float smartSharpenStrength{0.45f};
    bool enableClahe{false};
    float claheClipLimit{2.0f};
    bool enableTwoColorText{false};
    bool enableTextHysteresis{false};
    float textHysteresisStrength{0.08f};
    bool enableSelectiveSharpen{false};
    bool enableFocusDetection{false};
    float focusThreshold{0.012f};
    bool enableGlareSuppression{false};
    float glareSuppressionStrength{0.5f};
    bool enableMlSuperRes{false};
    // Transient scheduling intent, never a persisted user preference. Keep
    // current-frame spatial/base output while navigation has priority.
    bool deferMlSuperResForInteraction{false};
    float mlSuperResStrength{0.65f};
    bool mlSuperResUltra1440p{false};

    // Apply only to an effective per-frame copy, never persisted preferences.
    // Independent Black & White, display colors, and Maxine remain unchanged.
    void ApplyTextClarityMaster() {
        // Background and glare share a kernel. Its flatten arithmetic must be
        // neutral when only glare is selected, without erasing the saved knob.
        if (!enableAutoTextClarity || !enableBackgroundFlatten)
            backgroundFlattenStrength = 0.0f;
        if (enableAutoTextClarity) return;
        enableBackgroundFlatten = false;
        enableAdaptiveBinarization = false;
        enableSmartSharpen = false;
        enableClahe = false;
        enableTwoColorText = false;
        enableTextHysteresis = false;
        enableSelectiveSharpen = false;
        enableFocusDetection = false;
        enableGlareSuppression = false;
    }

    // A master switch permits its selected refinements; it never forces an
    // unchecked refinement on. Use this same selection at CUDA dispatch.
    TextStageActivity TextClarityStages() const {
        TextStageActivity stages{
            enableAutoTextClarity && enableBackgroundFlatten,
            enableAutoTextClarity && enableAdaptiveBinarization,
            enableAutoTextClarity && enableSmartSharpen,
            enableAutoTextClarity && enableClahe,
            enableAutoTextClarity && enableTwoColorText,
            enableAutoTextClarity && enableTextHysteresis,
            enableAutoTextClarity && enableSelectiveSharpen,
            enableAutoTextClarity && enableFocusDetection,
            enableAutoTextClarity && enableGlareSuppression};
        stages.pipeline = stages.background || stages.adaptive || stages.smartSharpen ||
                          stages.clahe || stages.focus || stages.glare;
        return stages;
    }

    float EffectiveViewingMagnification() const {
        return std::isfinite(zoomAmount) && zoomAmount > 1.0f
                   ? zoomAmount : 1.0f;
    }
};

} // namespace okuflow
