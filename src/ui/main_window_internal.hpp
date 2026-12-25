#pragma once
#ifdef _WIN32

#include "okuflow/ui/main_window.hpp"
#include "okuflow/ui/assistive_overlay.hpp"
#include "okuflow/ui/annotation_overlay.hpp"
#include "okuflow/ui/joystick_overlay.hpp"
#include "okuflow/ui/ultra_clear_text_overlay.hpp"
#include "okuflow/ui/ultra_clear_text_panel.hpp"
#include "okuflow/ui/video_transport.hpp"

#include "okuflow/app/app.hpp"
#include "okuflow/app/constants.hpp"
#include "okuflow/app/language_manager.hpp"
#include "okuflow/d3d12/presenter.hpp"
#include "okuflow/ui/color_scheme_picker.hpp"
#include "okuflow/ui/collapsible_section.hpp"
#include "okuflow/ui/live_status_text.hpp"
#include "okuflow/ui/responsive_slider_row.hpp"
#include "okuflow/ui/wheel_safe_combo_box.hpp"
#include "okuflow/ui/theme_contrast.hpp"
#include "okuflow/ui/ui_translation.hpp"

#include <QAbstractItemModel>
#include <QAbstractButton>
#include <QAction>
#include <QAccessible>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QCursor>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QDialogButtonBox>
#include <QDropEvent>
#include <QEvent>
#include <QFocusEvent>
#include <QAbstractItemView>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QLocale>
#include <QMouseEvent>
#include <QMimeData>
#include <QPainter>
#include <QPaintEvent>
#include <QParallelAnimationGroup>
#include <QPalette>
#include <QPlainTextEdit>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QRegion>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QScreen>
#include <QShortcut>
#include <QShowEvent>
#include <QSizePolicy>
#include <QSignalBlocker>
#include <QSlider>
#include <QSplitter>
#include <QStyle>
#include <QStyleHints>
#include <QStyleOptionButton>
#include <QStylePainter>
#include <QTabWidget>
#include <QTabBar>
#include <QScopedValueRollback>
#include <QLayout>
#include <QBoxLayout>
#include <QTextBrowser>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWindow>
#include <QUrl>

#include <algorithm>
#include <array>
#include <cmath>
#include <type_traits>
#include <utility>
#include <vector>

#include <windows.h>
#include <dbt.h>


namespace okuflow {

using namespace app_constants;

namespace {

constexpr int kSimpleChromeIdleMs = 5000;
constexpr int kSimpleChromeFadeMs = 260;
constexpr int kModeToastMs = 1200;
// The standard Android USB/ADB interface, including Samsung's WinUSB driver.
constexpr GUID kPhoneUsbInterfaceGuid{0xf72fe0d4,0xcbcb,0x407d,{0x88,0x14,0x9e,0xd6,0x73,0xd0,0xdd,0x6b}};
constexpr int kSimpleShortcutCount = 9;
int PresetShortcut(const QListWidgetItem* item,int row)
{
    if(!item || row<0 || row>=kSimpleShortcutCount)return 0;
    const auto eligible=item->data(kQuickModeShortcutRole);
    return !eligible.isValid() || eligible.toBool()?row+1:0;
}
constexpr int kAdvancedPanelMinimumWidth = 360;
constexpr int kAdvancedPanelDefaultWidth = 520;

QString PlainPresetLabel(const QString& original)
{
    if (original == QStringLiteral("Reading")) return QStringLiteral("Read a Page");
    if (original == QStringLiteral("High Contrast")) return QStringLiteral("High Contrast");
    if (original == QStringLiteral("Steady Text")) return QStringLiteral("Keep It Steady");
    if (original == QStringLiteral("Sharp Text")) return QStringLiteral("Sharpen Text");
    if (original == QStringLiteral("Large Zoom")) return QStringLiteral("Zoom In More");
    if (original == QStringLiteral("Low Light")) return QStringLiteral("See in Low Light");
    if (original == QStringLiteral("Scene Explain")) return QStringLiteral("Describe the Scene");
    return original;
}

// Current-mode carousel button. The label elides while painting, so live
// retranslation (which restores the full source text on Show/Polish) can never
// leave a clipped label, and the shortcut number is a separate trailing badge
// that is never elided away.
class ModeCarouselButton final : public QPushButton {
public:
    using QPushButton::QPushButton;

    void setShortcutNumber(int number)
    {
        if (shortcutNumber_ == number) {
            return;
        }
        shortcutNumber_ = number;
        updateGeometry();
        update();
    }

    QSize sizeHint() const override
    {
        QSize hint = QPushButton::sizeHint();
        if (shortcutNumber_ > 0) {
            hint.rwidth() += BadgeSize().width() + kBadgeGap;
        }
        return hint;
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QStylePainter painter(this);
        QStyleOptionButton option;
        initStyleOption(&option);
        const QString label = option.text;
        option.text.clear();
        painter.drawControl(QStyle::CE_PushButton, option);

        QRect contents =
            style()->subElementRect(QStyle::SE_PushButtonContents, &option, this);
        const QColor textColor = palette().color(
            isEnabled() ? QPalette::Active : QPalette::Disabled,
            QPalette::ButtonText);
        if (shortcutNumber_ > 0) {
            const QSize badgeSize = BadgeSize();
            QRect badge(QPoint(contents.right() - badgeSize.width() + 1,
                               contents.center().y() - badgeSize.height() / 2),
                        badgeSize);
            badge = QStyle::visualRect(layoutDirection(), contents, badge);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.setPen(QPen(textColor, 2));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(QRectF(badge).adjusted(1, 1, -1, -1), 6, 6);
            painter.setFont(BadgeFont());
            painter.drawText(badge, Qt::AlignCenter, QString::number(shortcutNumber_));
            const int reserved = badgeSize.width() + kBadgeGap;
            contents = layoutDirection() == Qt::RightToLeft
                           ? contents.adjusted(reserved, 0, 0, 0)
                           : contents.adjusted(0, 0, -reserved, 0);
        }
        painter.setFont(font());
        painter.setPen(textColor);
        painter.drawText(contents, Qt::AlignCenter,
                         fontMetrics().elidedText(label, Qt::ElideRight,
                                                  contents.width()));
    }

private:
    static constexpr int kBadgeGap = 10;

    QFont BadgeFont() const
    {
        QFont badgeFont = font();
        badgeFont.setPointSizeF(std::max(9.0, badgeFont.pointSizeF() * 0.75));
        badgeFont.setBold(true);
        return badgeFont;
    }

    QSize BadgeSize() const
    {
        const QFontMetrics metrics(BadgeFont());
        const int height = metrics.height() + 6;
        const int width = std::max(
            height, metrics.horizontalAdvance(QString::number(shortcutNumber_)) + 14);
        return {width, height};
    }

    int shortcutNumber_{};
};

// Retain QPushButton semantics, state, full text and accessible names while
// fitting the five actions in their corner group. Only their face changes.
class ChromeActionButton final : public QPushButton {
public:
    using QPushButton::QPushButton;
    enum class Face { Beside, Under, Icon };
    void SetFace(Face face) {
        if (face_ == face) return;
        face_ = face;
        setProperty("compactAction", face != Face::Beside);
        style()->unpolish(this); style()->polish(this);
        updateGeometry(); update();
    }
    QSize SizeHintForFace(Face face) const {
        if (hintText_ != text() || hintFont_ != font() || hintIconSize_ != iconSize() ||
            hintHasIcon_ != !icon().isNull() ||
            hintDpr_ != devicePixelRatioF()) {
            faceHints_ = {};
            hintText_ = text(); hintFont_ = font(); hintIconSize_ = iconSize();
            hintHasIcon_ = !icon().isNull();
            hintDpr_ = devicePixelRatioF();
        }
        auto& hint = faceHints_[static_cast<size_t>(face)];
        if (hint.isValid()) return hint;
        // Resolve the same inherited stylesheet, including compact padding,
        // without changing a visible button's face or native panel geometry.
        ChromeActionButton measure(text(), parentWidget());
        measure.setObjectName(objectName());
        measure.setFont(font());
        measure.setIcon(icon()); measure.setIconSize(iconSize());
        measure.setCheckable(isCheckable()); measure.setChecked(isChecked());
        measure.setEnabled(isEnabled());
        measure.ensurePolished(); measure.SetFace(face);
        hint = measure.sizeHint();
        return hint;
    }
    QSize sizeHint() const override {
        if (face_ == Face::Beside) return QPushButton::sizeHint();
        QStyleOptionButton option; initStyleOption(&option);
        const QSize content(face_ == Face::Icon ? iconSize().width()
                                               : std::max(iconSize().width(), fontMetrics().horizontalAdvance(text())),
                            iconSize().height() + (face_ == Face::Icon ? 0 : fontMetrics().height() + 3));
        return style()->sizeFromContents(QStyle::CT_PushButton, &option, content, this);
    }
    QSize minimumSizeHint() const override { return sizeHint(); }
protected:
    void changeEvent(QEvent* event) override {
        if (event->type() == QEvent::StyleChange || event->type() == QEvent::FontChange ||
            event->type() == QEvent::ApplicationFontChange) faceHints_ = {};
        QPushButton::changeEvent(event);
    }
    void paintEvent(QPaintEvent* event) override {
        if (face_ == Face::Beside) { QPushButton::paintEvent(event); return; }
        QStylePainter painter(this);
        QStyleOptionButton option; initStyleOption(&option);
        const QIcon image = option.icon;
        option.text.clear(); option.icon = {};
        painter.drawControl(QStyle::CE_PushButton, option);
        const QRect contents = style()->subElementRect(QStyle::SE_PushButtonContents, &option, this);
        const int totalHeight = iconSize().height() + (face_ == Face::Icon ? 0 : fontMetrics().height() + 3);
        const int top = contents.center().y() - totalHeight / 2;
        const QRect iconRect(contents.center().x() - iconSize().width() / 2, top,
                             iconSize().width(), iconSize().height());
        image.paint(&painter, iconRect, Qt::AlignCenter,
                    isEnabled() ? QIcon::Normal : QIcon::Disabled, isChecked() ? QIcon::On : QIcon::Off);
        if (face_ != Face::Icon) {
            const QRect label(contents.left(), iconRect.bottom() + 4, contents.width(), fontMetrics().height());
            style()->drawItemText(&painter, label, Qt::AlignCenter | Qt::TextShowMnemonic,
                                  option.palette, isEnabled(), text(),
                                  isChecked() ? QPalette::HighlightedText : QPalette::ButtonText);
        }
    }
private:
    Face face_{Face::Beside};
    mutable std::array<QSize, 3> faceHints_{};
    mutable QString hintText_;
    mutable QFont hintFont_;
    mutable QSize hintIconSize_;
    mutable bool hintHasIcon_{};
    mutable qreal hintDpr_{};
};

struct ChromeGridCell {
    QSize size;
    int row{};
    int column{};
    int columnSpan{1};
};

QSize ChromeGridSize(QWidget* panel, std::initializer_list<ChromeGridCell> cells)
{
    const auto* source = qobject_cast<QGridLayout*>(panel->layout());
    QGridLayout measure;
    measure.setContentsMargins(source->contentsMargins());
    measure.setHorizontalSpacing(source->horizontalSpacing());
    measure.setVerticalSpacing(source->verticalSpacing());
    for (const auto& cell : cells)
        measure.addItem(new QSpacerItem(cell.size.width(), cell.size.height(),
            QSizePolicy::Minimum, QSizePolicy::Minimum), cell.row, cell.column, 1, cell.columnSpan);
    const QMargins border = panel->contentsMargins();
    return measure.sizeHint() + QSize(border.left() + border.right(), border.top() + border.bottom());
}

// Keeps a companion widget's enabled state in step with a source widget, so a
// slider's value readout dims exactly when the slider does.
class EnabledMirror final : public QObject {
public:
    EnabledMirror(QWidget* source, QWidget* target)
        : QObject(target), target_(target)
    {
        source->installEventFilter(this);
        target_->setEnabled(source->isEnabled());
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() == QEvent::EnabledChange) {
            target_->setEnabled(static_cast<QWidget*>(watched)->isEnabled());
        }
        return false;
    }

private:
    QWidget* target_{};
};

// A wrapping companion retains the complete setting label when the native
// checkbox's single-line size hint would widen the inspector.
class CheckBoxLabel final : public QLabel {
public:
    explicit CheckBoxLabel(QCheckBox* checkbox)
        : QLabel(checkbox->text()), checkbox_(checkbox)
    {
        setWordWrap(true);
        setBuddy(checkbox);
        setToolTip(checkbox->toolTip());
        new EnabledMirror(checkbox, this);
    }
protected:
    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && rect().contains(event->position().toPoint()) && isEnabled()) {
            checkbox_->setFocus(Qt::MouseFocusReason);
            checkbox_->click();
            event->accept();
            return;
        }
        QLabel::mouseReleaseEvent(event);
    }
private:
    QCheckBox* checkbox_{};
};

class TrackingButtonRow final : public QWidget {
public:
    TrackingButtonRow(const QString& caption, const std::array<QPushButton*, 3>& buttons)
        : buttons_(buttons)
    {
        layout_ = new QGridLayout(this);
        layout_->setContentsMargins(0, 0, 0, 0);
        layout_->setSpacing(8);
        layout_->setSizeConstraint(QLayout::SetNoConstraint);
        caption_ = new QLabel(caption);
        caption_->setWordWrap(true);
        Reflow(3);
    }
    QSize minimumSizeHint() const override
    {
        int minimumWidth = caption_->minimumSizeHint().width();
        for (auto* button : buttons_) {
            minimumWidth = std::max(minimumWidth,
                button->minimumSizeHint().expandedTo(button->minimumSize()).width());
        }
        return QSize(minimumWidth, layout_->minimumSize().height());
    }
protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QWidget::resizeEvent(event);
        for (int columns : {3, 2, 1}) {
            std::array<int, 3> widths{};
            for (int index = 0; index < 3; ++index) {
                widths[index % columns] = std::max(widths[index % columns],
                    buttons_[index]->sizeHint().expandedTo(buttons_[index]->minimumSize()).width());
            }
            int required = (columns - 1) * layout_->horizontalSpacing();
            for (int column = 0; column < columns; ++column) required += widths[column];
            if (required <= event->size().width() || columns == 1) {
                Reflow(columns);
                break;
            }
        }
    }
private:
    void Reflow(int columns)
    {
        if (columns_ == columns) return;
        columns_ = columns;
        layout_->removeWidget(caption_);
        for (auto* button : buttons_) layout_->removeWidget(button);
        layout_->addWidget(caption_, 0, 0, 1, columns);
        for (int index = 0; index < 3; ++index) {
            layout_->addWidget(buttons_[index], 1 + index / columns, index % columns);
        }
        updateGeometry();
    }
    std::array<QPushButton*, 3> buttons_{};
    int columns_{};
    QLabel* caption_{};
    QGridLayout* layout_{};
};

// Slider readouts in display units, formatted for the active locale.
QString FormatPercent(int value)
{
    const QLocale locale;
    const QString number = locale.toString(value);
    // CLDR placement: Turkish prefixes the sign; these languages separate it
    // with a narrow no-break space. Others attach the locale's own sign.
    switch (locale.language()) {
    case QLocale::Turkish:
        return QStringLiteral("%") + number;
    case QLocale::German:
    case QLocale::French:
    case QLocale::Spanish:
    case QLocale::Russian:
    case QLocale::Czech:
    case QLocale::Swedish:
        return number + QStringLiteral(" %");
    default:
        return number + locale.percent();
    }
}

QString FormatScaled(int value, double divisor, int decimals)
{
    return QLocale().toString(value / divisor, 'f', decimals);
}

QString FormatSigned(int value)
{
    const QString number = QLocale().toString(value);
    return value > 0 ? QStringLiteral("+") + number : number;
}

bool HasEditableTextFocus()
{
    QWidget* focus = QApplication::focusWidget();
    while (focus) {
        if (qobject_cast<QLineEdit*>(focus) ||
            qobject_cast<QPlainTextEdit*>(focus)) {
            return true;
        }
        if (auto* combo = qobject_cast<QComboBox*>(focus); combo && combo->isEditable()) {
            return true;
        }
        focus = focus->parentWidget();
    }
    return false;
}

}  // namespace

namespace detail {

inline bool OwnsDesktopActivation()
{
    if (const HWND foreground = GetForegroundWindow()) {
        DWORD processId = 0;
        return GetWindowThreadProcessId(foreground, &processId) &&
               processId == GetCurrentProcessId();
    }
    // On an isolated non-active Win32 desktop (CreateDesktopW without
    // SwitchDesktop), GetForegroundWindow() returns nullptr while this
    // process owns thread-local active windows on that desktop.
    if (const HWND active = GetActiveWindow()) {
        DWORD processId = 0;
        return GetWindowThreadProcessId(active, &processId) &&
               processId == GetCurrentProcessId();
    }
    return false;
}

inline void ActivateOwnedWindow(QWidget* owner)
{
    if (!owner) return;
    if (const HWND handle = reinterpret_cast<HWND>(owner->winId())) {
        if (GetForegroundWindow()) {
            SetForegroundWindow(handle);
        } else {
            SetActiveWindow(handle);
        }
    }
    owner->activateWindow();
    QApplication::setActiveWindow(owner);
}

// Moves activation between OkuFlow's own windows before a keyboard focus
// change. Windows can refuse a plain activateWindow() depending on recent
// desktop input, which leaves keyboard focus in the previous window. Another
// application's foreground is never taken this way.
inline void ActivateForFocus(QWidget* window)
{
    if (OwnsDesktopActivation()) {
        ActivateOwnedWindow(window);
    } else {
        window->activateWindow();
    }
}

}  // namespace detail

} // namespace okuflow

#endif // _WIN32
