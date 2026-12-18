#ifdef _WIN32

#include "app_internal.hpp"
#include "okuflow/common/acp_client.hpp"
#include "okuflow/common/claude_adapter.hpp"
#include "okuflow/ui/live_status_text.hpp"
#include "okuflow/ui/ui_translation.hpp"

#include <QDialog>
#include <QDir>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLocale>
#include <QProgressBar>
#include <QPromise>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QThreadPool>
#include <QVBoxLayout>

namespace okuflow {
namespace {

class ClaudeSetupDialog final : public QDialog {
public:
    ClaudeSetupDialog(QString code,QWidget* parent) : QDialog(parent),code_(std::move(code))
    {
        setObjectName("claudeSetup");
        setWindowModality(Qt::ApplicationModal);
        setWindowTitle(TranslateUi("Install %1").arg("Claude Agent ACP"));
        setStyleSheet(QStringLiteral(
            "QDialog#claudeSetup QLabel { font-size: 18px; }"
            "QLabel#claudeHeading { font-size: 22px; font-weight: bold; }"
            "QLabel#claudeStatus { font-weight: bold; }"
            "QDialog#claudeSetup QPushButton { padding: 0 14px; min-height: 44px; border-radius: 6px; }"
            "QPushButton#claudeInstall { background: palette(highlight); color: palette(highlighted-text); }"
            "QDialog#claudeSetup QPushButton:focus { border: 3px solid palette(highlight); }"
            "QPushButton#claudeInstall:focus { border: 3px solid palette(highlighted-text); }"));
        const auto available=screen()->availableGeometry().size();
        const auto width=qMin(610,available.width()-24);
        setFixedWidth(width);
        const bool compact=width<480 || available.height()<510;
        const int margin=compact?12:20;
        auto* root=new QVBoxLayout(this);
        root->setContentsMargins(margin,margin,margin,margin);
        root->setSpacing(compact?8:14);
        auto* scroller=new QScrollArea;
        scroller->setFrameShape(QFrame::NoFrame);
        scroller->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroller->setWidgetResizable(true);
        scroller->setAccessibleName(windowTitle());
        auto* body=new QWidget;
        auto* stack=new QVBoxLayout(body);
        stack->setSpacing(compact?8:14);
        stack->setContentsMargins(0,0,0,0);
        scroller->setWidget(body);
        scroller->viewport()->setAutoFillBackground(false);
        body->setAutoFillBackground(false);
        root->addWidget(scroller,1);
        auto* row=new QHBoxLayout;
        auto* mark=new QLabel;
        mark->setPixmap(QIcon(":/okuflow/providers/claude.svg").pixmap(32,32));
        row->addWidget(mark);
        auto* title=new QLabel(QStringLiteral("Claude Agent ACP  %1").arg(claude::Version));
        title->setWordWrap(true);
        title->setObjectName("claudeHeading");
        row->addWidget(title,1);
        stack->addLayout(row);
        const auto label=[&](const QString& text) {
            auto* value=new QLabel;
            value->setTextFormat(Qt::PlainText);
            value->setWordWrap(true);
            value->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            value->setText(text);
            stack->addWidget(value);
            return value;
        };
        const auto size=QLocale().formattedDataSize(claude::ArchiveBytes,0,QLocale::DataSizeSIFormat);
        consent_=label(TranslateUi(QStringLiteral("OkuFlow will download the adapter if needed (%1), verify it and get the model list through Claude Code. No messages or camera images will be sent.")).arg(size));
        status_=label({});
        status_->setObjectName("claudeStatus");
        status_->hide();
        bar_=new QProgressBar;
        bar_->setRange(0,100);
        bar_->setAccessibleName(TranslateUi("Downloading from vendor..."));
        bar_->hide();
        stack->addWidget(bar_);
        label(QStringLiteral("GitHub · agentclientprotocol/claude-agent-acp\nClaude Code ≥ %1").arg(claude::MinCodeVersion));
        auto* path=label({});
        path->setObjectName("claudeProgram");
        path->setWordWrap(false);
        path->setLayoutDirection(Qt::LeftToRight);
        path->setToolTip(code_.toHtmlEscaped());
        path->setAccessibleDescription(code_);
        label(TranslateUi("Offer OkuFlow tools to ACP")+" · "+TranslateUi("Off"));
        stack->addStretch();
        auto* buttons=new QHBoxLayout;
        buttons->addStretch();
        install_=new QPushButton(TranslateUi("Install and set up"));
        install_->setObjectName("claudeInstall");
        install_->setAutoDefault(false);
        buttons->addWidget(install_);
        cancel_=new QPushButton(TranslateUi("Cancel"));
        cancel_->setObjectName("claudeCancel");
        cancel_->setDefault(true);
        buttons->addWidget(cancel_);
        root->addLayout(buttons);
        connect(install_,&QPushButton::clicked,this,[scroller]{scroller->verticalScrollBar()->setValue(0);});
        connect(cancel_,&QPushButton::clicked,this,&ClaudeSetupDialog::reject);
        connect(install_,&QPushButton::clicked,this,&ClaudeSetupDialog::Start);
        connect(&timer_,&QTimer::timeout,this,[this] {
            bar_->setValue(int(progress_->bytes.load()*100/claude::ArchiveBytes));
        });
        discovery_.SetModelListHandler([this](const QJsonArray& list,const QString& current,
                                              const QJsonArray& levels,const QString& level) {
            models=list; currentModel=current; efforts=levels; currentEffort=level;
        });
        ensurePolished();
        const int inner=width-2*margin;
        if (buttons->minimumSize().width()>inner) buttons->setDirection(QBoxLayout::TopToBottom);
        // Keep wrapped labels at their full height even while the scroll bar
        // is appearing or the progress label is being replaced by an error.
        textWidth_=inner-scroller->verticalScrollBar()->sizeHint().width()-6;
        path->ensurePolished();
        path->setText(path->fontMetrics().elidedText(QDir::toNativeSeparators(code_),Qt::ElideMiddle,textWidth_));
        for (auto* line : body->findChildren<QLabel*>()) {
            line->ensurePolished();
            if (line->wordWrap() && line!=status_ && line!=title)
                line->setMinimumHeight(line->heightForWidth(textWidth_));
        }
        const int desired=2*margin+root->spacing()+buttons->sizeHint().height()+stack->totalHeightForWidth(inner)+4;
        resize(width,qMin(desired,available.height()-48));
        cancel_->setFocus();
    }

    ~ClaudeSetupDialog() override { if (progress_) progress_->canceled=true; }

    QString program, currentModel, currentEffort;
    QJsonArray models,efforts;

    void reject() override
    {
        if (progress_) progress_->canceled=true;
        discovery_.Cancel();
        QDialog::reject();
    }

private:
    void ShowStatus(const QString& message,LivePoliteness politeness)
    {
        status_->setMinimumHeight(0);
        SetLiveText(status_,message,politeness);
        status_->setMinimumHeight(status_->heightForWidth(textWidth_));
        status_->show();
    }

    void Failed()
    {
        bar_->hide();
        ShowStatus(QStringLiteral("Could not set up Claude. Check your Claude Code version, sign-in and internet connection."),LivePoliteness::kAssertive);
        SetLiveText(install_,QStringLiteral("Try again"),LivePoliteness::kSilent);
        install_->show();
        cancel_->setFocus();
    }

    void Start()
    {
        if (!install_->isVisible()) return;
        install_->hide();
        cancel_->setFocus();
        consent_->hide();
        ShowStatus(QStringLiteral("Downloading from vendor..."),LivePoliteness::kPolite);
        bar_->setValue(0);
        bar_->show();
        progress_=std::make_shared<claude::Progress>();
        timer_.start(125);
        auto* watcher=new QFutureWatcher<QString>(this);
        connect(watcher,&QFutureWatcher<QString>::finished,this,[this,watcher] {
            watcher->deleteLater();
            timer_.stop();
            if (progress_->canceled) return;
            program=watcher->result();
            if (program.isEmpty()) { Failed(); return; }
            bar_->hide();
            ShowStatus(QStringLiteral("Loading models..."),LivePoliteness::kPolite);
            // Keep the selected harness and draft untouched until the adapter
            // has replied to a real, message-free ACP discovery request.
            const auto opened=discovery_.DiscoverModels(program,{},[this](QString,QString error,bool canceled) {
                if (progress_->canceled || canceled) return;
                if (!error.isEmpty()) { Failed(); return; }
                accept();
            });
            if (!opened) Failed();
        });
        QPromise<QString> promise;
        watcher->setFuture(promise.future());
        QThreadPool::globalInstance()->start([code=code_,root=claude::AdapterRoot(),progress=progress_,
                                              result=std::move(promise)]() mutable {
            result.start();
            result.addResult(claude::Install(root,code,*progress));
            result.finish();
        });
    }

    QString code_;
    int textWidth_{};
    AcpClient discovery_;
    QTimer timer_;
    std::shared_ptr<claude::Progress> progress_;
    QLabel *status_{}, *consent_{};
    QProgressBar* bar_{};
    QPushButton *install_{}, *cancel_{};
};
} // namespace

void OkuFlowApp::ConnectClaudeCode(const QString& executable)
{
    if (!mainWindow_ || !ChatPickersAvailable()) return;
    ClaudeSetupDialog setup(executable,mainWindow_.get());
    if (setup.exec()!=QDialog::Accepted || setup.program.isEmpty() || !ChatPickersAvailable()) {
        RefreshChatPickers();
        return;
    }
    auto config=settingsController_->MutableSettings().assistive;
    if (!config.acpExecutable.isEmpty()) {
        if (config.acpAlternatives.size()+1>=settings::AcpProfile::Limit) return;
        config.acpAlternatives.insert(config.acpAlternatives.begin(),config.CurrentAcp());
    }
    config.SetAcp({"Claude",QDir::toNativeSeparators(setup.program),{}});
    config.aiProvider=AssistantProvider::Acp;
    ApplyAssistantSettings(std::move(config),AssistantChange::Harness);
    acpModelCatalog_=setup.models;
    acpEffortCatalog_=setup.efforts;
    acpCurrentModel_=setup.currentModel;
    acpCurrentEffort_=setup.currentEffort;
    RefreshChatPickers();
    if (acpModelCatalog_.isEmpty()) ShowStatusMessage(QStringLiteral("The agent chooses the model."),6000);
}

} // namespace okuflow

#endif
