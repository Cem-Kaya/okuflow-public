#pragma once
#include "okuflow/app/agent/control_registry.hpp"
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace okuflow::agent {
enum class Field {
    ZoomEnabled, ZoomAmount, CenterX, CenterY, Framing, Rotation, Camera,
    BlackWhite, Threshold, Blur, BlurSigma, BlurRadius, Temporal, TemporalAlpha,
    Spatial, Upscaler, Sharpness, FocusMarker, Stabilization, Keystone,
    Scheme, Contrast, Brightness, AutoContrast, AutoContrastStrength, TextClarity,
    Flatten, FlattenStrength, Adaptive, Sauvola, Softness, Polarity, Stroke,
    SmartSharpen, SmartStrength, Clahe, ClaheLimit, TwoColor, Hysteresis,
    HysteresisStrength, SelectiveSharpen, FocusDetection, FocusThreshold,
    Glare, GlareStrength, Preset, PresetList, Recording,
    AssistantSceneExplain, AssistantOverlay, AssistantProvider, AssistantCodexModel, AssistantReasoning,
    AssistantInstructions, AssistantExplainPrompt, AssistantVoice, AssistantTtsRate, LectureNotes,
    DebugView, SuperResEnabled, SuperResStrength, SuperResPrefer2x, SuperResUltra1440p,
    SuperResPerformanceOverride, BumpHold, KeystonePaused, CustomColorMode, CustomColorStopCount,
    CustomColorStops, CustomColorStepped, CustomColorRecipe, PresentationRate, VirtualJoystick, ZoomWheelAcceleration,
    UiMode, UiInspectorWidth, UiLanguage, UiHidden, UiSectionExpanded, UiAssistiveDock, UiAssistiveGeometry,
    UiSetupPromptDeclined, UiActiveTab, AnnotationColor, AnnotationWidth, AnnotationTextSize, AnnotationDashed,
    AnnotationShape, AnnotationCaptureOnExit, AnnotationTool, AnnotationEnabled,
    CameraFormat, CameraAcceleration, CameraTorch, RecordingMicrophone, RecordingCanvas, NotesRoot,
    UctGpuDetector, UctGpuRecognizer, UctCpuDetector, UctCpuRecognizer,
    VideoSelection, UctEnabled, UctShowOriginal, Count
};
enum class ParameterGroup { Image, View, Camera, Recording, Assistant, Notes, Ui, Annotation };
enum class ParameterPermission {
    View,
    Source,
    CaptureConfiguration,
    AssistantPreference,
    ProviderConfiguration,
    FrameEgress,
    OutputDestination,
    UiPreference,
    AnnotationPreference,
    AnnotationEdit,
    PhotoEgress
};
enum class ParameterAccess { WritableWithPolicy, UiOnly };
// Changing Assistant configuration also invalidates consent for prior pixels.
enum class ParameterApproval { None, Explicit, AssistantConfiguration };
// Only canonical ids participate in parameter lookup. Legacy names are for
// old tool results and receipts, never additional accepted settings keys.
struct ControlFieldDescriptor {
    Field field;
    std::string_view id;
    std::string_view legacyName;
    std::string_view receiptLabel;

    constexpr std::string_view name() const { return legacyName.empty() ? id : legacyName; }
};
struct ParameterDescriptor : ControlFieldDescriptor {
    ParameterGroup group;
    std::string_view schema;
    std::string_view units;
    std::string_view persistence;
    ParameterPermission permission;
    ParameterAccess access;
    ParameterApproval approval;
    std::string_view nativeSource;
    std::string_view nativeHandler;
    std::string_view availability;

    constexpr bool isImageOrView() const { return group == ParameterGroup::Image || group == ParameterGroup::View; }
    constexpr bool isUiOrAnnotation() const { return group == ParameterGroup::Ui || group == ParameterGroup::Annotation; }
    // The Notes group spans two owners. Output paths never enter Assistant settings.
    constexpr bool isAssistantPreference() const { return group == ParameterGroup::Assistant || field == Field::LectureNotes; }
    constexpr bool isCapturePreference() const { return group == ParameterGroup::Camera || field == Field::NotesRoot; }
    constexpr bool requiresUiApproval() const { return approval != ParameterApproval::None; }
    constexpr bool isAssistantConfiguration() const { return approval == ParameterApproval::AssistantConfiguration; }
};
struct ProtectedControlDescriptor {
    std::string_view id, category;
    bool secret;
};
struct ControlActionDescriptor {
    std::string_view id, status, permission;
};
// Immutable first-party metadata. No runtime setting, device path or secret value.
std::span<const ParameterDescriptor> ParameterRegistry();
const ParameterDescriptor *FindParameter(std::string_view id);
const ParameterDescriptor *FindParameter(Field field);
const ControlFieldDescriptor *FindControlField(Field field);
std::span<const ProtectedControlDescriptor> ProtectedControlRegistry();
std::span<const ControlActionDescriptor> ControlActionRegistry();
std::string_view ParameterGroupName(ParameterGroup group);
std::string_view ParameterPermissionName(ParameterPermission permission);
bool ParameterGroupForTool(ToolId tool, ParameterGroup &group, bool &setter);
std::string ParameterGetSchema(ParameterGroup group);
std::string ParameterSetSchema(ParameterGroup group);
// Compact metadata only; target supplies honest runtime support/effective state.
// The page contains <=16 combined parameter/protected/action entries.
std::string ParameterMetadataPage(std::string_view group = {}, std::string_view afterField = {},
                                  std::size_t limit = 16,
                                  CatalogEdition edition = BuiltControlCatalogEdition());
} // namespace okuflow::agent
