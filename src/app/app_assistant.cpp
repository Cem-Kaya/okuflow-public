#ifdef _WIN32

#include "okuflow/app/agent/app_control_target.hpp"
#include "app_internal.hpp"
#include "okuflow/app/assistant_voice.hpp"
#include "okuflow/app/acp_profiles.hpp"
#include "okuflow/common/voice_message.hpp"
#include "okuflow/common/audio_transcription.hpp"
#include "okuflow/ui/ui_translation.hpp"
#include "okuflow/ui/live_status_text.hpp"
#include <QDialog>
#include <QHBoxLayout>
#include <QFileDialog>
#include <QFutureWatcher>
#include <QPromise>
#include <QThreadPool>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScreen>
#include <QStandardPaths>
#include <QTextCursor>
#include <QVBoxLayout>
#include "okuflow/ui/agent_control_panel.hpp"
#include "okuflow/common/codex_agent_client.hpp"
#include "okuflow/common/codex_model_options.hpp"
#include "okuflow/common/visible_chat_session_store.hpp"
#include <QScrollBar>
#include <QSignalBlocker>
#include <array>
#include <utility>
#include <QUuid>
#include "okuflow/ui/assistant_chat_view.hpp"

namespace okuflow {

namespace {
QJsonArray EffortsFor(const QJsonArray& models,const QString& model)
{
    QJsonArray options;
    for (const auto& id : codex::SupportedEfforts(models,model).ids)
        options.append(QJsonObject{{"id",id}});
    return options;
}

bool Offers(const QJsonArray& catalog,const QString& id)
{
    return std::any_of(catalog.constBegin(),catalog.constEnd(),[&](const QJsonValue& value) {
        return value.toObject().value("id")==id;
    });
}
} // namespace

void OkuFlowApp::BindChatPickers()
{
    using Programs=std::vector<settings::AcpProfile>;
    auto* lookup=new QFutureWatcher<Programs>(this);
    connect(lookup,&QFutureWatcher<Programs>::finished,this,[this,lookup] {
        lookup->deleteLater();
        detectedAcpPrograms_=lookup->result();
        if (!detectedAcpPrograms_.empty() && mainWindow_ && assistiveManager_ && settingsController_) RefreshChatPickers();
    });
    QPromise<Programs> promise;
    lookup->setFuture(promise.future());
    QThreadPool::globalInstance()->start([result=std::move(promise)]() mutable {
        result.start();
        result.addResult(settings::FindAcpPrograms(qEnvironmentVariable("PATH").split(';',Qt::SkipEmptyParts),QDir::homePath()));
        result.finish();
    });
    const auto mainChat=mainWindow_->assistantChatView();
    const auto floatingChat=assistiveManager_->Overlay().chatView();
    connect(&assistiveManager_->Runtime(), &AssistiveRuntime::CodexModelCatalogChanged,
            this, [this](const QJsonArray& models, const QString& selectedModel) {
                if (settingsController_->MutableSettings().assistive.aiProvider!=AssistantProvider::Codex) return;
                codexModelCatalog_ = models;
                selectedCodexModel_ = selectedModel;
                RefreshChatPickers();
            });
    connect(&assistiveManager_->Runtime(), &AssistiveRuntime::CodexProviderAdvisory,
            this,[this,mainChat,floatingChat](const QString& message) {
                if (settingsController_->MutableSettings().assistive.aiProvider!=AssistantProvider::Codex) return;
                for (auto* chat : {mainChat,floatingChat}) chat->SetProviderAdvisory(message);
            });
    connect(&assistiveManager_->Runtime(), &AssistiveRuntime::AcpModelsChanged,
            this,[this](const QJsonArray& models,const QString& model,const QJsonArray& efforts,const QString& effort) {
                if (settingsController_->MutableSettings().assistive.aiProvider!=AssistantProvider::Acp) return;
                acpModelCatalog_=models;
                acpEffortCatalog_=efforts;
                acpCurrentModel_=model;
                acpCurrentEffort_=effort;
                RefreshChatPickers();
            });
    connect(&assistiveManager_->Runtime(), &AssistiveRuntime::AcpDiscoveryFinished,
            this,[this](const QString& error) {
                acpModelsLoading_=false;
                RefreshChatPickers();
                if (!error.isEmpty()) ShowStatusMessage(error,6000);
                else if (acpModelCatalog_.isEmpty()) ShowStatusMessage(QStringLiteral("The agent chooses the model."),6000);
            });
    for (auto* chat : {mainChat,floatingChat}) {
        connect(chat,&AssistantChatView::HarnessRequested,this,&OkuFlowApp::SelectChatHarness);
        connect(chat,&AssistantChatView::ModelRequested,this,[this](const QString& id){SelectChatModel(id,false);});
        connect(chat,&AssistantChatView::EffortRequested,this,[this](const QString& id){SelectChatModel(id,true);});
        connect(chat,&AssistantChatView::ControlRequested,this,&OkuFlowApp::ToggleChatControl);
        connect(chat,&AssistantChatView::LoadModelsRequested,this,[this] {
            if (settingsController_->MutableSettings().assistive.aiProvider!=AssistantProvider::Acp || !ChatPickersAvailable(true)) {
                RefreshChatPickers();
                return;
            }
            acpModelsLoading_=true;
            RefreshChatPickers();
            assistiveManager_->Runtime().DiscoverAcpModels();
        });
    }
}

void OkuFlowApp::OpenAiSettingsDialog()
{
    EditAssistantSettings(false,false);
}

void OkuFlowApp::EditAssistantSettings(bool addAgent,bool control,const settings::AcpProfile& preset)
{
    if (!mainWindow_) {
        return;
    }
    AiSettingsDialog dialog(settingsController_->MutableSettings().assistive, mainWindow_.get());
    if (addAgent) dialog.AddAcpAgent(preset);
    if (control) dialog.FocusControl();
    dialog.SetCodexModelCatalog(codexModelCatalog_, selectedCodexModel_);
    connect(&assistiveManager_->Runtime(),
            &AssistiveRuntime::CodexModelCatalogChanged,
            &dialog,
            &AiSettingsDialog::SetCodexModelCatalog);
    if (dialog.exec() == QDialog::Accepted) ApplyAssistantSettings(dialog.result());
    else RefreshChatPickers();
}

void OkuFlowApp::ApplyAssistantSettings(settings::AssistiveSettings next,AssistantChange change)
{
    auto& current=settingsController_->MutableSettings().assistive;
    auto previous=std::exchange(current,std::move(next));
    if (controlTarget_) {
        if (auto pending=controlTarget_->TakePendingAssistantSelection()) previous=std::move(*pending);
    }
    SyncAssistantSettings(previous,change);
    SavePersistentSettings();
}

// Control transactions already persisted their writes. Synchronize only after
// the receipt, using the final selection (including any undo in the same turn).
void OkuFlowApp::SyncAssistantSettings(const settings::AssistiveSettings& previous,AssistantChange change)
{
    const auto& next=settingsController_->MutableSettings().assistive;
    const bool commandChanged=previous.acpExecutable!=next.acpExecutable || previous.acpArguments!=next.acpArguments;
    const bool codexChanged=previous.codexExecutablePath!=next.codexExecutablePath;
    const bool switchAgent=change==AssistantChange::Harness || previous.aiProvider!=next.aiProvider ||
        (next.aiProvider==AssistantProvider::Acp ? commandChanged : codexChanged);
    const auto voice=change==AssistantChange::Model && !switchAgent && assistantVoice_ && assistantVoice_->Attached()
        ? assistantVoice_->Prepare() : QByteArray{};
    auto& runtime=assistiveManager_->Runtime();
    const auto draft=runtime.ChatSession().Draft();
    CancelPendingAssistantCaptures();
    CancelAssistantHistoryLoad();
    if (switchAgent) {
        // History and any implicit attachment belong to the old harness.
        // Keep only the user's unsent text, for review before a manual Send.
        StartNewAssistantConversationAs(ChatBackendKind::Explain);
        runtime.ChatSession().SetDraft(draft);
    }
    if (switchAgent || commandChanged) {
        acpModelCatalog_={}; acpEffortCatalog_={};
        acpCurrentModel_.clear(); acpCurrentEffort_.clear(); acpModelsLoading_=false;
    }
    if (codexChanged || switchAgent) {
        codexModelCatalog_={};
        selectedCodexModel_.clear();
        for (auto* chat : {mainWindow_->assistantChatView(),assistiveManager_->Overlay().chatView()})
            chat->SetProviderAdvisory({});
    } else if (previous.codexModel!=next.codexModel) {
        selectedCodexModel_=next.codexModel;
    }
    if (visibleChatStore_) {
        visibleChatStore_->SetSecretFilters({qEnvironmentVariable("OKUFLOW_VLM_API_KEY").trimmed()});
        PopulateAssistantHistory();
    }
    RefreshAgentControlSettings();
    assistiveManager_->ApplySettings(next);
    RefreshChatPickers();
    if (!voice.isEmpty()) assistantVoice_->RestoreDraft(voice);
}

bool OkuFlowApp::ChatPickersAvailable(bool allowVoice) const
{
    auto& runtime=assistiveManager_->Runtime();
    return !runtime.IsForegroundBusy() && !runtime.ChatSession().Busy() && !pendingAssistantFramePrompt_ &&
        !pendingOnDemandAnalysis_ && !agentCapabilityTesting_ && (!assistantVoice_ ||
        (!assistantVoice_->Recording() && !assistantVoice_->Playing() && (allowVoice || !assistantVoice_->Attached())));
}

void OkuFlowApp::RefreshChatPickers()
{
    const auto& config=settingsController_->MutableSettings().assistive;
    const bool acp=config.aiProvider==AssistantProvider::Acp;
    QJsonArray agents;
    const auto addAgent=[&](const settings::AcpProfile& profile) {
        auto label=profile.name.isEmpty()?QFileInfo(profile.executable).completeBaseName():profile.name;
        if (label.isEmpty()) label=QStringLiteral("ACP");
        if (label.compare("Codex",Qt::CaseInsensitive)==0) label.prepend("ACP · ");
        agents.append(QJsonObject{{"name",label},{"executable",profile.executable}});
    };
    if (acp || !config.acpExecutable.isEmpty() || !config.acpAlternatives.empty()) addAgent(config.CurrentAcp());
    for (const auto& profile : config.acpAlternatives) addAgent(profile);
    if (agents.size()<settings::AcpProfile::Limit) {
        const auto known=agents;
        for (int i=0;i<int(detectedAcpPrograms_.size());++i) {
            const auto& profile=detectedAcpPrograms_[i];
            const bool configured=std::any_of(known.constBegin(),known.constEnd(),[&](const QJsonValue& value){
                const auto filename=QFileInfo(value.toObject()["executable"].toString()).fileName();
                return filename.compare(QFileInfo(profile.executable).fileName(),Qt::CaseInsensitive)==0 ||
                    (settings::NeedsClaudeAdapter(profile) && filename.compare("claude-agent-acp.exe",Qt::CaseInsensitive)==0);
            });
            if (!configured) agents.append(QJsonObject{{"name","+ "+profile.name},
                {"executable",profile.executable},{"preset",i}});
        }
    }
    const auto model=acp ? config.acpModel : config.codexModel.isEmpty()?selectedCodexModel_:config.codexModel;
    const auto efforts=acp ? acpEffortCatalog_ : EffortsFor(codexModelCatalog_,model);
    for (auto* chat : {mainWindow_->assistantChatView(),assistiveManager_->Overlay().chatView()}) {
        chat->SetProviderChoices(agents,acp ? 1 : 0,acp?acpModelCatalog_:codexModelCatalog_,model,
            efforts,acp ? config.acpEffort : config.codexReasoningEffort,
            acp ? config.acpTools && config.externalMcpEnabled : config.agentControlEnabled,
            acp && acpModelsLoading_,acpCurrentModel_,acpCurrentEffort_);
    }
}

void OkuFlowApp::SelectChatHarness(int index)
{
    RefreshChatPickers();
    if (!ChatPickersAvailable()) return;
    if (index==-1) { EditAssistantSettings(true,false); return; }
    if (index<=-2) {
        const auto preset=-(index+2);
        if (preset>=int(detectedAcpPrograms_.size())) return;
        const auto candidate=detectedAcpPrograms_[preset];
        if (settings::NeedsClaudeAdapter(candidate)) ConnectClaudeCode(candidate.executable);
        else EditAssistantSettings(true,false,candidate);
        return;
    }
    auto config=settingsController_->MutableSettings().assistive;
    if (index==0) {
        if (config.aiProvider==AssistantProvider::Codex) return;
        config.aiProvider=AssistantProvider::Codex;
    } else {
        if (index>int(config.acpAlternatives.size())+1) return;
        if (index>1) {
            auto& selected=config.acpAlternatives.at(index-2);
            const auto old=config.CurrentAcp();
            config.SetAcp(selected);
            selected=old;
        }
        if (config.acpExecutable.isEmpty()) { EditAssistantSettings(true,false); return; }
        if (index==1 && config.aiProvider==AssistantProvider::Acp) return;
        config.aiProvider=AssistantProvider::Acp;
    }
    // An alternative profile can share a command with the active one. Only
    // that explicit profile swap needs to force a conversation boundary.
    ApplyAssistantSettings(std::move(config),index>1 ? AssistantChange::Harness : AssistantChange::Settings);
}

void OkuFlowApp::SelectChatModel(const QString& id,bool effort)
{
    RefreshChatPickers();
    if (!ChatPickersAvailable(true) || acpModelsLoading_) return;
    auto config=settingsController_->MutableSettings().assistive;
    if (config.aiProvider==AssistantProvider::Acp) {
        auto& field=effort ? config.acpEffort : config.acpModel;
        if (field==id || (!id.isEmpty() && !Offers(effort?acpEffortCatalog_:acpModelCatalog_,id))) return;
        field=id;
        if (!effort) config.acpEffort.clear();
    } else if (effort) {
        const auto model=config.codexModel.isEmpty()?selectedCodexModel_:config.codexModel;
        if (!Offers(EffortsFor(codexModelCatalog_,model),id) || id==config.codexReasoningEffort) return;
        config.codexReasoningEffort=id;
    } else {
        if (!Offers(codexModelCatalog_,id) || id==config.codexModel) return;
        config.codexModel=id;
        const auto levels=codex::SupportedEfforts(codexModelCatalog_,id);
        if (!levels.ids.isEmpty()) config.codexReasoningEffort=levels.select(config.codexReasoningEffort);
    }
    ApplyAssistantSettings(std::move(config),AssistantChange::Model);
}

void OkuFlowApp::ToggleChatControl()
{
    if (!ChatPickersAvailable()) return;
    auto config=settingsController_->MutableSettings().assistive;
    if (config.aiProvider==AssistantProvider::Acp && config.externalMcpEnabled && config.acpTools) {
        // The switch belongs to this harness. Leave independent MCP clients
        // and the other saved profiles' opt-ins alone.
        config.acpTools=false;
        ApplyAssistantSettings(std::move(config));
        return;
    }
    if (config.aiProvider==AssistantProvider::Acp || config.codexCodingEnabled || config.codexInternetEnabled) {
        EditAssistantSettings(false,true);
        return;
    }
    if (!config.agentControlEnabled) {
        const auto question=TranslateUi(QStringLiteral("Allow the Assistant to see and adjust the current view when you send a message? Photos and recordings still need permission."));
        if (QMessageBox::question(mainWindow_.get(),TranslateUi(QStringLiteral("Assistant control")),
                question,QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel)!=QMessageBox::Yes ||
            !ChatPickersAvailable()) return;
    }
    config.agentControlEnabled=!config.agentControlEnabled;
    ApplyAssistantSettings(std::move(config));
}

void OkuFlowApp::OpenNotesFile()
{
    if (assistiveManager_->Runtime().HasPendingNotesWrites()) {
        openNotesWhenStored_ = true;
        ShowStatusMessage(QStringLiteral("Saving lecture notes..."), 3000);
        return;
    }
    const QString path = assistiveManager_->Runtime().notesFilePath();
    if (path.isEmpty()) {
        ShowStatusMessage(
            QStringLiteral("No lecture notes yet — use Read, Explain, or Assistant to add text."));
        qInfo() << "Open notes skipped: no notes file written yet";
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void OkuFlowApp::SubmitOnDemandAnalysis(bool readText)
{
    assistiveManager_->Runtime().CancelPeriodicForUserTurn();
    if (pendingOnDemandAnalysis_ || pendingAssistantFramePrompt_ ||
        assistiveManager_->Runtime().ChatSession().Busy() || assistiveManager_->Runtime().IsBusy()) {
        ShowStatusMessage(QStringLiteral("Scene explanation is busy with a previous request. Try again in a moment."));
        return;
    }
    // Read and Explain have their own inputs. Never leave a live mic
    // capturing while their busy state takes over the composer.
    if (assistantVoice_ && (assistantVoice_->Recording() || assistantVoice_->Playing()))
        assistantVoice_->Prepare();
    if (readText && !MediaViewSelected() && autoTextClarityEnabled_ && cudaSurface_ &&
        !cudaSurface_->IsFocusAcceptable(focusThreshold_)) {
        const QString message = QStringLiteral(
            "Image out of focus. Tap the phone screen to refocus before reading text.");
        assistiveManager_->ShowFocusWarning();
        ShowStatusMessage(message);
        return;
    }
    if (!readText) {
        CancelAssistantHistoryLoad();
        const bool frameAvailable = MediaGpuViewSelected() || (usingCudaLastFrame_ && cudaSharedTexture_ && presenter_ &&
            processedFrameWidth_ > 0 && processedFrameHeight_ > 0) ||
            (!presentationBuffer_.empty() && presentationWidth_ > 0 && presentationHeight_ > 0);
        if (frameAvailable && assistiveManager_->Runtime().ChatSession().Snapshot().value("kind").toString() != "explain")
            StartNewAssistantConversationAs(ChatBackendKind::Explain);
    }

    // Prefer the processed GPU output. Queue the request with the next
    // viewport presentation so the existing CUDA/D3D fence contract orders
    // the copy without blocking the UI thread.
    if (MediaGpuViewSelected() || (!MediaViewSelected() && usingCudaLastFrame_ && cudaSharedTexture_ && presenter_ &&
        processedFrameWidth_ > 0 && processedFrameHeight_ > 0)) {
        if (!readText && !assistiveManager_->Runtime().PrepareChatTurn(
            QCoreApplication::translate("OkuFlow","Explain"),ChatBackendKind::Explain,ChatRequestOrigin::ExplainButton)) return;
        if (!readText) assistiveManager_->Overlay().ShowChat(true);
        if (readText) assistiveManager_->Runtime().ReserveForegroundCapture();
        pendingOnDemandAnalysis_ = true;
        pendingOnDemandReadText_ = readText;
        ArmAssistantCaptureDeadline();
        if (mainWindow_) {
            mainWindow_->setExplainBusy(true);
        }
        pipelineOrchestrator_->MarkViewportDirty();
        if (MediaGpuViewSelected() &&
            (!PresentSelectedMediaFrameForCapture() || !pendingOnDemandReadbackId_)) {
            // Capture the displayed receipt in this turn. A later decoder
            // candidate must not silently become the image the user asked about.
            CancelPendingAssistantCaptures();
            ShowStatusMessage(QStringLiteral("No camera frame is available to attach."), 5000);
            return;
        }
        ShowStatusMessage(QStringLiteral("Capturing the current view..."), 3000);
        return;
    }

    // Fall back to the CPU-converted presentation frame when GPU readback is
    // unavailable (passthrough or debug view).
    if (!presentationBuffer_.empty() && presentationWidth_ > 0 && presentationHeight_ > 0) {
        if (!readText) {
            if (!assistiveManager_->Runtime().PrepareChatTurn(QCoreApplication::translate("OkuFlow","Explain"),
                ChatBackendKind::Explain,ChatRequestOrigin::ExplainButton)) return;
            assistiveManager_->Overlay().ShowChat(true);
        }
        assistiveManager_->Runtime().SubmitFrameForced(presentationBuffer_.data(),
                                             static_cast<int>(presentationWidth_),
                                             static_cast<int>(presentationHeight_),
                                             readText);
        return;
    }

    qWarning() << "On-demand analysis skipped: no frame available";
}

namespace {
QString TranscriptTime(qint64 ms)
{
    const auto seconds = ms / 1000;
    return QStringLiteral("%1:%2:%3").arg(seconds/3600,2,10,QChar('0'))
        .arg(seconds/60%60,2,10,QChar('0')).arg(seconds%60,2,10,QChar('0'));
}

// Preserve the start and file extension of long recording names.
class TranscriptIdentity final : public QLabel {
public:
    explicit TranscriptIdentity(QString text) : full_(std::move(text))
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        setText(full_);
        setToolTip(full_.toHtmlEscaped());
        setAccessibleName(full_);
    }
protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        setText(fontMetrics().elidedText(full_,Qt::ElideMiddle,contentsRect().width()));
    }
private:
    QString full_;
};

class TranscriptDialog final : public QDialog {
public:
    TranscriptDialog(QWidget* parent, const settings::AssistiveSettings& config, QByteArray draft,
                     QString path, AssistiveRuntime* runtime, std::function<QString()> recordingStatus,
                     std::function<bool(const QString&)> useText)
        : QDialog(parent), draft_(std::move(draft)), path_(std::move(path)),
          recordingStatus_(std::move(recordingStatus)), notesEnabled_(config.lectureNotesEnabled)
    {
        const bool acp = config.aiProvider == AssistantProvider::Acp;
        provider_ = {config.aiProvider, acp ? config.acpExecutable : config.codexExecutablePath,
                     acp ? config.acpArguments : QStringList{}, acp ? config.acpModel : config.codexModel,
                     acp ? config.acpEffort : config.codexReasoningEffort};
        const auto model = acp ? QFileInfo(config.acpExecutable).fileName() +
            (config.acpModel.isEmpty() ? QString() : " · " + config.acpModel) : config.codexModel;
        const QString provider = (acp ? QStringLiteral("ACP") : QStringLiteral("Codex")) +
                                 (model.isEmpty() ? QString() : QStringLiteral(" · ") + model);
        setObjectName("audioTranscript");
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(TranslateUi(path_.isEmpty() ? QStringLiteral("Transcribe voice message")
                                                   : QStringLiteral("Transcribe video audio")));
        setWindowModality(Qt::ApplicationModal);
        setStyleSheet(QStringLiteral(
            "#transcriptSource { font-size: 20px; font-weight: bold; }"
            "#transcriptConsent, #transcriptStatus { font-size: 18px; }"
            "#transcriptStatus { font-weight: bold; }"
            "#transcriptOutput { font-size: 20px; padding: 8px; }"
            "#audioTranscript > QPushButton { padding: 0 14px; border-radius: 5px; }"
            "QPushButton#transcriptSend { background: palette(highlight); color: palette(highlighted-text); }"
            "QPushButton:focus, QPlainTextEdit:focus { border: 3px solid palette(highlight); }"
            "QPushButton#transcriptSend:focus { border: 3px solid palette(highlighted-text); }"));
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(20,18,20,18);
        layout->setSpacing(12);
        const auto label = [layout](const char* name, const QString& text) {
            auto* value = new QLabel;
            value->setObjectName(name);
            value->setTextFormat(Qt::PlainText);
            value->setWordWrap(true);
            value->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            value->setText(text);
            layout->addWidget(value);
            return value;
        };
        const auto source = path_.isEmpty() ? TranslateUi(QStringLiteral("Voice message")) : QFileInfo(path_).fileName();
        auto* heading = new TranscriptIdentity(source);
        heading->setObjectName("transcriptSource");
        layout->addWidget(heading);
        providerLabel_ = label("transcriptProvider",provider);
        providerLabel_->hide();
        consent_ = label("transcriptConsent",TranslateUi(path_.isEmpty()
            ? QStringLiteral("Send this voice message to %1 for transcription?")
            : QStringLiteral("Send the audio to %1 for transcription? No video frames will be sent.")).arg(provider));
        // Keep the launcher inspectable without repeating a long path in
        // the dialog or revealing potentially sensitive command arguments.
        if (QFileInfo(provider_.executable).isAbsolute()) {
            const auto launcher=QDir::toNativeSeparators(provider_.executable);
            for (auto* identity : {providerLabel_,consent_}) {
                identity->setToolTip(launcher.toHtmlEscaped());
                identity->setAccessibleDescription(launcher);
            }
        }
        status_ = label("transcriptStatus",{});
        status_->hide();
        output_ = new QPlainTextEdit;
        output_->setObjectName("transcriptOutput");
        output_->setAccessibleName(windowTitle());
        output_->setReadOnly(true);
        output_->setTabChangesFocus(true);
        layout->addWidget(output_,1);
        output_->hide();
        const auto action = [this](const char* name,const QString& text) {
            auto* button = new QPushButton(TranslateUi(text),this);
            button->setObjectName(name);
            button->setMinimumHeight(46);
            button->setAutoDefault(false);
            return button;
        };
        if (useText) {
            insert_ = action("transcriptInsert",QStringLiteral("Use in message"));
            insert_->hide();
            layout->addWidget(insert_);
            connect(insert_,&QPushButton::clicked,this,[this,useText] {
                if (!useText(output_->toPlainText())) {
                    Status(TranslateUi(QStringLiteral("Action could not be completed.")));
                    return;
                }
                accept();
            });
        }

        notes_ = action("transcriptNotes",QStringLiteral("Add to lecture notes"));
        layout->addWidget(notes_);
        notes_->hide();
        send_ = action("transcriptSend",QStringLiteral("Send audio"));
        send_->setAccessibleDescription((consent_->text()+"\n"+consent_->accessibleDescription()).trimmed());
        stop_ = action("transcriptStop",QStringLiteral("Stop"));
        stop_->hide();
        save_ = action("transcriptSave",QStringLiteral("Save"));
        save_->setText(save_->text() + QStringLiteral(" (.txt)"));
        save_->setEnabled(false);
        save_->hide();
        close_ = action("transcriptClose",QStringLiteral("Cancel"));
        close_->setAccessibleDescription(source + "\n" + consent_->text());
        auto* buttons = new QHBoxLayout;
        buttons->addStretch();
        for (auto* button : {send_,stop_,save_,close_}) buttons->addWidget(button);
        layout->addLayout(buttons);
        connect(send_,&QPushButton::clicked,this,&TranscriptDialog::Start);
        connect(stop_,&QPushButton::clicked,this,[this] { if (job_) job_->Cancel(); });
        connect(close_,&QPushButton::clicked,this,&TranscriptDialog::reject);
        connect(save_,&QPushButton::clicked,this,&TranscriptDialog::Save);
        connect(notes_,&QPushButton::clicked,this,[this,runtime] {
            ticket_ = runtime->AddTranscriptToNotes(path_,output_->toPlainText().mid(notesLength_));
            if (ticket_.isEmpty()) {
                Status(TranslateUi(QStringLiteral("Lecture notes could not be saved.")));
                return;
            }
            notes_->setEnabled(false);
            send_->setEnabled(false);
            close_->setEnabled(false);
            save_->setEnabled(false);
            if (insert_) insert_->setEnabled(false);
            Status(TranslateUi(QStringLiteral("Saving lecture notes...")));
        });
        connect(runtime,&AssistiveRuntime::TranscriptStored,this,[this](const QString& id,bool ok) {
            if (ticket_.isEmpty() || ticket_ != id) return;
            ticket_.clear();
            send_->setEnabled(true);
            close_->setEnabled(true);
            save_->setEnabled(true);
            if (insert_) insert_->setEnabled(true);
            notes_->setEnabled(!ok);
            if (ok) {
                unsaved_ = false;
                notesLength_ = output_->toPlainText().size();
                notes_->setText(TranslateUi(QStringLiteral("Added to lecture notes")));
                save_->setFocus();
            }
            Status(TranslateUi(ok ? QStringLiteral("Added to lecture notes")
                                  : QStringLiteral("Lecture notes could not be saved.")));
        });
        close_->setFocus();
        ensurePolished();
        const int dialogWidth = std::min(600,parent->screen()->availableGeometry().width()-32);
        resize(dialogWidth,std::max(164,layout->totalHeightForWidth(dialogWidth)));
        if (!path_.isEmpty() && QFileInfo::exists(path_ + ".okuflow-media.json")) LoadPrevious();
    }

    void reject() override
    {
        if (!ticket_.isEmpty()) return;
        // Escape in progress stops the job and leaves any completed text available.
        if (job_) { job_->Cancel(); return; }
        if (unsaved_) { ConfirmDiscard(); return; }
        QDialog::reject();
    }

private:
    void Status(const QString& text, LivePoliteness priority=LivePoliteness::kPolite)
    {
        status_->setVisible(!text.isEmpty());
        SetLiveText(status_,text,priority);
    }

    void ShowOutput()
    {
        if (!output_->isHidden()) return;
        const auto screenBounds = screen()->availableGeometry();
        const auto center = frameGeometry().center();
        output_->show();
        resize(width(),std::min(screenBounds.height()-64,std::max(height(),460)));
        auto bounds = frameGeometry();
        bounds.moveCenter(center);
        bounds.moveTop(std::max(screenBounds.top(),
            std::min(bounds.top(),screenBounds.bottom()+1-bounds.height())));
        move(bounds.topLeft());
    }

    void OfferExport()
    {
        const bool available = !output_->document()->isEmpty();
        if (insert_) insert_->setVisible(available);
        save_->setEnabled(available);
        save_->setVisible(available);
        notes_->setVisible(available && notesEnabled_);
    }

    void LoadPrevious()
    {
        auto* lookup = new QFutureWatcher<QString>(this);
        connect(lookup,&QFutureWatcher<QString>::finished,this,[this,lookup] {
            lookup->deleteLater();
            if (attempted_ || lookup->isCanceled()) return;
            const auto previous = lookup->result();
            if (previous.isEmpty()) return;
            output_->setPlainText(previous);
            close_->setText(TranslateUi(QStringLiteral("Close")));
            ShowOutput();
            OfferExport();
            Status(TranslateUi(QStringLiteral("Saved transcript")));
        });
        QPromise<QString> promise;
        lookup->setFuture(promise.future());
        QThreadPool::globalInstance()->start([path=path_,result=std::move(promise)]() mutable {
            result.start();
            result.addResult(AssistiveRuntime::ReadRecordingTranscript(path));
            result.finish();
        });
    }

    void ConfirmDiscard()
    {
        auto* question = new QMessageBox(QMessageBox::Warning,windowTitle(),
            TranslateUi(QStringLiteral("Discard the unsaved transcript?")),
            QMessageBox::Discard | QMessageBox::Cancel,this);
        question->setAttribute(Qt::WA_DeleteOnClose);
        question->setDefaultButton(QMessageBox::Cancel);
        question->setEscapeButton(QMessageBox::Cancel);
        connect(question,&QDialog::finished,this,[this](int result) {
            if (result == QMessageBox::Discard) QDialog::reject();
        });
        question->open();
    }

    void Start()
    {
        if (job_ || !ticket_.isEmpty()) return;
        const auto blocked = recordingStatus_();
        if (!blocked.isEmpty()) { Status(blocked); return; }
        attempted_ = true;
        close_->setText(TranslateUi(QStringLiteral("Close")));
        if (height()<250) resize(width(),250);
        // Only this dialog's completed sections can be continued. A prior
        // sidecar has no verified audio position for a new request.
        if (!resume_.samples) {
            output_->clear();
            output_->hide();
            notesLength_ = 0;
        }
        job_ = new AudioTranscription(provider_,this);
        send_->hide();
        close_->hide();
        consent_->hide();
        providerLabel_->show();
        stop_->show();
        stop_->setFocus();
        save_->hide();
        save_->setEnabled(false);
        if (insert_) insert_->hide();
        notes_->hide();
        Status(TranslateUi(QStringLiteral("Transcribing…")));
        connect(job_,&AudioTranscription::Segment,this,[this](qint64 from,qint64 to,const QString& text) {
            completedMs_ = to;
            unsaved_ = true;
            ShowOutput();
            output_->appendPlainText(path_.isEmpty() ? text : "[" + TranscriptTime(from) + "]\n" + text + "\n");
            Status(TranslateUi(QStringLiteral("Transcribing…")) + "  " + TranscriptTime(to));
        });
        connect(job_,&AudioTranscription::Finished,this,[this](const QString& error,bool canceled) {
            resume_ = job_->CompletedAudio();
            job_->deleteLater();
            job_ = nullptr;
            const bool failed = !canceled && !error.isEmpty();
            const bool retry = canceled || (failed && error != QStringLiteral("Could not read the audio track."));
            stop_->hide();
            close_->show();
            close_->setAccessibleDescription(failed ? TranslateUi(error) : QString());
            send_->setText(resume_.samples ? TranslateUi(QStringLiteral("Continue")) :
                                             TranslateUi(QStringLiteral("Try again")));
            send_->setVisible(retry);
            consent_->setVisible(retry);
            providerLabel_->setVisible(!retry);
            const bool added = notesLength_ && notesLength_ == output_->toPlainText().size();
            notes_->setEnabled(!added);
            notes_->setText(TranslateUi(added ? QStringLiteral("Added to lecture notes") :
                                                QStringLiteral("Add to lecture notes")));
            OfferExport();
            auto message = canceled ? TranslateUi(QStringLiteral("Stopped.")) :
                           failed ? TranslateUi(error) : TranslateUi(QStringLiteral("Transcript ready"));
            if (retry && resume_.samples) message += "  " + TranscriptTime(completedMs_);
            Status(message,failed ? LivePoliteness::kAssertive : LivePoliteness::kPolite);
            if (output_->isHidden()) close_->setFocus();
            else {
                output_->moveCursor(QTextCursor::Start);
                output_->setFocus();
            }
        });
        if (path_.isEmpty()) job_->StartVoice(draft_);
        else job_->StartFile(path_,resume_);
    }

    void Save()
    {
        const QFileInfo source(path_);
        const auto target = path_.isEmpty()
            ? QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)).filePath("transcript.txt")
            : source.dir().filePath(source.completeBaseName()+".txt");
        auto* picker = new QFileDialog(this,windowTitle(),target,QStringLiteral("TXT (*.txt)"));
        picker->setAcceptMode(QFileDialog::AcceptSave);
        picker->setDefaultSuffix("txt");
        picker->setAttribute(Qt::WA_DeleteOnClose);
        connect(picker,&QFileDialog::fileSelected,this,[this](const QString& dest) {
            QSaveFile file(dest);
            const auto data = output_->toPlainText().toUtf8();
            if (!dest.endsWith(".txt",Qt::CaseInsensitive) || !file.open(QIODevice::WriteOnly) ||
                file.write(data) != data.size() || !file.commit()) {
                Status(TranslateUi(QStringLiteral("Action could not be completed.")));
                return;
            }
            unsaved_ = false;
            Status(TranslateUi(QStringLiteral("Saved to %1")).arg(QDir::toNativeSeparators(dest)));
        });
        picker->open();
    }

    QByteArray draft_;
    QString path_, ticket_;
    std::function<QString()> recordingStatus_;
    AudioTranscription::Provider provider_;
    AudioTranscription::Checkpoint resume_;
    qint64 completedMs_{};
    qsizetype notesLength_{};
    AudioTranscription* job_{};
    QLabel *providerLabel_{}, *consent_{}, *status_{};
    QPlainTextEdit* output_{};
    QPushButton *notes_{}, *send_{}, *stop_{}, *save_{}, *close_{}, *insert_{};
    bool notesEnabled_{}, attempted_{}, unsaved_{};
};

void OpenTranscript(QWidget* parent, const settings::AssistiveSettings& config, QByteArray draft,
                    const QString& path, AssistiveRuntime* runtime, const std::function<QString()>& recordingStatus,
                    std::function<bool(const QString&)> useText = {})
{
    if (draft.isEmpty() && path.isEmpty()) return;
    auto* dialog = new TranscriptDialog(parent,config,std::move(draft),path,runtime,recordingStatus,std::move(useText));
    dialog->show();
}
} // namespace

void OkuFlowApp::InitializeAssistantVoice()
{
    assistantVoice_=std::make_unique<AssistantVoice>([this]{RefreshAssistantVoice();});
    const auto recordingStatus = [this]() -> QString {
        if (!recordingManager_) return {};
        switch (recordingManager_->State()) {
        case RecordingState::Starting:
        case RecordingState::Recording:
            return TranslateUi(QStringLiteral("Stop recording before transcribing."));
        case RecordingState::Stopping:
        case RecordingState::Finalizing:
            return TranslateUi(QStringLiteral("Finishing recording…"));
        default: return {};
        }
    };
    const auto chooseRecording = [this,recordingStatus](QWidget* parent) {
        const auto blocked = recordingStatus();
        if (!blocked.isEmpty()) { ShowStatusMessage(blocked); return; }
        if (assistantVoice_) assistantVoice_->Suspend();
        auto* picker = new QFileDialog(parent,TranslateUi(QStringLiteral("Transcribe video audio")),
            userDataPaths_ ? userDataPaths_->Recordings() : QString(),QStringLiteral("MP4, M4A, WAV (*.mp4 *.m4a *.wav)"));
        picker->setObjectName("transcriptPicker");
        picker->setAttribute(Qt::WA_DeleteOnClose);
        picker->setFileMode(QFileDialog::ExistingFile);
        picker->setSupportedSchemes({QStringLiteral("file")});
        connect(picker,&QFileDialog::fileSelected,this,[this,parent,recordingStatus](const QString& path) {
            OpenTranscript(parent,settingsController_->MutableSettings().assistive,{},path,
                           &assistiveManager_->Runtime(),recordingStatus);
        });
        picker->open();
    };
    connect(mainWindow_->transcribeRecordingButton(),&QPushButton::clicked,this,
            [this,chooseRecording] { chooseRecording(mainWindow_.get()); });
    auto& session=assistiveManager_->Runtime().ChatSession();
    connect(&session,&VisibleChatSession::SnapshotChanged,this,
        [this,id=session.ConversationId()](const QJsonObject& snapshot) mutable {
            const auto next=snapshot["conversationId"].toString();
            if (assistantVoice_ && next!=id) assistantVoice_->Clear();
            else if (assistantVoice_ && !snapshot["busy"].toBool()) {
                const auto rows=snapshot["messages"].toArray();
                assistantVoice_->Completed(!rows.isEmpty() && rows.last().toObject()["errorCode"]=="audio_unavailable");
            }
            id=next;
        });
    for(auto* chat:{mainWindow_->assistantChatView(),assistiveManager_->Overlay().chatView()}) {
        connect(chat,&AssistantChatView::VoiceRemoved,this,[this]{if(assistantVoice_) assistantVoice_->Clear();});
        connect(chat,&AssistantChatView::TranscriptionRequested,this,[this,chat,recordingStatus,chooseRecording](bool draft) {
            if (!assistantVoice_ || assistantVoice_->Recording() || assistiveManager_->Runtime().IsForegroundBusy()) return;
            if (!draft) { chooseRecording(chat->window()); return; }
            const auto clip=assistantVoice_->Prepare();
            if (clip.isEmpty()) return;
            OpenTranscript(chat->window(),settingsController_->MutableSettings().assistive,clip,{},
                &assistiveManager_->Runtime(),recordingStatus,
                [this,chat,clip,id=assistiveManager_->Runtime().ChatSession().ConversationId()](const QString& text) {
                    auto& session=assistiveManager_->Runtime().ChatSession();
                    if (session.Busy() || session.ConversationId()!=id || !assistantVoice_ ||
                        !assistantVoice_->Attached() || assistantVoice_->Prepare()!=clip) return false;
                    auto draft=session.Draft();
                    if (!draft.isEmpty() && !draft.endsWith('\n')) draft+='\n';
                    if (draft.size()+text.size()>65536) return false;
                    session.SetDraft(draft+text);
                    assistantVoice_->Clear();
                    QTimer::singleShot(0,chat,[chat] {
                        chat->composer()->setFocus();
                        chat->composer()->moveCursor(QTextCursor::End);
                    });
                    return true;
                });
        });
        connect(chat,&AssistantChatView::VoiceRequested,this,[this,chat] {
            auto& runtime=assistiveManager_->Runtime();
            if (!assistantVoice_) return;
            if (assistantVoice_->Recording() || assistantVoice_->Playing()) {
                assistantVoice_->Prepare();
                return;
            }
            if(runtime.ChatSession().Busy() || runtime.IsForegroundBusy()) return;
            if(!assistantVoice_->Recording() && !assistantVoice_->Attached()) {
                const auto& config=settingsController_->MutableSettings().assistive;
                if ((config.aiProvider==AssistantProvider::Acp && config.acpExecutable.trimmed().isEmpty()) ||
                    (config.aiProvider==AssistantProvider::Codex && !codexModelCatalog_.isEmpty() &&
                     voice::AudioModel(codexModelCatalog_,config.codexModel,runtime.ChatSession().AttachCurrentView()).isEmpty())) {
                    chat->SetVoiceState(false,false,false,0,QStringLiteral("Audio input is unavailable."));
                    return;
                }
                runtime.StopReadAloud();
            }
            assistantVoice_->Toggle(chat);
        });
    }
    RefreshAssistantVoice();
}

void OkuFlowApp::RefreshAssistantVoice()
{
    if(!assistantVoice_) return;
    for(auto* chat:{mainWindow_->assistantChatView(),assistiveManager_->Overlay().chatView()})
        chat->SetVoiceState(assistantVoice_->Recording(),assistantVoice_->Attached(),
            assistantVoice_->Playing(),assistantVoice_->Seconds(),assistantVoice_->Error());
}

void OkuFlowApp::SubmitAssistantPrompt()
{
    if (!uiState_->assistantPromptEdit_ || assistiveManager_->Runtime().IsCodexTurnActive()) {
        return;
    }
    const QString prompt = assistiveManager_->Runtime().ChatSession().Draft().trimmed();
    if (prompt.isEmpty() && !(assistantVoice_ && (assistantVoice_->Recording() || assistantVoice_->Attached()))) {
        uiState_->assistantPromptEdit_->setFocus();
        return;
    }
    SubmitAssistantPromptText(prompt, true, false);
}

void OkuFlowApp::SubmitFloatingAssistantPrompt(const QString& prompt)
{
    SubmitAssistantPromptText(prompt.trimmed(), false, true);
}

void OkuFlowApp::StartNewAssistantConversation()
{
    const auto& settings = settingsController_->MutableSettings().assistive;
    const bool subscriptionProvider = settings.aiProvider == AssistantProvider::Codex;
    StartNewAssistantConversationAs(VisibleChatSession::NewConversationKind(subscriptionProvider,
        settings.agentControlEnabled,settings.codexCodingEnabled));
}

void OkuFlowApp::StartNewAssistantConversationAs(ChatBackendKind kind)
{
    if (assistantVoice_) assistantVoice_->Clear();
    PersistVisibleChat();
    CancelPendingAssistantCaptures();
    CancelAgentTurn();
    if (controlService_) controlService_->RetireOwner(agentOwner_);
    agentOwner_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    CancelAssistantHistoryLoad();
    auto& runtime = assistiveManager_->Runtime();
    runtime.ResetVisibleChat(kind);
    currentAssistantThreadId_.clear(); agentConversationId_.clear();
    agentConversationSelected_ = false; sendWithoutControlOnce_ = false;
    if (agentCodex_) agentCodex_->ResetConversation();
    pendingAssistantPrompt_.clear(); assistantResponseOpen_ = false;
    assistantResponseReceivedText_ = false;
    for (auto* list : {uiState_->assistantHistoryList_,assistiveManager_->Overlay().chatView()->historyList()})
        if (list) {QSignalBlocker block(list);list->setCurrentRow(-1);}
}

void OkuFlowApp::SubmitAssistantPromptText(const QString& text,
                                            bool clearAdvancedEditor,
                                            bool forceAttachFrame)
{
    // "Send without control" covers exactly this submission, admitted or not.
    const bool withoutControl = std::exchange(sendWithoutControlOnce_, false);
    if (assistantVoice_ && (assistantVoice_->Recording() || assistantVoice_->Playing())) {
        assistantVoice_->Suspend();
        return;
    }
    auto& runtime = assistiveManager_->Runtime();
    runtime.CancelPeriodicForUserTurn();
    if (pendingOnDemandAnalysis_ || runtime.IsBusy() || runtime.ChatSession().Busy() || pendingAssistantFramePrompt_) return;
    QString prompt=text.trimmed();
    QByteArray wav;
    if (assistantVoice_ && assistantVoice_->Attached()) {
        const auto label=QCoreApplication::translate("OkuFlow","Voice message");
        prompt=prompt.isEmpty() ? label : label+"\n"+prompt;
        if (prompt.size()>65536) return;
        wav=assistantVoice_->Prepare();
        if (wav.isEmpty()) return;
    }
    if (prompt.isEmpty()) return;
    CancelAssistantHistoryLoad();
    runtime.ChatSession().SetDraft(text);
    auto kind = runtime.ChatSession().Snapshot().value("kind").toString();
    const bool attachFrame = runtime.ChatSession().AttachCurrentView();
    const auto& prefs = settingsController_->MutableSettings().assistive;
    const bool direct = prefs.aiProvider == AssistantProvider::Codex;
    const bool embedded = direct && prefs.agentControlEnabled && !withoutControl;
    // Restored provider threads cannot contain turns from a different backend.
    // Continue Send in a fresh logical chat instead of requiring a routing click.
    if ((!direct && kind != "explain") || (embedded && kind != "explain") || (!embedded && kind == "agent")) {
        StartNewAssistantConversationAs(ChatBackendKind::Explain);
        runtime.ChatSession().SetDraft(text);
        runtime.ChatSession().SetAttachCurrentView(attachFrame);
        kind = "explain";
    }
    if (embedded) RefreshAgentControlSettings();
    const auto backend = embedded ? ChatBackendKind::Agent : kind == "coding" ? ChatBackendKind::Coding :
        kind == "assistant" ? ChatBackendKind::Assistant : ChatBackendKind::Explain;
    if (!runtime.PrepareChatTurn(prompt,backend,ChatRequestOrigin::Followup,withoutControl,wav)) {
        if (!wav.isEmpty()) assistantVoice_->RestoreDraft(wav);
        return;
    }
    if (!wav.isEmpty()) assistantVoice_->Submitted(std::move(wav));
    if (embedded && !agentConversationSelected_) {
        agentConversationId_.clear();
        agentCodex_->ResetConversation();
    }
    agentConversationSelected_ = embedded;
    if (embedded) {
        // Sending an embedded request authorizes observations of the current
        // view for this turn. The checkbox only attaches an initial image.
        agentFrames_ = true;
        mainWindow_->agentControlPanel()->SetRoutingNotice(false);
        assistiveManager_->Overlay().SetControlRoutingNotice(false);
        DispatchAssistantPrompt(prompt,clearAdvancedEditor,nullptr,0,0,false);
        return;
    }
    if (attachFrame && (MediaGpuViewSelected() || (!MediaViewSelected() && usingCudaLastFrame_ && cudaSharedTexture_ && presenter_ &&
        processedFrameWidth_ > 0 && processedFrameHeight_ > 0))) {
        pendingAssistantFramePrompt_ = PendingAssistantFramePrompt{prompt.trimmed(),clearAdvancedEditor};
        ArmAssistantCaptureDeadline(); SetAssistantBusy(true);
        pipelineOrchestrator_->MarkViewportDirty();
        if (MediaGpuViewSelected() &&
            (!PresentSelectedMediaFrameForCapture() || !pendingAssistantFrameReadbackId_)) {
            CancelPendingAssistantCaptures();
            ShowStatusMessage(QStringLiteral("No camera frame is available to attach."), 5000);
        }
        return;
    }
    const uint8_t* data = nullptr; int width = 0, height = 0;
    if (attachFrame && !presentationBuffer_.empty() && presentationWidth_ > 0 && presentationHeight_ > 0) {
        data = presentationBuffer_.data(); width = static_cast<int>(presentationWidth_); height = static_cast<int>(presentationHeight_);
    }
    DispatchAssistantPrompt(prompt,clearAdvancedEditor,data,width,height,attachFrame);
    (void)forceAttachFrame; // Floating and Advanced share the same explicit checkbox.
}

void OkuFlowApp::DispatchAssistantPrompt(const QString& prompt,
                                          bool clearAdvancedEditor,
                                          const uint8_t* bgraData,
                                          int width,
                                          int height,
                                          bool attachFrame)
{
    const QString submittedPrompt = prompt.trimmed();
    if (!assistiveManager_->Runtime().HasChatTurn() || !assistiveManager_->Runtime().ChatSession().Busy()) {
        SetAssistantBusy(assistiveManager_->Runtime().IsBusy()); return;
    }
    pendingAssistantPrompt_ = submittedPrompt;
    assistantResponseOpen_ = true; assistantResponseReceivedText_ = false;
    SetAssistantBusy(true);
    if (agentConversationSelected_) {
        if (AgentReady()) SubmitAgentPrompt(submittedPrompt);
        else if (const auto ticket=assistiveManager_->Runtime().ChatSession().ActiveTicket()) {
            pendingAgentSubmission_=PendingAgentSubmission{submittedPrompt,*ticket,agentConfigDigest_,agentGeneration_};
            TestAgentCapability();
        }
        return;
    }
    auto& runtime = assistiveManager_->Runtime();
    const auto kind = runtime.ChatSession().Snapshot().value("kind").toString();
    if (kind == "coding" || kind == "assistant")
        runtime.SubmitAssistantPrompt(submittedPrompt,currentAssistantThreadId_,bgraData,width,height,attachFrame,kind == "coding");
    else runtime.SubmitExplainFollowup(submittedPrompt,bgraData,width,height,attachFrame);
    (void)clearAdvancedEditor; // Admission clears the shared model draft once.
}

void OkuFlowApp::StopAssistantRequest()
{
    if (assistantVoice_) assistantVoice_->Clear();
    if (pendingAgentSubmission_) { CancelAgentTurn(); return; }
    if (pendingOnDemandAnalysis_ || pendingAssistantFramePrompt_) {
        CancelPendingAssistantCaptures();
        ShowStatusMessage(QStringLiteral("Assistant request stopped."), 3000);
        return;
    }
    assistiveManager_->Runtime().StopAssistant();
}

void OkuFlowApp::CancelPendingAssistantCaptures()
{
    ++assistantCaptureGeneration_;
    const bool hadAssistantFrame = pendingAssistantFramePrompt_.has_value();
    const bool hadExplainFrame = pendingOnDemandAnalysis_ && !pendingOnDemandReadText_;
    pendingOnDemandAnalysis_ = false;
    pendingOnDemandReadText_ = false;
    pendingOnDemandReadbackId_ = 0;
    pendingOnDemandReadbackTimer_.invalidate();
    pendingAssistantFramePrompt_.reset();
    pendingAssistantFrameReadbackId_ = 0;
    pendingAssistantFrameReadbackTimer_.invalidate();
    if (assistiveManager_) assistiveManager_->Runtime().ReleaseForegroundCapture();
    if (!assistiveManager_) {
        return;
    }
    if (hadAssistantFrame || hadExplainFrame) assistiveManager_->Runtime().FailPreparedChat("canceled");
    // Cancel queued camera captures without interrupting a dispatched chat.
    if (hadAssistantFrame && !assistiveManager_->Runtime().IsBusy()) {
        SetAssistantBusy(false);
    }
    if (mainWindow_) {
        mainWindow_->setExplainBusy(assistiveManager_->Runtime().IsBusy() &&
                                    !assistantResponseOpen_);
    }
}

void OkuFlowApp::ArmAssistantCaptureDeadline()
{
    const std::uint64_t generation = ++assistantCaptureGeneration_;
    QTimer::singleShot(5000, this, [this, generation]() {
        if (generation != assistantCaptureGeneration_ ||
            (!pendingOnDemandAnalysis_ && !pendingAssistantFramePrompt_)) {
            return;
        }
        CancelPendingAssistantCaptures();
        ShowStatusMessage(QStringLiteral("No camera frame is available to attach."), 5000);
    });
}

void OkuFlowApp::PopulateAssistantHistory()
{
    if (!mainWindow_ || !assistiveManager_ || !uiState_->assistantHistoryList_) {
        return;
    }
    const std::array<QListWidget*,2> lists{uiState_->assistantHistoryList_,assistiveManager_->Overlay().chatView()->historyList()};
    std::array<QString,2> selected;
    std::array<int,2> scroll;
    for (int index=0;index<2;++index) {
        selected[index]=lists[index]->currentItem()?lists[index]->currentItem()->data(Qt::UserRole).toString():QString();
        scroll[index]=lists[index]->verticalScrollBar()->value();
    }
    QSignalBlocker first(lists[0]), second(lists[1]);
    for (auto* list : lists) list->clear();
    struct Row { QString id,title,preview; qint64 updatedAt{}; };
    std::vector<Row> conversations;
    const auto& saved = settingsController_->MutableSettings();
    if (saved.assistive.aiProvider == AssistantProvider::Codex) for (const settings::CodexConversation& conversation : saved.codexConversations) {
        conversations.push_back({conversation.threadId,
            !conversation.title.trimmed().isEmpty() ? conversation.title.trimmed() : conversation.explain
                ? QCoreApplication::translate("OkuFlow","Explain conversation") : QStringLiteral("OkuFlow Assistant"),
            conversation.preview.simplified().left(110),
            (conversation.updatedAt>0?conversation.updatedAt:conversation.createdAt)*1000});
    }
    if (visibleChatStore_) for (const auto& entry : visibleChatStore_->List()) {
        QString preview=entry.draft.simplified().left(110);
        if (preview.isEmpty() && !entry.messages.isEmpty()) preview=entry.messages.last().toObject().value("text").toString().simplified().left(110);
        conversations.push_back({QStringLiteral("logical-chat-")+entry.id,
            entry.title.isEmpty()?QCoreApplication::translate("OkuFlow","Explain conversation"):entry.title,
            preview,entry.updatedAt});
    }
    std::sort(conversations.begin(), conversations.end(),
              [](const Row& lhs, const Row& rhs) {
                  return lhs.updatedAt > rhs.updatedAt;
              });
    for (const auto& conversation : conversations) {
        const qint64 timestamp = conversation.updatedAt;
        const QString timeText = timestamp > 0
                                     ? QDateTime::fromMSecsSinceEpoch(timestamp).toString(
                                           QStringLiteral("yyyy-MM-dd  HH:mm"))
                                     : QString();
        const QString title=conversation.title,preview=conversation.preview;
        for (int index=0;index<2;++index) {
        auto* list=lists[index];
        auto* item = new QListWidgetItem(
            QStringLiteral("%1\n%2%3")
                .arg(title,
                     timeText,
                     preview.isEmpty() ? QString() : QStringLiteral("\n%1").arg(preview)),
            list);
        item->setData(Qt::UserRole, conversation.id);
        item->setData(Qt::UserRole + 1, title);
        item->setToolTip(preview);
        const auto active=assistiveManager_->Runtime().ChatSession().IsLocalLogical()
            ? QStringLiteral("logical-chat-")+assistiveManager_->Runtime().ChatSession().ConversationId():currentAssistantThreadId_;
        if (conversation.id == (selected[index].isEmpty()?active:selected[index])) {
            list->setCurrentItem(item);
        }
        }
    }
    for (int index=0;index<2;++index) lists[index]->verticalScrollBar()->setValue(scroll[index]);
}

void OkuFlowApp::LoadSelectedAssistantConversation()
{
    if (!uiState_->assistantHistoryList_ || !uiState_->assistantHistoryList_->currentItem()) return;
    LoadAssistantConversationById(uiState_->assistantHistoryList_->currentItem()->data(Qt::UserRole).toString());
}
void OkuFlowApp::LoadAssistantConversationById(const QString& threadId)
{
    auto& runtime = assistiveManager_->Runtime();
    if (threadId.isEmpty() || runtime.IsBusy() || runtime.ChatSession().Busy() || pendingAssistantFramePrompt_) return;
    if (assistantVoice_) assistantVoice_->Clear();
    if (threadId.startsWith(QStringLiteral("logical-chat-"))) {
        PersistVisibleChat();
        const auto entry=visibleChatStore_?visibleChatStore_->Load(threadId.mid(13)):std::nullopt;
        if (!entry) {ShowStatusMessage(QStringLiteral("Could not load conversation."),7000);return;}
        CancelAssistantHistoryLoad();runtime.StopReadAloud();
        if (controlService_) controlService_->RetireOwner(agentOwner_);
        agentOwner_=QUuid::createUuid().toString(QUuid::WithoutBraces);
        agentConversationSelected_=false;agentConversationId_.clear();sendWithoutControlOnce_=false;
        if (agentCodex_) agentCodex_->ResetConversation();
        runtime.ResetVisibleChat();runtime.ChatSession().RestoreLogical(entry->id,entry->messages,entry->draft);
        currentAssistantThreadId_=threadId;
        mainWindow_->agentControlPanel()->SetRoutingNotice(false);assistiveManager_->Overlay().SetControlRoutingNotice(false);
        PopulateAssistantHistory();return;
    }
    const auto& conversations = settingsController_->MutableSettings().codexConversations;
    const auto entry = std::find_if(conversations.begin(),conversations.end(),[&](const auto& value) {return value.threadId == threadId;});
    if (entry == conversations.end()) return; // A native index selection, never model text.
    PersistVisibleChat();CancelAssistantHistoryLoad(); runtime.StopReadAloud();
    if (controlService_) controlService_->RetireOwner(agentOwner_);
    agentOwner_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto kind = settings::EffectiveConversationKind(*entry);
    if (kind == "agent") {
        currentAssistantThreadId_ = threadId;
        const auto messages = QJsonDocument::fromJson(agentTranscripts_.value(threadId).toUtf8()).array();
        runtime.ChatSession().Restore(threadId,ChatBackendKind::Agent,messages);
        agentConversationSelected_ = false;
        agentConversationId_.clear();agentCodex_->ResetConversation();
        mainWindow_->agentControlPanel()->SetRoutingNotice(false);
        assistiveManager_->Overlay().SetControlRoutingNotice(false); return;
    }
    pendingAssistantHistoryThreadId_ = threadId;
    runtime.LoadAssistantConversation(threadId);
}

void OkuFlowApp::PersistVisibleChat()
{
    if (!visibleChatStore_ || !assistiveManager_ || !assistiveManager_->Runtime().ChatSession().IsLocalLogical()) return;
    visibleChatStore_->SetSecretFilters({qEnvironmentVariable("OKUFLOW_VLM_API_KEY").trimmed()});
    const auto revision=visibleChatStore_->Revision();
    if (!visibleChatStore_->Save(assistiveManager_->Runtime().ChatSession().Snapshot())) {
        if (visibleChatStore_->Revision()!=revision) PopulateAssistantHistory();
        ShowStatusMessage(QStringLiteral("Conversation history could not be updated."),7000);return;
    }
    if (visibleChatStore_->Revision()!=revision) PopulateAssistantHistory();
}
void OkuFlowApp::RenameStoredConversation(const QString& id,const QString& title)
{
    if (!visibleChatStore_ || !id.startsWith(QStringLiteral("logical-chat-"))) return;
    if (!visibleChatStore_->Rename(id.mid(13),title)) {ShowStatusMessage(QStringLiteral("Conversation history could not be updated."),7000);return;}
    PopulateAssistantHistory();
}
void OkuFlowApp::DeleteStoredConversation(const QString& id)
{
    if (!visibleChatStore_ || !id.startsWith(QStringLiteral("logical-chat-"))) return;
    const auto logicalId=id.mid(13);
    if (!visibleChatStore_->Delete(logicalId)) {ShowStatusMessage(QStringLiteral("Conversation history could not be updated."),7000);return;}
    if (assistiveManager_->Runtime().ChatSession().ConversationId()==logicalId) {
        // Reset after deletion without writing the just-deleted session again.
        CancelPendingAssistantCaptures();CancelAgentTurn();CancelAssistantHistoryLoad();
        if (controlService_) controlService_->RetireOwner(agentOwner_);
        agentOwner_=QUuid::createUuid().toString(QUuid::WithoutBraces);
        assistiveManager_->Runtime().ResetVisibleChat();currentAssistantThreadId_.clear();
        agentConversationId_.clear();agentConversationSelected_=false;
        if (agentCodex_) agentCodex_->ResetConversation();
    }
    PopulateAssistantHistory();
}

void OkuFlowApp::CancelAssistantHistoryLoad()
{
    pendingAssistantHistoryThreadId_.clear();
    assistiveManager_->Runtime().CancelAssistantConversationLoad();
}

void OkuFlowApp::SetAssistantBusy(bool busy)
{
    assistiveManager_->Overlay().SetBusy(busy);
    for (auto* view : {mainWindow_->assistantChatView(),assistiveManager_->Overlay().chatView()})
        view->SetForegroundBusy(busy);
    if (uiState_->assistantStopButton_) {
        uiState_->assistantStopButton_->setEnabled(busy);
    }
    if (uiState_->assistantNewButton_) {
        uiState_->assistantNewButton_->setEnabled(!busy);
    }
    for (QPushButton* button : {uiState_->assistantConnectButton_, assistiveManager_->Overlay().chatView()->connectButton()}) {
        if (button) button->setEnabled(!busy);
    }
    if (uiState_->assistantPromptEdit_) {
        uiState_->assistantPromptEdit_->setEnabled(true);
    }
    if (uiState_->assistantHistoryList_) {
        uiState_->assistantHistoryList_->setEnabled(!busy);
    }
    for (QPushButton* button : {uiState_->assistantRenameButton_, uiState_->assistantExportButton_, uiState_->assistantDeleteButton_}) {
        if (button) {
            button->setEnabled(!busy);
        }
    }
}

void OkuFlowApp::OnVlmAssistToggled(bool checked)
{
    vlmAssistEnabled_ = checked;
    assistiveManager_->SetModes(
        vlmAssistEnabled_, assistiveOverlayEnabled_);
    UpdateProcessingStatusLabel();
    SyncCurrentConfigToPersistence();
}

void OkuFlowApp::OnAssistiveOverlayToggled(bool checked)
{
    assistiveOverlayEnabled_ = checked;
    assistiveManager_->SetModes(
        vlmAssistEnabled_, assistiveOverlayEnabled_);
    UpdateProcessingStatusLabel();
    SyncCurrentConfigToPersistence();
}


} // namespace okuflow

#endif // _WIN32
