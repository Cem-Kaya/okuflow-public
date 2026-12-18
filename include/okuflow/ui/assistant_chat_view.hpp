#pragma once
#if defined(_WIN32) || defined(Q_MOC_RUN)
#include <QJsonObject>
#include <QJsonArray>
#include <QPointer>
#include <QWidget>
QT_BEGIN_NAMESPACE
class QAction;
class QCheckBox;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QTextBrowser;
class QToolButton;
QT_END_NAMESPACE
namespace okuflow {
// Two instances render one app-owned VisibleChatSession. All model content is
// escaped; viewing a message can never approve an action. Scroll/selection are
// local to this view and are not part of the shared session snapshot.
class AssistantChatView final : public QWidget {
    Q_OBJECT
public:
    explicit AssistantChatView(QWidget* parent = nullptr);
    void SetChatSnapshot(const QJsonObject& snapshot);
    void SetSettingsWidget(QWidget* widget);
    void SetApprovalWidget(QWidget* widget);
    void SetRoutingWidget(QWidget* widget);
    void SetAttachCurrentView(bool attach);
    bool attachCurrentView() const;
    void SetUndoAvailable(bool available);
    void SetVoiceState(bool recording, bool attached, bool playing, int seconds, const QString& error = {});
    bool StopActiveVoice();
    void SetForegroundBusy(bool busy);
    void SetLeaseReviewVisible(bool visible);
    QToolButton* voiceButton() const { return voice_; }
    void SetConnectionState(bool connected);
    void SetProviderChoices(const QJsonArray& agents, int harness, const QJsonArray& models,
                            const QString& selected, const QJsonArray& efforts, const QString& effort,
                            bool control, bool loading, const QString& currentModel={}, const QString& currentEffort={});
    void InstallPickerShortcuts(QWidget* scope);
    void SetProviderAdvisory(const QString& message);
    void ShowSettings();
    void ShowHistory();
    void CloseDrawer();
    bool DrawerOpen() const;
    bool DrawerContainsFocus() const;
    void FocusApproval(QWidget* deny);
    QWidget* headerWidget() const { return header_; }
    QLabel* connectionLabel() const { return connection_; }
    QLabel* usageLabel() const { return usage_; }
    QPushButton* connectButton() const { return connect_; }
    QPushButton* newButton() const { return new_; }
    QPushButton* sendButton() const { return send_; }
    QPushButton* stopButton() const { return stop_; }
    QPushButton* stopUndoButton() const { return stopUndo_; }
    QPushButton* readAloudButton() const { return readAloud_; }
    QTextBrowser* transcript() const { return transcript_; }
    QPlainTextEdit* composer() const { return composer_; }
    QCheckBox* attachmentCheckbox() const { return attachment_; }
    QListWidget* historyList() const { return history_; }
    QPushButton* renameButton() const { return rename_; }
    QPushButton* exportButton() const { return export_; }
    QPushButton* deleteButton() const { return delete_; }
signals:
    void ChatDraftEdited(const QString& draft);
    void ChatAttachmentChanged(bool attached);
    void ChatSubmitted(const QString& draft);
    void VoiceRequested();
    void VoiceRemoved();
    void TranscriptionRequested(bool voiceDraft);
    void LeaseReviewRequested();
    void ChatNewRequested();
    void ChatHistoryRequested();
    void ChatSelected(const QString& id);
    void ChatReadAloudRequested(const QString& messageId,const QString& text);
    void AISettingsRequested();
    void HarnessRequested(int index);
    void ModelRequested(const QString& id);
    void EffortRequested(const QString& id);
    void LoadModelsRequested();
    void ControlRequested();
    void StopRequested();
    void StopAndUndoRequested();
    void EscapeRequested();
protected:
    void keyPressEvent(QKeyEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched,QEvent* event) override;
private:
    void OpenDrawer(QWidget* drawer);
    void RenderMessages();
    bool TryRenderStreamingAppend(const QJsonObject& previous);
    QString RenderContext() const;
    void RefreshActions();
    void RefreshTabOrder();
    void RefreshProviderLabels();
    void RefreshProviderIcons();
    void RefreshAttachmentLabel();
    void RefreshIcons();
    QWidget *header_{}, *bodyContent_{}, *settingsDrawer_{}, *historyDrawer_{}, *actionStrip_{}, *footer_{};
    QScrollArea *conversation_{}, *settingsScroll_{};
    QLabel *connection_{}, *connectionDot_{}, *usage_{};
    QWidget* choices_{};
    QComboBox *harness_{}, *model_{}, *effort_{};
    QAction* control_{};
    QLabel* advisory_{};
    bool controlEnabled_{}, acpSelected_{}, modelsLoading_{};
    QPushButton *connect_{}, *new_{}, *send_{}, *stop_{}, *stopUndo_{}, *readAloud_{};
    QPushButton *rename_{}, *export_{}, *delete_{};
    QPlainTextEdit* composer_{};
    QHBoxLayout *input_{}, *voiceActions_{};
    bool foregroundBusy_{};
    QToolButton *voice_{}, *removeVoice_{};
    QLabel* voiceStatus_{};
    QLabel* viewStatus_{};
    QLabel* attachmentLabel_{};
    int voiceSeconds_{};
    QString voiceError_;
    QPushButton *transcribeFile_{}, *transcribeVoice_{};
    QWidget* emptyChat_{};
    QPushButton *startVoice_{}, *startFile_{};
    QPushButton* reviewLease_{};
    bool recording_{}, voiceAttached_{}, playing_{};
    QCheckBox* attachment_{};
    QTextBrowser* transcript_{};
    QListWidget* history_{};
    QPointer<QWidget> restoreFocus_;
    QJsonObject snapshot_;
    QString renderedHtml_;
    QString renderedContext_;
    QWidget *approval_{}, *routing_{};
    bool undoAvailable_{};
    bool renderQueued_{};
};
} // namespace okuflow
#endif
