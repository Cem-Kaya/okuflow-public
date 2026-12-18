#include "okuflow/app/agent/parameter_registry.hpp"
#include "okuflow/app/agent/receipt_labels.hpp"
#include <algorithm>
#include <array>
#include <vector>
namespace okuflow::agent {
namespace {
constexpr ParameterDescriptor kParameters[] = {
    {{Field::UctEnabled, "image.uct.enabled", {}, "Ultra Clear Text (experimental)"},
     ParameterGroup::Image,R"parameter({"type":"boolean"})parameter","none",
     "shared_saved_immediate",ParameterPermission::View,ParameterAccess::WritableWithPolicy,ParameterApproval::None,
     "src/app/ultra_clear_text_controller.cpp","SetEnabled","requested preference; requires Text Clarity; effective only with a ready OCR backend"},
    {{Field::UctShowOriginal, "image.uct.showOriginal", {}, "Show original camera text"},
     ParameterGroup::Image,R"parameter({"type":"boolean"})parameter","none",
     "session_only",ParameterPermission::View,ParameterAccess::WritableWithPolicy,ParameterApproval::None,
     "src/app/ultra_clear_text_controller.cpp","SetShowOriginal","comparison preference; effective only while Ultra Clear Text and its OCR backend are ready"},
    {{Field::UctGpuDetector, "image.uct.gpu.detector", {}, "GPU text detector"},
     ParameterGroup::Image,R"parameter({"type":"string","enum":["tiny","small","medium"]})parameter","model_tier",
     "shared_saved_immediate",ParameterPermission::View,ParameterAccess::WritableWithPolicy,ParameterApproval::None,
     "src/app/app_ultra_clear_text.cpp","OnUltraClearTextModelsChanged","preference; active backend and model readiness reported separately"},
    {{Field::UctGpuRecognizer, "image.uct.gpu.recognizer", {}, "GPU text recognizer"},
     ParameterGroup::Image,R"parameter({"type":"string","enum":["tiny","small","medium"]})parameter","model_tier",
     "shared_saved_immediate",ParameterPermission::View,ParameterAccess::WritableWithPolicy,ParameterApproval::None,
     "src/app/app_ultra_clear_text.cpp","OnUltraClearTextModelsChanged","preference; active backend and model readiness reported separately"},
    {{Field::UctCpuDetector, "image.uct.cpu.detector", {}, "CPU text detector"},
     ParameterGroup::Image,R"parameter({"type":"string","enum":["tiny","small","medium"]})parameter","model_tier",
     "shared_saved_immediate",ParameterPermission::View,ParameterAccess::WritableWithPolicy,ParameterApproval::None,
     "src/app/app_ultra_clear_text.cpp","OnUltraClearTextModelsChanged","preference; active backend and model readiness reported separately"},
    {{Field::UctCpuRecognizer, "image.uct.cpu.recognizer", {}, "CPU text recognizer"},
     ParameterGroup::Image,R"parameter({"type":"string","enum":["tiny","small","medium"]})parameter","model_tier",
     "shared_saved_immediate",ParameterPermission::View,ParameterAccess::WritableWithPolicy,ParameterApproval::None,
     "src/app/app_ultra_clear_text.cpp","OnUltraClearTextModelsChanged","preference; active backend and model readiness reported separately"},
    {{Field::ZoomEnabled, "view.zoom.enabled", "zoomEnabled", "Zoom"},
     ParameterGroup::View, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnZoomToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::ZoomAmount, "view.zoom.amount", "zoomAmount", "Zoom"},
     ParameterGroup::View,
     R"parameter({"type":"number","minimum":0.01,"maximum":16})parameter", "magnification", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "SetZoom", "present_control; effective hardware capability must be reported separately"},
    {{Field::CenterX, "view.center.x", "centerX", "Horizontal position"},
     ParameterGroup::View, R"parameter({"type":"number","minimum":0,"maximum":1})parameter",
     "normalized_scene", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy,
     ParameterApproval::None, "src/app/app_controls.cpp", "SetZoomCenter",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::CenterY, "view.center.y", "centerY", "Vertical position"},
     ParameterGroup::View, R"parameter({"type":"number","minimum":0,"maximum":1})parameter",
     "normalized_scene", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy,
     ParameterApproval::None, "src/app/app_controls.cpp", "SetZoomCenter",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::FocusMarker, "view.focusMarker", "focusMarker", "Show Focus Point"},
     ParameterGroup::View, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnFocusMarkerToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Framing, "view.fit", "framing", "Viewport framing"},
     ParameterGroup::View, R"parameter({"type":"string","enum":["fill","fit"]})parameter", "none",
     "shared_saved_immediate", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "SetViewportFitMode",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::PresentationRate, "view.presentationRate", {}, "Viewport motion rate"},
     ParameterGroup::View,
     R"parameter({"type":"string","enum":["auto-up-to-120","60","90","120","match-display"]})parameter",
     "fps_cap", "shared_saved_immediate", ParameterPermission::View, ParameterAccess::WritableWithPolicy,
     ParameterApproval::None, "src/app/app_controls.cpp", "PipelineOrchestrator::SetViewportRateMode (bootstrap lambda)",
     "presentation cap only; does not change negotiated camera FPS"},
    {{Field::VirtualJoystick, "view.virtualJoystick", {}, "Virtual Joystick"},
     ParameterGroup::View, R"parameter({"type":"boolean"})parameter", "none",
     "shared_saved_immediate", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnVirtualJoystickToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::ZoomWheelAcceleration, "view.zoomWheelAcceleration", {}, "Zoom wheel acceleration"},
     ParameterGroup::View, R"parameter({"type":"boolean"})parameter", "none",
     "shared_saved_immediate", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_bootstrap.cpp", "zoomWheelAccelerationCheckbox toggled lambda",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::BlackWhite, "image.blackWhite.enabled", "blackWhite", "Black && White"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnBlackWhiteToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Threshold, "image.blackWhite.threshold", "threshold", "Black && White"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_luma", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnBlackWhiteThresholdChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Contrast, "image.contrast", "contrast", "Contrast"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0.25,"maximum":4})parameter", "none", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnContrastChanged", "present_control; effective hardware capability must be reported separately"},
    {{Field::Brightness, "image.brightness", "brightness", "Brightness"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":-1,"maximum":1})parameter", "none", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnBrightnessChanged", "present_control; effective hardware capability must be reported separately"},
    {{Field::AutoContrast, "image.autoContrast.enabled", "autoContrast", "Auto Contrast"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnAutoContrastToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::AutoContrastStrength, "image.autoContrast.strength", "autoContrastStrength", "Auto Contrast"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_strength", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnAutoContrastStrengthChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Blur, "image.blur.enabled", "blur", "Soften image (blur)"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnBlurToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::BlurSigma, "image.blur.sigma", "blurSigma", "Blur sigma"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0.1,"maximum":5})parameter", "sigma_pixels", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnBlurSigmaChanged", "present_control; effective hardware capability must be reported separately"},
    {{Field::BlurRadius, "image.blur.radius", "blurRadius", "Blur radius"},
     ParameterGroup::Image,
     R"parameter({"type":"integer","enum":[0,1,2,3,4,5,6,7,8,9,10,15,20,25,30,35,40,45,50]})parameter",
     "pixels", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnBlurRadiusChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Temporal, "image.temporal.enabled", "temporal", "Temporal Smooth"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTemporalSmoothToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::TemporalAlpha, "image.temporal.alpha", "temporalAlpha", "Temporal blend"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0.05,"maximum":1})parameter", "blend_factor", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTemporalSmoothStrengthChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Spatial, "image.spatial.enabled", "spatial", "Spatial Sharpen"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnSpatialSharpenToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Upscaler, "image.spatial.backend", "upscaler", "Spatial Sharpen"},
     ParameterGroup::Image,
     R"parameter({"type":"string","enum":["fsr1","nis"]})parameter", "none", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnSpatialUpscalerChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Sharpness, "image.spatial.sharpness", "sharpness", "Sharpness"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_strength", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnSpatialSharpnessChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::Stabilization, "image.stabilization.enabled", "stabilization", "Stabilize Image"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnStabilizationToggled",
     "requested preference may persist; effective full-strength CUDA only"},
    {{Field::Keystone, "image.keystone.enabled", "keystone", "Straighten Screen (Keystone)"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnKeystoneToggled",
     "requested preference may persist; effective CUDA tracking only"},
    {{Field::DebugView, "image.debugView", "image.debug", "Debug View"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnDebugViewToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::TextClarity, "image.textClarity.enabled", "textClarity", "Text Clarity"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "master preference also gates CPU OCR; CUDA enhancement readiness is separate; fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Flatten, "image.textClarity.flatten.enabled", "flatten", "Flatten Background"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::FlattenStrength, "image.textClarity.flatten.strength", "flattenStrength", "Flatten Background"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_strength", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Adaptive, "image.textClarity.adaptive.enabled", "adaptive", "Adaptive Text"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Sauvola, "image.textClarity.adaptive.sauvolaStrength", "sauvola", "Adaptive Text"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0.1,"maximum":0.5})parameter", "none", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Softness, "image.textClarity.adaptive.softness", "softness", "Edge softness"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":0.25})parameter", "none", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Polarity, "image.textClarity.polarity", "polarity", "Text polarity"},
     ParameterGroup::Image,
     R"parameter({"type":"string","enum":["auto","dark-on-light","light-on-dark"]})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Stroke, "image.textClarity.strokeWeight", "stroke", "Stroke weight"},
     ParameterGroup::Image,
     R"parameter({"type":"integer","minimum":-3,"maximum":3})parameter", "signed_stroke_steps",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::SmartSharpen, "image.textClarity.smartSharpen.enabled", "smartSharpen", "Smart Sharpen"},
     ParameterGroup::Image,
     R"parameter({"type":"boolean"})parameter", "none", "live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::SmartStrength, "image.textClarity.smartSharpen.strength", "smartStrength", "Smart Sharpen"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_strength", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Clahe, "image.textClarity.clahe.enabled", "clahe", "Local Contrast (CLAHE)"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::ClaheLimit, "image.textClarity.clahe.clipLimit", "claheLimit", "Local Contrast (CLAHE)"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":1,"maximum":8})parameter", "none", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::TwoColor, "image.textClarity.twoColor", "twoColor", "Two-Color Reading"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Hysteresis, "image.textClarity.hysteresis.enabled", "hysteresis", "Steady Text Edges"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::HysteresisStrength, "image.textClarity.hysteresis.strength", "hysteresisStrength", "Steady Text Edges"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":0.25})parameter", "normalized_strength",
     "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::SelectiveSharpen, "image.textClarity.selectiveSharpen", "selectiveSharpen", "Sharpen Text Only"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::FocusDetection, "image.textClarity.focusDetection.enabled", "focusDetection", "Warn When Out of Focus"},
     ParameterGroup::Image,
     R"parameter({"type":"boolean"})parameter", "none", "live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::FocusThreshold, "image.textClarity.focusDetection.threshold", "focusThreshold", "Warn When Out of Focus"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0.001,"maximum":0.1})parameter",
     "normalized_viewport_focus_score", "live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::Glare, "image.textClarity.glare.enabled", "glare", "Suppress Glare"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::GlareStrength, "image.textClarity.glare.strength", "glareStrength", "Suppress Glare"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_strength", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "fine tuning retained; MainWindow::refreshTextClarityUi gates refinements while master off; CPU/CUDA "
     "support must be truthful"},
    {{Field::SuperResEnabled, "image.superResolution.enabled", "image.superRes.enabled", "NVIDIA Super Resolution"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::Explicit,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "OKUFLOW_ENABLE_TEXT_SR + installed Maxine runtime + CUDA; status/performance fallback separate from "
     "requested preference"},
    {{Field::SuperResStrength, "image.superResolution.strength", "image.superRes.strength", "NVIDIA Super Resolution"},
     ParameterGroup::Image,
     R"parameter({"type":"number","minimum":0,"maximum":1})parameter", "normalized_strength", "live_profile",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::Explicit, "src/app/app_controls.cpp",
     "OnTextClarityControlsChanged",
     "OKUFLOW_ENABLE_TEXT_SR + installed Maxine runtime + CUDA; status/performance fallback separate from "
     "requested preference"},
    {{Field::SuperResPrefer2x, "image.superResolution.prefer2x", "image.superRes.prefer2x", "Faster 2x mode (narrower view)"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::Explicit,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "OKUFLOW_ENABLE_TEXT_SR + installed Maxine runtime + CUDA; status/performance fallback separate from "
     "requested preference"},
    {{Field::SuperResUltra1440p, "image.superResolution.ultra1440p", "image.superRes.ultra1440p", "Ultra quality (full frame, up to 1440p)"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::Explicit,
     "src/app/app_controls.cpp", "OnTextClarityControlsChanged",
     "OKUFLOW_ENABLE_TEXT_SR + installed Maxine runtime + CUDA; status/performance fallback separate from "
     "requested preference"},
    {{Field::SuperResPerformanceOverride, "image.superResolution.performanceOverride", "image.superRes.performanceOverride", "Ignore 24 ms performance limit"},
     ParameterGroup::Image,
     R"parameter({"type":"boolean"})parameter", "ignore_24ms_limit", "session_only",
     ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::Explicit, "src/app/app_controls.cpp",
     "SetSuperResPerformanceOverride",
     "only when SuperRes enabled and CUDA surface available; UI shown on measured limit"},
    {{Field::BumpHold, "image.stabilization.bumpHold", {}, "Extra Stable (hold on shake)"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "session_only", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnBumpHoldToggled",
     "stabilizationEnabled required; effective CUDA only; no saved field"},
    {{Field::KeystonePaused, "image.keystone.paused", {}, "Automatic screen correction"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "session_only", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "CudaInteropSurface::SetKeystoneTrackingPaused",
     "keystoneEnabled + CUDA tracking"},
    {{Field::Scheme, "image.colors.schemeId", "scheme", "Display colors"},
     ParameterGroup::Image,
     R"parameter({"type":"string","enum":["normal","inverted","white-black","yellow-black","black-yellow","cyan-black","black-cyan","green-black","black-green","amber-black","black-amber","white-blue","blue-white","yellow-blue","blue-yellow","white-dark-red","dark-red-white","magenta-black","black-white","grayscale","yellow-tint","sepia","posterize-6","custom"]})parameter",
     "none", "live_profile", ParameterPermission::View, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnDisplayColorSchemeChanged",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::CustomColorMode, "image.colors.custom.mode", {}, "Custom color mode"},
     ParameterGroup::Image,
     R"parameter({"type":"string","enum":["duotone","posterize","gradient"]})parameter", "none",
     "editor_draft_until_apply_then_live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/color_scheme_picker.cpp",
     "ApplyCustomScheme -> schemeChanged -> OkuFlowApp::OnDisplayColorSchemeChanged",
     "custom editor; atomically apply typed color object, not independent invalid draft components"},
    {{Field::CustomColorStopCount, "image.colors.custom.stopCount", {}, "Number of color stops"},
     ParameterGroup::Image,
     R"parameter({"type":"integer","minimum":2,"maximum":8})parameter", "none",
     "editor_draft_until_apply_then_live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/color_scheme_picker.cpp",
     "ApplyCustomScheme -> schemeChanged -> OkuFlowApp::OnDisplayColorSchemeChanged",
     "custom editor; atomically apply typed color object, not independent invalid draft components"},
    {{Field::CustomColorStops, "image.colors.custom.stops", {}, "Custom colors"},
     ParameterGroup::Image,
     R"parameter({"type":"array","minItems":2,"maxItems":8,"items":{"type":"string","pattern":"^#[0-9a-fA-F]{6}$","minLength":7,"maxLength":7}})parameter",
     "none", "editor_draft_until_apply_then_live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/color_scheme_picker.cpp",
     "ApplyCustomScheme -> schemeChanged -> OkuFlowApp::OnDisplayColorSchemeChanged",
     "custom editor; atomically apply typed color object, not independent invalid draft components"},
    {{Field::CustomColorStepped, "image.colors.custom.stepped", {}, "Stepped colors"},
     ParameterGroup::Image, R"parameter({"type":"boolean"})parameter", "none",
     "editor_draft_until_apply_then_live_profile", ParameterPermission::View,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/color_scheme_picker.cpp",
     "ApplyCustomScheme -> schemeChanged -> OkuFlowApp::OnDisplayColorSchemeChanged",
     "custom editor; atomically apply typed color object, not independent invalid draft components"},
    {{Field::Rotation, "camera.orientation", "rotation", "Orientation"},
     ParameterGroup::Camera,
     R"parameter({"type":"integer","enum":[0,90,180,270]})parameter", "degrees_clockwise",
     "live_profile_and_shared_rotation", ParameterPermission::Source, ParameterAccess::WritableWithPolicy,
     ParameterApproval::None, "src/app/app_controls.cpp", "SetRotationQuarterTurns", "must deny during recording"},
    {{Field::Camera, "camera.selection", "camera", "Camera"},
     ParameterGroup::Camera,
     R"parameter({"type":"string","pattern":"^cam-[a-f0-9]{32}$","maxLength":256})parameter", "none",
     "manual_saves_source_intent; agent_temporary_selection_preserves_saved_intent",
     ParameterPermission::Source, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnCameraSelectionChanged",
     "generated runtime camera handles and readiness-aware agentSelectable; production source integration "
     "newly written but compilation/device acceptance pending"},
    {{Field::CameraFormat, "camera.format", {}, "Camera resolution && frame rate"},
     ParameterGroup::Camera,
     R"parameter({"type":"string","maxLength":256,"pattern":"^(automatic|fmt-[a-f0-9]{32})$"})parameter",
     "none", "manual_saved_format; agent_temporary_format_must_preserve_saved_intent",
     ParameterPermission::Source, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_controls.cpp",
     "OnCameraFormatChanged",
     "enumerated advertised format or automatic; never synthesize resolution/FPS; source reopen and "
     "recording exclusion required"},
    {{Field::CameraAcceleration, "camera.acceleration", {}, "Camera acceleration"},
     ParameterGroup::Camera,
     R"parameter({"type":"string","enum":["automatic","accelerated","compatibility"]})parameter", "none",
     "shared_saved", ParameterPermission::Source, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_controls.cpp", "OnCameraAccelerationModeChanged",
     "per-camera current identity; confirmed capability only; automatic fallback status read-only"},
    {{Field::CameraTorch, "camera.phoneTorch", {}, "Phone light"},
     ParameterGroup::Camera, R"parameter({"type":"boolean"})parameter", "none",
     "session_only_device_state", ParameterPermission::Source, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_bootstrap.cpp", "phoneLightButton clicked -> MediaCapture::SetPhoneTorch",
     "selected connected phone + PhoneTorchAvailable; cannot assume physical phone supports torch"},
    {{Field::RecordingMicrophone, "recording.microphone", {}, "Microphone"},
     ParameterGroup::Recording,
     R"parameter({"type":"string","maxLength":256,"pattern":"^(none|mic-[a-f0-9]{32})$"})parameter", "none",
     "shared_saved_immediate", ParameterPermission::CaptureConfiguration, ParameterAccess::WritableWithPolicy,
     ParameterApproval::Explicit, "src/app/app_controls.cpp", "OnMicrophoneSelectionChanged",
     "enumerated installed endpoint or no-microphone; __none__ native token must become safe enum/handle"},
    {{Field::RecordingCanvas, "recording.canvas", {}, "Processed recording resolution"},
     ParameterGroup::Recording,
     R"parameter({"type":"string","enum":["source","360p","480p","720p","1080p","1440p","2160p"]})parameter",
       "original_source_dimensions", "deprecated_not_persisted", ParameterPermission::CaptureConfiguration,
       ParameterAccess::UiOnly, ParameterApproval::None, "src/app/agent/app_control_recording_parameters.cpp",
       "QueryRecordingParameters (deprecated Original-only metadata)",
       "deprecated; Original recording always retains selected camera source dimensions; writes unavailable"},
    {{Field::AssistantSceneExplain, "assistant_preferences.sceneExplain", {}, "Scene Explain"},
     ParameterGroup::Assistant,
     R"parameter({"type":"boolean"})parameter", "none", "context_only", ParameterPermission::FrameEgress,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_agent_control.cpp", "SetAgentSceneEnabled",
     "bounded live context frame grant and Observe budgets; preserves unrelated native periodic activity"},
    {{Field::AssistantOverlay, "assistant_preferences.overlayEnabled", {}, "Assistive Overlay"},
     ParameterGroup::Assistant,
     R"parameter({"type":"boolean"})parameter", "none", "live_profile",
     ParameterPermission::AssistantPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_assistant.cpp", "OnAssistiveOverlayToggled",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::AssistantProvider, "assistant_preferences.provider", {}, "AI Provider"},
     ParameterGroup::Assistant,
     R"parameter({"type":"string","enum":["codex","acp"]})parameter", "none",
     "dialog_draft_until_OK_then_saved", ParameterPermission::ProviderConfiguration,
     ParameterAccess::WritableWithPolicy, ParameterApproval::AssistantConfiguration, "src/ui/ai_settings_dialog.cpp",
     "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "existing native UI; string fields have no universal native widget maxLength; wire must use explicit "
     "finite bound"},
    {{Field::AssistantCodexModel, "assistant_preferences.codexModel", {}, "Codex Model"},
     ParameterGroup::Assistant,
     R"parameter({"type":"string","maxLength":256})parameter", "none", "dialog_draft_until_OK_then_saved",
     ParameterPermission::AssistantPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::AssistantConfiguration,
     "src/ui/ai_settings_dialog.cpp", "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "existing native UI; string fields have no universal native widget maxLength; wire must use explicit "
     "finite bound"},
    {{Field::AssistantReasoning, "assistant_preferences.codexReasoning", {}, "Codex Reasoning"},
     ParameterGroup::Assistant,
     R"parameter({"type":"string","maxLength":256})parameter", "none", "dialog_draft_until_OK_then_saved",
     ParameterPermission::AssistantPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::AssistantConfiguration,
     "src/ui/ai_settings_dialog.cpp", "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "initial low/medium/high/xhigh; model-reported options replace list; never assume advertised support"},
    {{Field::AssistantInstructions, "assistant_preferences.instructions", {}, "Assistant Instructions"},
     ParameterGroup::Assistant,
     R"parameter({"type":"string","maxLength":4096})parameter", "none", "dialog_draft_until_OK_then_saved",
     ParameterPermission::AssistantPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::AssistantConfiguration,
     "src/ui/ai_settings_dialog.cpp", "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "existing native UI; string fields have no universal native widget maxLength; wire must use explicit "
     "finite bound"},
    {{Field::AssistantExplainPrompt, "assistant_preferences.explainPrompt", {}, "Explain Prompt"},
     ParameterGroup::Assistant,
     R"parameter({"type":"string","maxLength":4096})parameter", "none", "dialog_draft_until_OK_then_saved",
     ParameterPermission::AssistantPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::AssistantConfiguration,
     "src/ui/ai_settings_dialog.cpp", "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "existing native UI; string fields have no universal native widget maxLength; wire must use explicit "
     "finite bound"},
    {{Field::AssistantVoice, "assistant_preferences.ttsVoice", {}, "Read Aloud Voice"},
     ParameterGroup::Assistant,
     R"parameter({"type":"string","maxLength":256,"pattern":"^(system|voice-[a-f0-9]{32})$"})parameter",
     "none", "dialog_draft_until_OK_then_saved", ParameterPermission::AssistantPreference,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/ai_settings_dialog.cpp",
     "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "installed Windows voice + OKUFLOW_HAS_TTS; missing voice retained honestly"},
    {{Field::AssistantTtsRate, "assistant_preferences.ttsRate", {}, "Read Aloud Speed"},
     ParameterGroup::Assistant,
     R"parameter({"type":"number","minimum":-1,"maximum":1})parameter", "normalized_speech_rate",
     "dialog_draft_until_OK_then_saved", ParameterPermission::AssistantPreference,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/ai_settings_dialog.cpp",
     "Settings + app/app_assistant.cpp OpenAiSettingsDialog",
     "existing native UI; string fields have no universal native widget maxLength; wire must use explicit "
     "finite bound"},
    {{Field::LectureNotes, "notes_output.lectureNotes", {}, "Write Lecture Notes File"},
     ParameterGroup::Notes, R"parameter({"type":"boolean"})parameter", "none",
     "dialog_draft_until_OK_then_saved", ParameterPermission::AssistantPreference,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/app/app_assistant.cpp",
     "AiSettingsDialog::Settings -> AssistiveFeatureManager::ApplySettings",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::NotesRoot, "notes_output.root", {}, "Notes and files"},
     ParameterGroup::Notes,
     R"parameter({"type":"string","minLength":36,"maxLength":36,"pattern":"^dir-[a-f0-9]{32}$"})parameter",
     "none", "shared_saved", ParameterPermission::OutputDestination, ParameterAccess::WritableWithPolicy,
     ParameterApproval::Explicit, "src/app/app_controls.cpp", "ChangeUserDataFolder",
     "pending trusted directory-handle integration: Documents/current/owner-approved roots only; safe "
     "labels; no model path"},
    {{Field::UiMode, "ui.mode", {}, kReceiptFallbackLabel},
     ParameterGroup::Ui, R"parameter({"type":"string","enum":["simple","advanced"]})parameter",
     "none", "shared_saved_on_explicit_Save_or_shutdown", ParameterPermission::UiPreference,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/main_window.cpp",
     "MainWindow::setSimpleMode + bootstrap lambdas",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::UiInspectorWidth, "ui.inspectorWidth", {}, "Resize Advanced settings"},
     ParameterGroup::Ui,
     R"parameter({"type":"integer","minimum":360,"maximum":1200})parameter", "logical_pixels", "shared_saved",
     ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/main_window.cpp",
     "MainWindow::setAdvancedPanelWidth",
     "preferred width bounded360..1200; effective width further limited by current window"},
    {{Field::UiLanguage, "ui.language", {}, "Language"},
     ParameterGroup::Ui,
     R"parameter({"type":"string","enum":["system","en","tr","de","fr","es","it","pt-BR","ru","uk","ar","hi","ja","ko","zh-Hans","nl","pl","cs","sv","id","vi","th","bn","fa","he","ur"]})parameter",
     "none", "shared_saved", ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/app_bootstrap.cpp",
     "applicationLanguageRequested lambda -> "
     "NormalizeLanguagePreference/ResolveLanguagePreference/LanguageManager::SetLanguage",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::UiHidden, "ui.hidden", {}, "Hide UI"},
     ParameterGroup::Ui, R"parameter({"type":"boolean"})parameter", "none", "session_only",
     ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/main_window.cpp",
     "MainWindow::setUiHidden", "present_control; effective hardware capability must be reported separately"},
    {{Field::UiSectionExpanded, "ui.sectionExpanded", {}, kReceiptFallbackLabel},
     ParameterGroup::Ui,
     R"parameter({"type":"object","properties":{"magnification":{"type":"boolean"},"readability":{"type":"boolean"},"textClarity":{"type":"boolean"},"textClarityFine":{"type":"boolean"},"stability":{"type":"boolean"},"screenFix":{"type":"boolean"},"sharpening":{"type":"boolean"},"assistant":{"type":"boolean"},"diagnostics":{"type":"boolean"},"device":{"type":"boolean"},"deviceMore":{"type":"boolean"},"recording":{"type":"boolean"},"notesFiles":{"type":"boolean"},"application":{"type":"boolean"},"aiDownloads":{"type":"boolean"},"troubleshooting":{"type":"boolean"}},"additionalProperties":false})parameter",
     "none", "shared_saved", ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/main_window.cpp", "MainWindow::setSectionStates",
     "only actual makeSection stable ids; unknown keys rejected"},
    {{Field::UiAssistiveDock, "ui.assistiveDock", {}, "Panel position"},
     ParameterGroup::Ui,
     R"parameter({"type":"string","enum":["floating","left","right"]})parameter", "none", "shared_saved",
     ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/assistive_overlay.cpp", "SetDockPosition",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::UiAssistiveGeometry, "ui.assistiveGeometry", {}, "Panel position"},
     ParameterGroup::Ui,
     R"parameter({"type":"object","properties":{"x":{"type":"integer","minimum":-32768,"maximum":32768},"y":{"type":"integer","minimum":-32768,"maximum":32768},"width":{"type":"integer","minimum":1,"maximum":8192},"height":{"type":"integer","minimum":1,"maximum":8192}},"required":["x","y","width","height"],"additionalProperties":false})parameter",
     "logical_pixels_relative_to_render_target", "shared_saved", ParameterPermission::UiPreference,
     ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/assistive_overlay.cpp",
     "AssistiveOverlay::RestoreRelativeGeometry / AssistiveFeatureManager::RestoreOverlayGeometry",
     "floating QRect relative to render target; native UpdatePlacement work-area checks; wire coordinates "
     "and size require explicit bounded validation"},
    {{Field::AnnotationColor, "annotation.color", {}, "Pen options"},
     ParameterGroup::Annotation,
     R"parameter({"type":"string","pattern":"^#[0-9a-fA-F]{6}$","maxLength":256})parameter", "none",
     "shared_saved", ParameterPermission::AnnotationPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp",
     "AnnotationOverlay::SetPreferences -> PreferencesChanged -> bootstrap save lambda",
     "UI six preset colors #ff4bd8,#fff000,#55ff55,#00e5ff,#2979ff,#ffffff; SetPreferences accepts valid "
     "QColor RGB"},
    {{Field::AnnotationWidth, "annotation.width", {}, "Annotation thickness"},
     ParameterGroup::Annotation,
     R"parameter({"type":"integer","minimum":2,"maximum":24})parameter", "logical_pixels", "shared_saved",
     ParameterPermission::AnnotationPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp",
     "AnnotationOverlay::SetPreferences -> PreferencesChanged -> bootstrap save lambda",
     "existing native control"},
    {{Field::AnnotationTextSize, "annotation.textSize", {}, "Text size"},
     ParameterGroup::Annotation,
     R"parameter({"type":"integer","minimum":12,"maximum":72})parameter", "logical_pixels", "shared_saved",
     ParameterPermission::AnnotationPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp",
     "AnnotationOverlay::SetPreferences -> PreferencesChanged -> bootstrap save lambda",
     "existing native control"},
    {{Field::AnnotationDashed, "annotation.dashed", {}, "Dashed stroke"},
     ParameterGroup::Annotation, R"parameter({"type":"boolean"})parameter", "none",
     "shared_saved", ParameterPermission::AnnotationPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp",
     "AnnotationOverlay::SetPreferences -> PreferencesChanged -> bootstrap save lambda",
     "existing native control"},
    {{Field::AnnotationShape, "annotation.shape", {}, "Shape"},
     ParameterGroup::Annotation,
     R"parameter({"type":"string","enum":["rectangle","ellipse"]})parameter", "none", "shared_saved",
     ParameterPermission::AnnotationPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp",
     "AnnotationOverlay::SetPreferences -> PreferencesChanged -> bootstrap save lambda",
     "existing native control"},
    {{Field::AnnotationCaptureOnExit, "annotation.captureOnExit", {}, "Save drawing to notes when leaving Draw"},
     ParameterGroup::Annotation, R"parameter({"type":"boolean"})parameter",
     "none", "shared_saved", ParameterPermission::PhotoEgress, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp",
     "AnnotationOverlay::SetPreferences -> PreferencesChanged -> bootstrap save lambda",
     "existing native control"},
    {{Field::AnnotationTool, "annotation.tool", {}, "Annotation tool"},
     ParameterGroup::Annotation,
     R"parameter({"type":"string","enum":["pointer","pen","line","shape","text","eraser"]})parameter", "none",
     "session_only", ParameterPermission::AnnotationEdit, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/ui/annotation_overlay.cpp", "AnnotationOverlay::SetTool",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::AnnotationEnabled, "annotation.enabled", {}, "Draw"},
     ParameterGroup::Annotation, R"parameter({"type":"boolean"})parameter", "none",
     "session_only", ParameterPermission::AnnotationEdit, ParameterAccess::WritableWithPolicy, ParameterApproval::Explicit,
     "src/ui/annotation_overlay.cpp", "MainWindow::setAnnotationMode",
     "present_control; effective hardware capability must be reported separately"},
    {{Field::UiSetupPromptDeclined, "ui.setupPromptDeclined", {}, "Setup Assistant"},
     ParameterGroup::Ui, R"parameter({"type":"boolean"})parameter", "none",
     "shared_saved_immediate", ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None,
     "src/app/setup_assistant.cpp",
     "SetupAssistantDialog::DeclinePreferenceChanged -> bootstrap persistence lambda",
     "existing native user control"},
    {{Field::UiActiveTab, "ui.activeTab", {}, kReceiptFallbackLabel},
     ParameterGroup::Ui,
     R"parameter({"type":"string","enum":["image","assistant","settings"]})parameter", "none", "session_only",
     ParameterPermission::UiPreference, ParameterAccess::WritableWithPolicy, ParameterApproval::None, "src/ui/main_window.cpp",
     "MainWindow advancedTabs_->setCurrentIndex", "existing native user control"},
};
// These fields participate in revisions or receipts but have no settings schema.
// The aggregate custom color recipe stays internal to the native transaction.
constexpr ControlFieldDescriptor kOtherFields[] = {
    {Field::Preset, "preset", {}, "Quick mode"},
    {Field::PresetList, "presetList", {}, "Quick mode"},
    {Field::Recording, "recording", {}, "Recording"},
    {Field::CustomColorRecipe, {}, "customColorRecipe", "Custom display colors"},
    {Field::VideoSelection, "video.selection", {}, kReceiptFallbackLabel},
};

constexpr auto kByField = [] {
    std::array<const ParameterDescriptor*, static_cast<std::size_t>(Field::Count)> entries{};
    for (const auto& parameter : kParameters)
        entries[static_cast<std::size_t>(parameter.field)] = &parameter;
    return entries;
}();

static_assert([] {
    std::array<unsigned, static_cast<std::size_t>(Field::Count)> counts{};
    for (const auto& parameter : kParameters) ++counts[static_cast<std::size_t>(parameter.field)];
    for (const auto& other : kOtherFields) ++counts[static_cast<std::size_t>(other.field)];
    for (auto count : counts) if (count != 1) return false;
    return true;
}(), "Each control field needs exactly one registry entry");

constexpr ProtectedControlDescriptor kProtected[] = {
    {"assistant.controlEnabled", "trusted_ui_master", false},
    {"assistant.externalMcpEnabled", "trusted_ui_master", false},
    {"assistant.internetEnabled", "privilege", false},
    {"assistant.codingEnabled", "privilege", false},
    {"assistant.workspace", "privilege_and_host_path", false},
    {"assistant.codexExecutable", "execution_identity", false},
    {"assistant.acpExecutable", "execution_identity", true},
    {"assistant.acpArguments", "execution_arguments", true},
    {"assistant.acpTools", "trusted_ui_master", true},
    {"assistant.attachCurrentView", "frame_grant", false},
    {"assistant.photosGrant", "capture_grant", false},
    {"assistant.recordingGrant", "capture_grant", false},
    {"assistant.externalLeaseBundle", "ui_lease_issuance", false},
    {"assistant.externalLease.frames", "ui_lease_issuance", false},
    {"assistant.externalLease.source", "ui_lease_issuance", false},
    {"assistant.externalLease.photos", "ui_lease_issuance", false},
    {"assistant.externalLease.recording", "ui_lease_issuance", false},
};
constexpr ControlActionDescriptor kActions[] = {
    {"camera.keystone.back", "native-ui-only", "source_exact_approval"},
    {"camera.keystone.next", "native-ui-only", "source_exact_approval"},
    {"camera.acceleration.test", "native-ui-only", "source_exact_approval"},
    {"mode.activate", "existing-tool-runtime-gated", "view_with_per_field_sensitivity"},
    {"mode.save", "native-ui-only", "mode_library_exact_approval"},
    {"mode.reset", "native-ui-only", "mode_reset_exact_approval"},
    {"capture.photo.take", "existing-tool-runtime-gated", "photos"},
    {"capture.recording.start", "existing-tool-runtime-gated", "recording"},
    {"capture.recording.stop", "existing-tool-runtime-gated", "recording_exact_session"},
    {"video.pause", "existing-tool-runtime-gated", "selected_view"},
    {"video.resume", "existing-tool-runtime-gated", "selected_view"},
    {"video.seek", "existing-tool-runtime-gated", "selected_view"},
    {"video.jump_latest_end", "existing-tool-runtime-gated", "selected_view"},
    {"video.return_to_camera", "existing-tool-runtime-gated", "selected_view"},
    {"video.save_frame", "existing-tool-runtime-gated", "photos_exact_selected_frame"},
    {"video.open", "native-ui-only", "native_file_chooser_or_drop"},
    {"annotation.snapshot", "native-ui-only", "photos"},
    {"notes.open", "native-ui-only", "trusted_UI"},
    {"output.open", "native-ui-only", "trusted_UI"},
    {"annotation.clear", "native-ui-only", "annotation_edit_and_photos"},
    {"annotation.undo", "native-ui-only", "annotation_edit"},
    {"annotation.redo", "native-ui-only", "annotation_edit"},
    {"annotation.cleanPhoto", "native-ui-only", "photos"},
    {"annotation.selection.edit", "native-ui-only", "annotation_edit"},
    {"assistant.connect", "native-ui-only", "explicit_UI_action"},
    {"assistant.send", "native-ui-only", "explicit_UI_action"},
    {"assistant.read", "native-ui-only", "explicit_UI_action"},
    {"assistant.explain", "native-ui-only", "explicit_UI_action"},
    {"assistant.readAloud", "native-ui-only", "explicit_UI_action"},
    {"assistant.stop", "native-ui-only", "explicit_UI_action"},
    {"assistant.new", "native-ui-only", "explicit_UI_action"},
    {"assistant.history.select", "native-ui-only", "explicit_UI_action"},
    {"assistant.history.rename", "native-ui-only", "explicit_UI_action"},
    {"assistant.history.export", "native-ui-only", "explicit_UI_action"},
    {"assistant.history.delete", "native-ui-only", "explicit_UI_action"},
    {"assistant.capability.test", "native-ui-only", "explicit_UI_action"},
    {"setup.download", "native-ui-only", "explicit_UI_action"},
    {"assistant.ttsPreview", "native-ui-only", "explicit_UI_action"},
    {"consent.approve", "native-ui-only", "explicit_UI_action"},
    {"consent.revoke", "native-ui-only", "explicit_UI_action"},
    {"consent.stopAndUndo", "native-ui-only", "explicit_UI_action"},
    {"assistant.controlConversation.start", "native-ui-only", "explicit_UI_action"},
    {"assistant.controlConversation.sendWithoutControl", "native-ui-only", "explicit_UI_action"},
    {"assistant.externalLease.issue", "native-ui-only", "ui_lease_issuance"},
    {"ui.help.open", "native-ui-only", "explicit_UI_action"},
    {"ui.assistive.dismiss", "native-ui-only", "explicit_UI_action"},
};
std::string Quote(std::string_view value) {
    std::string out = "\"";
    for (unsigned char ch : value) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += char(ch);
        } else if (ch == '\n')
            out += "\\n";
        else if (ch == '\r')
            out += "\\r";
        else if (ch == '\t')
            out += "\\t";
        else if (ch < 32) {
            constexpr char hex[] = "0123456789abcdef";
            out += "\\u00";
            out += hex[ch >> 4];
            out += hex[ch & 15];
        } else
            out += char(ch);
    }
    return out + '"';
}
std::string_view ActionGroup(std::string_view id) {
    if (id.starts_with("camera."))
        return "camera";
    if (id.starts_with("capture."))
        return "recording";
    if (id.starts_with("annotation."))
        return "annotation";
    if (id.starts_with("assistant."))
        return "assistant_preferences";
    if (id.starts_with("notes.") || id.starts_with("output."))
        return "notes_output";
    if (id.starts_with("mode."))
        return "image";
    return "ui";
}
std::string Properties(ParameterGroup group, bool writable) {
    std::string out = "{";
    bool first = true;
    for (const auto &field : kParameters) {
        if (field.group != group || (writable && field.access == ParameterAccess::UiOnly))
            continue;
        if (!first)
            out += ',';
        first = false;
        out += Quote(field.id) + ':' + std::string(field.schema);
    }
    return out + '}';
}
} // namespace
std::span<const ParameterDescriptor> ParameterRegistry() { return kParameters; }
const ParameterDescriptor *FindParameter(std::string_view id) {
    for (const auto &p : kParameters)
        if (p.id == id)
            return &p;
    return nullptr;
}
const ParameterDescriptor *FindParameter(Field field) {
    const auto index = static_cast<std::size_t>(field);
    return index < kByField.size() ? kByField[index] : nullptr;
}
const ControlFieldDescriptor *FindControlField(Field field) {
    if (const auto* parameter = FindParameter(field)) return parameter;
    for (const auto& other : kOtherFields)
        if (other.field == field) return &other;
    return nullptr;
}
std::string_view ReceiptLabelSource(std::string_view key) {
    if (key.empty()) return kReceiptFallbackLabel;
    for (const auto& parameter : kParameters)
        if (key == parameter.id || key == parameter.legacyName) return parameter.receiptLabel;
    for (const auto& other : kOtherFields)
        if (key == other.name()) return other.receiptLabel;
    return kReceiptFallbackLabel;
}
std::span<const ProtectedControlDescriptor> ProtectedControlRegistry() { return kProtected; }
std::span<const ControlActionDescriptor> ControlActionRegistry() { return kActions; }
std::string_view ParameterGroupName(ParameterGroup g) {
    constexpr std::array names{"image",        "view", "camera",    "recording", "assistant_preferences",
                               "notes_output", "ui",   "annotation"};
    const auto i = static_cast<std::size_t>(g);
    return i < names.size() ? names[i] : "invalid";
}
std::string_view ParameterPermissionName(ParameterPermission p) {
    constexpr std::array names{"view",
                               "source",
                               "capture-configuration",
                               "assistant-preference",
                               "provider-configuration",
                               "frame-egress",
                               "output-destination",
                               "ui-preference",
                               "annotation-preference",
                               "annotation-edit",
                               "photo-egress"};
    const auto i = static_cast<std::size_t>(p);
    return i < names.size() ? names[i] : "invalid";
}
bool ParameterGroupForTool(ToolId tool, ParameterGroup &group, bool &setter) {
    if (tool < ToolId::ImageSettingsGet || tool > ToolId::AnnotationPreferencesSet)
        return false;
    const int index = static_cast<int>(tool) - static_cast<int>(ToolId::ImageSettingsGet);
    group = static_cast<ParameterGroup>(index / 2);
    setter = (index % 2) != 0;
    return true;
}
std::string ParameterGetSchema(ParameterGroup group) {
    std::string choices = "[";
    bool first = true;
    for (const auto &p : kParameters)
        if (p.group == group) {
            if (!first)
                choices += ',';
            first = false;
            choices += Quote(p.id);
        }
    choices += ']';
    const auto projection = group == ParameterGroup::Assistant
                                ? ",\"valueKind\":{\"type\":\"string\",\"enum\":[\"all\",\"requested\","
                                  "\"saved\"],\"default\":\"all\"}"
                                : "";
    return "{\"$schema\":\"http://json-schema.org/draft-07/"
           "schema#\",\"type\":\"object\",\"additionalProperties\":false,\"properties\":{\"fields\":{"
           "\"type\":\"array\",\"minItems\":1,\"maxItems\":16,\"uniqueItems\":true,\"items\":{\"type\":"
           "\"string\",\"enum\":" +
           choices + "}}" + projection + "}}";
}
std::string ParameterSetSchema(ParameterGroup group) {
    std::size_t count = 0;
    for (const auto &p : kParameters)
        count += p.group == group && p.access != ParameterAccess::UiOnly;
    return "{\"$schema\":\"http://json-schema.org/draft-07/"
           "schema#\",\"type\":\"object\",\"additionalProperties\":false,\"minProperties\":1,"
           "\"maxProperties\":" +
           std::to_string(count) + ",\"properties\":" + Properties(group, true) + '}';
}
std::string ParameterMetadataPage(std::string_view group, std::string_view afterField, std::size_t limit,
                                  CatalogEdition edition) {
    std::vector<std::pair<std::string_view, std::string>> items;
    for (const auto &p : kParameters) {
        const auto g = ParameterGroupName(p.group);
        if (!group.empty() && group != g)
            continue;
        auto dto = "{\"id\":" + Quote(p.id) + ",\"group\":" + Quote(g) +
                   ",\"kind\":\"parameter\",\"schema\":" + std::string(p.schema) +
                   ",\"units\":" + Quote(p.units) + ",\"persistence\":" + Quote(p.persistence) +
                   ",\"permission\":" + Quote(ParameterPermissionName(p.permission)) + ",\"requiresUi\":" +
                   (p.requiresUiApproval() || p.access == ParameterAccess::UiOnly ? "true" : "false") +
                   ",\"writable\":" + (p.access == ParameterAccess::UiOnly ? "false" : "true") +
                   ",\"source\":" + Quote(p.nativeSource) + ",\"handler\":" + Quote(p.nativeHandler) +
                   ",\"availability\":" + Quote(p.availability) +
                   ",\"implementation\":\"target-integration-required\"}";
        items.emplace_back(p.id, std::move(dto));
    }
    for (const auto &p : kProtected)
        if (group.empty() || group == "assistant_preferences") {
            items.emplace_back(
                p.id, "{\"id\":" + Quote(p.id) +
                          ",\"group\":\"assistant_preferences\",\"kind\":\"protected\",\"category\":" +
                          Quote(p.category) + ",\"requiresUi\":true,\"writable\":false}");
        }
    for (const auto &action : kActions) {
        const auto g = ActionGroup(action.id);
        if (!group.empty() && group != g)
            continue;
        items.emplace_back(action.id, "{\"id\":" + Quote(action.id) + ",\"group\":" + Quote(g) +
                                          ",\"kind\":\"action\",\"status\":" + Quote(action.status) +
                                          ",\"permission\":" + Quote(action.permission) + ",\"requiresUi\":" +
                                          (action.status == "native-ui-only" ? "true" : "false") + "}");
    }
    std::sort(items.begin(), items.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    if (!group.empty() &&
        std::none_of(kParameters, kParameters + std::size(kParameters),
                     [group](const auto &p) { return ParameterGroupName(p.group) == group; }))
        return R"({"ok":false,"error":{"code":"invalid_argument","retryable":false}})";
    if (limit < 1 || limit > 16)
        return R"({"ok":false,"error":{"code":"invalid_argument","retryable":false}})";
    std::size_t offset = 0;
    if (!afterField.empty()) {
        const auto found = std::find_if(items.begin(), items.end(),
                                        [afterField](const auto &p) { return p.first == afterField; });
        if (found == items.end())
            return R"({"ok":false,"error":{"code":"invalid_argument","retryable":false}})";
        offset = static_cast<std::size_t>(found - items.begin()) + 1;
    }
    const auto end = std::min(offset + limit, items.size());
    std::string out = "{\"ok\":true,\"items\":[";
    for (auto i = offset; i < end; ++i) {
        if (i != offset)
            out += ',';
        out += items[i].second;
    }
    out += "],\"catalogEdition\":" + Quote(CatalogEditionName(edition)) +
           ",\"hasMore\":" + std::string(end < items.size() ? "true" : "false");
    if (end > offset && end < items.size())
        out += ",\"afterField\":" + Quote(items[end - 1].first);
    return out + '}';
}
} // namespace okuflow::agent
