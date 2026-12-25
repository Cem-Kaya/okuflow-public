#ifdef _WIN32

#include "main_window_internal.hpp"

namespace okuflow {

void MainWindow::ActivatePresetRow(int row)
{
    if (!presetList_ || row < 0 || row >= presetList_->count()) {
        return;
    }

    QListWidgetItem* item = presetList_->item(row);
    gridBrowsing_ = false;
    presetList_->setCurrentRow(row);
    UpdateCurrentPresetUi(item, nullptr);
    emit quickModeActivated(row);
    if (isSimpleMode()) {
        ShowModeAnnouncement(item->data(Qt::AccessibleTextRole).toString(),
                             item->data(Qt::StatusTipRole).toString());
    }
    presetList_->scrollToItem(item, QAbstractItemView::PositionAtCenter);
    CloseModeGrid(false);
}

void MainWindow::ActivateRelativePreset(int offset)
{
    if (!presetList_ || presetList_->count() == 0) {
        return;
    }
    const int count = presetList_->count();
    // Arrow browsing is only a candidate. Carousel navigation starts from
    // the mode still displayed/applied when the grid was opened.
    int row = gridBrowsing_ ? gridOriginalRow_ : presetList_->currentRow();
    if (row < 0) {
        row = offset < 0 ? count - 1 : 0;
    } else {
        row = (row + offset + count) % count;
    }
    ActivatePresetRow(row);
}

void MainWindow::ToggleModeGrid()
{
    if (!modeGridPopup_ || uiHidden_) {
        return;
    }
    const bool show = !modeGridPopup_->isVisible();
    if (show) {
        emit quickModeOptionsChanged();
        gridOriginalRow_ = presetList_->currentRow();
        gridBrowsing_ = true;
        if (isSimpleMode()) {
            RevealSimpleChrome();
        } else if (bottomLeftPanel_) {
            bottomLeftPanel_->setWindowOpacity(1.0);
            bottomLeftPanel_->show();
            bottomLeftPanel_->raise();
        }
        simpleChromeIdleTimer_->stop();
        UpdateSimpleChromeGeometry();
        modeGridPopup_->show();
        modeGridPopup_->raise();
        detail::ActivateForFocus(modeGridPopup_);
        presetList_->setFocus(Qt::ShortcutFocusReason);
        if (QListWidgetItem* current = presetList_->currentItem()) {
            presetList_->scrollToItem(current, QAbstractItemView::PositionAtCenter);
        }
    } else {
        CloseModeGrid(true);
    }
}

void MainWindow::UpdateCurrentPresetUi(QListWidgetItem* current, QListWidgetItem* previous)
{
    if (!currentModeButton_) {
        return;
    }

    auto* carousel = static_cast<ModeCarouselButton*>(currentModeButton_);
    if (!current) {
        if (currentModeSummaryLabel_) SetLiveText(currentModeSummaryLabel_,
            QStringLiteral("Custom Setup"), LivePoliteness::kSilent,
            QStringLiteral("Current quick mode"));
        carousel->setShortcutNumber(0);
        SetLiveAccessibleDescription(currentModeButton_, QString());
        SetLiveText(currentModeButton_, QStringLiteral("Custom Setup"),
                    LivePoliteness::kSilent,
                    QStringLiteral("Current quick mode"));
        return;
    }

    QString label = current->data(Qt::AccessibleTextRole).toString();
    if (label.isEmpty()) {
        label = PlainPresetLabel(current->data(Qt::StatusTipRole).toString());
    }
    if (currentModeSummaryLabel_) {
        SetLiveText(currentModeSummaryLabel_, label, LivePoliteness::kSilent,
                    QStringLiteral("Current quick mode"));
    }
    const int row = presetList_->row(current);
    const int shortcut = PresetShortcut(current,row);
    carousel->setShortcutNumber(shortcut);
    SetLiveAccessibleDescription(
        currentModeButton_,
        shortcut > 0 ? QStringLiteral("Number key %1").arg(shortcut) : QString());
    SetLiveText(currentModeButton_, label,
                LivePoliteness::kSilent,
                QStringLiteral("Current quick mode"));
    // The carousel lives in a top-level tool window that does not track its
    // contents; refit it so a longer label is not elided until the next reveal.
    UpdateSimpleChromeGeometry();

    if (previous && previous != current && isSimpleMode()) {
        ShowModeAnnouncement(label, current->data(Qt::StatusTipRole).toString());
    }
}

void MainWindow::ShowModeAnnouncement(const QString& label, const QString& profileName)
{
    if (uiHidden_ || label.trimmed().isEmpty() || !modeToast_) {
        return;
    }

    modeToastTitle_->setText(label);
    Q_UNUSED(profileName);
    modeToastSubtitle_->setText(TranslateUi(QStringLiteral("Quick mode")));
    modeToast_->setAccessibleName(
        TranslateUi(QStringLiteral("Quick mode changed to %1")).arg(label));
    UpdateSimpleChromeGeometry();
    modeToast_->show();
    modeToast_->raise();
    modeToastTimer_->start();

    QAccessibleAnnouncementEvent accessibleAnnouncement(modeToast_, label);
    accessibleAnnouncement.setPoliteness(QAccessible::AnnouncementPoliteness::Assertive);
    QAccessible::updateAccessibility(&accessibleAnnouncement);
}

void MainWindow::MoveSimpleChrome()
{
    if (updatingChromeGeometry_ || !renderWidget_) return;
    if (chromeViewportSize_ != renderWidget_->size() ||
        chromeDevicePixelRatio_ != renderWidget_->devicePixelRatioF()) {
        UpdateSimpleChromeGeometry();
        return;
    }
    MoveSimpleChrome(renderWidget_->mapToGlobal(QPoint()));
}

void MainWindow::MoveSimpleChrome(const QPoint& viewOrigin)
{
    if (updatingChromeGeometry_ || !chromeViewportSize_.isValid()) return;
    const QPoint delta = viewOrigin - chromeViewOrigin_;
    if (delta.isNull()) return;
    QScopedValueRollback<bool> geometryGuard(updatingChromeGeometry_, true);
    chromeViewOrigin_ = viewOrigin;
    const std::array<QWidget*, 9> peers{topLeftPanel_, bottomLeftPanel_,
        keystoneTrackingPanel_, bottomRightPanel_, modeGridPopup_, modeToast_,
        cameraPlaceholder_, uiVisibilityPanel_, ultraClearTextOverlay_};
    // UCT is a separate native tool window too. Its accepted glyph bitmap
    // must follow this immediate origin receipt, before Qt delivers Move;
    // moving the bitmap requires neither OCR nor a new projection paint.
    for (size_t index = 0; index < peers.size(); ++index) {
        // Preserve the peer's actual position after native pixel rounding,
        // rather than restoring an offset cached before that rounding.
        if (peers[index]) peers[index]->move(peers[index]->pos() + delta);
    }
}

void MainWindow::UpdateSimpleChromeGeometry()
{
    if (updatingChromeGeometry_) return;
    QScopedValueRollback<bool> geometryGuard(updatingChromeGeometry_, true);
    if (!renderWidget_ || !topLeftPanel_ || renderWidget_->width() <= 0 || renderWidget_->height() <= 0) {
        return;
    }

    const int viewWidth = renderWidget_->width();
    const int viewHeight = renderWidget_->height();
    const QPoint viewOrigin = renderWidget_->mapToGlobal(QPoint(0, 0));
    UpdateUiVisibilityControl();
    const std::array<std::pair<QPushButton*, QString>, 4> actionButtons{{
        {capturePhotoButton_, annotationOverlay_ && annotationOverlay_->DocumentInk() ? QStringLiteral("Save document") : QStringLiteral("Photo")},
        {recordButton_, !recordButton_->isEnabled() ? QStringLiteral("Finishing")
                         : recordButton_->isChecked() ? QStringLiteral("Stop") : QStringLiteral("Record")},
        {explainNowButton_, explainBusy_ ? QStringLiteral("Stop") : QStringLiteral("Explain")},
        {annotationButton_, QStringLiteral("Draw")},
    }};
    for (const auto& [button, label] : actionButtons)
        SetLiveText(button,label,LivePoliteness::kSilent,
                    button==recordButton_ ? QStringLiteral("Record")
                    : button==explainNowButton_ ? QStringLiteral("Explain") : QString{});
    const auto hint = [](QWidget* widget) {
        return widget->sizeHint().expandedTo(widget->minimumSizeHint());
    };
    const QSize simpleHint = hint(simpleModeButton_), advancedHint = hint(advancedModeButton_);
    const QSize clarityHint = hint(simpleTextClarityCheckbox_);
    int topRows = 1;
    if (ChromeGridSize(topLeftPanel_, {{simpleHint, 0, 0}, {advancedHint, 0, 1},
                                      {clarityHint, 0, 2}}).width() > viewWidth) {
        topRows = 2;
        if (ChromeGridSize(topLeftPanel_, {{simpleHint, 0, 0}, {advancedHint, 0, 1},
                                          {clarityHint, 1, 0, 2}}).width() > viewWidth) topRows = 3;
    }
    QSize modeHint = hint(currentModeButton_);
    modeHint.setWidth(std::max(220, modeHint.width()));
    const QSize gridHint = hint(modeGridButton_), previousHint = hint(previousModeButton_);
    const QSize nextHint = hint(nextModeButton_);
    const bool hasVideoControls = videoTransport_->snapshot().source != VideoTransport::Source::None;
    const QSize videoControlHint = hint(videoTransport_->collapseButton());
    int modeRows = 1;
    int carouselWidth = hasVideoControls
        ? ChromeGridSize(bottomLeftPanel_, {{videoControlHint, 0, 0}, {gridHint, 0, 1},
            {previousHint, 0, 2}, {modeHint, 0, 3}, {nextHint, 0, 4}}).width()
        : ChromeGridSize(bottomLeftPanel_, {{gridHint, 0, 0}, {previousHint, 0, 1},
            {modeHint, 0, 2}, {nextHint, 0, 3}}).width();
    // Advanced hides the tracking peer; it must not leave a blank toolbar row.
    const bool showTracking = keystoneTrackingActive_ && isSimpleMode();
    const int trackingWidth = showTracking ? keystoneTrackingPanel_->sizeHint().width() : 0;
    auto* actionsLayout = qobject_cast<QGridLayout*>(bottomRightPanel_->layout());
    using Face = ChromeActionButton::Face;
    Face actionFace = Face::Beside;
    int actionRows = 1;
    const auto actionButtonSize = [&](Face face) {
        QSize size;
        for (const auto& [button, label] : actionButtons)
            size = size.expandedTo(static_cast<ChromeActionButton*>(button)->SizeHintForFace(face));
        return size;
    };
    const auto actionGroupWidth = [&](Face face, int rows) {
        const QSize size = actionButtonSize(face);
        const int count = rows == 1 ? 4 : 2;
        // Nested independent rows keep the four actions in a filled rectangle.
        const QMargins border = bottomRightPanel_->contentsMargins();
        const QMargins margins = actionsLayout->contentsMargins();
        return count * size.width() + (count - 1) * actionsLayout->horizontalSpacing() +
            margins.left() + margins.right() + border.left() + border.right();
    };
    int actionWidth = actionGroupWidth(actionFace, actionRows);
    constexpr int groupGap = 8;
    const auto combinedWidth = [&] { return carouselWidth + trackingWidth + actionWidth + groupGap; };
    if (combinedWidth() > viewWidth) {
        modeRows = 2;
        // Ignored horizontal policy lets the name elide above the three buttons.
        modeHint.setWidth(120);
        carouselWidth = hasVideoControls
            ? ChromeGridSize(bottomLeftPanel_, {{modeHint, 0, 0, 4}, {videoControlHint, 1, 0},
                {previousHint, 1, 1}, {gridHint, 1, 2}, {nextHint, 1, 3}}).width()
            : ChromeGridSize(bottomLeftPanel_, {{modeHint, 0, 0, 3},
                {previousHint, 1, 0}, {gridHint, 1, 1}, {nextHint, 1, 2}}).width();
        if (combinedWidth() > viewWidth) {
            actionFace = Face::Under;
            actionWidth = actionGroupWidth(actionFace, actionRows);
        }
        if (combinedWidth() > viewWidth) {
            actionRows = 2;
            actionWidth = actionGroupWidth(actionFace, actionRows);
        }
        if (actionWidth > viewWidth) {
            actionFace = Face::Icon;
            actionWidth = actionGroupWidth(actionFace, actionRows);
        }
    }
    // Measurement above never resizes a visible peer. Commit only the selected
    // topology, retaining the real layouts/buttons while it stays unchanged.
    // A pending update adds one full-width row below the mode controls.
    const bool updateShown = updateButton_ && !updateButton_->isHidden();
    const int topTopology = topRows * 2 + (updateShown ? 1 : 0);
    if (auto* top = qobject_cast<QGridLayout*>(topLeftPanel_->layout());
        topLeftPanel_->property("topRows").toInt() != topTopology) {
        for (QWidget* widget : std::array<QWidget*, 4>{simpleModeButton_, advancedModeButton_,
                                                       simpleTextClarityCheckbox_, updateButton_})
            if (widget) top->removeWidget(widget);
        top->addWidget(simpleModeButton_, 0, 0);
        top->addWidget(advancedModeButton_, topRows == 3 ? 1 : 0, topRows == 3 ? 0 : 1);
        top->addWidget(simpleTextClarityCheckbox_, topRows - 1, topRows == 1 ? 2 : 0,
                       1, topRows == 2 ? 2 : 1);
        if (updateButton_) top->addWidget(updateButton_, topRows, 0, 1, topRows == 1 ? 3 : topRows == 2 ? 2 : 1);
        topLeftPanel_->setProperty("topRows", topTopology);
    }
    currentModeButton_->setMaximumWidth(modeRows == 1 ? QWIDGETSIZE_MAX : 220);
    currentModeButton_->setMinimumWidth(modeRows == 1 ? 220 : 120);
    currentModeButton_->setSizePolicy(modeRows == 1 ? QSizePolicy::Preferred : QSizePolicy::Ignored,
                                     QSizePolicy::Preferred);
    if (auto* carousel = qobject_cast<QGridLayout*>(bottomLeftPanel_->layout());
        bottomLeftPanel_->property("modeRows").toInt() != modeRows ||
        bottomLeftPanel_->property("videoControlsPresent").toBool() != hasVideoControls) {
        for (QWidget* widget : std::array<QWidget*, 5>{modeGridButton_, previousModeButton_,
                currentModeButton_, nextModeButton_, videoTransport_->collapseButton()}) carousel->removeWidget(widget);
        modeGridButton_->setVisible(true);
        const int firstModeColumn = hasVideoControls ? 1 : 0;
        for (int column = 0; column < carousel->columnCount(); ++column)
            carousel->setColumnStretch(column, modeRows == 1 ? int(column == firstModeColumn + 2)
                : int(column >= firstModeColumn && column < firstModeColumn + 3));
        if (modeRows == 1) {
            if (hasVideoControls) carousel->addWidget(videoTransport_->collapseButton(), 0, 0);
            carousel->addWidget(modeGridButton_, 0, firstModeColumn);
            carousel->addWidget(previousModeButton_, 0, firstModeColumn + 1);
            carousel->addWidget(currentModeButton_, 0, firstModeColumn + 2);
            carousel->addWidget(nextModeButton_, 0, firstModeColumn + 3);
        } else {
            carousel->addWidget(currentModeButton_, 0, 0, 1, hasVideoControls ? 4 : 3);
            if (hasVideoControls) carousel->addWidget(videoTransport_->collapseButton(), 1, 0);
            carousel->addWidget(previousModeButton_, 1, firstModeColumn);
            carousel->addWidget(modeGridButton_, 1, firstModeColumn + 1);
            carousel->addWidget(nextModeButton_, 1, firstModeColumn + 2);
        }
        bottomLeftPanel_->setProperty("modeRows", modeRows);
        bottomLeftPanel_->setProperty("videoControlsPresent", hasVideoControls);
    }
    const int buttonMinimum = actionButtonSize(actionFace).width();
    for (const auto& [button, label] : actionButtons) {
        static_cast<ChromeActionButton*>(button)->SetFace(actionFace);
        button->setMinimumWidth(buttonMinimum);
        button->setMaximumWidth(QWIDGETSIZE_MAX);
    }
    if (bottomRightPanel_->property("actionRows").toInt() != actionRows) {
        while (auto* item = actionsLayout->takeAt(0)) {
            if (auto* row = item->layout()) while (auto* cell = row->takeAt(0)) delete cell;
            delete item; // Layout items only; the buttons retain their owners/focus.
        }
        for (int column = 0; column < actionsLayout->columnCount(); ++column) {
            actionsLayout->setColumnStretch(column, column == 0 ? 1 : 0);
            actionsLayout->setColumnMinimumWidth(column, 0);
        }
        int index = 0;
        for (int rowIndex = 0; rowIndex < actionRows; ++rowIndex) {
            auto* row = new QHBoxLayout;
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(actionsLayout->horizontalSpacing());
            const int count = actionRows == 1 ? 4 : 2;
            for (int cell = 0; cell < count; ++cell) row->addWidget(actionButtons[index++].first, 1);
            actionsLayout->addLayout(row, rowIndex, 0, 1, actionsLayout->columnCount());
        }
        bottomRightPanel_->setProperty("actionRows", actionRows);
    }
    for (QWidget* panel : {bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
        panel->setMinimumSize(0, 0);
        panel->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    }
    for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
        panel->layout()->activate();
        panel->adjustSize();
    }
    actionWidth = bottomRightPanel_->width();
    const bool cornerChrome = bottomLeftPanel_->width() + trackingWidth + actionWidth + groupGap <= viewWidth;
    const QString chromeDock = cornerChrome ? QStringLiteral("corner") : QStringLiteral("stacked");
    for (QWidget* panel : {bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
        if (panel->property("chromeDock").toString() == chromeDock) continue;
        panel->setProperty("chromeDock", chromeDock);
        panel->style()->unpolish(panel); panel->style()->polish(panel);
        panel->update();
    }
    const bool rightToLeft = layoutDirection() == Qt::RightToLeft;
    const auto leadingX = [&](int itemWidth) {
        return rightToLeft
                   ? viewOrigin.x() + std::max(0, viewWidth - itemWidth)
                   : viewOrigin.x();
    };
    const auto trailingX = [&](int itemWidth) {
        return rightToLeft
                   ? viewOrigin.x()
                   : viewOrigin.x() + std::max(0, viewWidth - itemWidth);
    };

    const int topChromeOffset = uiVisibilityPanel_ &&
        topLeftPanel_->width() + uiVisibilityPanel_->width() + 8 > viewWidth
            ? uiVisibilityPanel_->height() + 8 : 0;
    topLeftPanel_->move(leadingX(topLeftPanel_->width()), viewOrigin.y() + topChromeOffset);
    // Height of the carousel row plus any tracking row stacked above it.
    int leftChromeHeight = 0;
    int bottomRightY = 0;
    if (cornerChrome) {
        // Corner placement already reserved room for tracking beside the
        // carousel, so it is always inline here.
        bottomLeftPanel_->move(leadingX(bottomLeftPanel_->width()),
                               viewOrigin.y() + std::max(0, viewHeight - bottomLeftPanel_->height()));
        if (showTracking) {
            const int trackingX = rightToLeft
                                      ? viewWidth - bottomLeftPanel_->width() - trackingWidth
                                      : bottomLeftPanel_->width();
            keystoneTrackingPanel_->move(
                viewOrigin.x() + trackingX,
                viewOrigin.y() + std::max(0, viewHeight - keystoneTrackingPanel_->height()));
        }
        leftChromeHeight = bottomLeftPanel_->height();
        bottomRightY = viewHeight - bottomRightPanel_->height();
    } else {
        // Very narrow views keep a compact left group above the actions,
        // never a full-width carousel band below/above the actions.
        const bool trackingInline =
            showTracking && bottomLeftPanel_->width() + trackingWidth <= viewWidth;
        const int carouselWidth = bottomLeftPanel_->width();
        int rowHeight = bottomLeftPanel_->height();
        if (trackingInline) {
            rowHeight = std::max(rowHeight, keystoneTrackingPanel_->height());
            keystoneTrackingPanel_->setFixedHeight(rowHeight);
        }
        bottomLeftPanel_->setFixedHeight(rowHeight);
        const int actionHeight = bottomRightPanel_->height();
        bottomLeftPanel_->move(leadingX(carouselWidth),
                               viewOrigin.y() + std::max(0, viewHeight - actionHeight - rowHeight));
        leftChromeHeight = actionHeight + rowHeight;
        if (showTracking) {
            if (trackingInline) {
                const int trackingX = rightToLeft ? viewWidth - carouselWidth - trackingWidth : carouselWidth;
                keystoneTrackingPanel_->move(viewOrigin.x() + trackingX,
                    viewOrigin.y() + std::max(0, viewHeight - actionHeight - rowHeight));
            } else {
                leftChromeHeight += keystoneTrackingPanel_->height();
                keystoneTrackingPanel_->move(
                    leadingX(trackingWidth), viewOrigin.y() + std::max(0, viewHeight - leftChromeHeight));
            }
        }
        bottomRightY = viewHeight - actionHeight;
    }
    bottomRightPanel_->move(trailingX(bottomRightPanel_->width()),
                            viewOrigin.y() + std::max(0, bottomRightY));

    if (modeGridPopup_) {
        const int popupWidth = std::min(viewWidth, std::max(420, std::min(860, viewWidth * 3 / 4)));
        const int columns = std::clamp((popupWidth - 28) / 220,1,presetList_->count()<=4?2:3);
        const int rows = std::max(1, (presetList_->count() + columns - 1) / columns);
        const int desiredPopupHeight = std::max(170, rows * 106 + 24 + moreQuickModesButton_->sizeHint().height());
        const int maxPopupHeight = std::max(126, viewHeight - leftChromeHeight);
        const int popupHeight = std::min(desiredPopupHeight, maxPopupHeight);
        const QSize gridSize(std::max(150, (popupWidth - 32) / columns), 102);
        presetList_->setGridSize(gridSize);
        for (int row = 0; row < presetList_->count(); ++row) {
            if (QListWidgetItem* item = presetList_->item(row)) {
                item->setSizeHint(gridSize - QSize(8, 8));
            }
        }
        modeGridPopup_->setGeometry(leadingX(popupWidth),
                                    viewOrigin.y() + std::max(0, viewHeight - leftChromeHeight - popupHeight),
                                    popupWidth,
                                    popupHeight);
    }

    if (modeToast_) {
        const int toastWidth = std::min(760, std::max(300, viewWidth - 32));
        const int toastHeight = std::min(170, std::max(112, viewHeight / 4));
        modeToast_->setGeometry(viewOrigin.x() + std::max(0, (viewWidth - toastWidth) / 2),
                                viewOrigin.y() + std::max(0, (viewHeight - toastHeight) / 2),
                                toastWidth,
                                toastHeight);
    }

    if (cameraPlaceholder_) {
        const int placeholderWidth = std::min(640, std::max(280, viewWidth - 48));
        cameraPlaceholder_->setFixedWidth(placeholderWidth);
        cameraPlaceholder_->adjustSize();
        cameraPlaceholder_->move(
            viewOrigin.x() + std::max(0, (viewWidth - placeholderWidth) / 2),
            viewOrigin.y() + std::max(0, (viewHeight - cameraPlaceholder_->height()) / 2));
    }
    chromeViewOrigin_ = viewOrigin;
    chromeViewportSize_ = renderWidget_->size();
    chromeViewOwnerOffset_ = viewOrigin - mapToGlobal(QPoint());
    chromeDevicePixelRatio_ = renderWidget_->devicePixelRatioF();

    // Reserve the actual visible native chrome, in render-relative coordinates.
    // SetSafeArea changes only untouched default assistant placement; saved or
    // user-adjusted geometry is retained by the overlay.
    if (auto* overlay = findChild<AssistiveOverlay*>()) {
        int safeTop = 8;
        int safeBottom = viewHeight - 8;
        for (QWidget* panel : {topLeftPanel_, uiVisibilityPanel_}) {
            if (panel && panel->isVisible()) {
                safeTop = std::max(safeTop, panel->geometry().bottom() - viewOrigin.y() + 9);
            }
        }
        for (QWidget* panel : {bottomLeftPanel_, bottomRightPanel_, keystoneTrackingPanel_}) {
            if (panel && panel->isVisible()) {
                safeBottom = std::min(safeBottom, panel->geometry().top() - viewOrigin.y() - 8);
            }
        }
        const int sideMargin = std::min(20, std::max(0, viewWidth / 30));
        overlay->SetSafeArea(QRect(sideMargin, safeTop,
            std::max(1, viewWidth - sideMargin * 2), std::max(1, safeBottom - safeTop)));
    }
}

void MainWindow::setCameraPlaceholder(const QString& title, const QString& detail)
{
    if (!cameraPlaceholder_) {
        return;
    }
    const QString translatedTitle = TranslateUi(title);
    const QString translatedDetail = TranslateUi(detail);
    if (cameraPlaceholderTitle_->text() == translatedTitle &&
        cameraPlaceholderDetail_->text() == translatedDetail) {
        UpdateCameraPlaceholderVisibility();
        return;
    }
    // Live sources keep the text correct across language switches; silent
    // because the pipeline status label already announces camera changes.
    SetLiveTranslationSource(cameraPlaceholderTitle_, title);
    SetLiveTranslationSource(cameraPlaceholderDetail_, detail);
    cameraPlaceholderTitle_->setText(translatedTitle);
    cameraPlaceholderDetail_->setText(translatedDetail);
    cameraPlaceholderDetail_->setVisible(!detail.isEmpty());
    UpdateSimpleChromeGeometry();
    UpdateCameraPlaceholderVisibility();
}

void MainWindow::UpdateCameraPlaceholderVisibility()
{
    if (!cameraPlaceholder_) {
        return;
    }
    // Like the corner chrome, this tool window would float above other
    // applications, so it only shows while OkuFlow is the active application.
    const bool show = !uiHidden_ && !cameraPlaceholderTitle_->text().isEmpty() &&
                      isVisible() && !isMinimized() &&
                      QGuiApplication::applicationState() == Qt::ApplicationActive;
    if (show == cameraPlaceholder_->isVisible()) {
        return;
    }
    if (show) {
        cameraPlaceholder_->show();
        cameraPlaceholder_->raise();
        RaiseDialogsAboveChrome();
    } else {
        cameraPlaceholder_->hide();
    }
}

void MainWindow::UpdateUiVisibilityControl()
{
    if (!uiVisibilityPanel_ || !uiVisibilityButton_ || !renderWidget_) return;
    SetLiveText(uiVisibilityButton_, uiHidden_ ? QStringLiteral("Show UI") : QStringLiteral("Hide UI"),
                LivePoliteness::kSilent,
                uiHidden_ ? QStringLiteral("Show controls and assistant")
                          : QStringLiteral("Hide controls and assistant"));
    uiVisibilityButton_->setToolTip(TranslateUi(QStringLiteral("Show or hide controls and assistant (Ctrl+H)")));
    uiVisibilityPanel_->adjustSize();
    const QPoint origin = renderWidget_->mapToGlobal(QPoint(0, 0));
    const int offset = layoutDirection() == Qt::RightToLeft ? 4
        : std::max(4, renderWidget_->width() - uiVisibilityPanel_->width() - 4);
    uiVisibilityPanel_->move(origin.x() + offset, origin.y() + 4);
    const bool visible = isVisible() && !isMinimized() &&
        QApplication::applicationState() == Qt::ApplicationActive;
    uiVisibilityPanel_->setVisible(visible);
    if (visible) {
        RaiseChromeAboveCanvas();
    }
}

void MainWindow::setUiHidden(bool hidden)
{
    if (uiHidden_ == hidden) return;
    const bool transportHadFocus = videoTransport_ && QApplication::focusWidget() &&
        videoTransport_->isAncestorOf(QApplication::focusWidget());
    if (hidden) {
        modeBeforeUiHiddenSimple_ = isSimpleMode();
        if (!modeBeforeUiHiddenSimple_) advancedPanelPreferredWidth_ = advancedPanelWidth();
        if (modeGridPopup_->isVisible()) CloseModeGrid(true);
        uiHidden_ = true;
        simpleChromeIdleTimer_->stop();
        modeToastTimer_->stop();
        if (chromeAnimation_) chromeAnimation_->stop();
        simpleChromeVisible_ = false;
        if (internalWinId() && detail::OwnsDesktopActivation()) {
            detail::ActivateOwnedWindow(this);
        }
        advancedPanel_->hide();
        for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_,
                              bottomRightPanel_, modeGridPopup_, modeToast_,
                              cameraPlaceholder_}) {
            if (panel) panel->hide();
        }
        if (annotationOverlay_ && annotationOverlay_->IsActive()) annotationOverlay_->hide();
    } else {
        uiHidden_ = false;
        setSimpleMode(modeBeforeUiHiddenSimple_);
        if (annotationOverlay_ && annotationOverlay_->IsActive()) {
            annotationOverlay_->show();
            annotationOverlay_->raise();
        }
        UpdateCameraPlaceholderVisibility();
    }
    if (auto* overlay = findChild<AssistiveOverlay*>()) overlay->SetUiSuppressed(hidden);
    if (videoTransport_) videoTransport_->SetUiHidden(hidden);
    if (hidden && internalWinId() && detail::OwnsDesktopActivation()) {
        detail::ActivateOwnedWindow(this);
    }
    UpdateSimpleChromeGeometry();
    UpdateUiVisibilityControl();
    if (hidden && transportHadFocus) {
        detail::ActivateOwnedWindow(this);
        renderWidget_->setFocus(Qt::ShortcutFocusReason);
    } else if (hidden && uiVisibilityButton_->isVisible()) {
        detail::ActivateOwnedWindow(uiVisibilityPanel_);
        uiVisibilityButton_->setFocus(Qt::ShortcutFocusReason);
    }
}

void MainWindow::SetChromeOpacity(qreal opacity, int durationMs, bool hideWhenFinished)
{
    if (uiHidden_) return;
    if (chromeAnimation_) {
        chromeAnimation_->stop();
        chromeAnimation_->deleteLater();
        chromeAnimation_ = nullptr;
    }

    chromeAnimation_ = new QParallelAnimationGroup(this);
    for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
        if (!panel) {
            continue;
        }
        if (panel == keystoneTrackingPanel_ && !keystoneTrackingActive_) {
            panel->hide();
            continue;
        }
        if (opacity > 0.0) {
            panel->show();
            panel->raise();
        }
        auto* animation = new QPropertyAnimation(panel, "windowOpacity", chromeAnimation_);
        animation->setDuration(durationMs);
        animation->setStartValue(panel->windowOpacity());
        animation->setEndValue(opacity);
        chromeAnimation_->addAnimation(animation);
    }
    RaiseDialogsAboveChrome();

    QParallelAnimationGroup* animationGroup = chromeAnimation_;
    connect(animationGroup, &QParallelAnimationGroup::finished, this,
            [this, animationGroup, hideWhenFinished]() {
                if (hideWhenFinished && !simpleChromeVisible_ && isSimpleMode()) {
                    QWidget* active = QApplication::activeWindow();
                    if (active && (active == topLeftPanel_ || active == bottomLeftPanel_ ||
                                   active == keystoneTrackingPanel_ || active == bottomRightPanel_)) {
                        // Hiding the active native tool window can otherwise
                        // hand activation to another application and reveal
                        // our chrome again when Windows activates its owner.
                        if (internalWinId() && detail::OwnsDesktopActivation()) {
                            detail::ActivateOwnedWindow(this);
                        }
                    }
                    for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
                        if (panel) {
                            panel->hide();
                        }
                    }
                }
                if (chromeAnimation_ == animationGroup) {
                    chromeAnimation_ = nullptr;
                }
                animationGroup->deleteLater();
            });
    animationGroup->start();
}

// Chrome panels and dialogs are sibling windows owned by this window, so the
// most recently raised one wins. Raising chrome on reveal/activation must not
// bury an open dialog (Setup Assistant, AI Settings) beneath it.
void MainWindow::RaiseChromeAboveCanvas()
{
    for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_,
                          bottomRightPanel_, uiVisibilityPanel_, modeGridPopup_,
                          modeToast_}) {
        if (panel && panel->isVisible()) panel->raise();
    }
    RaiseDialogsAboveChrome();
}

void MainWindow::RaiseDialogsAboveChrome()
{
    const QList<QDialog*> dialogs =
        findChildren<QDialog*>(QString(), Qt::FindDirectChildrenOnly);
    for (QDialog* dialog : dialogs) {
        if (dialog->isVisible()) {
            dialog->raise();
        }
    }
}

bool MainWindow::SimpleChromeHasFocus() const
{
    QWidget* focus = QApplication::focusWidget();
    if (!focus) {
        return false;
    }
    for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_, modeGridPopup_}) {
        if (panel && (focus == panel || panel->isAncestorOf(focus))) {
            return true;
        }
    }
    return false;
}

void MainWindow::RevealSimpleChrome()
{
    if (uiHidden_ || !isSimpleMode()) {
        return;
    }
    const bool alreadyVisible =
        simpleChromeVisible_ &&
        topLeftPanel_ && topLeftPanel_->isVisible() &&
        bottomLeftPanel_ && bottomLeftPanel_->isVisible() &&
        bottomRightPanel_ && bottomRightPanel_->isVisible();
    if (alreadyVisible) {
        // Mouse movement reaches both Qt's event filter and the native event
        // filter. While the chrome is already visible, activity should only
        // extend its idle deadline; moving/raising four native tool windows on
        // every pointer sample starves the high-refresh viewport clock.
        if (!chromePinned_ && modeGridPopup_ && !modeGridPopup_->isVisible()) {
            const int remainingMs = simpleChromeIdleTimer_->remainingTime();
            if (remainingMs < 0 ||
                remainingMs <= kSimpleChromeIdleMs - 100) {
                simpleChromeIdleTimer_->start();
            }
        }
        return;
    }
    const bool needsAnimation = !simpleChromeVisible_ ||
                                (topLeftPanel_ && !topLeftPanel_->isVisible());
    simpleChromeVisible_ = true;
    UpdateSimpleChromeGeometry();
    if (needsAnimation) {
        SetChromeOpacity(1.0, 120, false);
    } else {
        for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
            if (panel) {
                if (panel == keystoneTrackingPanel_ && !keystoneTrackingActive_) {
                    panel->hide();
                    continue;
                }
                panel->show();
                panel->raise();
            }
        }
        RaiseDialogsAboveChrome();
    }
    if (!chromePinned_ && !modeGridPopup_->isVisible()) {
        simpleChromeIdleTimer_->start();
    }
}

void MainWindow::FadeSimpleChrome()
{
    if (uiHidden_ || !isSimpleMode() || chromePinned_) {
        return;
    }
    if (modeGridPopup_->isVisible() || QApplication::activeModalWidget() ||
        QApplication::activePopupWidget() ||
        (chromeKeyboardFocus_ && SimpleChromeHasFocus())) {
        simpleChromeIdleTimer_->start();
        return;
    }
    // Hide/opacity changes can generate enter and stationary mouse messages.
    // Qt reports logical coordinates; native MSG::pt uses physical pixels.
    // Keep independent baselines rather than mixing them at scaled DPI.
    chromeMouseGlobalPosition_ = QCursor::pos();
    chromeMousePositionKnown_ = true;
    POINT nativePosition{};
    chromeNativeMousePositionKnown_ = GetCursorPos(&nativePosition) != FALSE;
    if (chromeNativeMousePositionKnown_) {
        chromeNativeMousePosition_ = QPoint(nativePosition.x, nativePosition.y);
    }
    simpleChromeVisible_ = false;
    SetChromeOpacity(0.0, kSimpleChromeFadeMs, true);
}

void MainWindow::setSimpleMode(bool simple)
{
    if (uiHidden_) {
        modeBeforeUiHiddenSimple_ = simple;
        return;
    }
    if (advancedPanel_) {
        advancedPanel_->setVisible(!simple);
    }
    // Checking one button in the exclusive group unchecks the other; the
    // toggled handlers re-enter here but converge because setChecked() and
    // setCurrentIndex() are no-ops once the state matches.
    if (simple && simpleModeButton_) {
        simpleModeButton_->setChecked(true);
        bottomLeftPanel_->show();
        if (keystoneTrackingActive_) {
            keystoneTrackingPanel_->show();
        }
        bottomRightPanel_->show();
        UpdateSimpleChromeGeometry();
        RevealSimpleChrome();
    } else if (!simple && advancedModeButton_) {
        advancedModeButton_->setChecked(true);
        QTimer::singleShot(0, this, [this]() { ApplyAdvancedPanelWidth(); });
        simpleChromeIdleTimer_->stop();
        modeToastTimer_->stop();
        modeGridPopup_->hide();
        modeToast_->hide();
        simpleChromeVisible_ = true;
        if (chromeAnimation_) {
            chromeAnimation_->stop();
        }
        topLeftPanel_->setWindowOpacity(1.0);
        topLeftPanel_->show();
        topLeftPanel_->raise();
        // Keep the quick-mode carousel available in Advanced as a compact
        // camera-corner control instead of duplicating the preset model.
        bottomLeftPanel_->setWindowOpacity(1.0);
        bottomLeftPanel_->show();
        bottomLeftPanel_->raise();
        keystoneTrackingPanel_->hide();
        bottomRightPanel_->setWindowOpacity(1.0);
        bottomRightPanel_->show();
        bottomRightPanel_->raise();
        RaiseDialogsAboveChrome();
        UpdateSimpleChromeGeometry();
    }
}

bool MainWindow::isSimpleMode() const
{
    return uiHidden_ ? modeBeforeUiHiddenSimple_
                     : !advancedPanel_ || !advancedPanel_->isVisible();
}

int MainWindow::advancedPanelWidth() const
{
    if (advancedPanel_ && advancedPanel_->isVisible() && advancedPanel_->width() > 0) {
        return advancedPanel_->width();
    }
    return advancedPanelPreferredWidth_;
}

int MainWindow::advancedActiveTab() const
{
    return advancedTabs_ ? advancedTabs_->currentIndex() : -1;
}

bool MainWindow::setAdvancedActiveTab(int index)
{
    if (!advancedTabs_ || index < 0 || index >= advancedTabs_->count()) return false;
    advancedTabs_->setCurrentIndex(index);
    return advancedTabs_->currentIndex() == index;
}

void MainWindow::setAdvancedPanelWidth(int width)
{
    advancedPanelPreferredWidth_ = std::clamp(width, kAdvancedPanelMinimumWidth, 1200);
    QTimer::singleShot(0, this, [this]() { ApplyAdvancedPanelWidth(); });
}

void MainWindow::ApplyAdvancedPanelWidth()
{
    if (!contentSplitter_ || !advancedPanel_ || !advancedPanel_->isVisible()) {
        return;
    }
    const int totalWidth = contentSplitter_->width();
    if (totalWidth <= 0) {
        return;
    }
    const int maximumPanelWidth = std::max(kAdvancedPanelMinimumWidth,
                                           totalWidth - renderWidget_->minimumWidth());
    const int panelWidth = std::clamp(advancedPanelPreferredWidth_,
                                      kAdvancedPanelMinimumWidth,
                                      maximumPanelWidth);
    contentSplitter_->setSizes({std::max(renderWidget_->minimumWidth(), totalWidth - panelWidth),
                                panelWidth});
}

void MainWindow::keyPressEvent(QKeyEvent* event)
{
    const bool controlZoom =
        app_ && (event->modifiers() & Qt::ControlModifier) &&
        !HasEditableTextFocus();
    if (controlZoom &&
        (event->key() == Qt::Key_Plus || event->key() == Qt::Key_Equal)) {
        app_->HandleKeyboardZoom(1.0f);
        event->accept();
        return;
    }
    if (controlZoom && event->key() == Qt::Key_Minus) {
        app_->HandleKeyboardZoom(-1.0f);
        event->accept();
        return;
    }
    if (app_ && app_->HandlePanKey(event->key(), true)) {
        event->accept();
        return;
    }
    QMainWindow::keyPressEvent(event);
}

void MainWindow::keyReleaseEvent(QKeyEvent* event)
{
    if (app_ && app_->HandlePanKey(event->key(), false)) {
        event->accept();
        return;
    }
    QMainWindow::keyReleaseEvent(event);
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    if (event && event->type() == QEvent::ActivationChange) emit windowActivationChanged(isActiveWindow());
    if (event && event->type() == QEvent::LanguageChange) {
        // The language manager switches the default locale with the
        // translator, so decimal marks and percent placement change too.
        refreshSliderReadouts();
        refreshTextClarityUi();
        refreshSystemLanguageItem();
        if(liveRecapMinutesCombo_) {
            for(int index=0;index<liveRecapMinutesCombo_->count();++index)
                liveRecapMinutesCombo_->setItemText(index,QLocale().toString(liveRecapMinutesCombo_->itemData(index).toInt()));
            setLiveRecapEstimate(liveRecapEstimateBitrate_);
        }
        if (cameraCombo_) {
            const QSignalBlocker blocker(cameraCombo_);
            for (const auto& entry : {std::pair{"video", "View video or picture"}, std::pair{"pdf", "View PDF"}}) {
                const int index = cameraCombo_->findData(QString::fromLatin1(entry.first));
                if (index >= 0) cameraCombo_->setItemText(index, TranslateUi(QString::fromLatin1(entry.second)));
            }
            UpdateCameraSourceUi();
            emit cameraLabelsRefreshRequested();
        }
        UpdateUiVisibilityControl();
        documentText_->setAccessibleName(TranslateUi(QStringLiteral("Document text")));
        ApplyExplainBusyUi();
        UpdateAdvancedTabToolTips();
        UpdateProfileButtonLayout();
        for (const auto& item : scopedDescriptions_) {
            item.widget->setAccessibleDescription(ScopedDescriptionText(item.scope, item.description));
        }
        // LanguageManager retranslates the whole tree after installing the
        // translator. Re-match after that pass, without moving keyboard focus
        // or replacing either tab's query or saved disclosure state.
        QTimer::singleShot(0, this, [this]() {
            UpdateSimpleChromeGeometry();
            if (imageSearchEdit_ && !imageSearchEdit_->text().trimmed().isEmpty()) {
                FilterSettingsTab(SettingsScope::kImage, imageSearchEdit_->text());
            }
            if (sharedSearchEdit_ && !sharedSearchEdit_->text().trimmed().isEmpty()) {
                FilterSettingsTab(SettingsScope::kShared, sharedSearchEdit_->text());
            }
        });
    }
    if (event && (event->type() == QEvent::PaletteChange ||
                  event->type() == QEvent::ApplicationPaletteChange)) {
        // The OS light/dark scheme (or an application palette replacement)
        // changed after startup: scheme-paired colors and baked icon pixmaps
        // must be re-derived. Own setPalette calls are guarded inside.
        ApplyThemeContrast(event->type() == QEvent::ApplicationPaletteChange);
    }
    if (event && event->type() == QEvent::LayoutDirectionChange) {
        UpdateDirectionalUi();
        UpdateSimpleChromeGeometry();
    }
}

void MainWindow::UpdateDirectionalUi()
{
    const bool rightToLeft = layoutDirection() == Qt::RightToLeft;
    const QString previousIcon =
        rightToLeft ? QStringLiteral(":/okuflow/icons/next.svg")
                    : QStringLiteral(":/okuflow/icons/previous.svg");
    const QString nextIcon =
        rightToLeft ? QStringLiteral(":/okuflow/icons/previous.svg")
                    : QStringLiteral(":/okuflow/icons/next.svg");
    const QString backIcon =
        rightToLeft ? QStringLiteral(":/okuflow/icons/step-forward.svg")
                    : QStringLiteral(":/okuflow/icons/step-back.svg");
    const QString forwardIcon =
        rightToLeft ? QStringLiteral(":/okuflow/icons/step-back.svg")
                    : QStringLiteral(":/okuflow/icons/step-forward.svg");

    if (previousAdvancedTabButton_) {
        previousAdvancedTabButton_->setIcon(ThemedIconFor(previousIcon));
    }
    if (nextAdvancedTabButton_) {
        nextAdvancedTabButton_->setIcon(ThemedIconFor(nextIcon));
    }
    if (advancedKeystoneBackButton_) {
        advancedKeystoneBackButton_->setIcon(ThemedIconFor(backIcon));
    }
    if (advancedKeystoneNextButton_) {
        advancedKeystoneNextButton_->setIcon(ThemedIconFor(forwardIcon));
    }
    if (simpleKeystoneBackButton_) {
        simpleKeystoneBackButton_->setIcon(ThemedIconFor(backIcon));
    }
    if (simpleKeystoneNextButton_) {
        simpleKeystoneNextButton_->setIcon(ThemedIconFor(forwardIcon));
    }
    if (previousModeButton_) {
        previousModeButton_->setIcon(
            style()->standardIcon(QStyle::SP_ArrowBack));
    }
    if (nextModeButton_) {
        nextModeButton_->setIcon(
            style()->standardIcon(QStyle::SP_ArrowForward));
    }
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event)
{
    const QEvent::Type type = event->type();
    if (type == QEvent::DragEnter || type == QEvent::DragMove || type == QEvent::Drop) {
        auto* widget = qobject_cast<QWidget*>(watched);
        const bool ownedDropSurface = widget &&
            (widget == this || widget == renderWidget_ ||
             widget->objectName() == QStringLiteral("videoViewColumn") ||
             widget->window() == topLeftPanel_ || widget->window() == bottomLeftPanel_ ||
             widget->window() == bottomRightPanel_ || widget->window() == keystoneTrackingPanel_ ||
             (annotationOverlay_ && widget->window() == annotationOverlay_->window()));
        if (ownedDropSurface && !QApplication::activeModalWidget()) {
            auto* drop = static_cast<QDropEvent*>(event);
            const auto urls = drop->mimeData()->urls();
            if (urls.size() == 1 && urls.front().isLocalFile() &&
                !urls.front().toLocalFile().isEmpty()) {
                drop->setDropAction(Qt::CopyAction);
                drop->accept();
                if (type == QEvent::Drop) emit videoFileDropped(urls.front().toLocalFile());
                return true;
            }
            drop->ignore();
            return true;
        }
    }
    if (type == QEvent::MouseButtonPress) {
        chromeKeyboardFocus_ = false;
    } else if (type == QEvent::FocusIn && SimpleChromeHasFocus()) {
        const auto reason = static_cast<QFocusEvent*>(event)->reason();
        // Native activation and grid restoration preserve the input modality.
        // Only an actual mouse press above clears the keyboard-focus latch.
        if (reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason ||
            reason == Qt::ShortcutFocusReason) {
            chromeKeyboardFocus_ = true;
        }
    } else if (type == QEvent::KeyPress && SimpleChromeHasFocus()) {
        chromeKeyboardFocus_ = true;
    }
    const bool keyboardFocusActivity = type == QEvent::FocusIn &&
        (static_cast<QFocusEvent*>(event)->reason() == Qt::TabFocusReason ||
         static_cast<QFocusEvent*>(event)->reason() == Qt::BacktabFocusReason ||
         static_cast<QFocusEvent*>(event)->reason() == Qt::ShortcutFocusReason);
    bool pointerMoved = false;
    if (type == QEvent::MouseMove) {
        // QCursor::pos() rounds the logical coordinates used by the fade
        // baseline. Native mouse events can retain a fractional logical part
        // at scaled DPI; compare in the same domain to avoid stationary wakes.
        // The native filter still detects movement at physical-pixel precision.
        const QPoint position = static_cast<QMouseEvent*>(event)->globalPosition().toPoint();
        pointerMoved = !chromeMousePositionKnown_ || position != chromeMouseGlobalPosition_;
        chromeMouseGlobalPosition_ = position;
        chromeMousePositionKnown_ = true;
    }
    const bool userActivity = pointerMoved ||
                              type == QEvent::MouseButtonPress ||
                              type == QEvent::Wheel ||
                              type == QEvent::KeyPress ||
                              keyboardFocusActivity ||
                              type == QEvent::TouchBegin ||
                              type == QEvent::ApplicationActivate;
    if (isSimpleMode() && userActivity) {
        RevealSimpleChrome();
    }
    if (!uiHidden_ && !isSimpleMode() && type == QEvent::ApplicationActivate) {
        simpleChromeVisible_ = true;
        topLeftPanel_->setWindowOpacity(1.0);
        bottomLeftPanel_->setWindowOpacity(1.0);
        bottomRightPanel_->setWindowOpacity(1.0);
        UpdateSimpleChromeGeometry();
        topLeftPanel_->show();
        topLeftPanel_->raise();
        bottomLeftPanel_->show();
        bottomLeftPanel_->raise();
        bottomRightPanel_->show();
        bottomRightPanel_->raise();
        RaiseDialogsAboveChrome();
    }
    if (type == QEvent::ApplicationActivate) {
        UpdateUiVisibilityControl();
        UpdateCameraPlaceholderVisibility();
    }

    if (type == QEvent::ApplicationDeactivate) {
        // The chrome panels, grid popup, and toast are top-level tool windows,
        // which stay above OTHER applications' windows. Hide them when the user
        // switches away (e.g. to take notes); reactivation reveals them again
        // via the ApplicationActivate branch above.
        simpleChromeIdleTimer_->stop();
        if (uiVisibilityPanel_) uiVisibilityPanel_->hide();
        if (modeToastTimer_) {
            modeToastTimer_->stop();
        }
        if (modeToast_) {
            modeToast_->hide();
        }
        if (modeGridPopup_) {
            if (gridBrowsing_) {
                const QSignalBlocker blocker(presetList_);
                presetList_->setCurrentRow(gridOriginalRow_);
                gridBrowsing_ = false;
            }
            modeGridPopup_->hide();
        }
        if (cameraPlaceholder_) {
            cameraPlaceholder_->hide();
        }
        for (QWidget* panel : {topLeftPanel_, bottomLeftPanel_, keystoneTrackingPanel_, bottomRightPanel_}) {
            if (panel) {
                panel->hide();
            }
        }
        simpleChromeVisible_ = false;
    }

    // Tool windows share the application's filter, but dialogs and transient
    // editors own their keyboard handling even when parented to this window.
    bool ownKeyboardSurface = false;
    if (type == QEvent::KeyPress) {
    auto* eventWidget = qobject_cast<QWidget*>(watched);
    auto* assistiveOverlay = findChild<AssistiveOverlay*>();
    const auto onSurface = [eventWidget](QWidget* surface) {
        return eventWidget && surface && eventWidget->window() == surface->window();
    };
    ownKeyboardSurface =
        !QApplication::activeModalWidget() && !QApplication::activePopupWidget() &&
        (onSurface(this) || onSurface(topLeftPanel_) || onSurface(bottomLeftPanel_) ||
         onSurface(bottomRightPanel_) || onSurface(keystoneTrackingPanel_) ||
         onSurface(annotationOverlay_) || onSurface(assistiveOverlay) ||
         onSurface(modeGridPopup_) || onSurface(uiVisibilityPanel_));
    }

    if (ownKeyboardSurface && type == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_O && key->modifiers() == Qt::ControlModifier) {
            if (!key->isAutoRepeat()) emit openVideoRequested();
            event->accept();
            return true;
        }
        if (watched == renderWidget_ && key->key() == Qt::Key_Space &&
            key->modifiers() == Qt::NoModifier && videoTransport_ &&
            !uiHidden_ && videoTransport_->snapshot().source != VideoTransport::Source::None) {
            if (!key->isAutoRepeat() && videoTransport_->IsCommandReady(videoTransport_->playPauseButton()))
                emit videoTransport_->PlayPauseRequested();
            event->accept();
            return true;
        }
        if (key->key() == Qt::Key_Escape && modeGridPopup_->isVisible()) {
            CloseModeGrid(true);
            event->accept();
            return true;
        }
    }

    if (ownKeyboardSurface && type == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (modeGridPopup_->isVisible() &&
            (watched == presetList_ || presetList_->isAncestorOf(qobject_cast<QWidget*>(watched))) &&
            (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter || key->key() == Qt::Key_Space)) {
            ActivatePresetRow(presetList_->currentRow());
            event->accept();
            return true;
        }
        if (key->key() == Qt::Key_F && key->modifiers() == Qt::ControlModifier) {
            setUiHidden(false);
            setSimpleMode(false);
            if (advancedTabs_->currentWidget() != settingsTabPage_) advancedTabs_->setCurrentWidget(imageTabPage_);
            auto* edit = advancedTabs_->currentWidget() == settingsTabPage_ ? sharedSearchEdit_ : imageSearchEdit_;
            activateWindow();
            edit->setFocus(Qt::ShortcutFocusReason);
            edit->selectAll();
            event->accept();
            return true;
        }
        if (key->key() == Qt::Key_F6 && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
            setUiHidden(false);
            FocusRegion(key->modifiers() & Qt::ShiftModifier);
            event->accept();
            return true;
        }
        if (key->key() == Qt::Key_H && key->modifiers() == Qt::ControlModifier) {
            setUiHidden(!uiHidden_);
            event->accept();
            return true;
        }
        const auto* floatingChat = findChild<AssistiveOverlay*>();
        const auto* focus = QApplication::focusWidget();
        const bool nativeChatTraversal = floatingChat && floatingChat->isVisible() && focus &&
            (focus == floatingChat || floatingChat->isAncestorOf(focus));
        if ((key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab) &&
            !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier)) &&
            !nativeChatTraversal &&
            !(assistantChatView_ && assistantChatView_->DrawerContainsFocus()) &&
            !modeGridPopup_->isVisible()) {
            std::vector<QWidget*> focusOrder{
                simpleModeButton_, advancedModeButton_, simpleTextClarityCheckbox_,
                videoTransport_->collapseButton(), modeGridButton_,
                previousModeButton_, currentModeButton_, nextModeButton_,
                simpleKeystoneBackButton_, simpleKeystonePauseButton_, simpleKeystoneNextButton_,
                capturePhotoButton_, recordButton_, explainNowButton_,
                annotationButton_};
            if (videoTransport_ && videoTransport_->isVisible()) {
                const auto transportTargets = videoTransport_->FocusTargets();
                focusOrder.insert(focusOrder.end(), transportTargets.begin(), transportTargets.end());
            }
            focusOrder.push_back(uiVisibilityButton_);
            if (annotationOverlay_ && annotationOverlay_->IsActive()) {
                const auto annotationTargets = annotationOverlay_->FocusTargets();
                focusOrder.insert(focusOrder.end(),
                                  annotationTargets.begin(),
                                  annotationTargets.end());
            }
            if (auto* overlay = findChild<AssistiveOverlay*>();
                overlay && overlay->isVisible()) {
                const auto overlayTargets = overlay->FocusTargets();
                focusOrder.insert(focusOrder.end(), overlayTargets.begin(), overlayTargets.end());
            }
            if (!isSimpleMode() && advancedTabs_) {
                focusOrder.push_back(advancedTabs_->tabBar());
                focusOrder.push_back(helpButton_);
                const auto inspector = InspectorFocusOrder(advancedTabs_->currentWidget());
                focusOrder.insert(focusOrder.end(), inspector.begin(), inspector.end());
            }
            QWidget* current = QApplication::focusWidget();
            int currentIndex = -1;
            for (int i = 0; i < static_cast<int>(focusOrder.size()); ++i) {
                if (focusOrder[i] == current) {
                    currentIndex = i;
                    break;
                }
            }
            const int direction = key->key() == Qt::Key_Backtab ||
                                  (key->modifiers() & Qt::ShiftModifier) ? -1 : 1;
            if (currentIndex < 0) {
                currentIndex = direction > 0 ? -1 : 0;
            }
            for (int step = 1; step <= static_cast<int>(focusOrder.size()); ++step) {
                const int candidate = (currentIndex + direction * step +
                                       static_cast<int>(focusOrder.size())) %
                                      static_cast<int>(focusOrder.size());
                QWidget* target = focusOrder[candidate];
                if (target && target->isVisible() && target->isEnabled() &&
                    (target->focusPolicy() & Qt::TabFocus)) {
                    // Preserve native traversal inside the inspector. Only
                    // bridge its boundaries to the separate chrome windows.
                    if (!isSimpleMode() && current &&
                        advancedPanel_->isAncestorOf(current) &&
                        advancedPanel_->isAncestorOf(target)) {
                        break;
                    }
                    detail::ActivateForFocus(target->window());
                    target->setFocus(direction > 0 ? Qt::TabFocusReason
                                                   : Qt::BacktabFocusReason);
                    event->accept();
                    return true;
                }
            }
        }
        const bool plainKey = key->modifiers() == Qt::NoModifier || key->modifiers() == Qt::KeypadModifier;
        if (isSimpleMode() && plainKey && !HasEditableTextFocus() &&
            key->key() >= Qt::Key_1 && key->key() <= Qt::Key_9) {
            const int row=key->key()-Qt::Key_1;
            if(PresetShortcut(presetList_->item(row),row)>0)ActivatePresetRow(row);
            event->accept();
            return true;
        }
    }

    if (watched == this && (type == QEvent::Show || type == QEvent::Hide ||
                            type == QEvent::WindowStateChange)) {
        QTimer::singleShot(0, this, &MainWindow::UpdateUiVisibilityControl);
    }
    if (type == QEvent::Resize && (watched == imageTabPage_ || watched == advancedPanel_)) {
        UpdateProfileButtonLayout();
    }
    if ((watched == this || watched == centralWidget() || watched == contentSplitter_ ||
         watched == renderWidget_) && type == QEvent::Move) {
        MoveSimpleChrome();
    }
    if ((watched == this || watched == centralWidget() || watched == contentSplitter_) &&
                           (type == QEvent::Resize ||
                            type == QEvent::WindowStateChange)) {
        QTimer::singleShot(0, this, &MainWindow::UpdateSimpleChromeGeometry);
    }

    if (watched == renderWidget_) {
        switch (type) {
        case QEvent::Resize:
            UpdateSimpleChromeGeometry();
            break;
        case QEvent::Wheel: {
            auto* wheel = static_cast<QWheelEvent*>(event);
            if (wheel->modifiers() & Qt::ControlModifier) {
                if (app_) {
                    app_->HandleZoomWheel(wheel);
                }
                event->accept();
                return true;
            } else if (app_ && app_->HandlePanScroll(wheel)) {
                event->accept();
                return true;
            }
            break;
        }
        case QEvent::MouseButtonPress: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (modeGridPopup_ && modeGridPopup_->isVisible()) {
                CloseModeGrid(true);
            }
            if (mouse->button() == Qt::MiddleButton) {
                if (app_) {
                    app_->BeginMousePan(mouse->position(), renderWidget_->size());
                }
                event->accept();
                return true;
            }
            break;
        }
        case QEvent::MouseMove: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (app_ && app_->UpdateMousePan(mouse->position())) {
                event->accept();
                return true;
            }
            break;
        }
        case QEvent::MouseButtonRelease: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::MiddleButton) {
                if (app_) {
                    app_->EndMousePan();
                }
                event->accept();
                return true;
            }
            break;
        }
        default:
            break;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    if (QGuiApplication::platformName() != QStringLiteral("windows")) return;
    const auto handle = effectiveWinId();
    if (phoneDeviceNotificationWindow_ == handle && phoneDeviceNotification_) return;
    if (phoneDeviceNotification_) UnregisterDeviceNotification(phoneDeviceNotification_);
    if (displayPowerNotification_) UnregisterPowerSettingNotification(displayPowerNotification_);
    // Modern standby laptops may skip suspend/resume broadcasts; the console
    // display turning on again is the reliable "back from sleep" signal.
    static const GUID kConsoleDisplayState{0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
    displayPowerNotification_ = RegisterPowerSettingNotification(reinterpret_cast<HWND>(handle),
        &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    DEV_BROADCAST_DEVICEINTERFACE_W filter{};
    filter.dbcc_size = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid = kPhoneUsbInterfaceGuid;
    phoneDeviceNotification_ = RegisterDeviceNotificationW(reinterpret_cast<HWND>(handle),
        &filter,DEVICE_NOTIFY_WINDOW_HANDLE);
    phoneDeviceNotificationWindow_ = handle;
    if (!phoneDeviceNotification_) qWarning() << "Android USB arrival registration failed:" << GetLastError();
}

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
    const auto* nativeMessage = static_cast<const MSG*>(message);
    if (nativeMessage && nativeMessage->hwnd == reinterpret_cast<HWND>(effectiveWinId()) &&
        nativeMessage->message == WM_POWERBROADCAST) {
        if (nativeMessage->wParam == PBT_APMSUSPEND) emit systemSuspending();
        else if (nativeMessage->wParam == PBT_APMRESUMEAUTOMATIC || nativeMessage->wParam == PBT_APMRESUMESUSPEND)
            emit systemResumed();
        else if (nativeMessage->wParam == PBT_POWERSETTINGCHANGE && nativeMessage->lParam) {
            const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(nativeMessage->lParam);
            static const GUID kConsoleDisplayState{0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
            if (IsEqualGUID(setting->PowerSetting, kConsoleDisplayState) && setting->DataLength >= sizeof(DWORD)) {
                DWORD state = 0;
                std::memcpy(&state, setting->Data, sizeof(state));
                if (state == 0) displayWasOff_ = true;
                else if (state == 1 && displayWasOff_) { displayWasOff_ = false; emit systemResumed(); }
            }
        }
    }
    if (nativeMessage && nativeMessage->hwnd == reinterpret_cast<HWND>(effectiveWinId()) &&
        nativeMessage->message == WM_DEVICECHANGE &&
        (nativeMessage->wParam == DBT_DEVICEARRIVAL || nativeMessage->wParam == DBT_DEVICEREMOVECOMPLETE) &&
        nativeMessage->lParam) {
        const auto* header = reinterpret_cast<const DEV_BROADCAST_HDR*>(nativeMessage->lParam);
        constexpr auto offset = offsetof(DEV_BROADCAST_DEVICEINTERFACE_W,dbcc_name);
        if (header->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE &&
            header->dbch_size >= offset + sizeof(wchar_t) && header->dbch_size <= 65536) {
            const auto* device = reinterpret_cast<const DEV_BROADCAST_DEVICEINTERFACE_W*>(header);
            const auto count = (header->dbch_size-offset)/sizeof(wchar_t);
            const auto* end = std::find(device->dbcc_name,device->dbcc_name+count,L'\0');
            if (IsEqualGUID(device->dbcc_classguid,kPhoneUsbInterfaceGuid) &&
                end != device->dbcc_name+count &&
                QString::fromWCharArray(device->dbcc_name,int(end-device->dbcc_name))
                    .startsWith(QStringLiteral("\\\\?\\usb#"),Qt::CaseInsensitive)) {
                if (nativeMessage->wParam == DBT_DEVICEARRIVAL) emit phoneUsbArrived();
                else emit phoneUsbRemoved();
            }
        }
    }
    // Snapshot the actual viewport origin before Windows changes the owner.
    // Full fitting can precede a native child-origin rounding adjustment;
    // using that earlier origin would add an unrelated pixel to the first
    // scaled RTL move. WM_WINDOWPOSCHANGING still sees the old native geometry.
    if (nativeMessage && nativeMessage->message == WM_WINDOWPOSCHANGING &&
        nativeMessage->hwnd == reinterpret_cast<HWND>(effectiveWinId()) &&
        !updatingChromeGeometry_ && renderWidget_ && chromeViewportSize_.isValid()) {
        const auto* position = reinterpret_cast<const WINDOWPOS*>(nativeMessage->lParam);
        if (position && !(position->flags & SWP_NOMOVE) &&
            (position->flags & SWP_NOSIZE) && !IsIconic(nativeMessage->hwnd)) {
            chromeViewOrigin_ = renderWidget_->mapToGlobal(QPoint());
        }
    }
    // External SetWindowPos and the Windows drag loop can queue Qt's Move
    // event. Follow the actual native owner position before that queue runs;
    // do not consume the message or create a native handle while checking it.
    if (nativeMessage && nativeMessage->message == WM_MOVE &&
        nativeMessage->hwnd == reinterpret_cast<HWND>(effectiveWinId()) &&
        !IsIconic(nativeMessage->hwnd) && renderWidget_) {
        // With scaling active Qt maps through the current native render HWND.
        // Keep its native child-origin rounding, including RTL placement.
        if (!qFuzzyCompare(renderWidget_->devicePixelRatioF(), qreal(1))) {
            MoveSimpleChrome(renderWidget_->mapToGlobal(QPoint()));
            return QMainWindow::nativeEvent(eventType, message, result);
        }
        // At 100% scaling QWindow::mapToGlobal uses its cached position,
        // which Qt has not updated yet. Convert the actual client origin
        // around its monitor's origin instead of scaling absolute desktop
        // coordinates (which would drift on non-primary monitors).
        POINT clientOrigin{};
        MONITORINFO monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        const HMONITOR monitor = MonitorFromWindow(nativeMessage->hwnd, MONITOR_DEFAULTTONEAREST);
        if (ClientToScreen(nativeMessage->hwnd, &clientOrigin) && monitor &&
            GetMonitorInfoW(monitor, &monitorInfo)) {
            const QPoint monitorOrigin(monitorInfo.rcMonitor.left, monitorInfo.rcMonitor.top);
            for (QScreen* targetScreen : QGuiApplication::screens()) {
                // Qt 6.12 exposes a friendly display name, not the GDI device
                // name. Windows Qt keeps each monitor's unscaled desktop
                // origin, so geometry identifies the matching Qt screen.
                if (targetScreen->geometry().topLeft() != monitorOrigin) continue;
                const qreal ratio = targetScreen->devicePixelRatio();
                if (ratio <= 0) break;
                const QPoint logicalClientOrigin = targetScreen->geometry().topLeft() +
                    QPoint(qRound((clientOrigin.x - monitorInfo.rcMonitor.left) / ratio),
                           qRound((clientOrigin.y - monitorInfo.rcMonitor.top) / ratio));
                // Use relative widget coordinates: global Qt geometry can
                // still be stale here. Later Qt events reconcile size/DPR;
                // this fast path only positions the already fitted peers.
                MoveSimpleChrome(logicalClientOrigin + chromeViewOwnerOffset_);
                break;
            }
        }
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}

bool MainWindow::nativeEventFilter(const QByteArray&, void* message, qintptr*)
{
    const auto* nativeMessage = static_cast<const MSG*>(message);
    if (!nativeMessage || !isSimpleMode()) {
        return false;
    }

    switch (nativeMessage->message) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MOUSEWHEEL:
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        break;
    default:
        return false;
    }

    // The application-wide native filter also sees dialogs and other Qt
    // windows. Only accept messages on the magnifier's existing surfaces;
    // looking up HWNDs must not create native windows as a side effect.
    const HWND rootHandle = GetAncestor(nativeMessage->hwnd, GA_ROOT);
    QWidget* messageWindow = rootHandle
        ? QWidget::find(reinterpret_cast<WId>(rootHandle)) : nullptr;
    auto* assistant = findChild<AssistiveOverlay*>();
    const auto onSurface = [messageWindow](QWidget* surface) {
        return messageWindow && surface && messageWindow == surface->window();
    };
    if (!onSurface(this) && !onSurface(renderWidget_) &&
        !onSurface(topLeftPanel_) && !onSurface(bottomLeftPanel_) &&
        !onSurface(keystoneTrackingPanel_) && !onSurface(bottomRightPanel_) &&
        !onSurface(modeGridPopup_) && !onSurface(uiVisibilityPanel_) &&
        !onSurface(annotationOverlay_) && !onSurface(assistant)) {
        return false;
    }

    switch (nativeMessage->message) {
    case WM_MOUSEMOVE: {
        const QPoint position(nativeMessage->pt.x, nativeMessage->pt.y);
        const bool moved = !chromeNativeMousePositionKnown_ || position != chromeNativeMousePosition_;
        chromeNativeMousePosition_ = position;
        chromeNativeMousePositionKnown_ = true;
        if (moved) RevealSimpleChrome();
        break;
    }
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
        chromeKeyboardFocus_ = false;
        RevealSimpleChrome();
        break;
    case WM_MOUSEWHEEL:
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        RevealSimpleChrome();
        break;
    default:
        break;
    }
    return false;
}

} // namespace okuflow

#endif // _WIN32
