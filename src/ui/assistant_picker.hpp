#pragma once

#include "assistant_icons.hpp"
#include "assistant_switch.hpp"

#include "okuflow/ui/theme_contrast.hpp"
#include "okuflow/ui/wheel_safe_combo_box.hpp"
#include "okuflow/ui/ui_translation.hpp"
#include <QAction>
#include <QTextDocument>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPainter>
#include <QToolTip>
#include <QScreen>
#include <QScrollBar>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>
#include <functional>

namespace okuflow {

// Keep the applied value separate from the keyboard highlight. Navigating
// the list does not switch providers, change effort or send the draft.
enum ChatChoiceRole { VoiceChoiceRole=Qt::UserRole+1, AppliedChoiceRole, DefaultModelIdRole,
                      ProviderMarkRole, EffortLabelRole };

// Preserve combo-box accessibility and middle elision in the composer. Opening
// any selector shows the other choices for the active harness in the same popup.
class ChatChoice final : public WheelSafeComboBox {
public:
    std::function<void()> open;
    QIcon voiceIcon,controlIcon;
    void showPopup() override { if (open && isEnabled()) open(); }
protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto group=isEnabled()?QPalette::Active:QPalette::Disabled;
        const auto ink=palette().color(group,QPalette::ButtonText);
        const auto bounds=rect().adjusted(2,2,-2,-2);
        auto tint=palette().color(group,QPalette::Highlight);
        if (hasFocus() || (isEnabled() && underMouse())) {
            p.setPen(hasFocus() ? QPen(tint,3) : QPen(Qt::NoPen));
            tint.setAlpha(36);
            p.setBrush(tint);
            p.drawRoundedRect(bounds,7,7);
        }
        const auto visual=[this](QRect r){return QStyle::visualRect(layoutDirection(),rect(),r);};
        const bool compact=width()<185;
        const int margin=compact?5:10;
        const int size=compact?16:20;
        const int gap=compact?4:6;
        auto label=rect().adjusted(margin,0,-(margin+13),0);
        const auto mode=isEnabled()?QIcon::Normal:QIcon::Disabled;
        const bool voice=currentData(VoiceChoiceRole).toBool();
        if (!controlIcon.isNull()) label.setRight(label.right()-16-gap);
        if (voice) label.setRight(label.right()-16-gap);
        const auto icon=itemIcon(currentIndex());
        if (!icon.isNull() && label.width()>=size+gap+fontMetrics().averageCharWidth()*4) {
            icon.paint(&p,visual(QRect(margin,(height()-size)/2,size,size)),Qt::AlignCenter,mode);
            label.setLeft(label.left()+size+gap);
        }
        const auto title=fontMetrics().elidedText(currentText(),Qt::ElideMiddle,label.width());
        p.setPen(ink);
        const auto align=isRightToLeft()?Qt::AlignRight:Qt::AlignLeft;
        p.drawText(visual(label),Qt::AlignAbsolute|align|Qt::AlignVCenter|Qt::TextSingleLine,title);
        if (voice) {
            const int x=label.left()+qMin(fontMetrics().horizontalAdvance(title),label.width())+gap;
            voiceIcon.paint(&p,visual(QRect(x,(height()-16)/2,16,16)),Qt::AlignCenter,mode);
        }
        if (!controlIcon.isNull())
            controlIcon.paint(&p,visual(QRect(label.right()+gap,(height()-16)/2,16,16)),Qt::AlignCenter,mode);
        const QPoint center=visual(QRect(width()-margin-10,height()/2-4,10,8)).center();
        p.setPen(QPen(ink,1.8,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
        p.drawPolyline(QPolygon{center+QPoint(-4,-1),center+QPoint(0,3),center+QPoint(4,-1)});
    }
    bool event(QEvent* event) override
    {
        if (event->type()==QEvent::ToolTip && currentIndex()>=0) {
            // Remote display names and local paths are text, never HTML.
            QString hint=currentText();
            auto detail=currentData(Qt::ToolTipRole).toString();
            if (!detail.isEmpty() && detail!=hint) hint+="\n"+detail;
            if (currentData(VoiceChoiceRole).toBool()) hint+="\n"+TranslateUi(QStringLiteral("Voice message"));
            if (!toolTip().isEmpty()) hint+="\n"+toolTip();
            QToolTip::showText(static_cast<QHelpEvent*>(event)->globalPos(),Qt::convertFromPlainText(hint),this);
            return true;
        }
        return WheelSafeComboBox::event(event);
    }
    void keyPressEvent(QKeyEvent* event) override
    {
        switch (event->key()) {
        case Qt::Key_Return: case Qt::Key_Enter: case Qt::Key_Space:
        case Qt::Key_Up: case Qt::Key_Down: case Qt::Key_F4:
            showPopup();
            return;
        default:
            // Typing a letter while tabbing past a closed selector should
            // never silently route a draft to a different agent.
            event->ignore();
        }
    }
};

// Render the provider mark in its original colors, including on highlighted
// rows. Voice capability and the saved selection are independent of the mark.
class ChatChoiceDelegate final : public QStyledItemDelegate {
public:
    explicit ChatChoiceDelegate(QListWidget* list)
        : QStyledItemDelegate(list)
    {
        const auto palette=list->palette();
        const auto ink=palette.color(QPalette::Text);
        voice_=theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/chat-mic.svg"),ink,ink);
        check_=theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/done.svg"),ink,ink);
    }
    QSize sizeHint(const QStyleOptionViewItem& option,const QModelIndex&) const override
    {
        return {0,qMax(42,option.fontMetrics.height()+18)};
    }
    void paint(QPainter* painter,const QStyleOptionViewItem& option,const QModelIndex& index) const override
    {
        auto opt=option;
        initStyleOption(&opt,index);
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const bool cursor=opt.state.testFlag(QStyle::State_Selected);
        const bool applied=index.data(AppliedChoiceRole).toBool();
        if (cursor || applied || opt.state.testFlag(QStyle::State_MouseOver)) {
            auto tint=opt.palette.color(QPalette::Highlight);
            tint.setAlpha(cursor ? 50 : 28);
            painter->setBrush(tint);
            painter->setPen(opt.state.testFlag(QStyle::State_HasFocus)
                ? QPen(opt.palette.color(QPalette::Highlight),2) : QPen(Qt::NoPen));
            painter->drawRoundedRect(opt.rect.adjusted(1,1,-1,-1),6,6);
        }
        const int margin=opt.rect.width()<155 ? 5 : 8;
        auto label=opt.rect.adjusted(margin,0,-margin,0);
        const auto visual=[&](QRect r){return QStyle::visualRect(opt.direction,opt.rect,r);};
        const auto badge=[&](const QIcon& icon,int x,int size) {
            icon.paint(painter,visual(QRect(x,label.top()+(label.height()-size)/2,size,size)));
        };
        if (!opt.icon.isNull()) {
            badge(opt.icon,label.left(),21);
            label.adjust(29,0,0,0);
        }
        if (applied) {
            badge(check_,label.right()-17,18);
            label.adjust(0,0,-22,0);
        }
        if (index.data(VoiceChoiceRole).toBool()) {
            badge(voice_,label.right()-17,18);
            label.adjust(0,0,-22,0);
        }
        painter->setPen(opt.palette.color(QPalette::Text));
        painter->setFont(opt.font);
        const auto align=opt.direction==Qt::RightToLeft?Qt::AlignRight:Qt::AlignLeft;
        painter->drawText(visual(label),Qt::AlignAbsolute|align|Qt::AlignVCenter|Qt::TextSingleLine,
            opt.fontMetrics.elidedText(opt.text,Qt::ElideMiddle,label.width()));
        painter->restore();
    }
private:
    QIcon voice_,check_;
};

class ChatPickerPopup final : public QFrame {
public:
    ChatPickerPopup(QWidget* parent, QComboBox* harness, QComboBox* model,
                    QComboBox* effort, QComboBox* anchor, QAction* control)
        : QFrame(parent,Qt::Popup | Qt::FramelessWindowHint)
    {
        setObjectName("chatPickerPopup");
        // Popups are windows and do not inherit an individual chat's direction.
        setLayoutDirection(anchor->layoutDirection());
        setAttribute(Qt::WA_DeleteOnClose);
        setAttribute(Qt::WA_NoMouseReplay);
        setStyleSheet(QStringLiteral(
            "QFrame#chatPickerPopup {background: palette(window);border: 1px solid palette(mid);border-radius: 12px;}"
            "QLabel {font-weight:600;padding: 0px 6px;}"
            "QListWidget {border: 2px solid transparent;background: palette(window);outline: none;}"
            "QTabWidget::pane {border:0;}"
            "QTabBar::tab {background:palette(window);color:palette(window-text);padding:0 8px;"
            "min-height:40px;border:0;border-bottom:3px solid palette(mid);}"
            "QTabBar::tab:selected {border-bottom-color:palette(highlight);font-weight:600;}"
            "QLineEdit {padding: 7px 10px;background: palette(base);border: 2px solid palette(mid);border-radius: 7px;}"
            "QLineEdit#chatModelSearch QToolButton {min-height:0px;padding:0px;border:none;background:transparent;}"
            "QLineEdit:focus,QListWidget:focus {border: 2px solid palette(highlight);}"));
        const auto bounds=anchor->screen()->availableGeometry().adjusted(8,8,-8,-8);
        const bool compact=bounds.width()<620;
        auto* layout=new QVBoxLayout(this);
        layout->setContentsMargins(compact?8:12,12,compact?8:12,12);
        layout->setSpacing(10);
        QHBoxLayout* columns=nullptr;
        if (bounds.width()<480) {
            // At high magnification three columns can leave only an ellipsis
            // between a provider mark and its check. Share the same lists.
            tabs_=new QTabWidget;
            tabs_->setObjectName("chatPickerTabs");
            tabs_->setDocumentMode(true);
            tabs_->tabBar()->setExpanding(true);
            tabs_->tabBar()->installEventFilter(this);
            layout->addWidget(tabs_,1);
        } else {
            columns=new QHBoxLayout;
            columns->setSpacing(compact?5:10);
            layout->addLayout(columns,1);
        }
        QWidget* initial=nullptr;
        QListWidgetItem* addAgent=nullptr;
        int rows=0;
        QWidget* previous=nullptr;
        // A popup has its own window palette, which can differ from the
        // docked or floating chat. Recolor monochrome marks on this surface.
        assistant_icons::Icons icons(palette(),QPalette::Text);
        for (auto* combo : {harness,model,effort}) {
            if (combo->isHidden() || !combo->isEnabled()) continue;
            if (previous && columns) {
                auto* separator=new QFrame;
                separator->setFrameShape(QFrame::VLine);
                separator->setFixedWidth(1);
                separator->setStyleSheet("border:0;background:palette(mid);");
                columns->addWidget(separator);
            }
            auto* column=new QVBoxLayout;
            if (tabs_) {
                auto* page=new QWidget;
                page->setLayout(column);
                column->setContentsMargins(0,6,0,0);
                tabs_->addTab(page,combo->accessibleName());
                if (combo==anchor) tabs_->setCurrentWidget(page);
            } else {
                // Give program names extra room on scaled displays.
                const int weight=compact ? (combo==model ? 43 : combo==harness ? 34 : 23) :
                                          (combo==model ? 5 : 3);
                columns->addLayout(column,weight);
                auto* label=new QLabel(combo->accessibleName());
                label->setTextFormat(Qt::PlainText);
                label->setWordWrap(true);
                column->addWidget(label);
            }
            auto* list=new QListWidget;
            list->setItemDelegate(new ChatChoiceDelegate(list));
            list->setMouseTracking(true);
            list->setObjectName(combo->objectName()+"List");
            list->setAccessibleName(combo->accessibleName());
            list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            list->setTextElideMode(Qt::ElideMiddle);
            list->setUniformItemSizes(true);
            list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
            list->setMinimumWidth(0);
            list->installEventFilter(this);
            lists_.append(list);
            if (combo==model) {
                models_=list;
                search_=new QLineEdit;
                search_->setObjectName("chatModelSearch");
                search_->setPlaceholderText(TranslateUi(QStringLiteral("Search models")));
                search_->setAccessibleName(search_->placeholderText());
                search_->setClearButtonEnabled(true);
                const auto ink=palette().color(QPalette::Text);
                auto* find=search_->addAction(theme_contrast::ThemedIcon(
                    QStringLiteral(":/okuflow/icons/search.svg"),ink,ink),QLineEdit::LeadingPosition);
                find->setText(search_->placeholderText());
                connect(find,&QAction::triggered,search_,[this]{search_->setFocus();});
                search_->installEventFilter(this);
                if (tabs_) column->addWidget(search_);
                else layout->insertWidget(0,search_);
                if (previous && !tabs_) setTabOrder(previous,search_);
                previous=search_;
                empty_=new QLabel(TranslateUi(QStringLiteral("No matching models")));
                empty_->setWordWrap(true);
                empty_->hide();
                column->addWidget(empty_);
                connect(search_,&QLineEdit::textChanged,this,[this](const QString& query) {
                    int first=-1;
                    for (int i=0;i<models_->count();++i) {
                        auto* item=models_->item(i);
                        const bool show=item->data(Qt::UserRole).toString().contains(query.trimmed(),Qt::CaseInsensitive);
                        item->setHidden(!show);
                        if (show && first<0) first=i;
                    }
                    models_->setCurrentRow(first);
                    empty_->setVisible(first<0);
                });
            }
            column->addWidget(list,1);
            if (previous && (!tabs_ || previous==search_)) setTabOrder(previous,list);
            previous=list;
            if (combo==anchor) initial=combo==model ? static_cast<QWidget*>(search_) : list;
            rows=qMax(rows,combo->count());
            for (int i=0;i<combo->count();++i) {
                const auto title=combo->itemText(i);
                const auto hint=combo->itemData(i,Qt::ToolTipRole).toString();
                const auto mark=combo->itemData(i,ProviderMarkRole);
                const auto icon=mark.isValid() ? icons(mark.value<assistant_icons::Mark>()) : combo->itemIcon(i);
                auto* item=new QListWidgetItem(icon,title,list);
                if (combo==harness && combo->itemData(i).toInt()==-1) {
                    addAgent=item;
                    item->setData(Qt::AccessibleTextRole,title);
                }
                item->setData(Qt::UserRole,title+" "+hint);
                if (i==combo->currentIndex()) {
                    item->setData(AppliedChoiceRole,true);
                    auto selected=item->font();selected.setWeight(QFont::DemiBold);item->setFont(selected);
                }
                // Qt tooltips auto-detect rich text, including agent labels.
                auto detail=hint.isEmpty()?title:hint;
                if (combo->itemData(i,VoiceChoiceRole).toBool()) {
                    const auto voice=TranslateUi(QStringLiteral("Voice message"));
                    item->setData(VoiceChoiceRole,true);
                    item->setData(Qt::AccessibleDescriptionRole,voice);
                    detail+="\n"+voice;
                }
                item->setToolTip(Qt::convertFromPlainText(detail));
            }
            list->setCurrentRow(combo->currentIndex());
            list->scrollToItem(list->currentItem(),QAbstractItemView::PositionAtCenter);
            const auto apply=[this,combo,list](QListWidgetItem* item) {
                if (!item || item->isHidden() || !list->isVisible() || !combo->isEnabled()) return;
                const int row=list->row(item);
                close();
                if (row>=0) emit combo->activated(row);
            };
            connect(list,&QListWidget::itemClicked,this,apply);
            connect(list,&QListWidget::itemActivated,this,apply);
            // Do not apply a stale row if login, configuration, or the agent
            // replaces the options while this menu is open.
            connect(combo->model(),&QAbstractItemModel::rowsAboutToBeRemoved,this,&QWidget::close);
            connect(combo->model(),&QAbstractItemModel::modelAboutToBeReset,this,&QWidget::close);
        }
        // Keep permissions outside the scrollable lists. Only a deliberate
        // activation of this switch may request a change to the active agent.
        auto* rule=new QFrame;
        rule->setFixedHeight(1);
        rule->setStyleSheet("border:0;background:palette(mid);");
        layout->addWidget(rule);
        auto* button=new ChatSwitch(ChatSwitch::Kind::AssistantControl);
        button->setText(control->text());
        button->setObjectName("chatControl");
        button->setAccessibleName(control->text());
        button->setAccessibleDescription(control->toolTip());
        button->setToolTip(control->toolTip());
        button->setChecked(control->data().toBool());
        button->setEnabled(control->isEnabled());
        button->installEventFilter(this);
        layout->addWidget(button,0,Qt::AlignTrailing);
        if (previous && !tabs_) setTabOrder(previous,button);
        connect(control,&QAction::changed,this,&QWidget::close);
        connect(button,&QCheckBox::clicked,this,[this,control] {
            if (!isVisible() || !control->isEnabled()) return;
            close(); // Release the popup grab before a permission dialog opens.
            control->trigger();
        });
        const auto origin=anchor->mapToGlobal(QPoint(0,0));
        const int width=qMin(bounds.width(),lists_.size()==3?720:lists_.size()==2?548:370);
        const int rowHeight=qMax(42,fontMetrics().height()+18);
        const int height=qMin(bounds.height(),52+button->minimumHeight()+21+
            (tabs_?tabs_->tabBar()->sizeHint().height():fontMetrics().height())+
            (search_ ? search_->sizeHint().height()+10 : 0)+qBound(3,rows,9)*rowHeight);
        const int x=layoutDirection()==Qt::RightToLeft?origin.x()+anchor->width()-width:origin.x();
        const int y=origin.y()-height-6>=bounds.top()?origin.y()-height-6:origin.y()+anchor->height()+6;
        setGeometry(qBound(bounds.left(),x,bounds.right()-width+1),
                    qBound(bounds.top(),y,bounds.bottom()-height+1),width,height);
        show();
        if (addAgent && !tabs_) {
            const auto* list=addAgent->listWidget();
            if (list->fontMetrics().horizontalAdvance(addAgent->text())+20>list->viewport()->width())
                addAgent->setText(QStringLiteral("+ ACP"));
        }
        if (initial) initial->setFocus(Qt::PopupFocusReason);
    }
protected:
    bool eventFilter(QObject* watched,QEvent* event) override
    {
        if (event->type()!=QEvent::KeyPress) return false;
        auto* key=static_cast<QKeyEvent*>(event);
        if (key->key()==Qt::Key_Escape) { close(); return true; }
        if (auto* button=qobject_cast<QCheckBox*>(watched)) {
            if (key->key()!=Qt::Key_Return && key->key()!=Qt::Key_Enter) return false;
            if (!key->isAutoRepeat()) button->click();
            return true;
        }
        auto* list=watched==search_ ? models_ : qobject_cast<QListWidget*>(watched);
        if (!list) return false;
        if (!tabs_ && watched==search_ && (key->key()==Qt::Key_Backtab ||
                (key->key()==Qt::Key_Tab && key->modifiers().testFlag(Qt::ShiftModifier)))) {
            if (const auto provider=lists_.value(lists_.indexOf(models_)-1)) {
                provider->setFocus(); return true;
            }
        }
        if (key->key()==Qt::Key_Return || key->key()==Qt::Key_Enter) {
            if (!key->isAutoRepeat() && list->currentItem()) emit list->itemActivated(list->currentItem());
            return true;
        }
        if (watched==search_ && (key->key()==Qt::Key_Down || key->key()==Qt::Key_Up)) {
            list->setFocus();
            return true;
        }
        if (key->key()==Qt::Key_Left || key->key()==Qt::Key_Right) {
            if (watched==search_ && !search_->text().isEmpty()) return false;
            const int direction=((key->key()==Qt::Key_Right) != isRightToLeft())?1:-1;
            const int target=lists_.indexOf(list)+direction;
            auto* next=lists_.value(target);
            if (next && tabs_) tabs_->setCurrentIndex(target);
            if (next==models_ && search_) search_->setFocus();
            else if (next) next->setFocus();
            return true;
        }
        return false;
    }
private:
    QTabWidget* tabs_{};
    QLabel* empty_{};
    QList<QListWidget*> lists_;
    QListWidget* models_{};
    QLineEdit* search_{};
};
} // namespace okuflow
