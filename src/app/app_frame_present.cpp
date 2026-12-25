#ifdef _WIN32

#include "app_pipeline_internal.hpp"

namespace okuflow {

using namespace pipeline_internal;

namespace {
QString PortableName(const processing::PortablePipeline::Result& frame) {
    if (!frame.success) return {};
    switch (frame.backend) {
    case ComputeBackend::DirectX: return QStringLiteral("DirectCompute");
    case ComputeBackend::Vulkan: return QStringLiteral("Vulkan");
    default: return QStringLiteral("CPU");
    }
}
} // namespace

// Judges the pipeline that produced the current camera scene. An unavailable
// measurement never blocks reading.
bool OkuFlowApp::CameraFocusAcceptable() const {
    if (!autoTextClarityEnabled_) return true;
    if (usingCudaLastFrame_) return !cudaSurface_ || cudaSurface_->IsFocusAcceptable(focusThreshold_);
    return !focusDetectionEnabled_ || !cpuSceneReady_ || portableCameraName_.isEmpty() ||
        portableFocusScore_ < 0.0f || portableFocusScore_ >= focusThreshold_;
}

void OkuFlowApp::RefreshAsyncSuperRes() {
    if (MediaViewSelected() || !cameraActive_ || !usingCudaLastFrame_ || !cudaSceneReady_ || !cudaSurface_ ||
        !presenter_ || !presenter_->IsInitialized() || !cudaSurface_->HasSuperResWork() ||
        pipelineOrchestrator_->IsViewportInteractionActive()) return;
    FenceSyncParams sync{};
    if (pipelineOrchestrator_->FenceInteropEnabled()) {
        sync.enable = true;
        sync.waitValue = presenter_->LastGraphicsSignal();
        sync.signalValue = presenter_->ReserveExternalSignal();
        if (!sync.signalValue) { HandlePresenterFault(); return; }
    } else {
        // A missing semaphore requires both APIs to be idle before a shared
        // write. Poll once; never wait for graphics or inference on this clock.
        auto* fence = presenter_->GetFence();
        if (!fence || fence->GetCompletedValue() < presenter_->LastGraphicsSignal()) return;
    }
    const auto result = cudaSurface_->RefreshSuperRes(sync);
    if (result == SuperResRefreshResult::Failed) {
        HandlePresenterFault(); // uncertain shared work retains its reservation
        return;
    }
    if (sync.enable) {
        const bool accepted = result == SuperResRefreshResult::NoWork
            ? presenter_->CancelExternalSignal(sync.signalValue)
            : presenter_->CommitExternalSignal(sync.signalValue);
        if (!accepted) { HandlePresenterFault(); return; }
    }
    if (result == SuperResRefreshResult::Published) {
        ++annotationSceneRevision_;
        asyncSuperResPresentPending_ = !sync.enable;
        pipelineOrchestrator_->MarkSceneDirty();
    }
}

void OkuFlowApp::PresentPendingScene() {
    portableCamera_.Drain();
    portableMedia_.Drain();
    RefreshZoomRange();
    if (MediaViewSelected()) {
        if (presenter_ && !HandlePresenterFault()) PresentMediaView();
        return;
    }
    RefreshAsyncSuperRes();
    if (!presenter_ || HandlePresenterFault() || !cameraActive_ ||
        (!pipelineOrchestrator_->IsViewportDirty() &&
         !presenter_->NeedsScenePresent())) {
        return;
    }
    if (usingCudaLastFrame_ && cudaSceneReady_) {
        PresentLatestCudaScene(false, nullptr);
    } else if (!usingCudaLastFrame_ && cpuSceneReady_) {
        PresentFitted(
            cpuSceneBuffer_.data(), cpuSceneWidth_, cpuSceneHeight_,
            pipelineOrchestrator_->ViewportFitMode() ==
                settings::ViewportFitModeSetting::Fill,
            zoomCenterX_, zoomCenterY_, nullptr);
    }
}

bool OkuFlowApp::RunFrameTick(double elapsedSeconds) {
    UpdatePhoneLightUi();
    PollSelectedVideoSave();
    if (HandlePresenterFault()) return false;
    // A completed capture is independent of another camera arrival or present.
    // Poll on idle ticks too, before any camera/readiness early return.
    DrainCompletedGpuReadbacks();
    if (!MediaViewSelected()) {
        mediaPresentedScenePixels_.reset();
        mediaPresentedAnalysisPixels_.reset();
        mediaViewportAdmission_.displayed.reset();
    }
    if (MediaViewSelected() || (!LiveRecapActive() &&
        (recordingManager_ && !recordingManager_->CurrentSessionInfo() && mediaHoldReadbackId_ == 0))
        )
        presentedOriginalCache_.Reset();
    // Camera loss / reconnect state machine. ConsumeDeviceLost() is polled
    // here in addition to the capture error callback so the reconnect starts
    // no matter which side notices the loss first.
    if (mediaCapture_.ConsumeDeviceLost()) {
        BeginCameraReconnect();
    }
    if (pipelineOrchestrator_->IsCameraReconnectPending()) {
        DriveCameraReconnect();
    }

    if (currentCaptureAccelerated_ &&
        mediaCapture_.ConsumeAccelerationValidated()) {
        auto& persistent = settingsController_->MutableSettings();
        persistent.cameraAccelerationAttempt.clear();
        settings::CameraAccelerationSetting& acceleration =
            persistent.cameraAcceleration[currentCameraAccelerationKey_];
        acceleration.automaticFallback = false;
        acceleration.reason =
            QStringLiteral("GPU-accelerated camera capture passed startup validation.");
        acceleration.decidedOn =
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        SavePersistentSettings();
        UpdateCameraAccelerationUi();
        qInfo() << "Camera acceleration validated for"
                << currentCameraAccelerationKey_;
    }

    if (ApplyInputForces(elapsedSeconds)) {
        pipelineOrchestrator_->MarkViewportDirty();
    }
    if (!cameraActive_ || !cameraIngress_) {
        return false;
    }
    MediaFrame frame;
    {
        std::scoped_lock lock(cameraIngress_->mutex);
        cameraIngress_->retainBurst = recordingManager_ && recordingManager_->IsActive();
        if (deferredGpuCameraFrame_) {
            frame = std::move(*deferredGpuCameraFrame_);
            deferredGpuCameraFrame_.reset();
        } else if (!cameraIngress_->frames.empty()) {
            frame = std::move(cameraIngress_->frames.front());
            cameraIngress_->frames.pop_front();
        }
    }
    const auto scheduleNextCameraFrame = qScopeGuard([this]() {
        bool hasPendingFrame = false;
        {
            if (!cameraIngress_) return;
            std::scoped_lock lock(cameraIngress_->mutex);
            hasPendingFrame =
                !deferredGpuCameraFrame_ &&
                !cameraIngress_->frames.empty();
        }
        if (hasPendingFrame && pipelineOrchestrator_) {
            pipelineOrchestrator_->NotifyCameraFrameAvailable();
        }
    });

    if ((frame.data.empty() && !frame.IsGpuResident()) ||
        frame.width == 0 || frame.height == 0) {
        return false;
    }

    const auto retainReadbackFrame = [&]() {
        deferredGpuCameraFrame_ = std::move(frame);
        pipelineOrchestrator_->NotifyCameraFrameAvailable(1);
    };
    // Finish the single retained copy before trying another direct GPU route.
    // This also applies when a photo was canceled while its copy was pending.
    if (mediaCapture_.HasPendingGpuReadback()) {
        const auto result = mediaCapture_.ReadbackGpuFrame(frame);
        if (result == GpuFrameReadbackResult::Pending) retainReadbackFrame();
        if (result != GpuFrameReadbackResult::Ready) return false;
    }

    currentCameraCaptureClock100ns_ = frame.captureClock100ns;
    currentCameraFrameSequence_ = frame.sequenceNumber;
    ObserveLiveRecapSource(frame);
    CapturedFrame originalFrame;
    bool recordingActive = recordingManager_ && recordingManager_->IsActive();
    bool cpuOriginalRequired = photoCapturePending_ || (LiveRecapActive() && !pipelineOrchestrator_->FenceInteropEnabled());
    if (cpuOriginalRequired && frame.data.empty() && frame.IsGpuResident()) {
        const auto result = mediaCapture_.ReadbackGpuFrame(frame);
        if (result == GpuFrameReadbackResult::Pending) {
            retainReadbackFrame();
            return false;
        }
        if (result == GpuFrameReadbackResult::Failed && photoCapturePending_) {
            if (controlTarget_) controlTarget_->PhotoState(photoOperationId_,agent::OperationState::Failed);
            ShowStatusMessage(
                QStringLiteral(
                    "Photo not saved: the original camera frame could not be read back."),
                8000);
            photoCapturePending_ = false;
            cpuOriginalRequired = false;
            return false;
        }
    }
    if (cpuOriginalRequired) {
        if (!PrepareOriginalFrame(frame, originalFrame) && recordingActive) {
            if (const auto session = recordingManager_->CurrentSessionInfo()) OnVideoRecordingStopping(*session);
            recordingManager_->Stop(QStringLiteral(
                "Recording stopped: the original camera frame could not be converted."));
            recordingActive = false;
        }
    } else if (recordingActive || LiveRecapActive()) {
        PopulateOriginalFrameMetadata(frame, originalFrame);
    }

    // With no Original/photo consumer, a hidden camera frame needs no pixel
    // processing. Ingress and device-loss handling continue independently.
    if (MediaViewSelected() && !recordingActive && !LiveRecapActive() && !photoCapturePending_) return true;

    // GPU fast path: NV12/YUY2 frames go straight to CUDA (conversion and
    // rotation on the GPU), skipping the per-pixel CPU work below. The CPU
    // path remains for the debug view, other subtypes, GPU-unavailable
    // passthrough, and any frame the raw path rejects.
    if (!debugViewEnabled_) {
        CaptureGpuPending gpuCompletionPending = CaptureGpuPending::None;
        if (TryProcessRawFrameWithCuda(
                frame, &originalFrame, &gpuCompletionPending)) {
            if (deferredGpuWaitTimer_.isValid())
                startupRetryMaxMs_ = std::max(startupRetryMaxMs_, deferredGpuWaitTimer_.elapsed());
            deferredGpuSequence_.reset();
            deferredGpuWaitTimer_.invalidate();
            return true;
        }
        if (HandlePresenterFault()) return false;
        if (cudaSubmissionBusy_) {
            // Drop this camera arrival rather than retrying or converting it;
            // the independent viewport callback presents the cached scene.
            if (recordingManager_) recordingManager_->NotifyCaptureGpuUploadBusy();
            return false;
        }
        if (gpuCompletionPending != CaptureGpuPending::None) {
            if (!deferredGpuSequence_ ||
                *deferredGpuSequence_ != frame.sequenceNumber) {
                deferredGpuSequence_ = frame.sequenceNumber;
                deferredGpuWaitTimer_.restart();
            }
            // A healthy conversion normally completes on the first retry.
            // Keep the wait bounded so a wedged driver can still fall back to
            // a safe copy for this frame instead of freezing preview.
            constexpr qint64 kGpuCompletionRetryBudgetMs = 25;
            startupRetryMaxMs_ = std::max(startupRetryMaxMs_, deferredGpuWaitTimer_.elapsed());
            if (gpuCompletionPending == CaptureGpuPending::CudaCopy ||
                gpuCompletionPending == CaptureGpuPending::Readback ||
                deferredGpuWaitTimer_.elapsed() <
                kGpuCompletionRetryBudgetMs) {
                {
                    deferredGpuCameraFrame_ = std::move(frame);
                }
                pipelineOrchestrator_->NotifyCameraFrameAvailable(1);
                return false;
            }

            if (recordingManager_) {
                recordingManager_->NotifyCaptureSafeCopyFallback();
            }
            ++startupRetryExpired_;
            if (captureHandoffPolicy_.RecordDeadline(gpuCompletionPending)) {
                // Do not clear the producer query or its allocations here.
                // Safe-copy and eventual teardown keep their real GPU waits.
                captureZeroCopyAvailable_ = false;
                currentCaptureZeroCopyActive_ = false;
                captureZeroCopyFailureReason_ = QStringLiteral(
                    "GPU camera capture is active with the safe copy fallback.");
                if (!currentCameraAccelerationKey_.isEmpty()) {
                    auto& acceleration = settingsController_->MutableSettings()
                        .cameraAcceleration[currentCameraAccelerationKey_];
                    acceleration.lastRung = QStringLiteral("acceleratedCopy");
                    acceleration.reason = captureZeroCopyFailureReason_;
                    acceleration.decidedOn = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
                    SavePersistentSettings();
                    captureZeroCopyStatusPersisted_ = true;
                }
                qWarning() << "Direct camera handoff disabled for this session after three consecutive D3D11 deadlines";
                UpdateCameraAccelerationUi();
            }
            deferredGpuSequence_.reset();
            deferredGpuWaitTimer_.invalidate();
        }
    }

    QElapsedTimer cpuPreparationTimer;
    cpuPreparationTimer.start();
    if (frame.data.empty() && frame.IsGpuResident()) {
        const auto result = mediaCapture_.ReadbackGpuFrame(frame);
        if (result == GpuFrameReadbackResult::Pending) retainReadbackFrame();
        if (result != GpuFrameReadbackResult::Ready) return false;
    }
    if ((recordingActive || LiveRecapActive()) && !originalFrame.HasCpuPixels() &&
        !PrepareOriginalFrame(frame, originalFrame)) {
        if(recordingActive) {
        if (const auto session = recordingManager_->CurrentSessionInfo()) OnVideoRecordingStopping(*session);
        recordingManager_->Stop(QStringLiteral(
            "Recording stopped: the original camera frame could not be converted."));
        }
        recordingActive = false;
    }
    if (recordingActive || LiveRecapActive()) AdmitOriginalFrame(originalFrame, false);
    if (MediaViewSelected()) return true;
    if (!cpuPipeline_.ConvertFrameToBgra(frame.data,
                                         frame.subtype,
                                         frame.width,
                                         frame.height,
                                         frame.stride,
                                         frame.dataSize,
                                         frame.yuvColor)) {
        return true;
    }

    UINT width = frame.width;
    UINT height = frame.height;
    cpuPipeline_.RotateRawBuffer(rotationQuarterTurns_, width, height);
    pipelineOrchestrator_->RecordStageSample(
        FrameTimingStage::CpuPreparation,
        static_cast<float>(cpuPreparationTimer.nsecsElapsed()) * 1e-6f);
    BuildCompositeAndPresent(width, height, &originalFrame);
    if (cudaSubmissionBusy_) {
        if (recordingManager_) recordingManager_->NotifyCaptureGpuUploadBusy();
        return false;
    }
    if (photoCapturePending_ && !usingCudaLastFrame_ && debugViewEnabled_) {
        CapturePendingPhoto(originalFrame);
    }
    return true;
}
void OkuFlowApp::BuildCompositeAndPresent(UINT width,
                                           UINT height,
                                           CapturedFrame* originalFrame) {
    cudaSubmissionBusy_ = false;
    if (!debugViewEnabled_ && ProcessFrameWithCuda(width, height)) {
        processedFrameWidth_ = width;
        processedFrameHeight_ = height;
        usingCudaLastFrame_ = true;
        // Original admission already happened on the camera producer path.
        // Periodic assistive grabs use the asynchronous viewport readback ring.
        pendingSceneCaptureClock100ns_ = currentCameraCaptureClock100ns_;
        ++startupProcessedScenes_;
        RetainOriginalForPresentation(presentedOriginalCache_, originalFrame,
            LiveOriginalRetentionId(),
            cameraSessionId_, CameraOriginalRotationQuarterTurns(), cudaSceneViewRecipe_);
        PresentLatestCudaScene(true, originalFrame);
        return;
    }

    if (cudaSubmissionBusy_) {
        return;
    }
    processedFrameWidth_ = width;
    processedFrameHeight_ = height;
    usingCudaLastFrame_ = false;

    if (!debugViewEnabled_) {
        const auto& raw = cpuPipeline_.StageRaw();
        if (raw.empty()) return;
        auto settings = BuildProcessingSettings(width, height, width, height, currentCameraFrameSequence_);
        const processing::PortablePipeline::Key key{cameraSessionId_, currentCameraFrameSequence_,
            processing::AppearanceSignature(settings), width, height, rotationQuarterTurns_};
        // Move the original only after recording admission. A queued frame can
        // be replaced, so a photo remains pending until its exact scene presents.
        auto original = std::make_shared<CapturedFrame>();
        if (originalFrame) *original = std::move(*originalFrame);
        portableCamera_.Submit(key, settings, raw,
            [this, original, clock = currentCameraCaptureClock100ns_, photo = photoOperationId_,
             applied = UltraClearTextRequest(), recipe = SceneViewRecipe(settings)]
            (processing::PortablePipeline::Result&& result) {
                const auto& stamp = result.key;
                if (!cameraActive_ || MediaViewSelected() || debugViewEnabled_ || usingCudaLastFrame_ ||
                    stamp.epoch != cameraSessionId_ || stamp.rotation != rotationQuarterTurns_ ||
                    stamp.width != processedFrameWidth_ || stamp.height != processedFrameHeight_ ||
                    result.pixels.empty() || !presenter_ || HandlePresenterFault()) return;
                const auto current = BuildProcessingSettings(stamp.width, stamp.height,
                    stamp.width, stamp.height, stamp.sequence);
                // Rapid adjustment supersedes every in-flight recipe. Show each
                // finished scene under the recipe it was built with; its older
                // provenance revokes recognized text and cannot confirm a control.
                cpuSceneSuperseded_ = stamp.appearance != processing::AppearanceSignature(current);
                cpuSceneViewRecipe_ = recipe;
                if (!result.success) {
                    // Failed effects show the image after geometry only.
                    cpuSceneViewRecipe_ = {};
                    cpuSceneViewRecipe_.canReproduceCleanView = !applied.keystone && !applied.stabilization;
                }
                const auto name = PortableName(result);
                const bool backendChanged = name != portableCameraName_;
                portableCameraName_ = name;
                portableFocusScore_ = result.focusScore;
                cpuSceneBuffer_ = std::move(result.pixels);
                cameraAnalysisPixels_ = std::move(result.analysis);
                cpuSceneWidth_ = stamp.width;
                cpuSceneHeight_ = stamp.height;
                cpuSceneReady_ = true;
                ++annotationSceneRevision_;
                uctProvenance_.OnPortableSceneProcessed(applied, stamp.width,
                    stamp.height, stamp.sequence, result.composite, result.held || !result.success);
                if (controlTarget_ && !cpuSceneSuperseded_) controlTarget_->FrameProcessed();
                if (backendChanged) UpdateProcessingStatusLabel();
                pendingSceneCaptureClock100ns_ = clock;
                ++startupProcessedScenes_;
                RetainOriginalForPresentation(presentedOriginalCache_, original.get(),
                    LiveOriginalRetentionId(), cameraSessionId_, CameraOriginalRotationQuarterTurns(),
                    cpuSceneViewRecipe_);
                PresentFitted(cpuSceneBuffer_.data(), stamp.width, stamp.height,
                    pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fill,
                    zoomCenterX_, zoomCenterY_, original.get());
                if (photoCapturePending_ && photo == photoOperationId_ && original->HasCpuPixels() &&
                    lastAnnotationPresentation_ && lastAnnotationPresentation_->frameSeq == stamp.sequence &&
                    !result.held && !cpuSceneSuperseded_)
                    CapturePendingPhoto(*original);
            });
        return;
    }
    portableCamera_.Reset();
    portableCameraName_.clear();
    portableFocusScore_ = -1.0f;
    cameraAnalysisPixels_.clear();
    cpuSceneViewRecipe_ = {};
    cpuSceneSuperseded_ = false;

    // Legacy CPU composite, kept as a diagnostic for the debug view only.
    presentedOriginalCache_.Reset(); // diagnostic panels have no single clean-source view
    processing::CpuPipelineConfig config{};
    config.enableBlackWhite = blackWhiteEnabled_;
    config.blackWhiteThreshold = blackWhiteThreshold_;
    // Viewport geometry owns zoom. Keeping it out of the stateful CPU stage
    // lets the cached result be re-presented smoothly without advancing
    // temporal effects or applying magnification twice.
    config.enableZoom = false;
    config.zoomAmount = 1.0f;
    config.zoomCenterX = zoomCenterX_;
    config.zoomCenterY = zoomCenterY_;
    config.enableBlur = blurEnabled_;
    config.blurRadius = std::max(0, blurRadius_);
    config.blurSigma = blurSigma_;
    config.enableTemporalSmooth = temporalSmoothEnabled_;
    config.temporalSmoothAlpha = temporalSmoothAlpha_;

    const processing::CpuPipelineOutput output =
        cpuPipeline_.BuildStages(width, height, config, debugViewEnabled_);

    if (!output.data || output.width == 0 || output.height == 0) {
        UpdateProcessingStatusLabel();
        return;
    }
    cpuSceneBuffer_.assign(
        output.data,
        output.data + static_cast<std::size_t>(output.width) *
                          output.height * 4);
    cpuSceneWidth_ = output.width;
    cpuSceneHeight_ = output.height;
    cpuSceneReady_ = true;
    ++annotationSceneRevision_;
    uctProvenance_.OnCpuSceneProcessed(cameraSessionId_, rotationQuarterTurns_, output.width,
                                       output.height, currentCameraFrameSequence_,
                                       config.enableTemporalSmooth);
    if (controlTarget_) controlTarget_->FrameProcessed();
    pendingSceneCaptureClock100ns_ = currentCameraCaptureClock100ns_;
    ++startupProcessedScenes_;

    const bool cropToFill =
        pipelineOrchestrator_->ViewportFitMode() ==
        settings::ViewportFitModeSetting::Fill;
    const float centerX = cropToFill ? zoomCenterX_ : 0.5f;
    const float centerY = cropToFill ? zoomCenterY_ : 0.5f;
    PresentFitted(cpuSceneBuffer_.data(),
                  cpuSceneWidth_,
                  cpuSceneHeight_,
                  cropToFill,
                  centerX,
                  centerY,
                  originalFrame);
}

void OkuFlowApp::ExpireAnnotationReadback() {
    if (pendingAnnotationReadbackId_ != 0 &&
        ((pendingAnnotationReadbackTimer_.isValid() && pendingAnnotationReadbackTimer_.elapsed() > 1000) ||
         (presenter_ && !presenter_->HasReadbackRequest(pendingAnnotationReadbackId_)))) {
        pendingAnnotationReadbackId_ = 0;
        pendingAnnotationReadbackTimer_.invalidate();
        // This intent belongs to the copied frame. A fresh frame cannot
        // replace an expired readback, even if it has the same dimensions.
        activeAnnotationCapture_.reset();
        ShowStatusMessage(QStringLiteral("Annotated view not saved: the viewport was unavailable."));
    }
}

bool OkuFlowApp::PresentSelectedMediaPixels(const uint8_t* data, UINT width, UINT height,
                                           UINT stride, std::uint64_t sourceEpoch,
                                           std::uint64_t frameSeq,
                                           const VideoPlaybackFrame* /*neighbor*/,
                                           std::int64_t pts100ns,
                                           bool continuousPlayback,
                                           uct::ImmutableCorroborationPolicy /*corroborationPolicy*/) {
    if (!data || !MediaFrameLayoutFits(width, height, stride) || !presenter_ ||
        !uiState_->renderWidget_ || !uiState_->renderWidget_->isPresenterReady()) return false;
    if (HandlePresenterFault()) return false;
    const int turns = ((rotationQuarterTurns_ % 4) + 4) % 4;
    const int colorTransform = displayColorScheme_.id == QStringLiteral("normal") ? 0 :
        displayColorScheme_.id == QStringLiteral("inverted") ? 1 : 2;
    const unsigned sceneWidth = (turns & 1) ? height : width;
    const unsigned sceneHeight = (turns & 1) ? width : height;
    auto settings = BuildProcessingSettings(sceneWidth, sceneHeight, sceneWidth, sceneHeight, frameSeq);
    // A selected sample must not inherit motion or held pixels from another
    // seek, page, or live acquisition. The view owns rotation and magnification.
    settings.enableBumpHold = settings.enableStabilization = false;
    settings.enableTemporalSmoothing = settings.enableTextHysteresis = false;
    std::array<std::uint64_t, 12> recipe{
        sourceEpoch, frameSeq, width, height, stride, static_cast<std::uint64_t>(turns),
        processing::AppearanceSignature(settings), std::bit_cast<std::uint32_t>(contrast_),
        std::bit_cast<std::uint32_t>(brightness_), static_cast<std::uint64_t>(blackWhiteEnabled_),
        std::bit_cast<std::uint32_t>(blackWhiteThreshold_), static_cast<std::uint64_t>(colorTransform)};
    const bool changed = !mediaSceneCacheValid_ || !mediaScenePixels_ || recipe != mediaSceneRecipe_;
    const processing::PortablePipeline::Key key{sourceEpoch, frameSeq, recipe[6], sceneWidth, sceneHeight, turns};
    const bool displayedAgain = mediaViewportAdmission_.displayed &&
        mediaViewportAdmission_.displayed->recipe == recipe && mediaPresentedScenePixels_;
    const bool needsWorker = changed && !displayedAgain && !mediaHoldBakedScene_ &&
        !LeavesPixelsUnchanged(settings);
    const auto obsolete = [&](processing::PortablePipeline::Key other) {
        other.appearance = key.appearance;
        return !needsWorker || other != key;
    };
    if ((portableMediaPending_ && obsolete(*portableMediaPending_)) ||
        (portableMediaReady_ && obsolete(portableMediaReady_->key))) {
        // Another source, or a view that needs no worker, releases the decoder
        // admission. An older recipe of this same frame may still finish, so
        // continuous adjustment cannot starve the view.
        portableMedia_.Reset();
        portableMediaPending_.reset();
        portableMediaReady_.reset();
    }
    const auto showBackend = [this](const QString& name) {
        if (portableMediaName_ == name) return;
        portableMediaName_ = name;
        UpdateProcessingStatusLabel();
    };
    bool superseded = false; // showing an older recipe than the current request
    const std::uint64_t neighborId = 0; // standalone held-frame analysis
    const uct::ImmutableCorroborationPolicy corroborationPolicy{};
    const bool wasContinuousPlayback = mediaUctContinuousPlayback_;
    std::optional<UctImmutableScene> pausedScene;
    ViewTransform transform;
    MediaViewportAdmission::Stamp viewportStamp;
    bool needsPresentation = true;
    try {
        if (changed) {
            // A deferred decoder-ahead candidate must not change the owned
            // source lease of the actual displayed frame selected by Save.
            uct::SharedPixels prepared;
            uct::SharedPixels analysis;
            if (displayedAgain) {
                prepared = mediaPresentedScenePixels_;
                analysis = mediaPresentedAnalysisPixels_;
            } else if (portableMediaReady_) {
                superseded = portableMediaReady_->key != key;
                recipe = portableMediaReadyRecipe_;
                auto pixels = std::make_shared<uct::PixelBuffer>();
                pixels->width = sceneWidth;
                pixels->height = sceneHeight;
                pixels->strideBytes = sceneWidth * 4;
                showBackend(PortableName(*portableMediaReady_));
                if (!portableMediaReady_->analysis.empty()) {
                    auto neutral = std::make_shared<uct::PixelBuffer>();
                    neutral->width = sceneWidth;
                    neutral->height = sceneHeight;
                    neutral->strideBytes = sceneWidth * 4;
                    neutral->bytes = std::move(portableMediaReady_->analysis);
                    analysis = std::move(neutral);
                }
                pixels->bytes = std::move(portableMediaReady_->pixels);
                portableMediaReady_.reset();
                if (!pixels->IsValid()) return false;
                prepared = std::move(pixels);
            } else {
                if (portableMediaPending_) return false;
                auto raw = PrepareMediaScene(data, width, height, stride, turns, false,
                                             0, 0, displayColorLut_, 1.0f, 0.0f);
                if (!raw) return false;
                if (!needsWorker) {
                    // The worker reports CPU for an image without effects too.
                    if (!mediaHoldBakedScene_) showBackend(QStringLiteral("CPU"));
                    prepared = std::move(raw);
                } else {
                    portableMedia_.Submit(key, settings, std::move(raw->bytes),
                        [this, recipe](processing::PortablePipeline::Result&& result) {
                            if (portableMediaPending_ != result.key) return;
                            portableMediaPending_.reset();
                            if (MediaViewSelected() && mediaDocumentEpoch_ == result.key.epoch) {
                                portableMediaReady_ = std::move(result);
                                portableMediaReadyRecipe_ = recipe;
                            }
                        });
                    portableMediaPending_ = key;
                    // The scene clock drains results. Without this, playback
                    // with no active camera waits for its 10 Hz idle tick.
                    pipelineOrchestrator_->UpdateTimerPolicy();
                    return false;
                }
            }
            if (!prepared) return false;
            if (!mediaSceneCacheValid_ || !std::equal(recipe.begin()+6, recipe.end(), mediaSceneRecipe_.begin()+6))
                ++mediaSceneAppearanceRevision_;
            mediaScenePixels_ = std::move(prepared);
            mediaAnalysisPixels_ = analysis ? std::move(analysis) : mediaScenePixels_;
            mediaSceneWidth_ = mediaScenePixels_->width;
            mediaSceneHeight_ = mediaScenePixels_->height;
            mediaSceneRecipe_ = recipe;
            mediaSceneCacheValid_ = true;
            ++annotationSceneRevision_;
            if (controlTarget_) controlTarget_->FrameProcessed();
        }
        transform = ComputeViewTransform(mediaSceneWidth_, mediaSceneHeight_,
            presenter_->ViewportWidth(), presenter_->ViewportHeight(),
            zoomEnabled_ ? zoomAmount_ : 1.0f, zoomCenterX_, zoomCenterY_,
            pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fit
                ? ViewportFitMode::kFit : ViewportFitMode::kFill);
        if (!transform.valid) return false;
        const bool drawMarker = focusMarkerEnabled_ &&
            pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fill;
        viewportStamp = {recipe, transform, presenter_->ViewportWidth(), presenter_->ViewportHeight(),
            drawMarker, drawMarker ? zoomCenterX_ : 0.0f, drawMarker ? zoomCenterY_ : 0.0f};
        needsPresentation = superseded || mediaViewportAdmission_.NeedsPresentation(viewportStamp,
            pipelineOrchestrator_->IsViewportDirty(), presenter_->NeedsScenePresent()) ||
            !lastAnnotationPresentation_ || presentationBuffer_.empty() ||
            presentationWidth_ != viewportStamp.width || presentationHeight_ != viewportStamp.height;
        if (ultraClearText_ && !superseded && !continuousPlayback && !mediaHoldBakedScene_) {
            if (changed || wasContinuousPlayback || ultraClearText_->HasAdvancingMediaScene() ||
                !ultraClearText_->HasImmutableScene() ||
                corroborationPolicy != mediaUctCorroborationPolicy_ ||
                neighborId != mediaUctNeighborSeq_) {
                UctImmutableScene scene;
                scene.admission = uct::ImmutableAdmission::Standalone;
                scene.geometry.settings.sourceEpoch = sourceEpoch;
                scene.geometry.settings.rotationQuarterTurns = turns;
                scene.geometry.settings.colorScheme = mediaSceneAppearanceRevision_;
                scene.geometry.sceneWidth = mediaSceneWidth_;
                scene.geometry.sceneHeight = mediaSceneHeight_;
                scene.sourceAuthority = sourceEpoch;
                scene.selected = {mediaAnalysisPixels_, frameSeq, pts100ns / 10'000};
                scene.corroborationPolicy = corroborationPolicy;
                scene.transform = transform;
                scene.viewportWidth = presenter_->ViewportWidth();
                scene.viewportHeight = presenter_->ViewportHeight();
                scene.strokeWeight = strokeWeight_;
                pausedScene = std::move(scene);
            }
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    const auto advancingReceipt = [&] {
        if (!ultraClearText_) return;
        ApplyUltraClearTextDisplayColors(colorTransform, settings.displayColorLutGeneration);
        ultraClearText_->SetMediaOverlaySuppressed(false);
        UctAdvancingMediaScene scene;
        scene.geometry.settings.sourceEpoch = sourceEpoch;
        scene.geometry.settings.rotationQuarterTurns = turns;
        scene.geometry.settings.colorScheme = mediaSceneAppearanceRevision_;
        scene.geometry.sceneWidth = mediaSceneWidth_;
        scene.geometry.sceneHeight = mediaSceneHeight_;
        scene.sourceAuthority = sourceEpoch;
        scene.current = {mediaAnalysisPixels_, frameSeq, pts100ns / 10'000};
        scene.transform = transform;
        scene.viewportWidth = viewportStamp.width;
        scene.viewportHeight = viewportStamp.height;
        scene.strokeWeight = strokeWeight_;
        ultraClearText_->OnAdvancingMediaPresented(std::move(scene));
    };
    const auto pausedReceipt = [&] {
        if (!ultraClearText_) return;
        ApplyUltraClearTextDisplayColors(mediaHoldBakedScene_ ? 0 : colorTransform, settings.displayColorLutGeneration);
        if(mediaHoldBakedScene_){ultraClearText_->SetMediaOverlaySuppressed(true);return;}
        ultraClearText_->SetMediaOverlaySuppressed(false);
        if (pausedScene) {
            ultraClearText_->SetImmutableScene(std::move(*pausedScene));
            mediaUctNeighborSeq_ = neighborId;
            mediaUctCorroborationPolicy_ = corroborationPolicy;
        } else if (needsPresentation) {
            ultraClearText_->UpdateImmutableView(transform, viewportStamp.width, viewportStamp.height, strokeWeight_);
        }
    };
    if (!needsPresentation) {
        // This exact frame/recipe/view still has its successful native receipt
        // and retained viewport. Polling and explicit Save may reuse it without
        // clearing, resampling or uploading the same pixels again.
        if (continuousPlayback && (!wasContinuousPlayback || (ultraClearText_ &&
            ultraClearText_->AdvancingMediaRetryRequested(sourceEpoch, frameSeq, pts100ns / 10'000)))) advancingReceipt();
        else if (!continuousPlayback) pausedReceipt();
        mediaUctContinuousPlayback_ = continuousPlayback;
        return true;
    }
    lastAnnotationPresentation_.reset();
    PresentFitted(mediaScenePixels_->bytes.data(), mediaSceneWidth_, mediaSceneHeight_,
        pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fill,
        zoomCenterX_, zoomCenterY_, nullptr, true);
    const bool presented = lastAnnotationPresentation_.has_value() && !presenter_->IsFaulted() &&
        !presenter_->NeedsScenePresent();
    if (presented) {
        mediaViewportAdmission_.Presented(viewportStamp);
        mediaPresentedScenePixels_ = mediaScenePixels_;
        mediaPresentedAnalysisPixels_ = mediaAnalysisPixels_;
        mediaPresentedWithCuda_ = mediaSuperResPresented_ = false;
        if (superseded) {
            // Keep the view moving, but grant this older recipe no recognized
            // text or control receipt. The next tick asks for the current one.
            if (ultraClearText_) ultraClearText_->SetMediaOverlaySuppressed(true);
            mediaUctContinuousPlayback_ = false;
            pipelineOrchestrator_->MarkSceneDirty();
            return true;
        }
        if (controlTarget_) {
            auto observation = controlTarget_->PresentedMediaFrame(transform,
                QSize(mediaSceneWidth_, mediaSceneHeight_), QSize(viewportStamp.width, viewportStamp.height),
                frameSeq, SelectedMediaDocumentPts100ns(pts100ns));
            observation.diagnostics["media"] = QJsonObject{
                {"sourceEpoch", qint64(sourceEpoch)}, {"frameSequence", qint64(frameSeq)},
                {"backend", "cpu-output"}};
            controlTarget_->CpuObservationPresented(QImage(presentationBuffer_.data(), viewportStamp.width,
                viewportStamp.height, viewportStamp.width * 4, QImage::Format_ARGB32), observation);
        }
        if (continuousPlayback) advancingReceipt();
        else pausedReceipt();
        mediaUctContinuousPlayback_ = continuousPlayback;
    }
    return presented;
}

void OkuFlowApp::PresentFitted(const uint8_t* data,
                                UINT srcWidth,
                                UINT srcHeight,
                                bool cropToFill,
                                float centerXNorm,
                                float centerYNorm,
                                const CapturedFrame* originalFrame,
                                bool selectedMedia) {
    if (!selectedMedia && MediaViewSelected()) {
        PresentMediaView();
        return;
    }
    if (!data || srcWidth == 0 || srcHeight == 0) {
        return;
    }

    if (!uiState_->renderWidget_ || !uiState_->renderWidget_->isPresenterReady()) {
        return;
    }

    const UINT viewportWidth = presenter_->ViewportWidth();
    const UINT viewportHeight = presenter_->ViewportHeight();
    if (viewportWidth == 0 || viewportHeight == 0) {
        return;
    }
    const ViewTransform transform =
        ComputeViewTransform(
            srcWidth,
            srcHeight,
            viewportWidth,
            viewportHeight,
            zoomEnabled_ ? zoomAmount_ : 1.0f,
            centerXNorm,
            centerYNorm,
            cropToFill ? ViewportFitMode::kFill : ViewportFitMode::kFit);
    const PixelViewMapping mapping =
        ComputePixelViewMapping(
            transform, srcWidth, srcHeight, viewportWidth, viewportHeight);
    if (!mapping.valid) {
        return;
    }
    if (mainWindow_) {
        mainWindow_->setAnnotationViewTransform(transform);
    }

    // The mutable CPU viewport no longer represents the last successful
    // present until the new submission below succeeds.
    lastAnnotationPresentation_.reset();
    presentationBuffer_.assign(static_cast<size_t>(mapping.targetWidth) * mapping.targetHeight * 4, 0);
    presentationWidth_ = mapping.targetWidth;
    presentationHeight_ = mapping.targetHeight;

    const UINT srcStride = srcWidth * 4;
    const UINT dstStride = mapping.targetWidth * 4;

    for (UINT y = 0; y < mapping.activeHeight; ++y) {
        const float sampleY = mapping.startY + static_cast<float>(y) * mapping.stepY;
        int srcYIndex = static_cast<int>(std::lroundf(sampleY));
        srcYIndex = std::clamp(srcYIndex, 0, static_cast<int>(srcHeight) - 1);
        uint8_t* dstRow = presentationBuffer_.data() +
                          (static_cast<size_t>(mapping.offsetY + y) * dstStride) +
                          mapping.offsetX * 4;
        const uint8_t* srcRow = data + static_cast<size_t>(srcYIndex) * srcStride;
        for (UINT x = 0; x < mapping.activeWidth; ++x) {
            const float sampleX = mapping.startX + static_cast<float>(x) * mapping.stepX;
            int srcXIndex = static_cast<int>(std::lroundf(sampleX));
            srcXIndex = std::clamp(srcXIndex, 0, static_cast<int>(srcWidth) - 1);
            const uint8_t* srcPixel = srcRow + srcXIndex * 4;
            uint8_t* dstPixel = dstRow + x * 4;
            dstPixel[0] = srcPixel[0];
            dstPixel[1] = srcPixel[1];
            dstPixel[2] = srcPixel[2];
            dstPixel[3] = srcPixel[3];
        }
    }

    // CPU presentation already owns system-memory viewport pixels; copy them
    // for Ultra Clear Text before the focus marker is drawn into them.
    if (ultraClearText_ && !selectedMedia) {
        const UctFrameContext uctContext = UltraClearTextContext(
            false, transform, mapping.targetWidth, mapping.targetHeight);
        if (ultraClearText_->OnPresented(uctContext)) {
            auto analysisContext=uctContext;
            analysisContext.transform={};analysisContext.transform.valid=true;
            analysisContext.viewportWidth=srcWidth;analysisContext.viewportHeight=srcHeight;
            ultraClearText_->OnCpuViewport(
                analysisContext, cameraAnalysisPixels_.empty() ? data : cameraAnalysisPixels_.data(), static_cast<int>(srcWidth),
                static_cast<int>(srcHeight), static_cast<int>(srcStride));
        }
    }

    if (focusMarkerEnabled_ && cropToFill) {
        const float focusX =
            std::clamp(centerXNorm, 0.0f, 1.0f) * static_cast<float>(srcWidth);
        const float focusY =
            std::clamp(centerYNorm, 0.0f, 1.0f) * static_cast<float>(srcHeight);
        const float localX = (focusX - mapping.startX) / mapping.stepX;
        const float localY = (focusY - mapping.startY) / mapping.stepY;
        const float markerX = static_cast<float>(mapping.offsetX) + localX;
        const float markerY = static_cast<float>(mapping.offsetY) + localY;

        auto drawFilledCircle = [&](float cx, float cy, float radius,
                                    uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
            const int minX = std::max(0, static_cast<int>(std::floor(cx - radius)));
            const int maxX = std::min(static_cast<int>(mapping.targetWidth) - 1,
                                      static_cast<int>(std::ceil(cx + radius)));
            const int minY = std::max(0, static_cast<int>(std::floor(cy - radius)));
            const int maxY = std::min(static_cast<int>(mapping.targetHeight) - 1,
                                      static_cast<int>(std::ceil(cy + radius)));
            const float radiusSq = radius * radius;
            for (int py = minY; py <= maxY; ++py) {
                const float dy = (static_cast<float>(py) + 0.5f) - cy;
                for (int px = minX; px <= maxX; ++px) {
                    const float dx = (static_cast<float>(px) + 0.5f) - cx;
                    if (dx * dx + dy * dy <= radiusSq) {
                        uint8_t* pixel = presentationBuffer_.data() +
                                         (static_cast<size_t>(py) * mapping.targetWidth + px) * 4;
                        pixel[0] = b;
                        pixel[1] = g;
                        pixel[2] = r;
                        pixel[3] = a;
                    }
                }
            }
        };

        constexpr float kMarkerRadius = 18.0f;
        drawFilledCircle(markerX, markerY, kMarkerRadius, 0, 0, 255, 255);
        constexpr float kInnerRadius = 6.0f;
        drawFilledCircle(markerX, markerY, kInnerRadius, 255, 255, 255, 255);
    }

    const bool focusGateEnabled = autoTextClarityEnabled_;
    const bool focusAcceptable = CameraFocusAcceptable();
    if (originalFrame) {
        assistiveManager_->MaybeRequestAnalysis(presentationBuffer_.data(),
                                                 mapping.targetWidth,
                                                 mapping.targetHeight,
                                                 debugViewEnabled_,
                                                 focusGateEnabled,
                                                 focusAcceptable);
    }
    presenter_->Present(presentationBuffer_.data(), mapping.targetWidth, mapping.targetHeight);
    if (presenter_->IsFaulted() || presenter_->NeedsScenePresent()) {
        if (ultraClearText_) {
            if (presenter_->IsFaulted()) {
                if (selectedMedia) ultraClearText_->OnMediaPresentationFailed();
                else ultraClearText_->OnPresentationFailed();
            } else ultraClearText_->OnPresentationDeferred();
        }
    }
    if (presenter_->IsFaulted()) {
        lastAnnotationPresentation_.reset();
        lastAnnotationGpuPresentation_.reset();
        return;
    }
    if (presenter_->NeedsScenePresent()) {
        lastAnnotationPresentation_.reset();
        lastAnnotationGpuPresentation_.reset();
        pipelineOrchestrator_->MarkViewportDirty();
        return;
    }
    if (ultraClearText_) {
        if (selectedMedia) ultraClearText_->OnMediaPresentationSucceeded();
        else ultraClearText_->OnPresentationSucceeded();
    }
    if (!selectedMedia) {
        ApplyUltraClearTextDisplayColors(cpuSceneViewRecipe_.colorTransform,
                                        cpuSceneViewRecipe_.colorLutGeneration);
    }
    if (!selectedMedia) { cameraFramePresented_ = true; ++cameraFramesPresented_; }
    if (!selectedMedia) {
        lastAnnotationPresentation_ = UltraClearTextContext(false, transform,
            mapping.targetWidth, mapping.targetHeight);
        presentedOriginalCache_.Presented(cameraSessionId_, lastAnnotationPresentation_->frameSeq,
            transform, !lastAnnotationPresentation_->compositeFrames && !debugViewEnabled_ &&
            !focusMarkerEnabled_, cropToFill ? ViewportFitMode::kFill : ViewportFitMode::kFit,
            zoomEnabled_ && zoomAmount_ <= kWholeSourceZoom);
        RetainPresentedCameraScene(lastAnnotationPresentation_->geometry.settings.sourceEpoch,
            lastAnnotationPresentation_->frameSeq,pendingSceneCaptureClock100ns_,
            nullptr,srcWidth,srcHeight,transform,data,0,focusMarkerEnabled_ && cropToFill,centerXNorm,centerYNorm);
    } else {
        UctFrameContext context;
        context.geometry.settings.sourceEpoch = mediaSceneRecipe_[0];
        context.geometry.settings.rotationQuarterTurns = static_cast<int>(mediaSceneRecipe_[5]);
        context.geometry.settings.colorScheme = mediaSceneAppearanceRevision_;
        context.geometry.sceneWidth = srcWidth;
        context.geometry.sceneHeight = srcHeight;
        context.requested = context.geometry.settings;
        context.frameSeq = mediaSceneRecipe_[1];
        context.transform = transform;
        context.viewportWidth = mapping.targetWidth;
        context.viewportHeight = mapping.targetHeight;
        lastAnnotationPresentation_ = context;
    }
    lastAnnotationSceneRevision_ = annotationSceneRevision_;
    lastAnnotationGpuPresentation_.reset();
    annotationPresentationCuda_ = false;
    if (!selectedMedia) {
        cameraIntent_.MarkFirstFrame(startingCameraIntentGeneration_);
        RecordStartupFirstPresent();
    }
    if (!selectedMedia && pendingSceneCaptureClock100ns_) {
        pipelineOrchestrator_->RecordCaptureToPresentSample(
            MeasureCaptureToPresentLatency(*pendingSceneCaptureClock100ns_));
        pendingSceneCaptureClock100ns_.reset();
    }
    pipelineOrchestrator_->MarkViewportPresented();
    if (controlTarget_ && !selectedMedia && !cpuSceneSuperseded_) {
        auto frame = controlTarget_->PresentedFrame(transform,QSize(srcWidth,srcHeight),QSize(mapping.targetWidth,mapping.targetHeight));
        controlTarget_->CpuObservationPresented(QImage(presentationBuffer_.data(),mapping.targetWidth,mapping.targetHeight,mapping.targetWidth*4,QImage::Format_ARGB32),frame);
    }
    if (originalFrame) {
        UpdateProcessingStatusLabel();
    }
}

bool OkuFlowApp::PrepareOriginalFrame(const MediaFrame& source,
                                       CapturedFrame& destination)
{
    destination = {};
    if (!capturePipeline_.ConvertFrameToBgra(source.data,
                                             source.subtype,
                                             source.width,
                                             source.height,
                                             source.stride,
                                             source.dataSize,
                                             source.yuvColor)) {
        return false;
    }

    UINT width = source.width;
    UINT height = source.height;
    capturePipeline_.RotateRawBuffer(CameraOriginalRotationQuarterTurns(), width, height);
    const std::vector<uint8_t>& pixels = capturePipeline_.StageRaw();
    if (pixels.empty()) {
        return false;
    }

    destination.pixels = pixels;
    destination.width = width;
    destination.height = height;
    destination.identity.captureTimestamp100ns =
        source.captureTimestamp100ns;
    destination.identity.captureClock100ns =
        source.captureClock100ns;
    destination.identity.sequenceNumber = source.sequenceNumber;
    destination.identity.frameRateNumerator =
        source.frameRateNumerator;
    destination.identity.frameRateDenominator =
        source.frameRateDenominator;
    return true;
}

bool OkuFlowApp::PopulateOriginalFrameMetadata(
    const MediaFrame& source,
    CapturedFrame& destination) const
{
    if (source.width == 0 || source.height == 0) {
        return false;
    }
    const int turns = ((CameraOriginalRotationQuarterTurns() % 4) + 4) % 4;
    destination = {};
    destination.width =
        ((turns & 1) != 0) ? source.height : source.width;
    destination.height =
        ((turns & 1) != 0) ? source.width : source.height;
    destination.identity.captureTimestamp100ns =
        source.captureTimestamp100ns;
    destination.identity.captureClock100ns =
        source.captureClock100ns;
    destination.identity.sequenceNumber = source.sequenceNumber;
    destination.identity.frameRateNumerator =
        source.frameRateNumerator;
    destination.identity.frameRateDenominator =
        source.frameRateDenominator;
    return true;
}

void OkuFlowApp::CapturePendingPhoto(const CapturedFrame& originalFrame)
{
    if (!photoCapturePending_) {
        return;
    }
    photoCapturePending_ = false;
    if (!originalFrame.HasCpuPixels()) {
        if (controlTarget_) controlTarget_->PhotoState(photoOperationId_,agent::OperationState::Failed);
        ShowStatusMessage(QStringLiteral(
            "Photo not saved: the original camera frame could not be converted."));
        return;
    }

    if (usingCudaLastFrame_) {
        // CUDA photos are paired with the asynchronous viewport readback in
        // PresentLatestCudaScene so the saved image matches the visible crop.
        photoCapturePending_ = true;
        return;
    }
    if (presentationBuffer_.empty() ||
        presentationWidth_ == 0 || presentationHeight_ == 0) {
        if (controlTarget_) controlTarget_->PhotoState(photoOperationId_,agent::OperationState::Failed);
        ShowStatusMessage(QStringLiteral("Photo not saved: no processed frame was available."));
        return;
    }
    pendingPhotoOverlays_ = lastAnnotationPresentation_ &&
        lastAnnotationPresentation_->frameSeq == originalFrame.identity.sequenceNumber &&
        lastAnnotationPresentation_->viewportWidth == presentationWidth_ &&
        lastAnnotationPresentation_->viewportHeight == presentationHeight_
        ? CaptureViewOverlays(lastAnnotationPresentation_->transform) : ViewOverlaySnapshot{};
    SaveCapturedPhotoPair(presentationBuffer_.data(),
                          presentationWidth_,
                          presentationHeight_,
                          originalFrame);
}

void OkuFlowApp::SaveCapturedPhotoPair(const uint8_t* processedData,
                                        UINT processedWidth,
                                        UINT processedHeight,
                                        const CapturedFrame& originalFrame)
{
    auto overlays = std::exchange(pendingPhotoOverlays_, {});
    const QString operationId = photoOperationId_;
    if (!processedData || processedWidth == 0 || processedHeight == 0 ||
        !originalFrame.HasCpuPixels()) {
        if (controlTarget_) controlTarget_->PhotoState(operationId,agent::OperationState::Failed);
        ShowStatusMessage(QStringLiteral(
            "Photo not saved: the processed or original frame was unavailable."));
        return;
    }
    QString outputError;
    const QString dirPath =
        userDataPaths_
            ? userDataPaths_->PhotosForDate(QDate::currentDate(), &outputError)
            : QString();
    if (dirPath.isEmpty()) {
        if (controlTarget_) controlTarget_->PhotoState(operationId,agent::OperationState::Failed);
        ShowStatusMessage(
            outputError.isEmpty()
                ? QStringLiteral(
                      "Photo not saved: the OkuFlow Photos folder is unavailable.")
                : outputError);
        return;
    }
    const QString timestamp =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
    const QString preferredStem = QStringLiteral("IMG_%1").arg(timestamp);

    QImage processedImage(processedData,
                          static_cast<int>(processedWidth),
                          static_cast<int>(processedHeight),
                          static_cast<int>(processedWidth) * 4,
                          QImage::Format_ARGB32);
    QImage originalImage(originalFrame.pixels.data(),
                         static_cast<int>(originalFrame.width),
                         static_cast<int>(originalFrame.height),
                         static_cast<int>(originalFrame.width) * 4,
                         QImage::Format_ARGB32);
    processedImage = processedImage.copy();
    originalImage = originalImage.copy();
    if (processedImage.isNull() || originalImage.isNull()) {
        if (controlTarget_) controlTarget_->PhotoState(operationId,agent::OperationState::Failed);
        ShowStatusMessage(
            QStringLiteral("Photo not saved: the image could not be queued."));
        return;
    }

    ShowStatusMessage(QStringLiteral("Saving original and processed photos..."),
                      2500);
    QPointer<OkuFlowApp> owner(this);
    if (controlTarget_) controlTarget_->PhotoState(operationId,agent::OperationState::Writing);
    const bool queued = imageIoPool_ && imageIoPool_->tryStart(
        [owner,
         operationId,
         processedImage = std::move(processedImage),
         originalImage = std::move(originalImage),
         overlays = std::move(overlays),
         dirPath,
         preferredStem]() mutable {
            {
                QPainter painter(&processedImage);
                overlays.Paint(painter, processedImage.size());
            }
            const PhotoPairWriteResult saved = UserDataPaths::WritePhotoPair(
                dirPath, preferredStem,
                [&originalImage](QIODevice* file) {
                    return originalImage.save(file, "JPG", 90);
                },
                [&processedImage](QIODevice* file) {
                    return processedImage.save(file, "JPG", 90);
                });
            const bool committed = saved.committed;
            const QString originalPath = saved.originalPath;
            const QString processedPath = saved.processedPath;
            QStringList leftoverPaths;
            for (const QString& path : saved.leftoverPaths) {
                leftoverPaths.append(QDir::toNativeSeparators(path));
            }
            if (!owner) {
                return;
            }
            QMetaObject::invokeMethod(
                owner,
                [owner,
                 operationId,
                 committed,
                 leftoverPaths,
                 processedPath,
                 originalPath]() {
                    if (!owner) {
                        return;
                    }
                    if (owner->controlTarget_) owner->controlTarget_->PhotoState(operationId,
                        committed ? agent::OperationState::Committed : agent::OperationState::Failed,
                        committed ? QJsonObject{{"originalName",QFileInfo(originalPath).fileName()},{"processedName",QFileInfo(processedPath).fileName()}} : QJsonObject{});
                    if (committed) {
                        qInfo() << "Saved paired snapshots to"
                                << originalPath << "and" << processedPath;
                        owner->assistiveManager_->Runtime()
                            .NoteCapturedPhotoPair(originalPath,
                                                   processedPath);
                        owner->ShowStatusMessage(
                            QStringLiteral(
                                "Saved original and processed photos. Press "
                                "Ctrl+Shift+O to open the OkuFlow folder."),
                            7000);
                    } else if (leftoverPaths.isEmpty()) {
                        owner->ShowStatusMessage(
                            QStringLiteral(
                                "The paired photos could not be saved, so no "
                                "files were kept. Try again."));
                    } else {
                        owner->ShowStatusMessage(
                            QStringLiteral(
                                "The paired photos could not be saved. A "
                                "partial file may remain: %1")
                                .arg(leftoverPaths.join(
                                    QStringLiteral(", "))),
                            10000);
                    }
                },
                Qt::QueuedConnection);
        });
    if (!queued) {
        if (controlTarget_) controlTarget_->PhotoState(operationId,agent::OperationState::Failed);
        ShowStatusMessage(
            QStringLiteral(
                "Photo not saved: the image writer is busy. Try again."));
    }
}

bool OkuFlowApp::AnnotationFrameMatches(const UctFrameContext& candidate) const
{
    if (annotationCaptureQueue_.empty()) return false;
    const auto& capture = annotationCaptureQueue_.front();
    const auto& frame = capture.frame;
    const auto& a = frame.transform;
    const auto& b = candidate.transform;
    return frame.cameraActive == candidate.cameraActive &&
        (frame.cameraActive || MediaViewSelected()) &&
        capture.sceneRevision == annotationSceneRevision_ &&
        frame.geometry == candidate.geometry && frame.requested == candidate.requested &&
        frame.frameSeq == candidate.frameSeq &&
        frame.viewportWidth == candidate.viewportWidth && frame.viewportHeight == candidate.viewportHeight &&
        frame.compositeFrames == candidate.compositeFrames &&
        a.valid && b.valid && a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
        a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight &&
        a.destinationX == b.destinationX && a.destinationY == b.destinationY &&
        a.destinationWidth == b.destinationWidth && a.destinationHeight == b.destinationHeight;
}

bool OkuFlowApp::AnnotationGpuPresentationMatches(const AnnotationGpuPresentation& candidate) const
{
    if (annotationCaptureQueue_.empty()) return false;
    const auto& before = annotationCaptureQueue_.front().presentation;
    const auto& a = before.transform;
    const auto& b = candidate.transform;
    return before.texture == candidate.texture && before.width == candidate.width &&
        before.height == candidate.height && before.superRes == candidate.superRes &&
        before.focusMarker == candidate.focusMarker &&
        (!before.focusMarker || (before.focusX == candidate.focusX && before.focusY == candidate.focusY)) &&
        a.valid == b.valid && a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
        a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight &&
        a.destinationX == b.destinationX && a.destinationY == b.destinationY &&
        a.destinationWidth == b.destinationWidth && a.destinationHeight == b.destinationHeight;
}

void OkuFlowApp::CancelAnnotationCaptures()
{
    annotationCaptureQueue_.clear();
    activeAnnotationCapture_.reset();
    pendingAnnotationReadbackId_ = 0;
    pendingAnnotationReadbackTimer_.invalidate();
    lastAnnotationPresentation_.reset();
    lastAnnotationGpuPresentation_.reset();
    ++annotationSceneRevision_;
}

void OkuFlowApp::QueueAnnotationSnapshot(int reason)
{
    if (SaveSelectedFileDocument()) return;
    if (!mainWindow_ || !mainWindow_->annotationOverlay() || !mainWindow_->annotationOverlay()->IsActive() ||
        !mainWindow_->annotationOverlay()->HasInk()) {
        return;
    }
    // A decoder-ahead candidate can have replaced the reusable scene while
    // the swapchain still shows doc.presented. Regenerate that exact selected
    // frame before reading its authority, rather than checking a revoked
    // receipt and giving up before the recovery path can run.
    if (MediaViewSelected() && pendingAnnotationReadbackId_ == 0 && annotationCaptureQueue_.empty() &&
        !PresentSelectedMediaFrameForCapture()) {
        ShowStatusMessage(QStringLiteral("Annotated view not saved: the viewport was unavailable."));
        return;
    }
    if (!lastAnnotationPresentation_ || (!lastAnnotationPresentation_->cameraActive && !MediaViewSelected()) ||
        pendingAnnotationReadbackId_ != 0 || !annotationCaptureQueue_.empty() ||
        (annotationPresentationCuda_ && !lastAnnotationGpuPresentation_)) {
        ShowStatusMessage(QStringLiteral("Annotated view not saved: the viewport was unavailable."));
        return;
    }
    PendingAnnotationCapture capture;
    capture.frame = *lastAnnotationPresentation_;
    capture.sceneRevision = lastAnnotationSceneRevision_;
    if (lastAnnotationGpuPresentation_) capture.presentation = *lastAnnotationGpuPresentation_;
    capture.transform = capture.frame.transform;
    capture.text = CaptureViewOverlays(capture.transform).text;
    capture.strokes = mainWindow_->annotationOverlay()->Strokes();
    capture.heading =
        reason == 1
            ? QCoreApplication::translate("OkuFlow",
                                          "Annotations cleared - snapshot")
            : reason == 2
                  ? QCoreApplication::translate(
                        "OkuFlow", "Annotation session ended - snapshot")
                  : QCoreApplication::translate("OkuFlow", "Annotated view");
    if (!annotationPresentationCuda_) {
        SaveAnnotationSnapshot(presentationBuffer_.data(), capture.frame.viewportWidth,
            capture.frame.viewportHeight, capture.strokes, capture.transform, capture.text, capture.heading);
        return;
    }
    annotationCaptureQueue_.push_back(std::move(capture));
    // Request the cached, already displayed scene in this UI turn, before a
    // later camera tick can replace it. Never defer the intent to fresh pixels.
    if (MediaViewSelected()) PresentSelectedMediaFrameForCapture();
    else PresentLatestCudaScene(false, nullptr);
    if (!annotationCaptureQueue_.empty()) {
        annotationCaptureQueue_.clear(); // Ring full or unavailable scene: no retarget/retry.
        ShowStatusMessage(QStringLiteral("Annotated view not saved: the viewport was unavailable."));
    } else if (activeAnnotationCapture_) {
        ShowStatusMessage(QStringLiteral("Saving annotated view to lecture notes..."), 2500);
    }
}

void OkuFlowApp::SaveAnnotationSnapshot(
    const uint8_t* processedData,
    UINT processedWidth,
    UINT processedHeight,
    const QVector<AnnotationStroke>& strokes,
    const ViewTransform& transform,
    const UctOverlaySnapshot& text,
    const QString& heading)
{
    if (!processedData || processedWidth == 0 || processedHeight == 0 ||
        strokes.isEmpty() || !transform.valid) {
        ShowStatusMessage(
            QStringLiteral("Annotated view not saved: the viewport was unavailable."));
        return;
    }

    QImage image(processedData,
                 static_cast<int>(processedWidth),
                 static_cast<int>(processedHeight),
                 static_cast<int>(processedWidth) * 4,
                 QImage::Format_ARGB32);
    QImage annotated = image.copy();
    if (annotated.isNull()) {
        ShowStatusMessage(
            QStringLiteral("Annotated view not saved: the image could not be queued."));
        return;
    }

    QString outputError;
    const QString dirPath =
        userDataPaths_
            ? userDataPaths_->PhotosForDate(QDate::currentDate(), &outputError)
            : QString();
    if (dirPath.isEmpty()) {
        ShowStatusMessage(
            outputError.isEmpty()
                ? QStringLiteral(
                      "Annotated view not saved: the OkuFlow Photos folder "
                      "is unavailable.")
                : outputError);
        return;
    }
    const QString timestamp =
        QDateTime::currentDateTime().toString(
            QStringLiteral("yyyyMMdd_HHmmss_zzz"));
    const QString preferredStem = QStringLiteral("ANNOTATION_%1").arg(timestamp);
    QPointer<OkuFlowApp> owner(this);
    const bool queued = imageIoPool_ && imageIoPool_->tryStart(
        [owner,
         annotated = std::move(annotated),
         strokes,
         transform,
         text,
         dirPath,
         preferredStem,
         heading]() mutable {
            {
                QPainter painter(&annotated);
                ViewOverlaySnapshot{text, strokes, transform}.Paint(painter, annotated.size());
            }
            const auto result = UserDataPaths::WriteAnnotationImage(dirPath, preferredStem,
                [&annotated](QIODevice* file) { return annotated.save(file, "PNG"); });
            const bool saved = result.committed;
            const QString path = result.path;
            if (!saved) {
                qWarning() << "Failed to publish annotation snapshot; owned temporary leftovers:"
                           << result.leftoverPaths;
            }
            if (!owner) {
                return;
            }
            QMetaObject::invokeMethod(
                owner,
                [owner, saved, path, heading]() {
                    if (!owner) {
                        return;
                    }
                    if (!saved) {
                        owner->ShowStatusMessage(
                            QStringLiteral(
                                "Annotated view could not be saved."));
                        return;
                    }
                    owner->assistiveManager_->Runtime()
                        .NoteAnnotationSnapshot(path, heading);
                    owner->ShowStatusMessage(
                        QStringLiteral(
                            "Saved annotated view to lecture notes. Press "
                            "Ctrl+Shift+O to open the OkuFlow folder."),
                        7000);
                },
                Qt::QueuedConnection);
        });
    if (!queued) {
        ShowStatusMessage(
            QStringLiteral(
                "Annotated view not saved: the image writer is busy. Try again."));
    }
}

} // namespace okuflow

#endif // _WIN32
