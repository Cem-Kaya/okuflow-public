#ifdef _WIN32

#include "app_pipeline_internal.hpp"

namespace okuflow {

namespace pipeline_internal {

float MeasureCaptureToPresentLatency(std::int64_t captureClock100ns)
{
    if (captureClock100ns < 0) {
        return -1.0f;
    }

    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    static const LONGLONG frequencyValue = [] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart;
    }();
    if (frequencyValue <= 0) {
        return -1.0f;
    }
    const std::int64_t now100ns =
        static_cast<std::int64_t>(
            static_cast<long double>(counter.QuadPart) *
            kMediaFoundationTicksPerSecond /
            static_cast<long double>(frequencyValue));

    static std::uint64_t samples = 0;
    static long double total100ns = 0.0;
    static std::int64_t maximum100ns = 0;
    static std::int64_t reportStart100ns = now100ns;
    const std::int64_t latency100ns =
        std::max<std::int64_t>(0, now100ns - captureClock100ns);
    const float latencyMs =
        static_cast<float>(latency100ns) / 10'000.0f;

    static const bool enabled =
        qEnvironmentVariableIsSet("OKUFLOW_CAPTURE_DIAGNOSTICS");
    if (!enabled) {
        return latencyMs;
    }
    ++samples;
    total100ns += latency100ns;
    maximum100ns = std::max(maximum100ns, latency100ns);
    if (now100ns - reportStart100ns < 5 * 10'000'000LL) {
        return latencyMs;
    }

    qInfo().nospace()
        << "Capture-to-present diagnostics: "
        << static_cast<double>(total100ns / samples / 10'000.0L)
        << " ms average | "
        << static_cast<double>(maximum100ns / 10'000.0)
        << " ms maximum | " << samples << " frames";
    samples = 0;
    total100ns = 0.0;
    maximum100ns = 0;
    reportStart100ns = now100ns;
    return latencyMs;
}

} // namespace pipeline_internal

using namespace pipeline_internal;

QSize OkuFlowApp::ProcessingCacheExtent(UINT width, UINT height) const {
    const auto extent = ComputeSuperResCacheExtent(width, height, mlTextSuperResolutionUltra1440p_);
    const QSize ceiling = width >= height ? QSize(2560, 1440) : QSize(1440, 2560);
    const QSize requested(extent.width, extent.height);
    return requested.width() <= ceiling.width() && requested.height() <= ceiling.height()
        ? requested : requested.scaled(ceiling, Qt::KeepAspectRatio);
}

void OkuFlowApp::EnumerateCameras() {
    cameras_ = mediaCapture_.EnumerateCameras(false);
    if (cameras_.empty()) {
        selectedCameraIndex_ = -1;
        return;
    }
    const int persistedIndex =
        settingsController_
            ? settingsController_->MutableSettings().cameraIndex
            : -1;
    selectedCameraIndex_ =
        persistedIndex >= 0 &&
                static_cast<size_t>(persistedIndex) < cameras_.size()
            ? persistedIndex
            : 0;
}

void OkuFlowApp::PopulateCameraCombo() {
    if (!uiState_ || !uiState_->cameraCombo_) {
        return;
    }

    QStringList names;
    for (const auto& camera : cameras_) {
        QString name = QString::fromStdWString(camera.name);
        if (!camera.phoneSerial.empty()) {
            QString label;
            if (camera.phoneCameraId.empty() || camera.phoneLensRole == "auto") label = TranslateUi(QStringLiteral("Automatic (recommended)"));
            else if (camera.phoneLensRole == "ultrawide") label = TranslateUi(QStringLiteral("Ultrawide camera"));
            else if (camera.phoneLensRole == "main") label = TranslateUi(QStringLiteral("Main camera"));
            else if (camera.phoneLensRole == "telephoto") label = TranslateUi(QStringLiteral("Telephoto camera"));
            if (!label.isEmpty()) name += QStringLiteral(" · ") + label;
        }
        names.append(name);
    }
    mainWindow_->setCameraDevices(names, selectedCameraIndex_);
}

void OkuFlowApp::RefreshPhoneIntentGeneration()
{
    const QString key = (cameraIntent_.TemporaryOwner().isEmpty() ? QStringLiteral("own|") : QStringLiteral("temporary|")) +
        cameraIntent_.TemporaryPhoneIntent() + QLatin1Char('|') + preferredPhoneCamera_ + QLatin1Char('|') +
        (automaticPhoneSelectionAllowed_ ? QStringLiteral("auto|") : QStringLiteral("manual|")) +
        (FileSourceRequested() ? QStringLiteral("file") : QStringLiteral("camera"));
    if (key == phoneIntentKey_) return;
    phoneIntentKey_ = key;
    phoneIntentGeneration_.fetch_add(1);
}

void OkuFlowApp::OnPhoneDiscoveryPulse()
{
    // A backstop for any source change without its own call: an in-flight
    // ladder loses its authority within one pulse.
    if (initialized_) RefreshPhoneIntentGeneration();
    if (initialized_ && !phoneDiscoveryCanceled_.load()) {
        // Sleep without a power broadcast (some modern-standby laptops): the
        // 100 ms pulse sees the wall clock jump and treats it as a resume.
        const qint64 wall = QDateTime::currentMSecsSinceEpoch();
        const bool jumped = lastPulseWallMs_ && wall - lastPulseWallMs_ > 30000;
        lastPulseWallMs_ = wall;
        if (jumped) {
            TracePhoneLink("wall clock advanced while the pulse was idle; treating it as a resume");
            OnSystemResume();
        }
    }
    PollPhoneCameraDiscovery();
}

void OkuFlowApp::PollPhoneCameraDiscovery()
{
    if (!initialized_ || phoneDiscoveryCanceled_.load() || cameraStartupPending_ ||
        (startupWorkers_ && startupWorkers_->active.load() != 0)) return;

    if (phoneDiscovery_.valid()) {
        if (phoneDiscovery_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
        try {
            auto [discoveryStatus, discovered] = phoneDiscovery_.get();
            phoneDiscoveryStatus_ = discoveryStatus;
            if (phoneLinkPending_) {
                const auto decision = phoneLinkPending_->decision;
                phoneLinkTargetSerial_ = phoneLinkPending_->targetSerial;
                phoneLinkPending_.reset();
                phoneLinkKnown_ = decision.nextPollMs != 0;
                if (phoneLinkKnown_) {
                    phoneLinkDecision_ = decision;
                    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    // The doctor paces discovery: 1 s after an event, never above 10 s.
                    phoneDiscoveryIntervalMs_ = std::clamp<qint64>(decision.nextPollMs - now, 0, 10000);
                } else {
                    phoneDiscoveryIntervalMs_ = 5000;
                }
            }
            if (discoveryStatus == PhoneDiscoveryStatus::Listed) {
                const std::wstring selectedLink = selectedCameraIndex_ >= 0 &&
                        static_cast<size_t>(selectedCameraIndex_) < cameras_.size()
                    ? cameras_[static_cast<size_t>(selectedCameraIndex_)].symbolicLink : std::wstring();
                auto merged = MergePhoneCameraDiscovery(cameras_, discovered,
                    cameraActive_ ? selectedLink : std::wstring());
                const bool changed = merged.size() != cameras_.size() ||
                    !std::equal(merged.begin(), merged.end(), cameras_.begin(),
                        [](const auto& a, const auto& b) {
                            return a.symbolicLink == b.symbolicLink && a.name == b.name && a.phoneLensRole == b.phoneLensRole;
                        });
                cameras_ = std::move(merged);
                selectedCameraIndex_ = -1;
                for (size_t i = 0; i < cameras_.size(); ++i) {
                    if (cameras_[i].symbolicLink == selectedLink) selectedCameraIndex_ = static_cast<int>(i);
                }
                // Keep an open picker and screen-reader focus stable on unchanged snapshots.
                if (changed && uiState_->cameraCombo_) {
                    auto blocker = uiState_->BlockSignals(uiState_->cameraCombo_);
                    PopulateCameraCombo();
                    if (!mainWindow_->videoSourceSelected() && preferredPhoneCamera_ != QStringLiteral("okuflow-phone:"))
                        uiState_->cameraCombo_->setCurrentIndex(selectedCameraIndex_);
                }
                UpdatePhoneLightUi();
                for (const auto& phone : discovered) {
                    if (!phone.phoneSerial.empty() && phone.phoneCameraId.empty())
                        phoneRetries_[phone.phoneSerial].Observe(phone.phoneTransportId,
                            phone.phoneAppReady, phone.phoneProblem, phone.phoneServerEpoch);
                }
                const bool streamingPhone = cameraActive_ && selectedCameraIndex_ >= 0 &&
                    !cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial.empty();
                const bool selectingAnyPhone = preferredPhoneCamera_ == QStringLiteral("okuflow-phone:");
                const bool freshIntent = !selectingAnyPhone ||
                    phoneDiscoveryIntentGeneration_ == cameraIntent_.Requested().generation;
                // Automatic discovery starts only a phone whose companion
                // answered ready, also with no camera running: a locked or
                // paused saved phone is woken and launched by the link
                // ladder, and capture starts once its probe reports ready
                // (a start would only spend its connect time showing
                // "Starting camera." over the instruction). Manual picks
                // are not restricted.
                int target = freshIntent && cameraIntent_.TemporaryOwner().isEmpty()
                    ? ResolveAutomaticPhoneIndex(cameras_, preferredPhoneCamera_.toStdWString(),
                        automaticPhoneSelectionAllowed_, true) : -1;
                if (target >= 0 && phoneLinkKnown_ && phoneLinkDecision_.action == PhoneLinkAction::WaitForUser &&
                    cameras_[static_cast<size_t>(target)].phoneSerial == phoneLinkTargetSerial_)
                    target = -1; // The doctor waits for the user on this very phone.
                const bool recording = recordingManager_ && recordingManager_->IsActive();
                const bool sameRecordedSource = target >= 0 &&
                    cameras_[static_cast<size_t>(target)].symbolicLink == mediaCapture_.LastSymbolicLink();
                if (!FileSourceRequested() && !pendingCameraStart_ && !cameraStopPending_ &&
                    !streamingPhone && target >= 0 && !mediaCapture_.WasAbandoned() &&
                    (!recording || sameRecordedSource) &&
                    phoneRetries_[cameras_[static_cast<size_t>(target)].phoneSerial]
                        .CanAttempt(static_cast<std::int64_t>(GetTickCount64()))) {
                    pipelineOrchestrator_->CancelCameraReconnect();
                    if (uiState_->cameraCombo_) {
                        auto blocker = uiState_->BlockSignals(uiState_->cameraCombo_);
                        if (!mainWindow_->videoSourceSelected()) uiState_->cameraCombo_->setCurrentIndex(target);
                    }
                    if (preferredPhoneCamera_.isEmpty() && cameraIntent_.FillStartupIdentity(
                            QString::fromStdWString(cameras_[static_cast<size_t>(target)].symbolicLink),target)) {
                        auto& saved = settingsController_->MutableSettings();
                        saved.cameraSymbolicLink = QString::fromStdWString(
                            cameras_[static_cast<size_t>(target)].symbolicLink);
                        preferredPhoneCamera_ = saved.cameraSymbolicLink;
                    }
                    qInfo() << "Automatically connecting to USB phone camera";
                    // The doctor named "a different phone is connected" for
                    // the saved phone, but OkuFlow switches to that ready
                    // phone now (the product's replacement rule): the
                    // sentence would only flash for one cycle.
                    if (phoneLinkKnown_ && phoneLinkDecision_.diagnosis == PhoneLinkDiagnosis::WantedPhoneNotAttached)
                        phoneLinkKnown_ = false;
                    if (selectingAnyPhone) OnCameraSelectionChanged(target);
                    else StartCameraCapture(static_cast<size_t>(target), false, false, true);
                } else if (!cameraActive_) {
                    StartFallbackCamera();
                }
            }
            // Every discovery result reaches the status line, not only the
            // (deliberately silent) placeholder: with no camera running there
            // are no frames to refresh it, and the screen reader must hear a
            // changed diagnosis.
            UpdateProcessingStatusLabel();
        } catch (const std::exception& error) {
            qWarning() << "Background phone discovery failed:" << error.what();
        }
    }
    // No new discovery while a camera start is in flight, also one queued
    // behind the previous camera's stop that is running now
    // (pendingCameraStart_ with cameraStopPending_; start-up workers end the
    // poll above): its result could not start anything (see above), and its
    // link ladder could restart the server or reset the transport of the
    // phone about to start, which registers as occupied only once its start
    // runs. Both are bounded (the stop by its 1.5 s budget, then the start).
    // A start that only waits for a recording to end (a manual pick while
    // recording) does not hold discovery back: that wait lasts as long as
    // the recording, and the link ladder must keep running meanwhile.
    if (cameraStartupPending_ || (pendingCameraStart_ && cameraStopPending_) ||
        (phoneDiscoveryTimer_.isValid() && phoneDiscoveryTimer_.elapsed() < phoneDiscoveryIntervalMs_)) return;
    std::string connectedSerial;
    if (cameraActive_ && selectedCameraIndex_ >= 0 &&
        static_cast<size_t>(selectedCameraIndex_) < cameras_.size())
        connectedSerial = cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial;
    std::string recoverySerial;
    const QString phonePrefix = QStringLiteral("okuflow-phone:");
    const auto temporaryPhone = cameraIntent_.TemporaryPhoneIntent();
    const bool temporarySource = !cameraIntent_.TemporaryOwner().isEmpty();
    const auto phoneIntent = temporarySource ? temporaryPhone : preferredPhoneCamera_;
    const bool permitPhone = temporarySource ? !temporaryPhone.isEmpty() : automaticPhoneSelectionAllowed_;
    if (permitPhone && connectedSerial.empty() && phoneIntent.startsWith(phonePrefix))
        recoverySerial = phoneIntent.mid(phonePrefix.size()).section('/', 0, 0).toStdString();
    phoneDiscoveryTimer_.start();
    phoneDiscoveryIntentGeneration_ = cameraIntent_.Requested().generation;
    RefreshPhoneIntentGeneration();
    PhoneLinkRequest linkRequest;
    linkRequest.intentGeneration = phoneIntentGeneration_.load();
    linkRequest.liveIntentGeneration = &phoneIntentGeneration_;
    linkRequest.phoneWanted = permitPhone && phoneIntent.startsWith(phonePrefix);
    // First start in automatic mode (no saved phone, no explicit webcam):
    // an attached Windows ADB interface counts as wanting the phone, so the
    // ladder runs before any re-plug or manual pick.
    linkRequest.phoneWantedIfAttached = !temporarySource && automaticPhoneSelectionAllowed_ && phoneIntent.isEmpty();
    linkRequest.captureAbandoned = mediaCapture_.WasAbandoned();
    // Measured by frames the capture delivered, not presented: a media view
    // (a PDF page, the recording) or a minimized or covered window presents
    // nothing while a healthy session keeps delivering (as for the resume
    // check). A live session is Connected for the doctor, which never
    // decides a stop of the server it uses.
    {
        std::uint64_t delivered = 0;
        if (!connectedSerial.empty() && cameraIngress_) {
            std::scoped_lock lock(cameraIngress_->mutex);
            delivered = cameraIngress_->delivered;
        }
        linkRequest.sessionStreaming = delivered != 0;
    }
    // The phone of the selected session, also before its first frame.
    linkRequest.targetSerial = !connectedSerial.empty() ? connectedSerial : recoverySerial;
    auto linkReport = std::make_shared<PhoneLinkReport>();
    phoneLinkPending_ = linkReport;
    try {
        phoneDiscovery_ = std::async(std::launch::async, [connectedSerial, recoverySerial,
            serverIntent = permitPhone ? PhoneServerIntent::PhoneUse
                                                          : PhoneServerIntent::ReleaseForWebcam,
            canceled = &phoneDiscoveryCanceled_, linkRequest, linkReport]() {
            PhoneDiscoveryStatus status{};
            auto phones = PhoneCameraTransport::Enumerate(connectedSerial, canceled, nullptr,
                                                         recoverySerial, &status, serverIntent,
                                                         &linkRequest, linkReport.get());
            return std::make_pair(status, std::move(phones));
        });
    } catch (const std::exception& error) {
        qWarning() << "Cannot dispatch phone discovery:" << error.what();
    }
}

void OkuFlowApp::StartFallbackCamera()
{
    if (FileSourceRequested() || pendingCameraStart_ || cameraStopPending_ ||
        !cameraIntent_.TemporaryOwner().isEmpty() || !automaticPhoneSelectionAllowed_ || cameraActive_ || cameraStartupPending_ ||
        mediaCapture_.WasAbandoned() || (startupWorkers_ && startupWorkers_->active.load() != 0) ||
        (recordingManager_ && recordingManager_->IsActive())) return;
    // A fallback is temporary; only an explicit camera pick changes the saved intent.
    for (size_t i = 0; i < cameras_.size(); ++i) {
        if (!cameras_[i].phoneSerial.empty()) continue;
        if (uiState_->cameraCombo_) {
            auto blocker = uiState_->BlockSignals(uiState_->cameraCombo_);
            if (!mainWindow_->videoSourceSelected() && preferredPhoneCamera_ != QStringLiteral("okuflow-phone:"))
                uiState_->cameraCombo_->setCurrentIndex(static_cast<int>(i));
        }
        StartCameraCapture(i, false, false, true,agent::CameraSourceOrigin::Fallback);
        return;
    }
}

void OkuFlowApp::EnumerateMicrophones()
{
    microphones_ = audioCapture_.EnumerateDevices();
}

void OkuFlowApp::PopulateMicrophoneCombo()
{
    if (!uiState_ || !uiState_->microphoneCombo_) {
        return;
    }
    const QSignalBlocker blocker(uiState_->microphoneCombo_);
    uiState_->microphoneCombo_->clear();
    uiState_->microphoneCombo_->addItem(
        QStringLiteral("No microphone (video only)"),
        QStringLiteral("__none__"));
    const QString persisted =
        settingsController_->MutableSettings().microphoneEndpointId;
    int selectedIndex = 0;
    for (const AudioDeviceDescriptor& microphone : microphones_) {
        const QString endpoint =
            QString::fromStdWString(microphone.endpointId);
        const QString label =
            microphone.isDefault
                ? QStringLiteral("%1 (system default)")
                      .arg(QString::fromStdWString(microphone.name))
                : QString::fromStdWString(microphone.name);
        uiState_->microphoneCombo_->addItem(
            label, endpoint);
        if (!persisted.isEmpty() && endpoint == persisted) {
            selectedIndex = uiState_->microphoneCombo_->count() - 1;
        } else if (persisted.isEmpty() && microphone.isDefault) {
            selectedIndex = uiState_->microphoneCombo_->count() - 1;
        }
    }
    if (persisted == QStringLiteral("__none__")) {
        selectedIndex = 0;
    } else if (persisted.isEmpty() && selectedIndex == 0 &&
               !microphones_.empty()) {
        selectedIndex = 1;
    }
    uiState_->microphoneCombo_->setCurrentIndex(selectedIndex);
    const QString selectedEndpoint =
        uiState_->microphoneCombo_->currentData().toString();
    if (persisted.isEmpty() && selectedIndex > 0) {
        settingsController_->MutableSettings().microphoneEndpointId =
            selectedEndpoint;
    } else if (!persisted.isEmpty() &&
               persisted != QStringLiteral("__none__") &&
               selectedIndex == 0) {
        settingsController_->MutableSettings().microphoneEndpointId.clear();
        ShowStatusMessage(
            QStringLiteral(
                "The saved microphone is unavailable. Recordings will be "
                "video only until another microphone is selected."),
            9000);
    }
}

void OkuFlowApp::RefreshCameraFormats(size_t index) {
    if (!uiState_->cameraFormatCombo_) {
        return;
    }
    const QSignalBlocker blocker(uiState_->cameraFormatCombo_);
    uiState_->cameraFormatCombo_->clear();
    uiState_->cameraFormatCombo_->addItem(
        QStringLiteral("Automatic (driver's choice)"), QString());
    cameraFormats_.clear();
    if (index >= cameras_.size()) {
        return;
    }

    // Reuse the reader already opened for capture; querying modes must not
    // activate and shut down the same physical camera a second time.
    const auto formats = cameraActive_ && static_cast<int>(index) == selectedCameraIndex_
                             ? mediaCapture_.NativeFormats()
                             : mediaCapture_.EnumerateFormats(cameras_[index]);
    if (formats.empty()) {
        const std::string& detail = mediaCapture_.LastError();
        if (uiState_->cameraFormatNoticeLabel_) {
            SetLiveText(
                uiState_->cameraFormatNoticeLabel_,
                !detail.empty()
                    ? QStringLiteral("Modes unavailable: %1")
                          .arg(QString::fromStdString(detail))
                    : QStringLiteral("No camera modes were reported."),
                LivePoliteness::kPolite,
                QStringLiteral("Camera format notice"));
            uiState_->cameraFormatNoticeLabel_->show();
        }
        return;
    }

    std::vector<VideoFormat> sorted = formats;
    std::sort(sorted.begin(), sorted.end(), [](const VideoFormat& a, const VideoFormat& b) {
        if (a.height != b.height) {
            return a.height > b.height;
        }
        const double fpsA = (a.denominator == 0) ? 0.0 : static_cast<double>(a.numerator) / static_cast<double>(a.denominator);
        const double fpsB = (b.denominator == 0) ? 0.0 : static_cast<double>(b.numerator) / static_cast<double>(b.denominator);
        if (std::abs(fpsA - fpsB) > 0.01) {
            return fpsA > fpsB;
        }
        if (a.width != b.width) {
            return a.width > b.width;
        }
        return a.stableId < b.stableId;
    });

    std::set<std::tuple<UINT, UINT, UINT, UINT>> displayed;
    int selectedIndex = 0;
    const QString persistedId =
        settingsController_->MutableSettings().cameraFormatStableId;
    for (const auto& fmt : sorted) {
        const auto key =
            std::make_tuple(fmt.width, fmt.height, fmt.numerator, fmt.denominator);
        if (!displayed.insert(key).second) {
            continue;
        }
        QString fpsText;
        if (fmt.numerator == 0 || fmt.denominator == 0) {
            fpsText = QStringLiteral("?");
        } else {
            const double fps = static_cast<double>(fmt.numerator) / static_cast<double>(fmt.denominator);
            if (std::abs(fps - std::round(fps)) < 0.01) {
                fpsText = QString::number(static_cast<int>(std::round(fps)));
            } else {
                fpsText = QString::number(fps, 'f', 2);
            }
        }
        const QString line = QStringLiteral("%1 \u00d7 %2 @ %3 fps")
                                 .arg(fmt.width)
                                 .arg(fmt.height)
                                 .arg(fpsText);
        cameraFormats_.push_back(fmt);
        const QString stableId = QString::fromStdWString(fmt.stableId);
        uiState_->cameraFormatCombo_->addItem(line, stableId);
        if (!persistedId.isEmpty() && persistedId == stableId) {
            selectedIndex = uiState_->cameraFormatCombo_->count() - 1;
        }
    }
    uiState_->cameraFormatCombo_->setCurrentIndex(selectedIndex);
    if (uiState_->cameraFormatNoticeLabel_) {
        uiState_->cameraFormatNoticeLabel_->hide();
    }
}

// Failed submissions cancel only their reservation. Repeated failures drain
// both APIs without resetting the presenter-owned live timeline.

bool OkuFlowApp::StartCameraCapture(size_t index,
                                     bool interactive,
                                     bool forceCompatibility,
                                     bool backgroundStartup, agent::CameraSourceOrigin origin,
                                     std::optional<QString> formatOverride, const QString& operationId) {
    if (index >= cameras_.size() || cameraStopFailed_) {
        return false;
    }
    const auto link = QString::fromStdWString(cameras_[index].symbolicLink);
    const auto& saved = settingsController_->Settings();
    const bool restoreWorkingSet = origin != agent::CameraSourceOrigin::AgentTemporary &&
        cameraIntent_.TemporaryOwner().isEmpty() && link != currentCameraAccelerationKey_ && saved.cameraWorkingSets.contains(link);
    const auto fallbackFormat = !currentCameraAccelerationKey_.isEmpty() && link != currentCameraAccelerationKey_ &&
        origin != agent::CameraSourceOrigin::AgentTemporary ? QString() : saved.cameraFormatStableId;
    const auto format = formatOverride.value_or(restoreWorkingSet ? saved.cameraWorkingSets.value(link).formatStableId : fallbackFormat);
    if (cameraIntent_.Requested().identity.symbolicLink != link || cameraIntent_.Requested().identity.formatStableId != format || cameraIntent_.Requested().operationId != operationId
        || cameraIntent_.Requested().origin != origin)
        cameraIntent_.Request({link,format,false},origin,operationId);

    if (recordingManager_ && recordingManager_->CurrentSessionInfo()) {
        if (origin != agent::CameraSourceOrigin::Manual) return false;
        pendingCameraStart_ = PendingCameraStart{index,interactive,forceCompatibility,backgroundStartup,cameras_[index].symbolicLink,origin,formatOverride,operationId,cameraIntent_.Requested().generation};
        QTimer::singleShot(25,this,&OkuFlowApp::ResumePendingCameraStart);
        return true;
    }

    if (cameraActive_ || cameraStartupPending_ || cameraStopPending_) {
        pendingCameraStart_ = PendingCameraStart{index,interactive,forceCompatibility,backgroundStartup,cameras_[index].symbolicLink,origin,formatOverride,operationId,cameraIntent_.Requested().generation};
        StopCameraCapture();
        return !cameraStopFailed_;
    }
    if (startupWorkers_ && startupWorkers_->active.load() != 0) return false;

    selectedCameraIndex_ = static_cast<int>(index);
    startingCameraIntentGeneration_ = cameraIntent_.Requested().generation;
    if (mediaCapture_.WasAbandoned()) {
        ShowStatusMessage(QStringLiteral(
            "Camera did not stop in time. Restart OkuFlow before changing cameras."), 15000);
        return false;
    }
    const uint64_t captureSession = cameraSessionId_;
    portableCamera_.Reset();
    cpuPipeline_.ResetTemporalHistory();
    if (cudaSurface_ && !cudaSurface_->IsFaulted()) {
        cudaSurface_->ResetTemporalHistory();
        cudaSurface_->ResetStabilization();
        cudaSurface_->ResetKeystone();
        cudaSurface_->ResetTextClarityHistory();
    }
    ++uctWarpRevision_;
    UpdateKeystoneTrackingUi();

    const CameraDescriptor& descriptor = cameras_[index];
    // Only the explicit legacy profiling comparison may open a physical
    // driver on this thread. Every ordinary reopen/reconnect uses one owner.
    backgroundStartup = backgroundStartup || !startupSynchronousProfile_ || !descriptor.phoneSerial.empty();
    auto& persistent = settingsController_->MutableSettings();
    currentCameraAccelerationKey_ =
        QString::fromStdWString(descriptor.symbolicLink);
    settings::CameraAccelerationSetting& acceleration =
        persistent.cameraAcceleration[currentCameraAccelerationKey_];
    if (persistent.legacyWiderCameraCompatibility) {
        acceleration.mode =
            settings::CameraAccelerationMode::ForceCompatibility;
        acceleration.automaticFallback = false;
        acceleration.reason =
            QStringLiteral(
                "Compatibility mode was migrated from the former global "
                "camera-compatibility option.");
        acceleration.decidedOn =
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        persistent.legacyWiderCameraCompatibility = false;
        SavePersistentSettings();
    }
    if (persistent.cameraAccelerationAttempt ==
        currentCameraAccelerationKey_) {
        acceleration.automaticFallback = true;
        acceleration.reason =
            QStringLiteral(
                "The previous accelerated camera start did not finish. "
                "Compatibility mode was selected automatically.");
        acceleration.decidedOn =
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        persistent.cameraAccelerationAttempt.clear();
        forceCompatibility = true;
    }
    const bool explicitlyCompatible =
        acceleration.mode ==
        settings::CameraAccelerationMode::ForceCompatibility;
    const bool automaticFallback =
        acceleration.mode ==
            settings::CameraAccelerationMode::Automatic &&
        acceleration.automaticFallback;
    const bool requestAcceleration =
        !forceCompatibility &&
        !explicitlyCompatible && !automaticFallback;
    const QString requestedStableId = format;
    cameraIngress_ = std::make_shared<CameraIngress>();
    cameraIngress_->receiver = this;
    cameraIngress_->accepting = true;
    cameraIngress_->retainBurst = recordingManager_ && recordingManager_->IsActive();
    const auto ingress = cameraIngress_;
    FrameCallback callback = [ingress, captureSession](MediaFrame&& frame) {
        // Release dropped sample leases outside the ingress lock. A slow COM
        // release on this worker must not prevent the UI from canceling it.
        std::deque<MediaFrame> retired;
        {
            std::scoped_lock lock(ingress->mutex);
            if (!ingress->accepting) return;
            ++ingress->received;
            ++ingress->delivered;
            if (ingress->profileReceived++ == 0)
                ingress->firstArrivalMs = GetTickCount64();
            else {
                const auto interval = GetTickCount64() - ingress->lastArrivalMs;
                if (interval < 8) ++ingress->shortArrivalIntervals;
                if (interval > 45) ++ingress->longArrivalIntervals;
                ingress->maxArrivalIntervalMs = std::max(ingress->maxArrivalIntervalMs, interval);
            }
            ingress->lastArrivalMs = GetTickCount64();
            const auto dropped = EnqueueCaptureFrame(
                ingress->frames, std::move(frame), ingress->retainBurst,
                kMaxRecordingCameraFrames, retired);
            ingress->dropped += dropped;
            ingress->profileDropped += dropped;
            if (!ingress->wakeQueued && ingress->receiver) {
                ingress->wakeQueued = true;
                auto* app = ingress->receiver;
                QMetaObject::invokeMethod(app, [app, ingress, captureSession] {
                    if (app->cameraSessionId_ != captureSession || app->cameraIngress_ != ingress) return;
                    std::uint64_t received = 0, dropped = 0;
                    {
                        std::scoped_lock lock(ingress->mutex);
                        ingress->wakeQueued = false;
                        received = std::exchange(ingress->received, 0);
                        dropped = std::exchange(ingress->dropped, 0);
                        ingress->retainBurst = app->recordingManager_ && app->recordingManager_->IsActive();
                    }
                    if (app->recordingManager_) {
                        app->recordingManager_->NotifyCaptureFrames(received, dropped);
                    }
                    if (app->pipelineOrchestrator_)
                        app->pipelineOrchestrator_->NotifyCameraFrameAvailable();
                }, Qt::QueuedConnection);
            }
        }
    };
    CaptureErrorCallback errorCallback = [ingress, captureSession](const std::string& detail) {
        const QString message = QString::fromStdString(detail);
        std::scoped_lock lock(ingress->mutex);
        if (!ingress->accepting || !ingress->receiver) return;
        auto* app = ingress->receiver;
        QMetaObject::invokeMethod(app,
                                  [app, captureSession, message]() {
                                      app->HandleCameraRuntimeFailure(captureSession, message);
                                  },
                                  Qt::QueuedConnection);
    };

    if (backgroundStartup) {
        persistent.cameraAccelerationAttempt = requestAcceleration
            ? currentCameraAccelerationKey_ : QString();
        SavePersistentSettings();
        QueueInitialCameraStart(descriptor, requestedStableId, callback, errorCallback,
                                requestAcceleration, interactive, captureSession);
        return true; // Accepted; readiness is reported after worker adoption.
    }

    auto startWithMode = [&](CaptureAccelerationMode mode) {
        const std::atomic<bool> notCanceled{false};
        if (cameraStartForTest_) return cameraStartForTest_(notCanceled);
        return mediaCapture_.StartCapture(
            descriptor,
            nullptr,
            callback,
            mode == CaptureAccelerationMode::Accelerated
                ? MFVideoFormat_ARGB32
                : MFVideoFormat_NV12,
            errorCallback,
            mode,
            requestedStableId.toStdWString());
    };

    bool started = false;
    if (requestAcceleration) {
        persistent.cameraAccelerationAttempt =
            currentCameraAccelerationKey_;
        SavePersistentSettings();
        started = startWithMode(CaptureAccelerationMode::Accelerated);
        if (!started) {
            const QString acceleratedError =
                QString::fromStdString(mediaCapture_.LastError());
            const CameraFailureKind acceleratedFailure =
                mediaCapture_.LastFailureKind();
            persistent.cameraAccelerationAttempt.clear();
            const bool transientDeviceFailure =
                acceleratedFailure == CameraFailureKind::DeviceBusy ||
                acceleratedFailure == CameraFailureKind::DeviceMissing;
            if (!transientDeviceFailure) {
                acceleration.reason =
                    acceleratedError.isEmpty()
                        ? QStringLiteral(
                              "GPU camera acceleration could not start; using "
                              "compatibility mode.")
                        : QStringLiteral(
                              "GPU camera acceleration could not start: %1")
                              .arg(acceleratedError);
                acceleration.decidedOn =
                    QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
                if (acceleration.mode ==
                    settings::CameraAccelerationMode::Automatic) {
                    acceleration.automaticFallback = true;
                }
            }
            SavePersistentSettings();
            if (!transientDeviceFailure) {
                qWarning() << acceleration.reason;
                started =
                    startWithMode(CaptureAccelerationMode::Compatibility);
            }
        }
    } else {
        persistent.cameraAccelerationAttempt.clear();
        started =
            startWithMode(CaptureAccelerationMode::Compatibility);
    }

    return CompleteCameraCaptureStart(started, interactive);
}

bool OkuFlowApp::CompleteCameraCaptureStart(bool started, bool interactive, const QString& startupError) {
    if (!started) {
        if (!cameraIntent_.TemporaryOwner().isEmpty() && controlTarget_) {
            controlTarget_->CameraTransitionFailed(); return false;
        }
        const std::string detail = startupError.isEmpty()
                                      ? mediaCapture_.LastError()
                                      : startupError.toStdString();
        const CameraFailureKind kind = mediaCapture_.LastFailureKind();
        const bool phone = selectedCameraIndex_ >= 0 &&
            static_cast<size_t>(selectedCameraIndex_) < cameras_.size() &&
            !cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial.empty();
        QString message;
        if (!detail.empty() && (kind == CameraFailureKind::DeviceBusy ||
                                kind == CameraFailureKind::DeviceMissing ||
                                kind == CameraFailureKind::AccessDenied)) {
            // LastError() is already a full plain-language sentence for these
            // failure kinds; show it verbatim.
            message = QString::fromStdString(detail);
        } else {
            message = QStringLiteral("Failed to start camera capture");
            if (!detail.empty()) {
                message += QStringLiteral(" (%1)").arg(QString::fromStdString(detail));
            }
        }
        if (phone) {
            const auto& descriptor = cameras_[static_cast<size_t>(selectedCameraIndex_)];
            phoneRetries_[descriptor.phoneSerial].Failed(
                static_cast<std::int64_t>(GetTickCount64()), kind == CameraFailureKind::DeviceBusy ||
                    mediaCapture_.PhoneProblemCode() == "busy" || mediaCapture_.PhoneProblemCode() == "sessionBusy" ||
                    mediaCapture_.PhoneProblemCode() == "hot");
            qWarning() << "Phone camera start delayed:" << message;
            lastCameraError_ = message;
            StopCameraCapture();
            UpdateProcessingStatusLabel();
            if (interactive) ShowStatusMessage(message, 12000, LivePoliteness::kAssertive);
            QTimer::singleShot(100, this, &OkuFlowApp::StartFallbackCamera);
        } else if (cameraIntent_.Requested().origin == agent::CameraSourceOrigin::Reconnect &&
                   pipelineOrchestrator_->IsCameraReconnectPending()) {
            qWarning() << "Camera reconnect attempt failed:" << message;
            lastCameraError_ = message;
            StopCameraCapture();
            pipelineOrchestrator_->ScheduleCameraReconnectRetry(QDateTime::currentMSecsSinceEpoch());
            UpdateProcessingStatusLabel();
        } else if (interactive &&
            (kind == CameraFailureKind::DeviceBusy ||
             kind == CameraFailureKind::DeviceMissing)) {
            qWarning() << "Camera start delayed:" << message;
            lastCameraError_ = message;
            StopCameraCapture();
            UpdateProcessingStatusLabel();
            ShowStatusMessage(
                QStringLiteral("%1 OkuFlow will keep trying without "
                               "blocking the controls.")
                    .arg(message),
                12000,
                LivePoliteness::kAssertive);
            BeginCameraReconnect();
        } else if (interactive) {
            HandleCameraStartFailure(message);
        } else {
            qWarning() << "Camera start failed (silent):" << message;
            lastCameraError_ = message;
            UpdateProcessingStatusLabel();
        }
        currentCaptureAccelerated_ = false;
        UpdateCameraAccelerationUi();
        return false;
    }

    processedFrameWidth_ = 0;
    processedFrameHeight_ = 0;
    cpuSceneBuffer_.clear();
    cpuSceneWidth_ = 0;
    cpuSceneHeight_ = 0;
    cpuSceneReady_ = false;
    cameraActive_ = true;
    if (!cameraIntent_.Activate(startingCameraIntentGeneration_,
        {currentCameraAccelerationKey_,QString::fromStdWString(mediaCapture_.NegotiatedFormat().stableId),false},
        cameraIntent_.Requested().origin == agent::CameraSourceOrigin::Fallback)) {
        StopCameraCapture();
        return false;
    }
    if (controlService_) controlService_->SourceChanged();
    if (selectedCameraIndex_ >= 0 && static_cast<size_t>(selectedCameraIndex_) < cameras_.size() &&
        !cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial.empty()) {
        phoneRetries_[cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial].Succeeded();
        const auto [minimum, maximum] = mediaCapture_.PhoneZoomRange();
        const auto key = QString::fromStdWString(cameras_[size_t(selectedCameraIndex_)].symbolicLink);
        mediaCapture_.SetPhoneZoom(std::clamp(settingsController_->Settings().phoneCameraZoom.value(key, 1.0f), minimum, maximum));
        pipelineOrchestrator_->CancelCameraReconnect();
    }
    if (cameraIntent_.FillStartupIdentity(currentCameraAccelerationKey_,selectedCameraIndex_))
        settingsController_->InitializeLegacyCameraIdentity(selectedCameraIndex_,currentCameraAccelerationKey_);
    if (cameraIntent_.TemporaryOwner().isEmpty()) {
        auto& saved = settingsController_->MutableSettings();
        saved.cameraFormatStableId = cameraIntent_.Requested().identity.formatStableId;
        cameraIntent_.RememberAdoptedFormat(startingCameraIntentGeneration_,saved.cameraFormatStableId);
        const auto working = saved.cameraWorkingSets.constFind(currentCameraAccelerationKey_);
        if (working != saved.cameraWorkingSets.cend()) SetRotationQuarterTurns(working->rotationQuarterTurns);
        else if (saved.cameraWorkingSets.size() < 64)
            saved.cameraWorkingSets.insert(currentCameraAccelerationKey_, {saved.cameraFormatStableId, CameraOriginalRotationQuarterTurns()});
    }
    cameraFramePresented_ = false;
    pendingSceneCaptureClock100ns_.reset();
    currentCameraCaptureClock100ns_ = -1;
    currentCaptureAccelerated_ =
        mediaCapture_.AccelerationMode() ==
        CaptureAccelerationMode::Accelerated;
    currentCaptureZeroCopyActive_ = false;
    const bool forceCopyRung =
        qEnvironmentVariableIntValue(
            "OKUFLOW_FORCE_CAPTURE_COPY_RUNG") != 0;
    captureZeroCopyAvailable_ =
        currentCaptureAccelerated_ && !forceCopyRung;
    captureHandoffPolicy_.Reset();
    captureZeroCopyStatusPersisted_ = false;
    captureZeroCopyFailureReason_ =
        forceCopyRung
            ? QStringLiteral(
                  "The direct GPU rung was disabled by the diagnostic "
                  "OKUFLOW_FORCE_CAPTURE_COPY_RUNG setting.")
            : QString{};
    if (!currentCaptureAccelerated_ &&
        !currentCameraAccelerationKey_.isEmpty()) {
        auto& compatibility =
            settingsController_->MutableSettings().cameraAcceleration[
                currentCameraAccelerationKey_];
        compatibility.lastRung = QStringLiteral("compatibility");
        compatibility.decidedOn =
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        SavePersistentSettings();
    }
    RefreshCameraFormats(static_cast<size_t>(selectedCameraIndex_));
    if (uiState_->cameraFormatNoticeLabel_) {
        const QString notice =
            QString::fromStdString(mediaCapture_.FormatNotice());
        SetLiveText(uiState_->cameraFormatNoticeLabel_, notice,
                    notice.isEmpty() ? LivePoliteness::kSilent
                                     : LivePoliteness::kPolite,
                    QStringLiteral("Camera format notice"));
        uiState_->cameraFormatNoticeLabel_->setVisible(!notice.isEmpty());
    }
    lastCameraError_.clear();
    if (startupCameraReadyMs_ < 0) {
        startupCameraReadyMs_ = startupTimer_.elapsed();
        qInfo() << "Startup timing: camera ready" << startupCameraReadyMs_ << "ms";
    }
    UpdateKeystoneTrackingUi();
    UpdateCameraAccelerationUi();
    UpdateProcessingStatusLabel();
    return true;
}

void OkuFlowApp::StopCameraCaptureAtExit() {
    const bool atProcessExit = true;
    if (controlTarget_) controlTarget_->CancelObservations();
    if (controlTarget_) controlTarget_->CancelPhotoReadback();
    if (controlService_) controlService_->SourceChanged();
    CancelPendingAssistantCaptures();
    pendingSceneCaptureClock100ns_.reset();
    currentCameraCaptureClock100ns_ = -1;
    const bool startupWasPending = cameraStartupPending_;
    if (pendingCameraStartupCancel_) pendingCameraStartupCancel_->store(true);
    pendingCameraStartupCancel_.reset();
    cameraStartupPending_ = false;
    pendingCameraStartupError_.clear();
    if (!atProcessExit && uiState_) {
        if (uiState_->cameraCombo_) uiState_->cameraCombo_->setEnabled(true);
        if (uiState_->cameraFormatCombo_) uiState_->cameraFormatCombo_->setEnabled(true);
        UpdateCameraAccelerationUi();
    }
    ++cameraSessionId_;
    const auto retiredIngress = std::move(cameraIngress_);
    if (retiredIngress) {
        std::scoped_lock lock(retiredIngress->mutex);
        retiredIngress->accepting = false;
        retiredIngress->receiver = nullptr;
    }
    const bool captureStopped = mediaCapture_.StopCapture([this, atProcessExit](bool quiesced) {
        if (cudaSurface_) {
            const bool producerSafe = quiesced &&
                (!presenter_ || !presenter_->IsFaulted());
            const bool consumerSafe = producerSafe && cudaSurface_->WaitForIdle();
            if (consumerSafe) cudaSurface_->ResetCaptureInterop(atProcessExit);
            else cudaSurface_->AbandonCaptureInterop();
        }
    });
    if (!captureStopped && retiredIngress) {
        // A timed-out driver may still reference any queued sample. Keep the
        // disconnected ingress alive until process exit without holding a UI
        // pointer, even if its last callback eventually returns.
        retiredIngress->retainedAfterTimeout = retiredIngress;
        if (deferredGpuCameraFrame_) {
            std::scoped_lock lock(retiredIngress->mutex);
            retiredIngress->frames.push_back(std::move(*deferredGpuCameraFrame_));
        }
    }
    if (!captureStopped && !atProcessExit) {
        ShowStatusMessage(QStringLiteral(
            "Camera did not stop in time. Restart OkuFlow before changing cameras."), 15000);
    }
    if (captureStopped && !startupWasPending && settingsController_ &&
        settingsController_->MutableSettings().cameraAccelerationAttempt ==
            currentCameraAccelerationKey_) {
        // Reaching this point means the capture thread and driver stopped
        // cleanly. A process/driver hang never reaches this clear, so the
        // persisted marker still identifies an incomplete accelerated start
        // on the next launch.
        settingsController_->MutableSettings()
            .cameraAccelerationAttempt.clear();
        if (uiState_ && assistiveManager_) {
            SavePersistentSettings();
        }
    }
    cameraActive_ = false;
    cameraFramePresented_ = false;
    presentationBuffer_.clear();
    presentationWidth_ = 0;
    presentationHeight_ = 0;
    currentCaptureAccelerated_ = false;
    currentCaptureZeroCopyActive_ = false;
    captureZeroCopyAvailable_ = true;
    captureHandoffPolicy_.Reset();
    captureZeroCopyStatusPersisted_ = false;
    captureZeroCopyFailureReason_.clear();

    deferredGpuCameraFrame_.reset();
    deferredGpuSequence_.reset();
    deferredGpuWaitTimer_.invalidate();

    portableCamera_.Reset();
    cpuPipeline_.ResetTemporalHistory();
    if (cudaSurface_ && !cudaSurface_->IsFaulted()) {
        cudaSurface_->ResetTemporalHistory();
        cudaSurface_->ResetStabilization();
        cudaSurface_->ResetKeystone();
        cudaSurface_->ResetTextClarityHistory();
    }
    ++uctWarpRevision_;
    UpdateKeystoneTrackingUi();
    processedFrameWidth_ = 0;
    processedFrameHeight_ = 0;
    cpuSceneBuffer_.clear();
    cpuSceneWidth_ = 0;
    cpuSceneHeight_ = 0;
    cpuSceneReady_ = false;
    UpdateProcessingStatusLabel();
}

void OkuFlowApp::HandleCameraStartFailure(const QString& message) {
    qWarning() << "Camera start failed:" << message;
    lastCameraError_ = message;
    StopCameraCapture();
    UpdateProcessingStatusLabel();
    if (mainWindow_) {
        QMessageBox::warning(mainWindow_.get(), QStringLiteral("Camera Error"), message);
    }
}

void OkuFlowApp::HandleCameraRuntimeFailure(uint64_t captureSession, const QString& message) {
    if (captureSession == cameraSessionId_ && cameraStartupPending_) {
        pendingCameraStartupError_ = message;
        return;
    }
    // Never surface a modal dialog while the automatic reconnect is running:
    // popping one up mid-lecture would steal focus from the student.
    if (pipelineOrchestrator_->IsCameraReconnectPending()) {
        return;
    }
    if (captureSession != cameraSessionId_ || !cameraActive_) {
        return;
    }

    qWarning() << "Camera runtime failure:" << message;
    lastCameraError_ = message;

    if (currentCaptureAccelerated_ &&
        mediaCapture_.ConsumeAccelerationRejected()) {
        auto& persistent = settingsController_->MutableSettings();
        settings::CameraAccelerationSetting& acceleration =
            persistent.cameraAcceleration[currentCameraAccelerationKey_];
        acceleration.reason =
            QStringLiteral(
                "GPU camera acceleration did not produce a usable startup "
                "image, so OkuFlow switched to compatibility mode.");
        acceleration.decidedOn =
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        if (acceleration.mode ==
            settings::CameraAccelerationMode::Automatic) {
            acceleration.automaticFallback = true;
        }
        persistent.cameraAccelerationAttempt.clear();
        const int cameraIndex = selectedCameraIndex_;
        SavePersistentSettings();
        StopCameraCapture();
        if (cameraIndex >= 0 &&
            StartCameraCapture(
                static_cast<size_t>(cameraIndex), false, true)) {
            ShowStatusMessage(
                QStringLiteral(
                    "Camera switched to compatibility mode because the "
                    "accelerated startup image was not usable."),
                10000);
            return;
        }
    }

    // Mid-stream device loss is handled by the reconnect state machine instead
    // of an error dialog; the flag is also polled from OnFrameTick in case the
    // tick sees it first.
    if (mediaCapture_.ConsumeDeviceLost()) {
        BeginCameraReconnect();
        return;
    }

    StopCameraCapture();
    UpdateProcessingStatusLabel();
    if (mainWindow_) {
        QMessageBox::warning(mainWindow_.get(), QStringLiteral("Camera Error"), message);
    }
}

// Camera reconnect state machine. Entered on mid-stream device loss; driven
// from OnFrameTick with QDateTime-based backoff (2s/4s/8s), no blocking
// sleeps, no modal dialogs. Gives up after ~30 seconds.
void OkuFlowApp::BeginCameraReconnect() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!pipelineOrchestrator_->BeginCameraReconnect(now)) {
        // A reopened reader failed before presenting video. Keep the original
        // deadline and retire this attempt; opening alone is not reconnection.
        if (cameraActive_) {
            StopCameraCapture();
            pipelineOrchestrator_->ScheduleCameraReconnectRetry(now);
            UpdateProcessingStatusLabel();
        }
        return;
    }
    qWarning() << "Camera connection lost; reconnecting automatically";
    const bool phone = selectedCameraIndex_ >= 0 &&
        static_cast<size_t>(selectedCameraIndex_) < cameras_.size() &&
        !cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial.empty();
    if (phone) {
        phoneRetries_[cameras_[static_cast<size_t>(selectedCameraIndex_)].phoneSerial]
            .Failed(static_cast<std::int64_t>(GetTickCount64()));
    }
    lastCameraError_ = QStringLiteral("Reconnecting to camera…");
    StopCameraCapture();
    UpdateProcessingStatusLabel();
    if (phone) QTimer::singleShot(100, this, &OkuFlowApp::StartFallbackCamera);
}

void OkuFlowApp::DriveCameraReconnect() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!pipelineOrchestrator_->IsCameraReconnectPending()) return;
    const std::wstring targetLink = cameraIntent_.Requested().identity.symbolicLink.toStdWString();
    if (targetLink.starts_with(L"okuflow-phone:")) return; // phone has separate retry ownership
    // Expiry also applies while opening or waiting for the first video frame;
    // a successful reader activation must not renew this recovery window.
    if (pipelineOrchestrator_->CameraReconnectExpired(now)) {
        pipelineOrchestrator_->CancelCameraReconnect();
        if (pendingCameraStart_ && pendingCameraStart_->origin == agent::CameraSourceOrigin::Reconnect)
            pendingCameraStart_.reset();
        if (cameraIntent_.Requested().origin == agent::CameraSourceOrigin::Reconnect &&
            (cameraActive_ || cameraStartupPending_)) StopCameraCapture();
        const std::string detail = mediaCapture_.LastError();
        lastCameraError_ = !detail.empty()
            ? QString::fromStdString(detail)
            : QStringLiteral("The camera did not come back. Check the connection, then pick it "
                             "again from the camera list.");
        qWarning() << "Camera reconnect gave up:" << lastCameraError_;
        ShowStatusMessage(lastCameraError_, 15000,
                          LivePoliteness::kAssertive);
        return;
    }

    if (!pipelineOrchestrator_->CameraReconnectDue(now) || cameraActive_ ||
        cameraStartupPending_ || cameraStopPending_ ||
        (startupWorkers_ && startupWorkers_->active.load()!=0)) return;
    // Wait for video from an adopted reader; never reopen it on every idle tick.
    // Physical activation stays on the startup worker.
    int matchIndex = -1;
    if (!targetLink.empty()) {
        for (size_t i = 0; i < cameras_.size(); ++i) {
            if (cameras_[i].symbolicLink == targetLink) {
                matchIndex = static_cast<int>(i);
                break;
            }
        }
    }

    if (matchIndex >= 0 && StartCameraCapture(static_cast<size_t>(matchIndex), false,false,false,agent::CameraSourceOrigin::Reconnect)) {
        // Accepted is not ready. Completion owns retry/cancel and updates
        // the mode list only after the worker's reader has been adopted.
        return;
    }

    pipelineOrchestrator_->ScheduleCameraReconnectRetry(now);

    // The orchestrator schedules 2s/4s/8s retry backoff.
}




} // namespace okuflow

#endif // _WIN32
