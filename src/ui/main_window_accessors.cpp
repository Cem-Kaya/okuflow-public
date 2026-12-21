#ifdef _WIN32

#include "main_window_internal.hpp"

namespace okuflow {

void MainWindow::setApp(OkuFlowApp* app)
{
    app_ = app;
}

RenderWidget* MainWindow::renderWidget() const
{
    return renderWidget_;
}

QComboBox* MainWindow::cameraCombo() const { return cameraCombo_; }

void MainWindow::setCameraDevices(const QStringList& names, int selectedCamera)
{
    const QString fileType = fileSourceType();
    const bool phonePending = cameraCombo_->currentData() == QStringLiteral("phone");
    const QSignalBlocker blocker(cameraCombo_);
    cameraCombo_->clear();
    cameraCombo_->addItems(names);
    cameraCombo_->addItem(QStringLiteral("OkuFlow Camera · ") +
        TranslateUi(QStringLiteral("Automatic (recommended)")), QStringLiteral("phone"));
    cameraCombo_->addItem(TranslateUi(QStringLiteral("View video or picture")), QStringLiteral("video"));
    cameraCombo_->addItem(TranslateUi(QStringLiteral("View PDF")), QStringLiteral("pdf"));
    cameraCombo_->setCurrentIndex(!fileType.isEmpty() ? cameraCombo_->findData(fileType)
        : phonePending ? cameraCombo_->findData(QStringLiteral("phone"))
        : selectedCamera >= 0 && selectedCamera < names.size() ? selectedCamera : -1);
    UpdateCameraSourceUi();
}

bool MainWindow::videoSourceSelected() const
{
    return !fileSourceType().isEmpty();
}

QString MainWindow::fileSourceType() const
{
    const auto type = cameraCombo_ ? cameraCombo_->currentData().toString() : QString();
    return type == "video" || type == "pdf" ? type : QString();
}

void MainWindow::setVideoSourceSelected(bool selected, int cameraIndex)
{
    setFileSourceSelected(selected ? QStringLiteral("video") : QString(), cameraIndex);
}

void MainWindow::setFileSourceSelected(const QString& type, int cameraIndex)
{
    const QSignalBlocker blocker(cameraCombo_);
    const int videoIndex = cameraCombo_->findData(QStringLiteral("video"));
    const int target = !type.isEmpty() ? cameraCombo_->findData(type)
        : cameraIndex >= 0 && cameraIndex < videoIndex ? cameraIndex : -1;
    if (cameraCombo_->currentIndex() != target) cameraCombo_->setCurrentIndex(target);
    UpdateCameraSourceUi();
}

void MainWindow::setDocumentText(const QString& text) {
    if (documentText_->toPlainText() != text) documentText_->setPlainText(text);
    documentText_->setVisible(!text.isEmpty());
}

void MainWindow::UpdateCameraSourceUi()
{
    const bool video = videoSourceSelected();
    openVideoButton_->setVisible(video);
    const auto type = fileSourceType();
    const auto source = type == "pdf" ? QStringLiteral("Select PDF") : QStringLiteral("Select video or picture");
    SetLiveTranslationSource(openVideoButton_, source);
    RetranslateWidget(openVideoButton_);
    cameraFormatControls_->setVisible(!video && cameraCombo_->currentData() != QStringLiteral("phone"));
    if (video) {
        phoneLightButton_->hide();
        phoneZoomControls_->hide();
    }
}
QPushButton* MainWindow::phoneLightButton() const { return phoneLightButton_; }
void MainWindow::setPhoneZoomControls(bool visible, bool enabled, float minimum, float maximum, float requested)
{
    phoneZoomControls_->setVisible(visible);
    phoneZoomControl_->setEnabled(enabled);
    const QSignalBlocker blocker(phoneZoomControl_);
    phoneZoomControl_->setRange(minimum, maximum);
    if (!phoneZoomControl_->hasFocus()) phoneZoomControl_->setValue(requested);
}
QComboBox* MainWindow::microphoneCombo() const { return microphoneCombo_; }
QListWidget* MainWindow::presetList() const { return presetList_; }
bool MainWindow::moreQuickModesShown() const { return moreQuickModesButton_->isChecked(); }
QLabel* MainWindow::presetDescriptionLabel() const { return presetDescriptionLabel_; }
QPushButton* MainWindow::promotePresetButton() const { return promotePresetButton_; }
QCheckBox* MainWindow::blackWhiteCheckbox() const { return bwCheckbox_; }
QSlider* MainWindow::blackWhiteSlider() const { return bwSlider_; }
QCheckBox* MainWindow::zoomCheckbox() const { return zoomCheckbox_; }
QSlider* MainWindow::zoomSlider() const { return zoomSlider_; }
void MainWindow::setZoomRange(float fitZoom, float requestedZoom) {
    if (!zoomSlider_ || !std::isfinite(fitZoom) || fitZoom <= 0 || fitZoom > 1) return;
    const int minimum = std::clamp(static_cast<int>(std::ceil(fitZoom * kZoomSliderScale)), 1, kZoomSliderScale);
    const float effective = EffectiveFillZoom(requestedZoom, fitZoom);
    const int value = std::max(minimum, static_cast<int>(std::lround(effective * kZoomSliderScale)));
    if (zoomSlider_->property("okuflowFitZoom").toFloat() == fitZoom &&
        zoomSlider_->property("okuflowRequestedZoom").toFloat() == requestedZoom &&
        zoomSlider_->minimum() == minimum && zoomSlider_->value() == value) return;
    const QSignalBlocker blocker(zoomSlider_);
    zoomSlider_->setProperty("okuflowFitZoom", fitZoom);
    zoomSlider_->setProperty("okuflowRequestedZoom", requestedZoom);
    zoomSlider_->setMinimum(minimum);
    zoomSlider_->setValue(value);
    SetLiveText(zoomValueLabel_, QLocale().toString(effective, 'f', 2) + QStringLiteral("×"),
                LivePoliteness::kSilent, QStringLiteral("Zoom"));
}
QPushButton* MainWindow::debugButton() const { return debugButton_; }
QComboBox* MainWindow::rotationCombo() const { return rotationCombo_; }
QComboBox* MainWindow::viewportRateCombo() const { return viewportRateCombo_; }
QComboBox* MainWindow::viewportFitCombo() const { return viewportFitCombo_; }
QComboBox* MainWindow::cameraAccelerationCombo() const {
    return cameraAccelerationCombo_;
}
QLabel* MainWindow::cameraAccelerationStatusLabel() const {
    return cameraAccelerationStatusLabel_;
}
QPushButton* MainWindow::testCameraAccelerationButton() const {
    return testCameraAccelerationButton_;
}
QComboBox* MainWindow::recordingCanvasCombo() const {
    return recordingCanvasCombo_;
}
void MainWindow::setLiveRecapMinutes(int minutes) {
    const QSignalBlocker blocker(liveRecapMinutesCombo_);
    liveRecapMinutesCombo_->setCurrentIndex(liveRecapMinutesCombo_->findData(std::clamp(minutes,1,5)));
    setLiveRecapEstimate(liveRecapEstimateBitrate_);
}
void MainWindow::setLiveRecapEstimate(std::uint32_t bitrate) {
    liveRecapEstimateBitrate_=bitrate;
    const int minutes=liveRecapMinutesCombo_->currentData().toInt();
    const QLocale locale;
    const QString amount=bitrate?locale.toString(qint64(bitrate)*60*minutes/8/1'000'000)
        :QStringLiteral("%1–%2").arg(locale.toString(minutes*60),locale.toString(minutes*120));
    const auto source=QStringLiteral("Estimated video history: %1 MB").arg(amount);
    SetLiveText(liveRecapEstimateLabel_,source,LivePoliteness::kSilent);
    SetLiveAccessibleDescription(liveRecapMinutesCombo_,source);
}
void MainWindow::refreshSystemLanguageItem()
{
    if (!applicationLanguageCombo_ || applicationLanguageCombo_->count() == 0) {
        return;
    }
    applicationLanguageCombo_->setItemText(
        0,
        TranslateUi(QStringLiteral("System default (%1)"))
            .arg(AppLanguageNativeName(AppLanguageFromSystemLocale())));
}

QComboBox* MainWindow::applicationLanguageCombo() const {
    return applicationLanguageCombo_;
}
QComboBox* MainWindow::cameraFormatCombo() const { return cameraFormatCombo_; }
QLabel* MainWindow::cameraFormatNoticeLabel() const { return cameraFormatNoticeLabel_; }
QCheckBox* MainWindow::zoomWheelAccelerationCheckbox() const {
    return zoomWheelAccelerationCheckbox_;
}
QCheckBox* MainWindow::focusMarkerCheckbox() const { return focusMarkerCheckbox_; }
QSlider* MainWindow::zoomCenterXSlider() const { return zoomCenterXSlider_; }
QSlider* MainWindow::zoomCenterYSlider() const { return zoomCenterYSlider_; }
QCheckBox* MainWindow::joystickCheckbox() const { return joystickCheckbox_; }
QToolButton* MainWindow::controlsToggleButton() const { return controlsToggleButton_; }
QWidget* MainWindow::controlsContainer() const { return controlsContainer_; }
QCheckBox* MainWindow::blurCheckbox() const { return blurCheckbox_; }
QSlider* MainWindow::blurSigmaSlider() const { return blurSigmaSlider_; }
QSlider* MainWindow::blurRadiusSlider() const { return blurRadiusSlider_; }
QLabel* MainWindow::blurSigmaValueLabel() const { return blurSigmaValueLabel_; }
QLabel* MainWindow::blurRadiusValueLabel() const { return blurRadiusValueLabel_; }
QPushButton* MainWindow::capturePhotoButton() const { return capturePhotoButton_; }
QPushButton* MainWindow::recordButton() const { return recordButton_; }
QPushButton* MainWindow::annotationButton() const { return annotationButton_; }
AnnotationOverlay* MainWindow::annotationOverlay() const { return annotationOverlay_; }
QCheckBox* MainWindow::temporalSmoothCheckbox() const { return temporalSmoothCheckbox_; }
QSlider* MainWindow::temporalSmoothSlider() const { return temporalSmoothSlider_; }
QLabel* MainWindow::temporalSmoothValueLabel() const { return temporalSmoothValueLabel_; }
QCheckBox* MainWindow::vlmAssistCheckbox() const { return vlmAssistCheckbox_; }
QCheckBox* MainWindow::assistiveOverlayCheckbox() const { return assistiveOverlayCheckbox_; }
void MainWindow::focusAgentApproval()
{
    for (auto* focus=QApplication::focusWidget();focus;focus=focus->parentWidget()) {
        auto* overlay=qobject_cast<AssistiveOverlay*>(focus);
        if (overlay && overlay->agentControlPanel()->hasPendingApproval()) {
            overlay->chatView()->FocusApproval(overlay->agentControlPanel()->approvalDenyButton());
            return;
        }
    }
    if (!agentControlPanel_ || !agentControlPanel_->hasPendingApproval()) return;
    setUiHidden(false);
    advancedModeButton_->setChecked(true);
    advancedTabs_->setCurrentIndex(1);
    assistantChatView_->FocusApproval(agentControlPanel_->approvalDenyButton());
}
QCheckBox* MainWindow::spatialSharpenCheckbox() const { return spatialSharpenCheckbox_; }
QComboBox* MainWindow::spatialBackendCombo() const { return spatialBackendCombo_; }
QSlider* MainWindow::spatialSharpnessSlider() const { return spatialSharpnessSlider_; }
QLabel* MainWindow::spatialSharpnessValueLabel() const { return spatialSharpnessValueLabel_; }
QLabel* MainWindow::processingStatusLabel() const { return processingStatusLabel_; }
QLabel* MainWindow::performanceDiagnosticsLabel() const
{
    return performanceDiagnosticsLabel_;
}
QAbstractButton* MainWindow::simpleModeButton() const { return simpleModeButton_; }
QAbstractButton* MainWindow::advancedModeButton() const { return advancedModeButton_; }
QPushButton* MainWindow::explainNowButton() const { return explainNowButton_; }
void MainWindow::rotateAnnotationsClockwise(int quarterTurns)
{
    if (annotationOverlay_) annotationOverlay_->RotateClockwise(quarterTurns);
}

void MainWindow::setAnnotationPreferences(const QColor& color,
                                          int widthPixels,
                                          bool captureOnExit,
                                          bool dashed,
                                          const QString& shapeKind,
                                          int textSizePixels)
{
    if (annotationCaptureOnExitCheckbox_) {
        const QSignalBlocker blocker(annotationCaptureOnExitCheckbox_);
        annotationCaptureOnExitCheckbox_->setChecked(captureOnExit);
    }
    if (annotationOverlay_) {
        annotationOverlay_->SetPreferences(color,
                                           widthPixels,
                                           captureOnExit,
                                           dashed,
                                           shapeKind,
                                           textSizePixels);
    }
}

void MainWindow::setAnnotationViewTransform(const ViewTransform& transform)
{
    if (annotationOverlay_) {
        annotationOverlay_->SetViewTransform(transform);
    }
}

void MainWindow::setDocumentAnnotationMode(bool enabled)
{
    if (!annotationOverlay_) return;
    annotationOverlay_->SetDocumentInk(enabled);
    capturePhotoButton_->setToolTip(enabled ? QStringLiteral("Save document") : QStringLiteral("Capture original and processed photos"));
    SetLiveAccessibleDescription(capturePhotoButton_, enabled ? QStringLiteral("Save document") : QStringLiteral("Capture original and processed photos"));
    SetThemedIcon(capturePhotoButton_,enabled ? QStringLiteral(":/okuflow/icons/save.svg") : QStringLiteral(":/okuflow/icons/camera.svg"));
    UpdateSimpleChromeGeometry();
    RetranslateWidget(capturePhotoButton_);
}

void MainWindow::setAnnotationMode(bool enabled, std::optional<AnnotationTool> initialTool, bool preserveFocus)
{
    if (!annotationOverlay_ || !annotationButton_) {
        return;
    }
    if (!enabled) {
        annotationOverlay_->CommitPendingText();
    }
    changingAnnotationMode_ = true;
    annotationButton_->setChecked(enabled);
    changingAnnotationMode_ = false;
    annotationOverlay_->SetActive(enabled, initialTool, initialTool.has_value(), preserveFocus);
    if (uiHidden_) {
        annotationOverlay_->hide();
        return;
    }
    if (enabled) {
        chromePinned_ = true;
        RevealSimpleChrome();
        // The annotation canvas is a transparent top-level tool window. Keep
        // the persistent action bar above it so visible Photo, Record/Stop,
        // Explain, Read, and Draw controls remain clickable in both modes.
        if (bottomRightPanel_) {
            bottomRightPanel_->show();
            bottomRightPanel_->raise();
        }
        RaiseChromeAboveCanvas();
    } else {
        chromePinned_ = false;
        if (!preserveFocus) annotationButton_->setFocus(Qt::OtherFocusReason);
        if (isSimpleMode()) {
            simpleChromeIdleTimer_->start();
        }
    }
}
QCheckBox* MainWindow::stabilizationCheckbox() const { return stabilizationCheckbox_; }
QCheckBox* MainWindow::bumpHoldCheckbox() const {
    return bumpHoldCheckbox_;
}
QCheckBox* MainWindow::keystoneCheckbox() const { return keystoneCheckbox_; }
QCheckBox* MainWindow::autoContrastCheckbox() const { return autoContrastCheckbox_; }
QSlider* MainWindow::autoContrastStrengthSlider() const { return autoContrastStrengthSlider_; }
QCheckBox* MainWindow::simpleTextClarityCheckbox() const { return simpleTextClarityCheckbox_; }
QCheckBox* MainWindow::textClarityCheckbox() const { return textClarityCheckbox_; }
QCheckBox* MainWindow::backgroundFlattenCheckbox() const { return backgroundFlattenCheckbox_; }
QSlider* MainWindow::backgroundFlattenStrengthSlider() const { return backgroundFlattenStrengthSlider_; }
QCheckBox* MainWindow::adaptiveBinarizationCheckbox() const { return adaptiveBinarizationCheckbox_; }
QSlider* MainWindow::sauvolaStrengthSlider() const { return sauvolaStrengthSlider_; }
QSlider* MainWindow::binarizationSoftnessSlider() const { return binarizationSoftnessSlider_; }
QComboBox* MainWindow::textPolarityCombo() const { return textPolarityCombo_; }
QSlider* MainWindow::strokeWeightSlider() const { return strokeWeightSlider_; }
QCheckBox* MainWindow::smartSharpenCheckbox() const { return smartSharpenCheckbox_; }
QSlider* MainWindow::smartSharpenStrengthSlider() const { return smartSharpenStrengthSlider_; }
QCheckBox* MainWindow::claheCheckbox() const { return claheCheckbox_; }
QSlider* MainWindow::claheClipLimitSlider() const { return claheClipLimitSlider_; }
QCheckBox* MainWindow::twoColorTextCheckbox() const { return twoColorTextCheckbox_; }
QCheckBox* MainWindow::textHysteresisCheckbox() const { return textHysteresisCheckbox_; }
QSlider* MainWindow::textHysteresisStrengthSlider() const { return textHysteresisStrengthSlider_; }
QCheckBox* MainWindow::selectiveSharpenCheckbox() const { return selectiveSharpenCheckbox_; }
QCheckBox* MainWindow::focusDetectionCheckbox() const { return focusDetectionCheckbox_; }
QSlider* MainWindow::focusThresholdSlider() const { return focusThresholdSlider_; }
QCheckBox* MainWindow::glareSuppressionCheckbox() const { return glareSuppressionCheckbox_; }
QSlider* MainWindow::glareSuppressionStrengthSlider() const { return glareSuppressionStrengthSlider_; }
QCheckBox* MainWindow::mlTextSuperResolutionCheckbox() const { return mlTextSuperResolutionCheckbox_; }
QSlider* MainWindow::mlTextSuperResolutionStrengthSlider() const { return mlTextSuperResolutionStrengthSlider_; }
QCheckBox* MainWindow::mlTextSuperResolutionPrefer2xCheckbox() const {
    return mlTextSuperResolutionPrefer2xCheckbox_;
}
QCheckBox* MainWindow::mlTextSuperResolutionUltra1440pCheckbox() const {
    return mlTextSuperResolutionUltra1440pCheckbox_;
}
ColorSchemePicker* MainWindow::displayColorPicker() const { return displayColorPicker_; }
QSlider* MainWindow::contrastSlider() const { return contrastSlider_; }
QSlider* MainWindow::brightnessSlider() const { return brightnessSlider_; }
QPushButton* MainWindow::aiSettingsButton() const { return aiSettingsButton_; }
QPushButton* MainWindow::openNotesButton() const { return openNotesButton_; }
QPushButton* MainWindow::setupAssistantButton() const { return setupAssistantButton_; }

void MainWindow::setMaxineRuntimeInstalled(bool installed)
{
    maxineRuntimeInstalled_ = installed;
#if OKUFLOW_ENABLE_TEXT_SR
    if (mlTextSuperResolutionCheckbox_) {
        mlTextSuperResolutionCheckbox_->setEnabled(installed);
        mlTextSuperResolutionCheckbox_->setToolTip(
            installed
                ? QStringLiteral("Use NVIDIA Video Effects SuperRes at 1.33x zoom and above; "
                                 "falls back to NIS automatically")
                : QStringLiteral("NVIDIA Video Effects runtime is not installed; "
                                 "open Setup & Downloads"));
    }
    if (mlTextSuperResolutionStrengthSlider_) {
        mlTextSuperResolutionStrengthSlider_->setEnabled(
            installed && mlTextSuperResolutionCheckbox_ &&
            mlTextSuperResolutionCheckbox_->isChecked());
    }
    if (mlTextSuperResolutionPrefer2xCheckbox_) {
        mlTextSuperResolutionPrefer2xCheckbox_->setEnabled(
            installed && mlTextSuperResolutionCheckbox_ &&
            mlTextSuperResolutionCheckbox_->isChecked());
    }
    if (mlTextSuperResolutionUltra1440pCheckbox_) {
        mlTextSuperResolutionUltra1440pCheckbox_->setEnabled(
            installed && mlTextSuperResolutionCheckbox_ &&
            mlTextSuperResolutionCheckbox_->isChecked());
    }
    if (!installed && mlTextSuperResolutionStatusLabel_) {
        setSuperResStatus(QStringLiteral("Runtime not installed; use Setup & Downloads"),
                          false);
    }
#else
    Q_UNUSED(installed);
    if (mlTextSuperResolutionCheckbox_) {
        mlTextSuperResolutionCheckbox_->setEnabled(false);
        mlTextSuperResolutionCheckbox_->setToolTip(
            QStringLiteral("Unavailable in this build; NVIDIA Super Resolution "
                           "support was not compiled"));
    }
    if (mlTextSuperResolutionStrengthSlider_) {
        mlTextSuperResolutionStrengthSlider_->setEnabled(false);
    }
    if (mlTextSuperResolutionPrefer2xCheckbox_) {
        mlTextSuperResolutionPrefer2xCheckbox_->setEnabled(false);
    }
    if (mlTextSuperResolutionUltra1440pCheckbox_) {
        mlTextSuperResolutionUltra1440pCheckbox_->setEnabled(false);
    }
    if (mlTextSuperResolutionStatusLabel_) {
        setSuperResStatus(QStringLiteral("Unavailable in this build"), false);
    }
#endif

    if (!maxineAttribution_) {
        return;
    }
    const QString status = installed
                               ? QStringLiteral("NVIDIA Video Effects runtime installed")
                               : QStringLiteral("NVIDIA Video Effects runtime not installed; use Setup & Downloads");
    maxineAttribution_->setToolTip(status);
    maxineAttribution_->setAccessibleDescription(status);
}

bool MainWindow::isMaxineRuntimeInstalled() const
{
    return maxineRuntimeInstalled_;
}

void MainWindow::ShowHelpDialog()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("OkuFlow Help"));
    dialog.setWindowIcon(windowIcon());
    dialog.setModal(true);
    dialog.setMinimumSize(520, 420);

    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(14, 14, 14, 14);
    layout->setSpacing(10);

    auto* guide = new QTextBrowser(&dialog);
    guide->setAccessibleName(QStringLiteral("OkuFlow controls and features guide"));
    guide->setOpenExternalLinks(false);
    guide->setHtml(TranslateUi(QStringLiteral(
        "<h2>Controls</h2>"
        "<p><b>Simple</b> maximizes the camera view. Use the corner carousel "
        "or number keys 1 through 9 to change quick modes.</p>"
        "<p><b>Hide UI</b> or <b>Ctrl+H</b> clears controls and the assistant from "
        "the camera view. <b>Show UI</b> restores them and the existing answer.</p>"
        "<p><b>Advanced</b> opens detailed image and Assistant settings. Drag "
        "the divider at the panel edge to resize it.</p>"
        "<p>Drag the camera view to pan. Use Ctrl plus the mouse wheel to zoom. "
        "Enable <b>Virtual Joystick</b> under <b>Settings &gt; View and navigation</b> "
        "for an on-screen movement control.</p>"
        "<p>Photo saves original and processed versions. Record saves Original video. Explain "
        "describes the scene; Read recognizes text. Press <b>Ctrl+Shift+O</b> "
        "to open the folder containing your OkuFlow files.</p>"
        "<h2>Features</h2>"
        "<p><b>Text Clarity</b> combines document cleanup, local contrast, "
        "sharpening, and stable text edges. <b>Display Colors</b> provides "
        "reading palettes and custom color schemes.</p>"
        "<p><b>NVIDIA Super Resolution</b> improves zoomed detail when the "
        "optional NVIDIA Video Effects runtime is installed.</p>"
        "<p><b>Text reading and Assistant</b> can read text, explain the view, answer "
        "follow-up questions, and add results to lecture notes.</p>")));
    layout->addWidget(guide, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void MainWindow::setSuperResStatus(const QString& status,
                                   bool active,
                                   bool performanceLimited)
{
    if (!mlTextSuperResolutionStatusLabel_) {
        return;
    }
    SetLiveText(mlTextSuperResolutionStatusLabel_, status,
                LivePoliteness::kSilent,
                QStringLiteral("NVIDIA Super Resolution status"));
    mlTextSuperResolutionStatusLabel_->setToolTip(status);
    mlTextSuperResolutionStatusLabel_->setAccessibleDescription(status);
    superResStatusKnown_ = true;
    superResStatusOff_ = status == QStringLiteral("Off");
    superResStatusActive_ = active;
    UpdateSuperResStatusStyle();
    if (mlTextSuperResolutionOverrideCheckbox_) {
        mlTextSuperResolutionOverrideCheckbox_->setVisible(
            maxineRuntimeInstalled_ &&
            (performanceLimited || mlTextSuperResolutionOverrideCheckbox_->isChecked()));
    }
}

void MainWindow::setSuperResPerformanceOverrideChecked(bool checked)
{
    if (!mlTextSuperResolutionOverrideCheckbox_) {
        return;
    }
    const QSignalBlocker blocker(mlTextSuperResolutionOverrideCheckbox_);
    mlTextSuperResolutionOverrideCheckbox_->setChecked(checked);
    if (!checked) {
        mlTextSuperResolutionOverrideCheckbox_->setVisible(false);
    }
}
QLabel* MainWindow::assistantConnectionLabel() const { return assistantConnectionLabel_; }
QLabel* MainWindow::assistantUsageLabel() const { return assistantUsageLabel_; }
QPushButton* MainWindow::assistantConnectButton() const { return assistantConnectButton_; }
QTextBrowser* MainWindow::assistantTranscript() const { return assistantTranscript_; }
QPlainTextEdit* MainWindow::assistantPromptEdit() const { return assistantPromptEdit_; }
QCheckBox* MainWindow::assistantAttachFrameCheckbox() const { return assistantAttachFrameCheckbox_; }
QPushButton* MainWindow::assistantSendButton() const { return assistantSendButton_; }
QPushButton* MainWindow::assistantStopButton() const { return assistantStopButton_; }
void MainWindow::RefreshControlReadouts()
{
    for(const auto& refresh:sliderReadoutRefreshers_)refresh();
}

QPushButton* MainWindow::assistantNewButton() const { return assistantNewButton_; }
QListWidget* MainWindow::assistantHistoryList() const { return assistantHistoryList_; }
QPushButton* MainWindow::assistantRenameButton() const { return assistantRenameButton_; }
QPushButton* MainWindow::assistantExportButton() const { return assistantExportButton_; }
QPushButton* MainWindow::assistantDeleteButton() const { return assistantDeleteButton_; }

void MainWindow::setKeystoneTrackingControls(bool active,
                                              bool available,
                                              bool paused,
                                              bool canStepBack,
                                              bool canStepForward,
                                              bool stepPending,
                                              int position,
                                              int count)
{
    const bool wasActive = keystoneTrackingActive_;
    const QString pauseText = paused ? QStringLiteral("Continue") : QStringLiteral("Stop");
    const bool geometryChanged = wasActive != active ||
                                 advancedKeystonePauseButton_->text() != pauseText;
    keystoneTrackingActive_ = active;

    const QString positionText = count > 0
                                     ? QStringLiteral(" Correction %1 of %2.")
                                           .arg(std::clamp(position, 1, count))
                                           .arg(count)
                                     : QString();
    const QString unavailable = QStringLiteral("GPU screen correction is unavailable.");
    const QString backTip = available
                                ? QStringLiteral("Previous screen correction.%1").arg(positionText)
                                : unavailable;
    const QString pauseTip = available
                                 ? (paused ? QStringLiteral("Continue automatic screen correction.%1")
                                           : QStringLiteral("Stop and hold the current screen correction.%1"))
                                       .arg(positionText)
                                 : unavailable;
    const QString nextTip = !available
                                ? unavailable
                                : stepPending
                                      ? QStringLiteral("Finding one new screen correction...")
                                      : QStringLiteral("Next screen correction, or find one new correction.%1")
                                            .arg(positionText);

    SetLiveText(advancedKeystonePauseButton_, pauseText,
                LivePoliteness::kSilent,
                QStringLiteral("Automatic screen correction"));
    keystonePaused_ = paused;
    const QIcon pauseIcon(ThemedIconFor(paused ? QStringLiteral(":/okuflow/icons/play.svg")
                                               : QStringLiteral(":/okuflow/icons/pause.svg")));
    advancedKeystonePauseButton_->setIcon(pauseIcon);
    simpleKeystonePauseButton_->setIcon(pauseIcon);

    const bool controlsEnabled = active && available;
    advancedKeystoneTrackingRow_->setEnabled(controlsEnabled);
    for (QPushButton* button : {simpleKeystoneBackButton_, advancedKeystoneBackButton_}) {
        button->setEnabled(controlsEnabled && canStepBack);
        button->setToolTip(backTip);
    }
    for (QPushButton* button : {simpleKeystonePauseButton_, advancedKeystonePauseButton_}) {
        button->setEnabled(controlsEnabled);
        button->setToolTip(pauseTip);
        button->setAccessibleName(paused ? QStringLiteral("Continue Automatic Screen Correction")
                                         : QStringLiteral("Stop Automatic Screen Correction"));
    }
    for (QPushButton* button : {simpleKeystoneNextButton_, advancedKeystoneNextButton_}) {
        button->setEnabled(controlsEnabled && paused && canStepForward && !stepPending);
        button->setToolTip(nextTip);
    }

    if (!active || !isSimpleMode()) {
        keystoneTrackingPanel_->hide();
    } else if (simpleChromeVisible_ && !uiHidden_) {
        keystoneTrackingPanel_->show();
        keystoneTrackingPanel_->raise();
        RaiseDialogsAboveChrome();
    }
    if (geometryChanged) {
        UpdateSimpleChromeGeometry();
    }
}

void MainWindow::setAvailableUpdate(const QString& version)
{
    if (!updateButton_ || availableUpdate_ == version) return;
    availableUpdate_ = version;
    if (!version.isEmpty()) {
        updateButton_->setToolTip(
            QStringLiteral("OkuFlow %1 is available. Select to update with WinGet.").arg(version));
        updateButton_->setAccessibleName(QStringLiteral("Update OkuFlow to %1").arg(version));
        updateButton_->setAccessibleDescription(
            QStringLiteral("OkuFlow closes, WinGet installs the update and OkuFlow opens again."));
        RetranslateWidget(updateButton_);
    }
    updateButton_->setVisible(!version.isEmpty());
    UpdateSimpleChromeGeometry();
    // Simple-mode chrome fades while the pointer rests, which would hide a
    // newly found update until the user happens to move the mouse. Reveal it
    // once per version; it fades again on the usual idle timeout.
    if (!version.isEmpty()) RevealSimpleChrome();
}

void MainWindow::setUpdateStatus(const QString& sourceText, bool canCheck)
{
    if (updateStatusLabel_) {
        updateStatusLabel_->setText(sourceText);
        updateStatusLabel_->setVisible(!sourceText.isEmpty());
        RetranslateWidget(updateStatusLabel_);
    }
    if (checkForUpdatesButton_) checkForUpdatesButton_->setEnabled(canCheck);
    if (automaticUpdatesCheckbox_) automaticUpdatesCheckbox_->setEnabled(canCheck);
}

} // namespace okuflow

#endif // _WIN32
