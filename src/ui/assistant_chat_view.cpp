#ifdef _WIN32
#include "okuflow/ui/assistant_chat_view.hpp"
#include "okuflow/ui/ui_translation.hpp"
#include "okuflow/ui/live_status_text.hpp"
#include "okuflow/ui/theme_contrast.hpp"
#include "assistant_picker.hpp"
#include "assistant_switch.hpp"
#include "assistant_icons.hpp"
#include "assistant_effort.hpp"
#include "okuflow/common/voice_message.hpp"
#include <QApplication>
#include <QBuffer>
#include <QImageReader>
#include <QCheckBox>
#include <QDateTime>
#include <QEvent>
#include <QFrame>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QPlainTextEdit>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QScopeGuard>
#include <QStyle>
#include <QTextBrowser>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QToolButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <optional>

namespace okuflow {
namespace {
QPushButton* Action(const QString& text,const char* name,QWidget* parent=nullptr)
{
    auto* button=new QPushButton(text,parent);
    button->setObjectName(QString::fromLatin1(name));
    button->setAutoDefault(false); button->setDefault(false);
    button->setMinimumHeight(44);
    button->setAccessibleName(text);
    return button;
}
QString Escape(const QString& text) { return text.toHtmlEscaped().replace(QLatin1Char('\n'),QStringLiteral("<br>")); }
class ChatBlockIdentity final : public QTextBlockUserData {
public:
    QString messageId;
    int part{}; // heading or message body, both root-level paragraphs
};
struct ChatTextAnchor {
    QString messageId;
    int part{}, offset{}, absolute{};
};
ChatTextAnchor CaptureChatAnchor(QTextDocument* document,int position)
{
    const auto block=document->findBlock(position);
    const auto* identity=dynamic_cast<ChatBlockIdentity*>(block.userData());
    return {identity?identity->messageId:QString(),identity?identity->part:0,
            position-block.position(),position};
}
std::optional<int> RestoreChatAnchor(QTextDocument* document,const ChatTextAnchor& anchor)
{
    if(anchor.messageId.isEmpty())return {};
    for(auto block=document->begin();block.isValid();block=block.next()) {
        const auto* identity=dynamic_cast<ChatBlockIdentity*>(block.userData());
        if(identity && identity->messageId==anchor.messageId && identity->part==anchor.part)
            return block.position()+std::clamp(anchor.offset,0,std::max(0,block.length()-1));
    }
    return {};
}
void TagChatBlocks(QTextDocument* document,const QJsonArray& messages)
{
    auto block=document->begin();int index=0;
    for(const auto value:messages) {
        const auto id=value.toObject().value("id").toString();
        const QString identity=id.isEmpty()?QStringLiteral("index/%1").arg(index):QStringLiteral("id/")+id;
        for(int part=0;part<2 && block.isValid();++part,block=block.next()) {
            auto* data=new ChatBlockIdentity;
            data->messageId=identity;data->part=part;block.setUserData(data);
        }
        ++index;
    }
}
struct ChatReadingState {
    ChatTextAnchor anchor, position, top;
    int scroll{}, topOffset{};
    bool follow{};
};
ChatReadingState CaptureChatReadingState(QTextBrowser* transcript)
{
    const auto cursor=transcript->textCursor();
    const int scroll=transcript->verticalScrollBar()->value();
    const auto top=transcript->cursorForPosition(QPoint(0,0));
    return {CaptureChatAnchor(transcript->document(),cursor.anchor()),
        CaptureChatAnchor(transcript->document(),cursor.position()),
        CaptureChatAnchor(transcript->document(),top.position()),scroll,
        transcript->cursorRect(top).top(),
        !cursor.hasSelection() && scroll>=transcript->verticalScrollBar()->maximum()-4};
}
void RestoreChatReadingState(QTextBrowser* transcript,const ChatReadingState& state)
{
    QTextCursor restored(transcript->document());
    const int end=std::max(0,transcript->document()->characterCount()-1);
    const auto anchor=RestoreChatAnchor(transcript->document(),state.anchor);
    const auto position=RestoreChatAnchor(transcript->document(),state.position);
    if((!state.anchor.messageId.isEmpty() && !anchor) || (!state.position.messageId.isEmpty() && !position)) {
        // A removed message must not transfer selection to unrelated text.
        restored.setPosition(position.value_or(anchor.value_or(end)));
    } else {
        restored.setPosition(anchor.value_or(std::min(state.anchor.absolute,end)));
        restored.setPosition(position.value_or(std::min(state.position.absolute,end)),QTextCursor::KeepAnchor);
    }
    transcript->setTextCursor(restored);
    if(state.follow)transcript->verticalScrollBar()->setValue(transcript->verticalScrollBar()->maximum());
    else if(const auto position=RestoreChatAnchor(transcript->document(),state.top)) {
        QTextCursor top(transcript->document());top.setPosition(*position);
        const int delta=transcript->cursorRect(top).top()-state.topOffset;
        transcript->verticalScrollBar()->setValue(transcript->verticalScrollBar()->value()+delta);
    } else transcript->verticalScrollBar()->setValue(state.scroll);
}
}
AssistantChatView::AssistantChatView(QWidget* parent):QWidget(parent)
{
    setObjectName(QStringLiteral("assistantChatView"));setAttribute(Qt::WA_StyledBackground);
    setStyleSheet(QStringLiteral(
        "QWidget#assistantChatView { background: palette(base); }"
        "QPushButton:focus, QToolButton:focus, QPlainTextEdit:focus, QCheckBox:focus, QComboBox:focus { border: 3px solid palette(highlight); }"
        "QFrame#chatDrawer { background: palette(base); border: 1px solid palette(mid); }"
        "QTextBrowser#chatMessages { background: palette(base); border: none; padding: 12px; }"
        "QPlainTextEdit#chatComposer { background: palette(base); border: 1px solid palette(mid); border-radius: 6px; padding: 8px; }"
        "QPushButton#chatSend { background: palette(highlight); color: palette(highlighted-text); border-radius: 6px; padding: 6px 12px; min-width: 78px; }"
        "QPushButton#chatSend:disabled { background: palette(button); color: palette(button-text); }"
        "QPushButton#chatSend:focus { border: 3px solid palette(highlighted-text); }"));
    auto* root=new QVBoxLayout(this); root->setContentsMargins(0,0,0,0); root->setSpacing(0);
    auto* header=new QWidget;
    header_=header;header->setObjectName(QStringLiteral("chatHeader"));
    auto* bar=new QHBoxLayout(header); bar->setContentsMargins(12,4,12,4); bar->setSpacing(6);
    header->setMinimumHeight(52);
    connectionDot_=new QLabel;connectionDot_->setFixedSize(12,12);connectionDot_->setAccessibleName(QStringLiteral("Assistant Connection"));
    bar->addWidget(connectionDot_);SetConnectionState(false);
    connection_=new QLabel(QStringLiteral("Starting Codex..."));
    connection_->setTextFormat(Qt::PlainText);
    connection_->setWordWrap(true);
    connection_->setMinimumWidth(80);
    connection_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    bar->addWidget(connection_,1);
    connect_=Action(QStringLiteral("Connect ChatGPT"),"chatConnect");
    new_=Action(QStringLiteral("New"),"chatNew");
    new_->setIcon(theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/chat-new.svg"),palette().color(QPalette::ButtonText),palette().color(QPalette::Disabled,QPalette::ButtonText)));
    new_->setAccessibleName(QStringLiteral("New Conversation"));
    new_->setToolTip(QStringLiteral("New Conversation"));
    new_->setMinimumWidth(44);
    header->installEventFilter(this);
    new_->setIconSize(QSize(24,24));bar->addWidget(new_);
    auto* historyButton=new QToolButton;
    historyButton->setObjectName(QStringLiteral("chatHistory"));
    SetLiveText(historyButton,QStringLiteral("Assistant History"),LivePoliteness::kSilent);
    historyButton->setIcon(theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/chat-history.svg"),palette().color(QPalette::ButtonText),palette().color(QPalette::Disabled,QPalette::ButtonText)));
    historyButton->setIconSize(QSize(24,24));historyButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    historyButton->setAccessibleName(QStringLiteral("Assistant History"));
    historyButton->setToolTip(QStringLiteral("Assistant History"));
    historyButton->setMinimumSize(44,44); bar->addWidget(historyButton);
    auto* settingsButton=new QToolButton;
    settingsButton->setObjectName(QStringLiteral("chatSettings"));
    SetLiveText(settingsButton,QStringLiteral("Assistant settings"),LivePoliteness::kSilent);
    settingsButton->setIcon(theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/chat-settings.svg"),palette().color(QPalette::ButtonText),palette().color(QPalette::Disabled,QPalette::ButtonText)));
    settingsButton->setIconSize(QSize(24,24));settingsButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    settingsButton->setAccessibleName(QStringLiteral("Assistant settings"));
    settingsButton->setToolTip(QStringLiteral("Assistant settings"));
    settingsButton->setMinimumSize(44,44); bar->addWidget(settingsButton);
    root->addWidget(header);
    // Short floating windows can fit fewer controls than a voice attachment
    // needs. Let the conversation scroll instead of squeezing the message or
    // approval area to zero. Drawers use the full space below the header.
    conversation_=new QScrollArea;
    conversation_->setWidgetResizable(true);
    conversation_->setFocusPolicy(Qt::NoFocus);
    conversation_->setFrameShape(QFrame::NoFrame);
    connect(conversation_->verticalScrollBar(),&QScrollBar::rangeChanged,this,[this](int,int maximum) {
        // Resizing or reopening a short window must keep Stop and the clip
        // controls in reach. Do not scroll away from an active approval.
        if ((recording_ || voiceAttached_) && (!approval_ || approval_->isHidden()) &&
            bodyContent_ && !bodyContent_->isAncestorOf(QApplication::focusWidget()))
            conversation_->verticalScrollBar()->setValue(maximum);
    });
    auto* page=new QWidget;
    auto* pageLayout=new QVBoxLayout(page);
    pageLayout->setContentsMargins(0,0,0,0);
    pageLayout->setSpacing(0);
    conversation_->setWidget(page);
    root->addWidget(conversation_,1);
    bodyContent_=new QWidget;
    auto* messages=new QVBoxLayout(bodyContent_); messages->setContentsMargins(0,0,0,0); messages->setSpacing(6);
    transcript_=new QTextBrowser;
    transcript_->setObjectName(QStringLiteral("chatMessages"));
    transcript_->setOpenLinks(false); transcript_->setOpenExternalLinks(false);
    transcript_->setAccessibleName(QStringLiteral("Assistant Conversation"));
    transcript_->viewport()->installEventFilter(this);
    QFont font=transcript_->font();font.setPixelSize(20);transcript_->setFont(font);
    transcript_->setMinimumHeight(108);
    messages->addWidget(transcript_,1);
    emptyChat_=new QWidget;
    auto* starters=new QVBoxLayout(emptyChat_);
    starters->setContentsMargins(12,8,12,8);
    starters->setSpacing(10);
    starters->addStretch();
    startVoice_=Action(QStringLiteral("Record voice message"),"chatStartVoice");
    startFile_=Action(QStringLiteral("Transcribe video audio"),"chatStartFile");
    for (auto* action : {startVoice_,startFile_}) {
        action->setIconSize(QSize(24,24));
        action->setMinimumHeight(52);
        starters->addWidget(action);
    }
    starters->addStretch();
    messages->addWidget(emptyChat_,1);
    pageLayout->addWidget(bodyContent_,1);

    const auto drawer=[this,root](const QString& title)->QWidget* {
        auto* frame=new QFrame(this); frame->setObjectName(QStringLiteral("chatDrawer"));
        root->addWidget(frame,1);
        auto* layout=new QVBoxLayout(frame); layout->setContentsMargins(12,12,12,12);
        auto* row=new QHBoxLayout;
        auto* label=new QLabel(title);label->setTextFormat(Qt::PlainText);row->addWidget(label,1);
        auto* close=Action(QStringLiteral("Close"),"chatCloseDrawer");row->addWidget(close);
        connect(close,&QPushButton::clicked,this,&AssistantChatView::CloseDrawer);
        layout->addLayout(row);
        auto* escape=new QShortcut(QKeySequence(Qt::Key_Escape),frame);
        escape->setContext(Qt::WidgetWithChildrenShortcut);
        connect(escape,&QShortcut::activated,this,&AssistantChatView::CloseDrawer);
        frame->hide();return frame;
    };
    settingsDrawer_=drawer(QStringLiteral("Assistant settings"));
    auto* settings=qobject_cast<QVBoxLayout*>(settingsDrawer_->layout());
    auto* ai=Action(QStringLiteral("AI Settings"),"chatAISettings");
    connect(ai,&QPushButton::clicked,this,&AssistantChatView::AISettingsRequested);
    settings->addWidget(ai);
    transcribeFile_=Action(QStringLiteral("Transcribe video audio"),"chatTranscribeFile");
    settings->addWidget(transcribeFile_);
    connect(transcribeFile_,&QPushButton::clicked,this,[this] {
        CloseDrawer();
        emit TranscriptionRequested(false);
    });
    settings->addWidget(connect_);
    usage_=new QLabel;usage_->setTextFormat(Qt::PlainText);usage_->setWordWrap(true);settings->addWidget(usage_);
    advisory_=new QLabel;
    advisory_->setObjectName("chatProviderAdvisory");
    advisory_->setTextFormat(Qt::PlainText);
    advisory_->setWordWrap(true);
    advisory_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    advisory_->hide();
    settings->addWidget(advisory_);
    settingsScroll_=new QScrollArea;settingsScroll_->setWidgetResizable(true);settingsScroll_->setFrameShape(QFrame::NoFrame);settings->addWidget(settingsScroll_,1);
    historyDrawer_=drawer(QStringLiteral("Assistant History"));
    auto* historyLayout=qobject_cast<QVBoxLayout*>(historyDrawer_->layout());
    history_=new QListWidget;history_->setAccessibleName(QStringLiteral("Assistant History"));history_->setWordWrap(true);
    historyLayout->addWidget(history_,1);
    auto* historyActions=new QHBoxLayout;
    rename_=Action(QStringLiteral("Rename"),"chatRename");export_=Action(QStringLiteral("Export"),"chatExport");delete_=Action(QStringLiteral("Delete"),"chatDelete");
    for (auto* button:{rename_,export_,delete_})historyActions->addWidget(button);
    historyLayout->addLayout(historyActions);
    connect(history_,&QListWidget::itemActivated,this,[this](QListWidgetItem* row) {emit ChatSelected(row->data(Qt::UserRole).toString());CloseDrawer();});
    connect(new_,&QPushButton::clicked,this,&AssistantChatView::ChatNewRequested);
    connect(historyButton,&QToolButton::clicked,this,[this]{ShowHistory();emit ChatHistoryRequested();});
    connect(settingsButton,&QToolButton::clicked,this,&AssistantChatView::ShowSettings);

    actionStrip_=new QWidget;
    auto* active=new QHBoxLayout(actionStrip_);active->setContentsMargins(12,2,12,2);
    stop_=Action(QStringLiteral("Stop"),"chatStop");stopUndo_=Action(QStringLiteral("Stop and undo (Ctrl+Shift+U)"),"chatStopUndo");
    readAloud_=Action(QStringLiteral("Read Aloud"),"chatReadAloud");
    active->addWidget(stop_);active->addWidget(stopUndo_);active->addStretch(1);
    root->addWidget(actionStrip_);actionStrip_->hide();
    connect(stop_,&QPushButton::clicked,this,&AssistantChatView::StopRequested);
    connect(stopUndo_,&QPushButton::clicked,this,&AssistantChatView::StopAndUndoRequested);
    connect(readAloud_,&QPushButton::clicked,this,[this] {
        auto rows=snapshot_.value("messages").toArray();
        for (auto it=rows.constEnd();it!=rows.constBegin();) {
            const auto row=(--it)->toObject();
            if(row.value("role").toString()=="assistant" && row.value("status").toString()=="completed" && row.value("complete").toBool()) {
                emit ChatReadAloudRequested(row.value("id").toString(),row.value("text").toString());return;
            }
        }
    });
    reviewLease_=Action(QStringLiteral("Review lease permissions"),"chatReviewLease");
    reviewLease_->hide();
    connect(reviewLease_,&QPushButton::clicked,this,[this] {
        ShowSettings();
        emit LeaseReviewRequested();
        QTimer::singleShot(0,this,[this] {
            auto* focus=QApplication::focusWidget();
            if (focus && settingsScroll_->isAncestorOf(focus)) settingsScroll_->ensureWidgetVisible(focus);
        });
    });
    root->addWidget(reviewLease_);
    auto* composerArea=new QWidget;
    auto* compose=new QVBoxLayout(composerArea);compose->setContentsMargins(12,8,12,6);compose->setSpacing(6);
    choices_=new QFrame;
    auto* pair=new QHBoxLayout(choices_);
    pair->setContentsMargins(1,1,1,1);
    pair->setSpacing(0);
    harness_=new ChatChoice;
    model_=new ChatChoice;
    effort_=new ChatChoice;
    harness_->setObjectName("chatHarness");
    model_->setObjectName("chatModel");
    effort_->setObjectName("chatEffort");
    choices_->setObjectName("chatChoices");
    choices_->setStyleSheet(QStringLiteral(
        "QFrame#chatChoices {background:palette(button); color:palette(button-text);"
        "border:1px solid palette(mid);border-radius:9px;}"));
    control_=new QAction(this);
    control_->setObjectName("chatControlAction");
    for (auto* combo : {harness_,model_,effort_}) {
        SetComboItemsAreData(combo);
        static_cast<ChatChoice*>(combo)->open=[this,combo] {
            if (choices_->isVisible() && combo->isVisible() && combo->isEnabled())
                new ChatPickerPopup(this,harness_,model_,effort_,combo,control_);
        };
        combo->setMinimumHeight(42);
        combo->setCursor(Qt::PointingHandCursor);
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
        combo->setMaxVisibleItems(12);
        if (combo!=harness_) {
            auto* divider=new QFrame;
            divider->setFixedSize(1,24);
            divider->setStyleSheet("background: palette(mid);");
            pair->addWidget(divider);
            if (combo==effort_) divider->setObjectName("chatEffortDivider");
        }
        pair->addWidget(combo,combo==model_ ? 9 : combo==harness_ ? 5 : 4);
    }
    choices_->hide();
    compose->addWidget(choices_);
    connect(harness_,&QComboBox::activated,this,[this](int row) {
        emit HarnessRequested(harness_->itemData(row).toInt());
    });
    connect(model_,&QComboBox::activated,this,[this](int row) {
        if (!model_->itemData(row).isValid()) emit LoadModelsRequested();
        else emit ModelRequested(model_->itemData(row).toString());
    });
    connect(control_,&QAction::triggered,this,&AssistantChatView::ControlRequested);
    connect(effort_,&QComboBox::activated,this,[this](int row) {
        emit EffortRequested(effort_->itemData(row).toString());
    });
    InstallPickerShortcuts(this);
    composer_=new QPlainTextEdit;composer_->setObjectName(QStringLiteral("chatComposer"));
    composer_->setPlaceholderText(QStringLiteral("Ask about this view..."));
    composer_->setAccessibleName(QStringLiteral("Assistant Question"));
    composer_->installEventFilter(this);composer_->setTabChangesFocus(true);
    composer_->setMinimumHeight(64);composer_->setMaximumHeight(82);
    input_=new QHBoxLayout;
    input_->addWidget(composer_,1);
    voice_=new QToolButton;voice_->setObjectName("chatVoice");
    removeVoice_=new QToolButton;removeVoice_->setObjectName("chatRemoveVoice");
    for(auto* button:{voice_,removeVoice_}) {
        button->setIconSize(QSize(26,26));button->setMinimumSize(48,48);
        button->setToolButtonStyle(Qt::ToolButtonIconOnly);
        button->hide();
    }
    input_->addWidget(voice_);
    compose->addLayout(input_);
    voiceStatus_=new QLabel;
    voiceStatus_->setObjectName("chatVoiceStatus");
    voiceStatus_->setTextFormat(Qt::PlainText);
    voiceStatus_->setWordWrap(true);
    voiceStatus_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    voiceStatus_->hide();compose->addWidget(voiceStatus_);
    voiceActions_=new QHBoxLayout;
    voiceActions_->addWidget(removeVoice_);
    compose->addLayout(voiceActions_);
    transcribeVoice_=Action(QStringLiteral("Transcribe voice message"),"chatTranscribeVoice");
    transcribeVoice_->hide();
    compose->addWidget(transcribeVoice_);
    connect(transcribeVoice_,&QPushButton::clicked,this,[this] { emit TranscriptionRequested(true); });
    connect(voice_,&QToolButton::clicked,this,&AssistantChatView::VoiceRequested);
    connect(removeVoice_,&QToolButton::clicked,this,&AssistantChatView::VoiceRemoved);
    auto* micKey=new QShortcut(QKeySequence("Ctrl+Shift+D"),this);
    micKey->setContext(Qt::WidgetWithChildrenShortcut);
    micKey->setAutoRepeat(false);
    connect(micKey,&QShortcut::activated,this,[this] {
        if(voice_->isVisible() && voice_->isEnabled()) voice_->click();
    });
    pageLayout->addWidget(composerArea);
    footer_=new QWidget;
    auto* footerLayout=new QVBoxLayout(footer_);
    footerLayout->setContentsMargins(12,0,12,12);
    viewStatus_=new QLabel;
    viewStatus_->setObjectName("chatViewPermission");
    viewStatus_->setTextFormat(Qt::PlainText);
    viewStatus_->setWordWrap(true);
    viewStatus_->setAlignment(Qt::AlignCenter);
    viewStatus_->hide();
    footerLayout->addWidget(viewStatus_);
    auto* composeActions=new QHBoxLayout;
    footerLayout->addLayout(composeActions);
    composeActions->setSpacing(6);
    composeActions->addWidget(readAloud_);
    attachmentLabel_=new QLabel;
    attachmentLabel_->setObjectName("chatAttachmentState");
    attachmentLabel_->setAlignment(Qt::AlignTrailing|Qt::AlignVCenter);
    attachmentLabel_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
    attachmentLabel_->setTextFormat(Qt::PlainText);
    attachmentLabel_->installEventFilter(this);
    composeActions->addWidget(attachmentLabel_,1);
    attachment_=new ChatSwitch(ChatSwitch::Kind::Camera);
    attachment_->setText(QStringLiteral("Attach current view"));
    attachment_->setObjectName(QStringLiteral("chatAttachView"));
    attachment_->setAccessibleName(QStringLiteral("Allow camera views for this turn"));
    attachment_->setToolTip(QStringLiteral("Camera views are sent to the selected provider. This permission ends with the turn or a camera source change."));
    attachment_->setChecked(false);composeActions->addWidget(attachment_);
    send_=Action(QStringLiteral("Send"),"chatSend");send_->setIcon(theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/chat-send.svg"),palette().color(QPalette::HighlightedText),palette().color(QPalette::Disabled,QPalette::ButtonText)));send_->setIconSize(QSize(22,22));
    composeActions->addWidget(send_);root->addWidget(footer_);
    connect(startVoice_,&QPushButton::clicked,this,[this] {
        voice_->setFocus(Qt::OtherFocusReason);
        voice_->click();
    });
    connect(startFile_,&QPushButton::clicked,transcribeFile_,&QPushButton::click);
    connect(composer_,&QPlainTextEdit::textChanged,this,[this]{RefreshActions();emit ChatDraftEdited(composer_->toPlainText());});
    connect(attachment_,&QCheckBox::toggled,this,[this](bool attached) {
        SetAttachCurrentView(attached);
        emit ChatAttachmentChanged(attached);
    });
    connect(send_,&QPushButton::clicked,this,[this]{
        if(!recording_ && !playing_ && !snapshot_.value("busy").toBool() &&
           (voiceAttached_||!composer_->toPlainText().trimmed().isEmpty())) emit ChatSubmitted(composer_->toPlainText());
    });
    const QList<QWidget*> focusOrder{new_,historyButton,settingsButton,transcript_,stop_,stopUndo_,reviewLease_,composer_,voice_,removeVoice_,transcribeVoice_,readAloud_,attachment_,send_};
    for(int i=1;i<focusOrder.size();++i)QWidget::setTabOrder(focusOrder[i-1],focusOrder[i]);
    QWidget::setTabOrder(history_,rename_);QWidget::setTabOrder(rename_,export_);QWidget::setTabOrder(export_,delete_);
    RefreshIcons();RefreshActions();
}
void AssistantChatView::SetChatSnapshot(const QJsonObject& value)
{
    const bool same=snapshot_.value("conversationId")==value.value("conversationId");
    const auto previous=snapshot_;
    snapshot_=value;
    {const QSignalBlocker block(composer_);if(composer_->toPlainText()!=value.value("draft").toString())composer_->setPlainText(value.value("draft").toString());}
    SetAttachCurrentView(value.value("attachCurrentView").toBool());
    if(!same){transcript_->clear();renderedHtml_.clear();}
    if(!same || !TryRenderStreamingAppend(previous))RenderMessages();
    RefreshActions();
}
QString AssistantChatView::RenderContext() const
{
    return QStringLiteral("%1/%2/%3/%4/%5/%6/%7/%8")
        .arg(palette().cacheKey()).arg(transcript_->font().key()).arg(locale().name())
        .arg(static_cast<int>(layoutDirection())).arg(transcript_->viewport()->width())
        .arg(TranslateUi(QStringLiteral("You")),TranslateUi(QStringLiteral("Assistant")),TranslateUi(QStringLiteral("Explain")));
}
bool AssistantChatView::TryRenderStreamingAppend(const QJsonObject& previous)
{
    if(renderedContext_!=RenderContext())return false;
    auto before=previous,after=snapshot_;
    before.remove("messages");after.remove("messages");
    if(before!=after)return false;
    const auto oldMessages=previous.value("messages").toArray();
    const auto messages=snapshot_.value("messages").toArray();
    if(messages.isEmpty() || messages.size()!=oldMessages.size())return false;
    for(int i=0;i<messages.size()-1;++i)if(messages[i]!=oldMessages[i])return false;
    auto oldLast=oldMessages.last().toObject(),last=messages.last().toObject();
    const QString oldText=oldLast.value("text").toString();
    const QString text=last.value("text").toString();
    oldLast.remove("text");last.remove("text");
    if(oldLast!=last || last.value("role").toString()!=QStringLiteral("assistant") ||
       last.value("status").toString()!=QStringLiteral("streaming") ||
       !last.value("actions").toArray().isEmpty() || !last.value("imagePreviewJpeg").toString().isEmpty() ||
       oldText.isEmpty() || text.size()<=oldText.size() || text.size()>262144 || !text.startsWith(oldText))return false;
    auto* document=transcript_->document();
    auto body=document->lastBlock();
    const auto* identity=dynamic_cast<ChatBlockIdentity*>(body.userData());
    const auto id=last.value("id").toString();
    const auto expected=id.isEmpty()?QStringLiteral("index/%1").arg(messages.size()-1):QStringLiteral("id/")+id;
    if(document->blockCount()!=messages.size()*2 || !identity || identity->messageId!=expected || identity->part!=1)return false;
    const int available=std::max(1,transcript_->viewport()->width()-24);
    const int maximum=std::max(1,available*85/100);
    const bool rtl=layoutDirection()==Qt::RightToLeft;
    const auto format=body.blockFormat();
    // A saturated bubble cannot grow on append. Short bubbles use the full
    // renderer so heading and body margins always change together.
    const auto heading=body.previous().blockFormat();
    const auto saturated=[&](const QTextBlockFormat& block) {
        return qAbs(block.leftMargin()-(rtl?available-maximum:0))<.5 &&
               qAbs(block.rightMargin()-(rtl?0:available-maximum))<.5;
    };
    if(!saturated(format) || !saturated(heading))return false;
    const auto state=CaptureChatReadingState(transcript_);
    // Reparse only the final body, so HTML whitespace/newline handling remains
    // identical to a full render. Root paragraphs retain accessible geometry.
    {
        // QTextCursor replacement removes then reinserts text. Defer layout
        // until the final body/format exists, avoiding transient scrollbar size
        // changes and duplicate full-document work in queued resize callbacks.
        const bool enabled=document->isLayoutEnabled();
        document->setLayoutEnabled(false);
        const auto restoreLayout=qScopeGuard([document,enabled] {document->setLayoutEnabled(enabled);});
        QTextCursor edit(body);edit.movePosition(QTextCursor::EndOfBlock,QTextCursor::KeepAnchor);
        edit.beginEditBlock();
        edit.insertHtml(QStringLiteral("<span style='font-size:20px;color:%1'>%2</span>")
            .arg(palette().color(QPalette::Text).name(),Escape(text)));
        edit.setBlockFormat(format);edit.endEditBlock();
        auto* tag=new ChatBlockIdentity;tag->messageId=expected;tag->part=1;edit.block().setUserData(tag);
    }
    // A later resize/status/action change must reconstruct current text rather
    // than compare against the stale HTML from before these incremental edits.
    renderedHtml_.clear();
    RestoreChatReadingState(transcript_,state);
    return true;
}
void AssistantChatView::RenderMessages()
{
    const auto readingState=CaptureChatReadingState(transcript_);
    renderedContext_=RenderContext();
    const bool dark=palette().color(QPalette::Base).lightness()<128;
    const QString textColor=palette().color(QPalette::Text).name();
    const QString userColor=dark?QStringLiteral("#1d3d5a"):QStringLiteral("#dcecff");
    const QString assistantColor=dark?QStringLiteral("#303030"):QStringLiteral("#f0f1f3");
    const bool rtl=layoutDirection()==Qt::RightToLeft;
    QString html=QStringLiteral("<html><head><style>p { margin:0px; } table { margin:0px; }</style></head><body dir='%1' style='font-size:20px;color:%2'>").arg(rtl?QStringLiteral("rtl"):QStringLiteral("ltr"),textColor);
    QList<QPair<QUrl,QImage>> previews;
    int messageIndex=0;
    for(const auto value:snapshot_.value("messages").toArray()) {
        const auto message=value.toObject();const bool user=message.value("role").toString()=="user";
        const QString role=TranslateUi(user?QStringLiteral("You"):QStringLiteral("Assistant"));
        const qint64 time=message.value("updatedAt").toInteger();
        const QString timestamp=time>0?locale().toString(QDateTime::fromMSecsSinceEpoch(time).time(),QLocale::ShortFormat):QString{};
        QString body=Escape(message.value("text").toString().left(262144));
        const QString status=message.value("status").toString();
        if(body.isEmpty()&&(status=="pending"||status=="streaming"))body=QStringLiteral("…");
        if(status=="failed")body+=QStringLiteral("<br><span style='font-size:14px'>%1</span>")
            .arg(Escape(TranslateUi(message["errorCode"] == "audio_unavailable" ?
                QStringLiteral("Audio input is unavailable.") : QStringLiteral("The request could not finish."))));
        if(status=="interrupted")body+=QStringLiteral("<br><span style='font-size:14px'>%1</span>")
            .arg(Escape(TranslateUi(QStringLiteral("Request stopped"))));
        for(const auto receipt:message.value("actions").toArray()) {
            const QString text=receipt.toString().left(2048);
            if(!text.isEmpty())body+=QStringLiteral("<br><span style='font-size:16px'><b>%1</b></span>").arg(Escape(text));
        }
        const QString origin=message.value("origin").toString()==QStringLiteral("explain")
            ?QStringLiteral(" <img src='okuflow-chat-origin' width='16' height='16'> <span style='font-size:13px'>%1</span>").arg(Escape(TranslateUi(QStringLiteral("Explain")))):QString{};
        const QString heading=QStringLiteral("<b>%1</b> <span style='font-size:13px'>%2</span><br>").arg(Escape(role),Escape(timestamp)).replace(QStringLiteral("<br>"),QString{})+origin;
        QFont bodyFont=transcript_->font();bodyFont.setPixelSize(20);const QFontMetrics metrics(bodyFont);
        int measured=std::max(160,metrics.horizontalAdvance(role+QStringLiteral(" ")+timestamp+QStringLiteral(" ")+TranslateUi(QStringLiteral("Explain")))+24);
        for(const auto& line:message.value("text").toString().split(QLatin1Char('\n')))measured=std::max(measured,metrics.horizontalAdvance(line)+24);
        for(const auto& receipt:message.value("actions").toArray())measured=std::max(measured,metrics.horizontalAdvance(receipt.toString())+24);
        const int available=std::max(1,transcript_->viewport()->width()-24);
        const int maximum=std::max(1,available*85/100);
        int bubble=std::clamp(measured,std::min(160,maximum),maximum);
        QString preview;
        const auto encoded=message.value("imagePreviewJpeg").toString().toLatin1();
        if(user && !encoded.isEmpty() && encoded.size()<=88*1024) {
            QByteArray bytes=QByteArray::fromBase64(encoded,QByteArray::AbortOnBase64DecodingErrors);
            QBuffer buffer(&bytes);buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer,"JPEG");
            const auto size=reader.size();
            if(bytes.size()<=64*1024 && size.isValid() && size.width()<=320 && size.height()<=320) {
                const auto image=reader.read();
                if(!image.isNull()) {
                    bubble=std::min(maximum,std::max(bubble,image.width()));
                    const auto shown=image.size().scaled(QSize(std::min({280,bubble,image.width()}),320),Qt::KeepAspectRatio);
                    const QUrl url(QStringLiteral("okuflow-chat-preview-%1").arg(messageIndex));
                    previews.append({url,image});
                    preview=QStringLiteral("<img src='%1' width='%2' height='%3' alt='%4'><br>")
                        .arg(url.toString()).arg(shown.width()).arg(shown.height()).arg(Escape(TranslateUi(QStringLiteral("Image"))));
                    // A changed image must refresh even if its dimensions match.
                    preview+=QStringLiteral("<!--%1-->").arg(qHash(bytes));
                }
            }
        }
        const int leading=(user!=rtl)?available-bubble:0,trailing=(user!=rtl)?0:available-bubble;
        // Root-level paragraphs keep QTextLayout positions in document coordinates.
        // QTextEdit accessibility omits containing table/frame offsets.
        const QString margins=QStringLiteral("margin-left:%1px;margin-right:%2px;").arg(leading).arg(trailing);
        html+=QStringLiteral("<p style='%1margin-top:6px;margin-bottom:4px'>%2</p><p style='%1background-color:%3;margin-top:0px;margin-bottom:16px'>%4%5</p>")
            .arg(margins,heading,user?userColor:assistantColor,preview,body);
        ++messageIndex;

    }
    html+=QStringLiteral("</body></html>");
    if(renderedHtml_==html)return;
    const auto originIcon=theme_contrast::ThemedIcon(QStringLiteral(":/okuflow/icons/camera.svg"),palette().color(QPalette::Text),palette().color(QPalette::Disabled,QPalette::Text)).pixmap(16,16);
    transcript_->document()->addResource(QTextDocument::ImageResource,QUrl(QStringLiteral("okuflow-chat-origin")),originIcon);
    for(const auto& preview:previews)transcript_->document()->addResource(QTextDocument::ImageResource,preview.first,preview.second);
    renderedHtml_=html;transcript_->setHtml(html);
    TagChatBlocks(transcript_->document(),snapshot_.value("messages").toArray());
    for(const auto& preview:previews)transcript_->document()->addResource(QTextDocument::ImageResource,preview.first,preview.second);
    transcript_->document()->addResource(QTextDocument::ImageResource,QUrl(QStringLiteral("okuflow-chat-origin")),originIcon);
    RestoreChatReadingState(transcript_,readingState);
}
void AssistantChatView::SetForegroundBusy(bool busy)
{
    foregroundBusy_=busy;
    RefreshActions();
}
void AssistantChatView::SetLeaseReviewVisible(bool visible)
{
    const bool newlyPending=visible && reviewLease_->isHidden();
    reviewLease_->setVisible(visible);
    RefreshActions();
    if (newlyPending && isVisible())
        AnnounceLiveText(reviewLease_,QStringLiteral("Review lease permissions"),LivePoliteness::kPolite);
}
void AssistantChatView::SetVoiceState(bool recording,bool attached,bool playing,int seconds,const QString& error)
{
    const bool changed=recording_!=recording || voiceAttached_!=attached || playing_!=playing;
    const bool reviewing=recording||attached;
    if (!reviewing && (removeVoice_->hasFocus() || transcribeVoice_->hasFocus()))
        composer_->setFocus(Qt::OtherFocusReason);
    if (reviewing != (recording_||voiceAttached_)) {
        if (reviewing) {
            input_->removeWidget(voice_);
            voiceActions_->insertWidget(0,voice_);
        } else {
            voiceActions_->removeWidget(voice_);
            input_->addWidget(voice_);
        }
    }
    recording_=recording;voiceAttached_=attached;playing_=playing;
    voiceSeconds_=seconds;
    voiceError_=error;
    const auto label=TranslateUi(QStringLiteral("Voice message"));
    const auto action=TranslateUi(recording||playing ? QStringLiteral("Stop") :
        attached ? QStringLiteral("Play voice message") : QStringLiteral("Record voice message"));
    const auto privacy=TranslateUi(QStringLiteral("Send shares your recording with the selected AI provider."));
    voice_->show();
    voice_->setToolButtonStyle(reviewing ? Qt::ToolButtonTextBesideIcon : Qt::ToolButtonIconOnly);
    voice_->setSizePolicy(reviewing ? QSizePolicy::Expanding : QSizePolicy::Fixed,QSizePolicy::Fixed);
    voice_->setText(!reviewing ? QString() : TranslateUi(recording||playing ? QStringLiteral("Stop") : QStringLiteral("Play")));
    removeVoice_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    removeVoice_->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed);
    removeVoice_->setText(TranslateUi(QStringLiteral("Remove")));
    voice_->setAccessibleName(action);
    voice_->setAccessibleDescription(privacy);
    voice_->setToolTip(action+QStringLiteral(" (Ctrl+Shift+D)\n")+privacy);
    const auto remove=TranslateUi(QStringLiteral("Remove %1")).arg(label);
    removeVoice_->setAccessibleName(remove);removeVoice_->setToolTip(remove);
    removeVoice_->setVisible(recording||attached);
    transcribeVoice_->setVisible(attached);
    QString status=error.isEmpty()?QString():TranslateUi(error);
    if(recording||attached) {
        const auto duration=[](int value) {return QStringLiteral("%1:%2").arg(value/60).arg(value%60,2,10,QLatin1Char('0'));};
        const auto time=duration(seconds)+(recording ? " / "+duration(voice::Seconds) : QString());
        if (!status.isEmpty()) status+=QLatin1Char(' ');
        status+=(recording?TranslateUi(QStringLiteral("Recording")):label)+"  "+time+"  ·  "+privacy;
    }
    voiceStatus_->setVisible(!status.isEmpty());
    SetLiveText(voiceStatus_,status,changed||!error.isEmpty()?LivePoliteness::kPolite:LivePoliteness::kSilent);
    if(changed) RefreshIcons();
    RefreshActions();
    if (changed && reviewing && conversation_->isVisible()) {
        QTimer::singleShot(0,this,[this] {
            if ((recording_ || voiceAttached_) && (!approval_ || approval_->isHidden()))
                conversation_->verticalScrollBar()->setValue(conversation_->verticalScrollBar()->maximum());
        });
    }
}
bool AssistantChatView::StopActiveVoice()
{
    if (!recording_ && !playing_) return false;
    emit VoiceRequested();
    return true;
}
void AssistantChatView::keyPressEvent(QKeyEvent* key)
{
    if (key->key()==Qt::Key_Escape && key->modifiers()==Qt::NoModifier) {
        if (StopActiveVoice()) { key->accept(); return; }
        if (DrawerOpen()) { CloseDrawer(); key->accept(); return; }
    }
    QWidget::keyPressEvent(key);
}
void AssistantChatView::SetProviderAdvisory(const QString& message)
{
    // Retain both startup warnings if Codex reports them together.
    if (message.isEmpty()) advisory_->clear();
    else if (!advisory_->text().contains(message)) {
        const auto old=advisory_->text().section(QStringLiteral("\n\n"),-1);
        advisory_->setText(old.isEmpty()?message:old+QStringLiteral("\n\n")+message);
    }
    advisory_->setVisible(!message.isEmpty());
}

void AssistantChatView::InstallPickerShortcuts(QWidget* scope)
{
    const auto bind=[this,scope](const QKeySequence& key,auto callback) {
        auto* shortcut=new QShortcut(key,scope);
        shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        shortcut->setAutoRepeat(false);
        connect(shortcut,&QShortcut::activated,this,callback);
    };
    bind(QKeySequence("Ctrl+Shift+M"),[this]{model_->showPopup();});
    bind(QKeySequence("Ctrl+Shift+E"),[this]{effort_->showPopup();});
    const auto step=[this](int direction) {
        if (!effort_->isVisible() || !effort_->isEnabled()) return;
        const int row=effort_->currentIndex()+direction;
        if (row>=0 && row<effort_->count()) emit effort_->activated(row);
    };
    bind(QKeySequence(Qt::CTRL|Qt::SHIFT|Qt::Key_Comma),[step]{step(-1);});
    bind(QKeySequence(Qt::CTRL|Qt::SHIFT|Qt::Key_Period),[step]{step(1);});
}

void AssistantChatView::SetProviderChoices(const QJsonArray& agents,int harness,const QJsonArray& models,
                                           const QString& selected,const QJsonArray& efforts,
                                           const QString& effort,bool control,bool loading,
                                           const QString& currentModel,const QString& currentEffort)
{
    const QSignalBlocker noHarnessChange(harness_),noModelChange(model_),noEffortChange(effort_);
    harness_->clear();
    harness_->addItem(QStringLiteral("Codex"),0);
    int saved=0;
    for (const auto& value : agents) {
        const auto agent=value.toObject();
        const int index=harness_->count();
        const auto preset=agent.value("preset").toInt(-1);
        harness_->addItem(agent.value("name").toString(),preset>=0 ? -2-preset : ++saved);
        harness_->setItemData(index,agent.value("executable").toString(),Qt::ToolTipRole);
    }
    if (saved<16) harness_->addItem(QString(),-1);
    harness_->setCurrentIndex(harness_->findData(harness));
    controlEnabled_=control;
    control_->setData(controlEnabled_); // Only a confirmed change can switch control on.
    acpSelected_=harness!=0;
    modelsLoading_=loading;
    model_->clear();
    if (acpSelected_) model_->addItem(QString(),QString());
    for (const auto& value : models) {
        const auto model=value.toObject();
        const auto id=model.value("id").toString();
        if (id.isEmpty() || model_->findData(id)>=0) continue;
        const auto name=model.value("displayName").toString().simplified();
        const auto label=name.isEmpty()?id:name;
        const auto index=model_->count();
        model_->addItem(label,id);
        model_->setItemData(index,id,Qt::ToolTipRole);
        if (model.value("inputModalities").toArray().contains("audio"))
            model_->setItemData(index,true,VoiceChoiceRole);
    }
    if (!selected.isEmpty() && model_->findData(selected)<0) model_->addItem(selected,selected);
    if (model_->count()==0) model_->addItem(TranslateUi(QStringLiteral("Default")),QString());
    model_->setCurrentIndex(qMax(0,model_->findData(selected)));
    if (acpSelected_) {
        const int current=model_->findData(currentModel);
        if (selected.isEmpty() && current>0) {
            model_->setItemData(0,model_->itemText(current),Qt::ToolTipRole);
            model_->setItemData(0,currentModel,DefaultModelIdRole);
            model_->setItemData(0,model_->itemData(current,VoiceChoiceRole),VoiceChoiceRole);
        }
        model_->addItem(QString());
    }
    effort_->clear();
    if (acpSelected_) effort_->addItem(QString(),QString());
    for (const auto& value : efforts) {
        const auto option=value.toObject();
        const auto id=option.value("id").toString();
        if (id.isEmpty() || effort_->findData(id)>=0) continue;
        const auto label=option.value("displayName").toString(id);
        effort_->addItem(label,id);
        // Localize a plain effort ID (Claude supplies "Xhigh"), preserving
        // descriptive provider labels and the exact value sent to the agent.
        const auto source=ReasoningLabel(id);
        if (acpSelected_ && label.compare(id,Qt::CaseInsensitive)==0 && source!=id.toLower())
            effort_->setItemData(effort_->count()-1,source,EffortLabelRole);
    }
    if (acpSelected_ && !effort.isEmpty() && effort_->findData(effort)<0)
        effort_->addItem(effort,effort);
    effort_->setCurrentIndex(qMax(0,effort_->findData(effort)));
    if (acpSelected_ && effort.isEmpty() && !currentEffort.isEmpty()) {
        const int current=effort_->findData(currentEffort);
        if (current>0) {
            effort_->setItemData(0,effort_->itemText(current),Qt::ToolTipRole);
            effort_->setItemData(0,effort_->itemData(current,EffortLabelRole),EffortLabelRole);
        }
    }
    const bool showEffort=!efforts.isEmpty() || (acpSelected_ && !effort.isEmpty());
    effort_->setVisible(showEffort);
    choices_->findChild<QFrame*>("chatEffortDivider")->setVisible(showEffort);
    RefreshProviderLabels();
    RefreshProviderIcons();
    choices_->show();
    RefreshActions();
}

void AssistantChatView::RefreshProviderIcons()
{
    using namespace assistant_icons;
    Icons icons(palette());
    const auto setMark=[&](QComboBox* combo,int row,Mark mark) {
        combo->setItemData(row,QVariant::fromValue(mark),ProviderMarkRole);
        combo->setItemIcon(row,icons(mark));
    };
    auto active=Mark::Local;
    for (int row=0;row<harness_->count();++row) {
        const int id=harness_->itemData(row).toInt();
        if (id==-1) continue; // The add action already has a leading plus.
        const auto mark=id==0 ? Mark::OpenAI : Harness(harness_->itemData(row,Qt::ToolTipRole).toString());
        setMark(harness_,row,mark);
        if (row==harness_->currentIndex()) active=mark;
    }
    const auto ink=palette().color(QPalette::ButtonText);
    const auto disabled=palette().color(QPalette::Disabled,QPalette::ButtonText);
    static_cast<ChatChoice*>(harness_)->controlIcon=controlEnabled_ ? theme_contrast::ThemedIcon(
        QStringLiteral(":/okuflow/icons/pointer.svg"),ink,disabled) : QIcon();
    static_cast<ChatChoice*>(model_)->voiceIcon=theme_contrast::ThemedIcon(
        QStringLiteral(":/okuflow/icons/chat-mic.svg"),ink,disabled);
    for (int row=0;row<model_->count();++row) {
        const auto id=acpSelected_ && row==0 ? model_->itemData(row,DefaultModelIdRole) : model_->itemData(row);
        setMark(model_,row,model_->itemData(row).isValid() ?
            Model(id.toString(),model_->itemText(row),active) : Mark::Search);
    }
}

void AssistantChatView::RefreshProviderLabels()
{
    harness_->setAccessibleName(TranslateUi(QStringLiteral("Harness")));
    model_->setAccessibleName(TranslateUi(QStringLiteral("Model")));
    effort_->setAccessibleName(TranslateUi(QStringLiteral("Effort")));
    model_->setToolTip(model_->accessibleName()+" · Ctrl+Shift+M");
    model_->setAccessibleDescription(model_->currentData(VoiceChoiceRole).toBool() ?
        TranslateUi(QStringLiteral("Voice message")) : QString());
    effort_->setToolTip(effort_->accessibleName()+" · Ctrl+Shift+E");
    if (!acpSelected_) {
        for (int i=0;i<effort_->count();++i)
            effort_->setItemText(i,TranslateUi(ReasoningLabel(effort_->itemData(i).toString())));
    } else {
        for (int i=1;i<effort_->count();++i) {
            const auto source=effort_->itemData(i,EffortLabelRole).toString();
            if (!source.isEmpty()) effort_->setItemText(i,TranslateUi(source));
        }
        for (auto* combo : {model_,effort_}) {
            const auto source=combo->itemData(0,EffortLabelRole).toString();
            const auto selected=source.isEmpty() ? combo->itemData(0,Qt::ToolTipRole).toString() : TranslateUi(source);
            const auto base=TranslateUi(QStringLiteral("Default"));
            // Some agents offer a real option named "default". Keep it
            // distinct from leaving the agent's own selection untouched.
            const bool explicitDefault=combo->findData("default")>0;
            const auto automatic=explicitDefault ? QStringLiteral("ACP · ")+base : base;
            combo->setItemText(0,selected.isEmpty() || selected==base || selected=="Default" ||
                (explicitDefault && selected==combo->itemText(combo->findData("default"))) ?
                automatic : selected+" · "+base);
        }
    }
    const auto add=harness_->findData(-1);
    if (add>=0) harness_->setItemText(add,QStringLiteral("+ ")+TranslateUi(QStringLiteral("Local agent (ACP)")));
    if (acpSelected_) {
        model_->setItemText(model_->count()-1,TranslateUi(QStringLiteral("Load models")));
        if (modelsLoading_) model_->setItemText(model_->currentIndex(),TranslateUi(QStringLiteral("Loading models...")));
    }
    const QString state=TranslateUi(controlEnabled_ ? QStringLiteral("On") : QStringLiteral("Off"));
    const QString label=TranslateUi(QStringLiteral("Assistant control"));
    control_->setText(label+QStringLiteral(" · ")+state);
    harness_->setAccessibleDescription(control_->text());
    harness_->setToolTip(control_->text());
    model_->setToolTip(model_->toolTip()+QLatin1Char('\n')+control_->text());
    control_->setToolTip(TranslateUi(acpSelected_ ? QStringLiteral("Offer OkuFlow tools to ACP") :
        QStringLiteral("With control on, Send lets the Assistant see and adjust the view even without an attachment. Photos and recordings need separate permission. Stop and undo with Ctrl+Shift+U.")));
    RefreshAttachmentLabel();
}

void AssistantChatView::RefreshActions()
{
    if(!send_||!composer_)return;
    const bool busy=foregroundBusy_||snapshot_.value("busy").toBool();
    const bool editable=!busy && !recording_ && !playing_;
    choices_->setEnabled(editable);
    harness_->setEnabled(!voiceAttached_);
    model_->setEnabled(!modelsLoading_);
    effort_->setEnabled(!modelsLoading_);
    control_->setEnabled(editable && !voiceAttached_);
    // While a lease is pending, reserve the space occupied by disabled
    // buttons for the actual request. A checked camera can still be revoked.
    footer_->setVisible(!DrawerOpen() && (!busy || reviewLease_->isHidden() || attachment_->isChecked()));
    const bool empty=!busy && !voice_->isHidden() && !recording_ && !voiceAttached_ &&
                     snapshot_.value("messages").toArray().isEmpty();
    emptyChat_->setVisible(empty);
    transcript_->setVisible(!empty);
    send_->setEnabled(!busy&&!recording_&&!playing_&&(voiceAttached_||!composer_->toPlainText().trimmed().isEmpty()));
    voice_->setEnabled(!busy||recording_||playing_);
    transcribeFile_->setEnabled(!busy && !recording_);
    transcribeVoice_->setEnabled(!busy && voiceAttached_);
    new_->setEnabled(!busy);
    if (auto* history=header_->findChild<QToolButton*>("chatHistory")) history->setEnabled(!busy);
    attachment_->setEnabled(!busy||attachment_->isChecked());
    stop_->setVisible(busy);stop_->setEnabled(busy);stopUndo_->setVisible(busy||undoAvailable_);
    bool completed=false;for(const auto row:snapshot_.value("messages").toArray()){const auto message=row.toObject();completed|=message.value("role").toString()=="assistant"&&message.value("status").toString()=="completed"&&message.value("complete").toBool();}
    readAloud_->setEnabled(completed&&!busy);actionStrip_->setVisible(busy||undoAvailable_);
}
void AssistantChatView::SetSettingsWidget(QWidget* widget){settingsScroll_->setWidget(widget);}
void AssistantChatView::RefreshTabOrder()
{
    QWidget::setTabOrder(transcript_,startVoice_);
    QWidget::setTabOrder(startVoice_,startFile_);
    QWidget* previous=startFile_;
    for (auto* row : {approval_,routing_}) {
        if (!row) continue;
        for (auto* target : row->findChildren<QWidget*>()) {
            if (target->focusPolicy() & Qt::TabFocus) {
                QWidget::setTabOrder(previous,target);previous=target;
            }
        }
    }
    for (QWidget* target : {static_cast<QWidget*>(stop_),static_cast<QWidget*>(stopUndo_),
            static_cast<QWidget*>(reviewLease_),static_cast<QWidget*>(harness_),static_cast<QWidget*>(model_),
            static_cast<QWidget*>(effort_),static_cast<QWidget*>(composer_),static_cast<QWidget*>(voice_),
            static_cast<QWidget*>(removeVoice_),static_cast<QWidget*>(transcribeVoice_),static_cast<QWidget*>(readAloud_),
            static_cast<QWidget*>(attachment_),static_cast<QWidget*>(send_)}) {
        QWidget::setTabOrder(previous,target);previous=target;
    }
}
void AssistantChatView::SetApprovalWidget(QWidget* widget)
{
    approval_=widget;
    qobject_cast<QVBoxLayout*>(bodyContent_->layout())->addWidget(widget);
    approval_->installEventFilter(this);
    RefreshTabOrder();
}
void AssistantChatView::SetRoutingWidget(QWidget* widget){routing_=widget;qobject_cast<QVBoxLayout*>(bodyContent_->layout())->addWidget(widget);RefreshTabOrder();}
void AssistantChatView::RefreshAttachmentLabel()
{
    if (!attachmentLabel_ || !attachment_) return;
    const auto title=TranslateUi(QStringLiteral("Attach current view"));
    const auto state=TranslateUi(attachment_->isChecked()?QStringLiteral("On"):QStringLiteral("Off"));
    const auto full=title+QStringLiteral(" · ")+state;
    // Use only the space left between Read Aloud and the switch. A long
    // translation must not reduce any hit target or push Send out of view.
    const auto width=attachmentLabel_->contentsRect().width();
    const auto metrics=attachmentLabel_->fontMetrics();
    if (!attachment_->isChecked() && metrics.horizontalAdvance(full)<=width)
        attachmentLabel_->setText(full);
    else attachmentLabel_->setText(metrics.horizontalAdvance(state)<=width ? state : QString());
    const auto hint=controlEnabled_ && !acpSelected_ ? control_->toolTip() :
        TranslateUi(QStringLiteral("Camera views are sent to the selected provider. This permission ends with the turn or a camera source change."));
    attachmentLabel_->setToolTip(full);
    attachment_->setAccessibleName(title);
    attachment_->setAccessibleDescription(hint);
    attachment_->setToolTip(full+QLatin1Char('\n')+hint);
}
void AssistantChatView::SetAttachCurrentView(bool value)
{
    const QSignalBlocker block(attachment_);
    attachment_->setChecked(value);
    RefreshAttachmentLabel();
    viewStatus_->setVisible(value);
    if (value) SetLiveText(viewStatus_,TranslateUi(QStringLiteral("Attach current view"))+
        QStringLiteral("  ·  ")+TranslateUi(QStringLiteral("On")),LivePoliteness::kPolite);
}
bool AssistantChatView::attachCurrentView() const{return attachment_->isChecked();}
void AssistantChatView::SetUndoAvailable(bool value){undoAvailable_=value;RefreshActions();}
void AssistantChatView::SetConnectionState(bool connected)
{
    connectionDot_->setStyleSheet(connected?QStringLiteral("background:#138b47;border-radius:6px;"):QStringLiteral("background:#777777;border-radius:6px;"));
}
void AssistantChatView::OpenDrawer(QWidget* drawer)
{
    StopActiveVoice();
    if (!conversation_->isHidden()) restoreFocus_=QApplication::focusWidget();
    conversation_->hide();
    footer_->hide();
    settingsDrawer_->setVisible(drawer==settingsDrawer_);
    historyDrawer_->setVisible(drawer==historyDrawer_);
    if(auto* close=drawer->findChild<QPushButton*>(QStringLiteral("chatCloseDrawer")))close->setFocus(Qt::OtherFocusReason);
}
void AssistantChatView::ShowSettings(){OpenDrawer(settingsDrawer_);}
void AssistantChatView::ShowHistory(){OpenDrawer(historyDrawer_);}
bool AssistantChatView::DrawerOpen() const {return !settingsDrawer_->isHidden() || !historyDrawer_->isHidden();}
bool AssistantChatView::DrawerContainsFocus() const
{
    auto* focus = QApplication::focusWidget();
    for (auto* drawer : {settingsDrawer_, historyDrawer_})
        if (drawer->isVisible() && focus && (focus == drawer || drawer->isAncestorOf(focus))) return true;
    return false;
}
void AssistantChatView::CloseDrawer()
{
    settingsDrawer_->hide();
    historyDrawer_->hide();
    conversation_->show();
    RefreshActions();
    if (voiceAttached_ && (!approval_ || approval_->isHidden()))
        conversation_->verticalScrollBar()->setValue(conversation_->verticalScrollBar()->maximum());
    if(restoreFocus_ && restoreFocus_->isVisible()) restoreFocus_->setFocus(Qt::OtherFocusReason);
    restoreFocus_.clear();
}
void AssistantChatView::FocusApproval(QWidget* deny)
{
    CloseDrawer();
    if (deny) {
        deny->setFocus(Qt::ShortcutFocusReason);
        conversation_->ensureWidgetVisible(deny,0,12);
    }
}
void AssistantChatView::RefreshIcons()
{
    const auto icon=[this](const QString& resource,bool send=false){return theme_contrast::ThemedIcon(resource,palette().color(send?QPalette::HighlightedText:QPalette::ButtonText),palette().color(QPalette::Disabled,QPalette::ButtonText));};
    new_->setIcon(icon(QStringLiteral(":/okuflow/icons/chat-new.svg")));
    startVoice_->setIcon(icon(QStringLiteral(":/okuflow/icons/chat-mic.svg")));
    startFile_->setIcon(icon(QStringLiteral(":/okuflow/icons/text.svg")));
    send_->setIcon(icon(QStringLiteral(":/okuflow/icons/chat-send.svg"),true));
    attachment_->setIcon(icon(QStringLiteral(":/okuflow/icons/camera.svg")));
    voice_->setIcon(icon(recording_||playing_ ? QStringLiteral(":/okuflow/icons/record-stop.svg") :
        voiceAttached_ ? QStringLiteral(":/okuflow/icons/play.svg") : QStringLiteral(":/okuflow/icons/chat-mic.svg")));
    removeVoice_->setIcon(icon(QStringLiteral(":/okuflow/icons/clear.svg")));
    if(auto* history=header_->findChild<QToolButton*>(QStringLiteral("chatHistory")))history->setIcon(icon(QStringLiteral(":/okuflow/icons/chat-history.svg")));
    if(auto* settings=header_->findChild<QToolButton*>(QStringLiteral("chatSettings")))settings->setIcon(icon(QStringLiteral(":/okuflow/icons/chat-settings.svg")));
}
void AssistantChatView::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if(event->type()==QEvent::LanguageChange||event->type()==QEvent::PaletteChange||event->type()==QEvent::LayoutDirectionChange) {
        RetranslateWidgetTree(this);if(header_&&header_->parentWidget()!=this)RetranslateWidgetTree(header_);
        if (choices_ && !choices_->isHidden()) RefreshProviderLabels();
        if (event->type()==QEvent::PaletteChange && choices_ && !choices_->isHidden()) RefreshProviderIcons();
        if(event->type()==QEvent::LanguageChange && voice_ && !voice_->isHidden())
            SetVoiceState(recording_,voiceAttached_,playing_,voiceSeconds_,voiceError_);
        if(event->type()==QEvent::LanguageChange && attachment_ && attachment_->isChecked())
            SetAttachCurrentView(true);
        if(transcript_)RenderMessages();if(new_&&send_)RefreshIcons();
    }
}
bool AssistantChatView::eventFilter(QObject* watched,QEvent* event)
{
    if (watched==attachmentLabel_ && (event->type()==QEvent::Resize || event->type()==QEvent::FontChange))
        RefreshAttachmentLabel();
    if (watched==approval_ && event->type()==QEvent::Show) {
        // Reposition without activating the window or granting focus.
        QTimer::singleShot(0,this,[this] {
            if (!approval_->isVisible()) return;
            conversation_->verticalScrollBar()->setValue(approval_->mapTo(conversation_->widget(),QPoint()).y());
            auto* deny=approval_->findChild<QPushButton*>("agentApprovalDeny");
            conversation_->ensureWidgetVisible(deny ? deny : approval_,0,12);
        });
    }
    if (watched==header_ && (event->type()==QEvent::Resize || event->type()==QEvent::LayoutRequest)) {
        // Keep the action's name available to assistive technology even when
        // a long translation would crowd out the provider status.
        const auto name=TranslateUi(QStringLiteral("New"));
        const int reserve=header_->parentWidget()==this ? 348 : 424;
        const auto caption=header_->width() < reserve+new_->fontMetrics().horizontalAdvance(name) ? QString() : name;
        if (new_->text()!=caption) new_->setText(caption);
    }
    if(transcript_ && watched==transcript_->viewport() && event->type()==QEvent::Resize && !renderQueued_) {
        renderQueued_=true;
        QTimer::singleShot(0,this,[this] {
            renderQueued_=false;
            // A completed render/edit may already cover the final viewport
            // width. A stale resize callback must not undo incremental work.
            if(renderedContext_!=RenderContext())RenderMessages();
        });
    }
    if(watched==composer_&&(event->type()==QEvent::ShortcutOverride||event->type()==QEvent::KeyPress)) {
        auto* key=static_cast<QKeyEvent*>(event);
        if((key->key()==Qt::Key_Return||key->key()==Qt::Key_Enter)&&key->modifiers()==Qt::NoModifier) {
            key->accept();if(event->type()==QEvent::ShortcutOverride)return true;
            if(!key->isAutoRepeat()) {
                if(!StopActiveVoice() && send_->isEnabled()) send_->click();
            }
            return true;
        }
        if(key->key()==Qt::Key_Escape&&key->modifiers()==Qt::NoModifier) {
            key->accept();if(event->type()==QEvent::ShortcutOverride)return true;
            if(!StopActiveVoice()) {
                if(!composer_->toPlainText().isEmpty())composer_->clear();
                else emit EscapeRequested();
            }
            return true;
        }
    }
    return QWidget::eventFilter(watched,event);
}
} // namespace okuflow
#endif
