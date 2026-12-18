// Deterministic preparation completions; no provider, camera, or credentials.
#include <QFile>
#include <QBuffer>
#include <QJsonDocument>
#include "okuflow/common/acp_client.hpp"
#include "okuflow/common/claude_adapter.hpp"
#include "okuflow/common/audio_transcription.hpp"
#include "okuflow/common/voice_message.hpp"
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QtTest>
#include "okuflow/common/assistive_runtime.hpp"
#include "okuflow/common/codex_app_server_client.hpp"
#include <QScopeGuard>
#include <QThreadPool>

namespace {
struct AcpFixture {
    QString log;
    explicit AcpFixture(const QTemporaryDir& directory) : log(directory.filePath("acp.jsonl")) {}
    QString program() const { return QCoreApplication::applicationDirPath()+"/fake_acp_agent.exe"; }
    QStringList args(QString mode="ok") const { return {log,mode,"literal & spaces"}; }
    void configure(okuflow::AssistiveRuntimeConfig& config,QString mode="ok") const {
        config.aiProvider=okuflow::AssistantProvider::Acp; config.acpExecutable=program(); config.acpArguments=args(mode);
        config.notesDirectory=QFileInfo(log).path();
    }
    QList<QJsonObject> requests(const QString& method) const {
        QList<QJsonObject> out;
        QFile file(log);
        if (!file.exists() || !file.open(QIODevice::ReadOnly)) return out;
        while (!file.atEnd()) {
            const auto row=QJsonDocument::fromJson(file.readLine()).object();
            if (row["method"]==method) out.append(row["params"].toObject());
        }
        return out;
    }
};
} // namespace

class AssistivePreparationTests : public QObject {
    Q_OBJECT
private:
    // Isolates TEMP/TMP (temporary Codex frames) and the fake scenario.
    struct CodexFixture {
        QTemporaryDir directory;
        QByteArray oldTemp{qgetenv("TEMP")};
        QByteArray oldTmp{qgetenv("TMP")};
        QByteArray oldScenario{qgetenv("OKUFLOW_FAKE_CODEX_SCENARIO")};
        QByteArray oldScopedExpectation{qgetenv("OKUFLOW_FAKE_SCENE_EXPECT_RESTRICTED")};
        QByteArray oldScopedMode{qgetenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE")};
        QByteArray oldScopedArgs{qgetenv("OKUFLOW_FAKE_SCENE_ARGS_FILE")};
        explicit CodexFixture(const QByteArray& scenario)
        {
            qputenv("TEMP", directory.path().toLocal8Bit());
            qputenv("TMP", directory.path().toLocal8Bit());
            qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", scenario);
        }
        ~CodexFixture()
        {
            if (oldTemp.isNull()) qunsetenv("TEMP"); else qputenv("TEMP", oldTemp);
            if (oldTmp.isNull()) qunsetenv("TMP"); else qputenv("TMP", oldTmp);
            if (oldScenario.isNull()) qunsetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
            else qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", oldScenario);
            if(oldScopedExpectation.isNull())qunsetenv("OKUFLOW_FAKE_SCENE_EXPECT_RESTRICTED");else qputenv("OKUFLOW_FAKE_SCENE_EXPECT_RESTRICTED",oldScopedExpectation);
            if(oldScopedMode.isNull())qunsetenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE");else qputenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE",oldScopedMode);
            if(oldScopedArgs.isNull())qunsetenv("OKUFLOW_FAKE_SCENE_ARGS_FILE");else qputenv("OKUFLOW_FAKE_SCENE_ARGS_FILE",oldScopedArgs);
        }
        okuflow::AssistiveRuntimeConfig Config() const
        {
            okuflow::AssistiveRuntimeConfig config;
            config.codexExecutablePath = QCoreApplication::applicationDirPath() +
                                         QStringLiteral("/fake_codex_app_server.exe");
            config.notesDirectory = directory.path();
            // Advanced opt-ins never apply to Read or Explain threads.
            config.codexInternetEnabled = true;
            config.codexCodingEnabled = true;
            config.codexWorkspaceDirectory = directory.path();
            return config;
        }
        okuflow::AssistiveRuntimeConfig ScopedConfig(const QByteArray& mode={}) const {
            qputenv("OKUFLOW_FAKE_SCENE_EXPECT_RESTRICTED","1");qputenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE",mode);
            qputenv("OKUFLOW_FAKE_SCENE_ARGS_FILE",(directory.path()+"/launch.json").toLocal8Bit());
            auto config=Config();config.codexExecutablePath=QCoreApplication::applicationDirPath()+"/fake_scoped_codex_vision.exe";
            return config;
        }
    };

    // Submits one forced Read/Explain and returns its finished turn.
    static QList<QVariant> RunCameraTurn(okuflow::AssistiveRuntime& runtime, bool readText)
    {
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        QImage frame(128, 96, QImage::Format_ARGB32);
        frame.fill(Qt::white);
        runtime.SubmitFrameForced(frame.constBits(), frame.width(), frame.height(), readText);
        if (!QTest::qWaitFor([&]() { return finished.size() == 1 && !runtime.IsBusy(); }, 10000)) {
            return {};
        }
        return finished.first();
    }

    static bool RunAcpFrame(okuflow::AssistiveRuntime& runtime, AcpFixture& endpoint, bool readText)
    {
        const auto before = endpoint.requests("session/prompt").size();
        QImage frame(128, 96, QImage::Format_ARGB32);
        frame.fill(Qt::white);
        runtime.SubmitFrameForced(frame.constBits(), frame.width(), frame.height(), readText);
        return QTest::qWaitFor([&]() {
            return endpoint.requests("session/prompt").size() == before + 1 && !runtime.IsBusy();
        }, 10000);
    }

    static void Begin(okuflow::AssistiveRuntime& runtime, const QString& prompt)
    {
        ++runtime.vlmPreparationGeneration_;
        runtime.vlmPreparationPending_ = true;
        runtime.vlmPreparationPersistent_ = true;
        runtime.vlmPreparationThreadId_ = QStringLiteral("fixture-thread");
        runtime.pendingAssistantNotePrompt_ = prompt;
        QImage image(8, 8, QImage::Format_ARGB32);
        image.fill(Qt::white);
        runtime.pendingAssistantNoteImagePath_ = runtime.SaveAnalyzedImageForNotes(image);
    }
private slots:
    void voiceTranscriptionIsAudioOnly() {
        using namespace okuflow;
        QTemporaryDir dir;
        AcpFixture fixture(dir);
        const AudioTranscription::Provider cfg{okuflow::AssistantProvider::Acp,fixture.program(),fixture.args(),{}};
        const auto clip=voice::Wave(QByteArray(32000,'s'));
        {
            AudioTranscription job(cfg);
            QSignalSpy segments(&job,&AudioTranscription::Segment);
            QSignalSpy finished(&job,&AudioTranscription::Finished);
            job.StartVoice(clip);
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,7000);
            QVERIFY(finished.first().first().toString().isEmpty());
            QCOMPARE(segments.size(),1);
            QCOMPARE(segments.first()[1].toLongLong(),1000);
        }
        // Deliberately make a longer file than either single-request limit.
        const QByteArray pcm=QByteArray(88*32000,'s')+QByteArray(12000,'\0')+QByteArray(4*32000,'x');
        QByteArray header=clip.first(voice::Header);
        qToLittleEndian<quint32>(pcm.size()+36,header.data()+4);
        qToLittleEndian<quint32>(pcm.size(),header.data()+40);
        QFile file(dir.filePath("private-name.wav"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(header+pcm),pcm.size()+voice::Header);
        file.close();
        {
            AudioTranscription job(cfg);
            QSignalSpy segments(&job,&AudioTranscription::Segment);
            QSignalSpy finished(&job,&AudioTranscription::Finished);
            job.StartFile(file.fileName());
            // Drive decoder callbacks with a live event loop. QTRY's polling
            // sleeps between queued PCM buffers and can dominate decode time.
            QVERIFY(!finished.isEmpty() || finished.wait(12000));
            QCOMPARE(finished.size(),1);
            QVERIFY2(finished.first().first().toString().isEmpty(),qPrintable(finished.first().first().toString()));
            QCOMPARE(segments.size(),2);
            QCOMPARE(segments[0][0].toLongLong(),0);
            QCOMPARE(segments[1][0],segments[0][1]);
            QCOMPARE(segments[1][1].toLongLong(),92375);
        }
        const auto requests=fixture.requests("session/prompt");
        QCOMPARE(requests.size(),3);
        QByteArray joined;
        for (int i=0; i<requests.size(); ++i) {
            const auto content=requests[i]["prompt"].toArray();
            QCOMPARE(content.size(),2);
            QCOMPARE(content.first().toObject()["type"].toString(),"text");
            QVERIFY(!QJsonDocument(content).toJson().contains("private-name"));
            const auto audio=content.last().toObject();
            QCOMPARE(audio["type"].toString(),"audio");
            QCOMPARE(audio["mimeType"].toString(),"audio/wav");
            const auto submitted=QByteArray::fromBase64(audio["data"].toString().toLatin1());
            QVERIFY(voice::Valid(submitted));
            if (i==0) QCOMPARE(submitted,clip);
            else joined+=submitted.mid(voice::Header);
        }
        QCOMPARE(joined,pcm);
        for (const auto& session:fixture.requests("session/new"))
            QVERIFY(session["mcpServers"].toArray().isEmpty());

        AudioTranscription cancel(cfg);
        QSignalSpy stopped(&cancel,&AudioTranscription::Finished);
        connect(&cancel,&AudioTranscription::Segment,&cancel,&AudioTranscription::Cancel);
        cancel.StartFile(file.fileName());
        QVERIFY(!stopped.isEmpty() || stopped.wait(12000));
        QCOMPARE(stopped.size(),1);
        QVERIFY(stopped.first()[1].toBool());
        QCOMPARE(fixture.requests("session/prompt").size(),4);
        const auto point=cancel.CompletedAudio();
        QVERIFY(point.samples>0 && point.samples<pcm.size()/2);
        AudioTranscription resumed(cfg);
        QSignalSpy rest(&resumed,&AudioTranscription::Segment);
        QSignalSpy done(&resumed,&AudioTranscription::Finished);
        resumed.StartFile(file.fileName(),point);
        QVERIFY(!done.isEmpty() || done.wait(12000));
        QVERIFY(done.first().first().toString().isEmpty());
        QCOMPARE(rest.size(),1);
        QCOMPARE(rest.first()[0].toLongLong(),point.samples*1000/16000);
        QCOMPARE(fixture.requests("session/prompt").size(),5);
        const auto tail=fixture.requests("session/prompt").last()["prompt"].toArray().last().toObject();
        QCOMPARE(QByteArray::fromBase64(tail["data"].toString().toLatin1()).mid(voice::Header),pcm.mid(point.samples*2));
        // Same size, different first sample. Never join this file to earlier text.
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.seek(voice::Header));
        QCOMPARE(file.write("x",1),1);
        file.close();
        AudioTranscription changed(cfg);
        QSignalSpy rejected(&changed,&AudioTranscription::Finished);
        changed.StartFile(file.fileName(),point);
        QVERIFY(!rejected.isEmpty() || rejected.wait(12000));
        QVERIFY(!rejected.first().first().toString().isEmpty());
        QCOMPARE(fixture.requests("session/prompt").size(),5);
        AudioTranscription invalid(cfg);
        QSignalSpy failed(&invalid,&AudioTranscription::Finished);
        QVERIFY(file.open(QIODevice::WriteOnly|QIODevice::Truncate));
        file.write("not a wave");
        file.close();
        invalid.StartFile(file.fileName());
        QCOMPARE(failed.size(),1);
        QVERIFY(!failed.first().first().toString().isEmpty());
        QCOMPARE(fixture.requests("session/prompt").size(),5);
    }

    void voiceAttachmentsAreBoundedAndSingleUse() {
        using namespace okuflow;
        const auto wav=voice::Wave(QByteArray(32000,'s'));
        const QJsonArray catalog{QJsonObject{{"id","astra"},{"isDefault",true},{"inputModalities",QJsonArray{"audio"}}},
                                 QJsonObject{{"id","silent"},{"inputModalities",QJsonArray{"image"}}}};
        QCOMPARE(voice::AudioModel(catalog,{},false),"astra");
        QVERIFY(voice::AudioModel(catalog,"silent",false).isEmpty());
        QVERIFY(voice::AudioModel(catalog,"astra",true).isEmpty());
        QVERIFY(voice::AudioModel(catalog,"missing",false).isEmpty());
        QVERIFY(voice::Valid(wav));
        QVERIFY(!voice::Valid(wav.left(wav.size()-2)));
        QVERIFY(!voice::Valid(QByteArray(voice::MaxBytes+1,'s')));
        QCOMPARE(voice::Seconds,90);
        for (int rate : {16000,44100,48000}) {
            const int bytes=rate*2*90;
            const auto full=voice::Wave(QByteArray(bytes,'s'),rate);
            QCOMPARE(full.size(),bytes+voice::Header);
            QVERIFY(voice::Valid(full));
            QVERIFY(voice::Wave(QByteArray(bytes+2,'s'),rate).isEmpty());
        }
        QTemporaryDir dir; AcpFixture fixture(dir);
        AssistiveRuntime runtime;
        AssistiveRuntimeConfig config; fixture.configure(config);
        runtime.SetConfig(config);
        const auto prepare=[&](QByteArray audio) {
            return runtime.PrepareChatTurn("Voice message",ChatBackendKind::Explain,
                ChatRequestOrigin::Followup,false,audio);
        };
        QVERIFY(!prepare("invalid"));
        QVERIFY(prepare(wav));
        QVERIFY(!prepare(wav));
        runtime.SubmitExplainFollowup("Voice message");
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.ChatSession().Busy(),5000);
        QVERIFY(prepare({}));
        runtime.SubmitExplainFollowup("next");
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.ChatSession().Busy(),5000);
        const auto prompts=fixture.requests("session/prompt");
        QCOMPARE(prompts.size(),2);
        const auto blocks=prompts.first()["prompt"].toArray();
        QCOMPARE(blocks.size(),2);
        QCOMPARE(blocks.last().toObject()["type"].toString(),"audio");
        QCOMPARE(blocks.last().toObject()["mimeType"].toString(),"audio/wav");
        QCOMPARE(blocks.last().toObject()["data"].toString().toLatin1(),wav.toBase64());
        QCOMPARE(prompts.last()["prompt"].toArray().size(),1);

        // Warm the session, then cancel in the same event-loop turn as a
        // combined prompt larger than 12 MiB. No protocol error or second reply.
        {
            QTemporaryDir queuedDir;
            AcpFixture endpoint(queuedDir);
            AcpClient client;
            const AcpConnection connection{endpoint.program(),endpoint.args("normal"),{},{}};
            int count=0;
            bool canceled=false;
            QString failure;
            const auto complete=[&](QString,QString error,bool stopped) {
                ++count; failure=error; canceled=stopped;
            };
            QVERIFY(client.Submit(connection,"warm up",{},{},complete));
            QTRY_COMPARE_WITH_TIMEOUT(count,1,5000);
            QVERIFY(failure.isEmpty());
            QVERIFY(client.Submit(connection,"image and audio",QByteArray(1024*1024,'i'),{},complete,
                                  voice::Wave(QByteArray(96000*90,'s'),48000)));
            client.Cancel();
            QCOMPARE(count,2);
            QVERIFY(canceled && failure.isEmpty() && !client.Busy());
        }
        QVERIFY(!QJsonDocument(runtime.ChatSession().Snapshot()).toJson().contains(wav.toBase64()));
        QImage image(128,96,QImage::Format_ARGB32); image.fill(Qt::red);
        runtime.SetModes(true);
        QVERIFY(prepare(wav));
        runtime.SubmitExplainFollowup("Read and listen",image.constBits(),image.width(),image.height(),true);
        runtime.SetModes(false);
        QVERIFY(!runtime.ChatSession().Busy());
        QVERIFY(runtime.TakeChatVoice().isEmpty());
        runtime.imagePreparationPool_->waitForDone();
        QCoreApplication::processEvents();
        QCOMPARE(fixture.requests("session/prompt").size(),2);
        QVERIFY(prepare(wav));
        runtime.SubmitExplainFollowup("Read and listen",image.constBits(),image.width(),image.height(),true);
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.ChatSession().Busy(),5000);
        const auto combined=fixture.requests("session/prompt").last()["prompt"].toArray();
        QCOMPARE(combined.size(),3);
        QCOMPARE(combined[1].toObject()["type"].toString(),"image");
        QCOMPARE(combined[2].toObject()["type"].toString(),"audio");
        fixture.configure(config,"text");
        runtime.SetConfig(config);
        QVERIFY(prepare(wav));
        runtime.SubmitExplainFollowup("Voice message");
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.ChatSession().Busy(),5000);
        QCOMPARE(fixture.requests("session/prompt").size(),3);
        QCOMPARE(runtime.ChatSession().Snapshot()["messages"].toArray().last().toObject()["errorCode"].toString(),"audio_unavailable");
    }
    void voiceCodexRequiresLiveModality() {
        for (const QString model : {QStringLiteral("silent"),QStringLiteral("astra"),QString()}) {
            const bool supported=model!="silent";
            CodexFixture fixture("audio-supported");
            const auto cfg=fixture.Config(); // ordinary fixture models the reviewed 0.178.0 wire format
            okuflow::CodexAppServerClient client;
            client.Configure(cfg.codexExecutablePath,model,"low",{},false,false,{});
            QSignalSpy done(&client,&okuflow::CodexAppServerClient::TurnFinished);
            client.RequestVisionTurn("Voice message",{},{},false,true,false,{},
                okuflow::voice::Wave(QByteArray(32000,'s')));
            QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,8000);
            QCOMPARE(done.first().at(3).toString(),supported ? QString() : QString("Audio input is unavailable."));
            if(supported) {
                QVERIFY(!done.first().at(2).toString().isEmpty());
                QSignalSpy loaded(&client,&okuflow::CodexAppServerClient::ConversationTranscriptLoaded);
                client.LoadConversation(done.first().at(0).toString());
                QTRY_COMPARE_WITH_TIMEOUT(loaded.size(),1,5000);
                const auto rows=loaded.first().at(1).toJsonArray();
                QCOMPARE(rows.size(),2);
                QCOMPARE(rows.first().toObject()["text"].toString(),"Voice message");
                QCOMPARE(rows.last().toObject()["text"].toString(),"heard");
            }
        }
    }
    void acpClaudeSetupRejectsUntrustedSourcesAndKeepsExistingFiles() {
        using namespace okuflow::claude;
        QVERIFY(IsReleaseUrl(QUrl("https://github.com/agentclientprotocol/claude-agent-acp")));
        QVERIFY(IsReleaseUrl(QUrl("https://release-assets.githubusercontent.com/x")));
        for (const auto* url:{"http://github.com/x","file:///C:/untrusted","https://github.com.example.org",
                              "https://me@github.com/download","https://github.com:1234"}) QVERIFY(!IsReleaseUrl(QUrl(url)));
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto cli=directory.filePath("claude.exe");
        const auto root=directory.filePath("adapters");
        const auto program=AdapterPath(root,cli);
        const auto folder=QFileInfo(program).absolutePath();
        QVERIFY(QFile::copy(AcpFixture(directory).program(),cli));
        QCOMPARE(CodeVersion(cli),QString(MinCodeVersion));
        QVERIFY(CodeVersion(AcpFixture(directory).program()).isEmpty());
        QVERIFY(AdapterPath(root,directory.filePath("other/claude.exe"))!=program);
        QVERIFY(!IsManaged(program));
        QVERIFY(IsManaged(AdapterPath(AdapterRoot(),cli)));
        Progress progress;
        progress.canceled=true;
        QVERIFY(Install(root,cli,progress,cli).isEmpty());
        QVERIFY(!QFileInfo::exists(root));
        progress.canceled=false;
        QVERIFY(Install(root,cli,progress,cli).isEmpty());
        QVERIFY(!QFileInfo::exists(folder));
        QVERIFY(QDir().mkpath(folder));
        QFile receipt(folder+"/claude.path");
        QVERIFY(receipt.open(QIODevice::WriteOnly|QIODevice::NewOnly));
        receipt.write(cli.toUtf8());
        receipt.close();
        QFile unknown(program);
        QVERIFY(unknown.open(QIODevice::WriteOnly|QIODevice::NewOnly));
        unknown.write("unverified");
        unknown.close();
        QVERIFY(!Verify(root,program).imageLock);
        QVERIFY(Install(root,cli,progress,cli).isEmpty());
        QVERIFY(unknown.open(QIODevice::ReadOnly));
        QCOMPARE(unknown.readAll(),QByteArray("unverified"));
    }
    void acpDiscoversChoicesWithoutAPromptOrTools() {
        for (const auto mode:{"picker","legacy","ok"}) {
            QTemporaryDir dir;
            AcpFixture fixture(dir);
            okuflow::AcpClient agent;
            QString error;
            QJsonArray models,levels;
            bool finished=false;
            agent.SetModelListHandler([&](QJsonArray names,QString model,QJsonArray efforts,QString level){
                models=names; levels=efforts;
                if (!names.isEmpty()) QCOMPARE(model,"base");
                if (!efforts.isEmpty()) QCOMPARE(level,"medium");
            });
            QVERIFY(agent.DiscoverModels(fixture.program(),fixture.args(mode),
                [&](QString,QString e,bool){error=e;finished=true;}));
            QTRY_VERIFY_WITH_TIMEOUT(finished,5000);
            QVERIFY2(error.isEmpty(),qPrintable(error));
            QCOMPARE(models.size(),QString(mode)=="ok"?0:2);
            QCOMPARE(levels.size(),QString(mode)=="picker"?2:0);
            QVERIFY(fixture.requests("session/prompt").isEmpty());
            QVERIFY(fixture.requests("session/set_config_option").isEmpty());
            const auto opened=fixture.requests("session/new");
            if (QString(mode)=="picker") {
                QCOMPARE(fixture.requests("session/options").size(),1);
                QVERIFY(opened.isEmpty());
                QCOMPARE(models.last().toObject()["id"].toString(),"full");
            } else {
                QCOMPARE(opened.size(),1);
                QVERIFY(opened.first()["mcpServers"].toArray().isEmpty());
            }
        }
    }
    void acpConfirmsModelAndEffortBeforeSending() {
        for (const auto mode:{"picker","legacy","picker-missing","picker-decline","picker-no-effort","picker-drift","picker-reset"}) {
            QTemporaryDir dir;
            AcpFixture fixture(dir);
            const bool legacy=QString(mode)=="legacy";
            const bool success=legacy || QString(mode)=="picker";
            const bool missing=QString(mode)=="picker-missing";
            okuflow::AcpClient agent;
            QString error,reply;
            bool finished=false;
            const okuflow::AcpConnection config{fixture.program(),fixture.args(mode),{},{},
                missing?"bypass":"full",legacy?"":"persistent"};
            QVERIFY(agent.Submit(config,"private draft",{},{},[&](QString text,QString e,bool) {
                reply=text;error=e;finished=true;
            }));
            QTRY_VERIFY_WITH_TIMEOUT(finished,5000);
            QCOMPARE(error.isEmpty(),success);
            QCOMPARE(fixture.requests("session/prompt").size(),success?1:0);
            QCOMPARE(fixture.requests("session/set_model").size(),legacy?1:0);
            const auto sent=fixture.requests("session/set_config_option");
            if (legacy || missing) QVERIFY(sent.isEmpty());
            else {
                QVERIFY(!sent.isEmpty());
                QCOMPARE(sent.first()["configId"].toString(),"engine");
                QCOMPARE(sent.first()["value"].toString(),"full");
                if (success) {
                    QCOMPARE(sent.size(),2);
                    QCOMPARE(sent.last()["configId"].toString(),"level");
                    QCOMPARE(sent.last()["value"].toString(),"persistent");
                }
            }
            if (success) QCOMPARE(reply,"Hello world");
        }
    }
    void acpReviewsOnePermissionOnlyForToolSessions() {
        QTemporaryDir dir; AcpFixture fixture(dir);
        for (const auto mode : {"review-yes","review-no","review-disabled","review-stop","review-shell","review-bad-kind","review-duplicate"}) {
            const QString name(mode);
            okuflow::AssistiveRuntime runtime;
            okuflow::AssistiveRuntimeConfig config;
            fixture.configure(config,name);
            config.lectureNotesEnabled=false;
            config.acpTools = true;
            runtime.SetConfig(config);
            runtime.SetAcpBridge(fixture.program(),"selector");
            QVERIFY(runtime.PrepareChatTurn("test",okuflow::ChatBackendKind::Explain,
                okuflow::ChatRequestOrigin::Followup,name=="review-disabled"));
            runtime.SubmitExplainFollowup("test");
            if (name!="review-disabled" && name!="review-shell" && name!="review-bad-kind" && name!="review-duplicate") {
                QTRY_VERIFY_WITH_TIMEOUT(!runtime.PendingAcpPermission().isEmpty(),5000);
                const auto request=runtime.PendingAcpPermission();
                QCOMPARE(request["kind"].toString(),QString("acp"));
                QVERIFY(request["expiresInMs"].toInteger()>0);
                const auto id=request["approvalId"].toString();
                QVERIFY(!runtime.ResolveAcpPermission("other",true));
                if (name=="review-stop") runtime.RevokeAcpTools();
                else QVERIFY(runtime.ResolveAcpPermission(id,name=="review-yes"));
                QVERIFY(!runtime.ResolveAcpPermission(id,true));
            }
            QTRY_VERIFY_WITH_TIMEOUT(!runtime.IsBusy() && !runtime.ChatSession().Busy(),5000);
            QVERIFY(runtime.PendingAcpPermission().isEmpty());
            if (name!="review-stop")
                QCOMPARE(runtime.ChatSession().Snapshot()["messages"].toArray().last().toObject()["text"].toString(),"Hello world");
        }
    }
    void acpAgentDiscoversRealBridgeToolsWithoutAnApp() {
        QTemporaryDir dir; AcpFixture fixture(dir);
        okuflow::AcpClient client;
        QString result, failure;
        const QString selector=QUuid::createUuid().toString(QUuid::Id128);
        QVERIFY(client.Submit({fixture.program(),fixture.args("bridge"),QStringLiteral(OKUFLOW_ACP_BRIDGE_FIXTURE),selector},
            "discovery",{}, {},[&](QString text,QString error,bool){result=text; failure=error;}));
        QTRY_VERIFY_WITH_TIMEOUT(!client.Busy(),10000);
        QVERIFY2(failure.isEmpty(),qPrintable(failure));
        QCOMPARE(result,QString("Hello world"));
    }
    void acpToolBridgeIsExplicitAndScopedToSend()
    {
        QTemporaryDir dir; QVERIFY(dir.isValid()); AcpFixture fixture(dir);
        okuflow::AssistiveRuntime runtime;
        okuflow::AssistiveRuntimeConfig config;
        fixture.configure(config,"permissions");
        config.lectureNotesEnabled=false;
        runtime.SetAcpBridge(fixture.program(),"selector");
        runtime.SetConfig(config);
        runtime.SetModes(true);
        QVERIFY(!runtime.WantsAnalysis());
        QVERIFY(!QFileInfo::exists(fixture.log));
        const auto send = [&] {
            QVERIFY(runtime.PrepareChatTurn("test",okuflow::ChatBackendKind::Explain));
            runtime.SubmitExplainFollowup("test");
            QTRY_VERIFY_WITH_TIMEOUT(!runtime.IsBusy() && !runtime.ChatSession().Busy(),5000);
            QCOMPARE(runtime.ChatSession().Snapshot()["messages"].toArray().last().toObject()["text"].toString(),"Hello world");
        };
        send();
        QCOMPARE(fixture.requests("session/new").size(),1);
        QVERIFY(fixture.requests("session/new").first()["mcpServers"].toArray().isEmpty());
        config.acpTools=true;
        runtime.SetConfig(config);
        send(); send();
        const auto sessions=fixture.requests("session/new");
        QCOMPARE(sessions.size(),2);
        const auto binding=sessions.last()["mcpServers"].toArray().first().toObject()["env"].toArray();
        QCOMPARE(binding.size(),1);
        QCOMPARE(binding.first().toObject()["name"].toString(),"OKUFLOW_ACP_SESSION");
        QCOMPARE(binding.first().toObject()["value"].toString().size(),32);
        const QJsonArray expected{QJsonObject{{"name","okuflow"},{"command",fixture.program()},
            {"args",QJsonArray{"--instance","selector"}},{"env",binding}}};
        QCOMPARE(sessions.last()["mcpServers"].toArray(),expected);
        const auto controlPrompt=QJsonDocument(fixture.requests("session/prompt").last()).toJson();
        QVERIFY(controlPrompt.contains("search the okuflow namespace"));
        QVERIFY(controlPrompt.contains("view.zoom.set") && controlPrompt.contains("tools.okuflow.view_zoom_set"));
        QVERIFY(controlPrompt.contains("display.reading_colors.set") && controlPrompt.contains("intent grayscale"));
        QVERIFY(RunAcpFrame(runtime,fixture,true));
        QVERIFY(fixture.requests("session/new").last()["mcpServers"].toArray().isEmpty());
        runtime.SetAcpBridge({},{});
        QVERIFY(runtime.PrepareChatTurn("after revoke",okuflow::ChatBackendKind::Explain));
        runtime.SubmitExplainFollowup("after revoke");
        QVERIFY(!runtime.IsBusy());
        QCOMPARE(fixture.requests("session/prompt").size(),4);
    }
    void acpRejectsProtocolAndImageFailures_data() {
        QTest::addColumn<QString>("mode");
        for (auto mode : {"version","text","oversize","broken","exit","cancel"})
            QTest::newRow(mode) << QString::fromLatin1(mode);
    }
    void acpRejectsProtocolAndImageFailures() {
        QFETCH(QString,mode);
        QTemporaryDir dir; AcpFixture fixture(dir);
        okuflow::AcpClient client;
        int count=0; QString answer, failure; bool canceled=false;
        QVERIFY(client.Submit({fixture.program(),fixture.args(mode),{},{}},"test","jpeg",{},
            [&](QString text,QString error,bool stopped){++count;answer=text;failure=error;canceled=stopped;}));
        QTRY_COMPARE_WITH_TIMEOUT(count,1,5000);
        QVERIFY(!client.Busy()); QVERIFY(answer.isEmpty());
        QCOMPARE(canceled,mode=="cancel"); QVERIFY(canceled || !failure.isEmpty());
        if(mode=="version" || mode=="text") QVERIFY(fixture.requests("session/prompt").isEmpty());
    }
    void acpRejectsLegacyEndpointAndDoesNotRunOnStartup() {
        QTemporaryDir dir; AcpFixture fixture(dir);
        okuflow::AssistiveRuntime runtime; okuflow::AssistiveRuntimeConfig config;
        fixture.configure(config); config.aiProvider=okuflow::ParseAssistantProvider(u"openai-compatible");runtime.SetConfig(config);
        QVERIFY(!runtime.VlmConfigured());
        QVERIFY(!runtime.SubmitScopedScene("image",[]{return true;},[](bool){}));
        QVERIFY(!QFileInfo::exists(fixture.log));
    }
    void scopedCodexGuardIsCheckedAfterInitialization()
    {
        CodexFixture fixture("vision-lifecycle-hold-start");
        okuflow::AssistiveRuntime runtime;runtime.SetConfig(fixture.ScopedConfig());
        const auto before=runtime.ChatSession().Snapshot();
        bool allowed=true,done=false,success=true;
        QVERIFY(runtime.SubmitScopedScene("fixture-jpeg",[&]{return allowed;},[&](bool ok){done=true;success=ok;}));
        QSignalSpy state(runtime.scopedSceneCodex_.get(),&okuflow::CodexAppServerClient::ServerStateChanged);
        auto held=[&]{for(const auto& row:state)if(row.at(1).toString()=="held opening")return true;return false;};
        QTRY_VERIFY_WITH_TIMEOUT(held(),5000);
        allowed=false;
        runtime.scopedSceneCodex_->RefreshAccount();
        QTRY_VERIFY_WITH_TIMEOUT(done,5000);QVERIFY(!success);
        QCOMPARE(runtime.ChatSession().Snapshot(),before);QVERIFY(runtime.notesFilePath().isEmpty());
    }

    void scopedCodexUsesTemporaryRestrictedThreadDespiteOrdinaryOptins()
    {
        CodexFixture fixture("explain-threads");
        okuflow::AssistiveRuntime runtime;runtime.SetConfig(fixture.ScopedConfig());
        const auto before=runtime.ChatSession().Snapshot();
        QSignalSpy overlay(&runtime,&okuflow::AssistiveRuntime::OverlayUpdated);
        QSignalSpy turns(&runtime,&okuflow::AssistiveRuntime::AssistantTurnFinished);
        bool done=false,success=false;
        QVERIFY(runtime.SubmitScopedScene("fixture-jpeg",[]{return true;},[&](bool ok){done=true;success=ok;}));
        QTRY_VERIFY_WITH_TIMEOUT(done,5000);QVERIFY(success);QCOMPARE(overlay.size(),1);
        QCOMPARE(overlay.last().at(1).toString(),QString("tmp_1 explain first"));
        QCOMPARE(turns.size(),0);QCOMPARE(runtime.ChatSession().Snapshot(),before);QVERIFY(runtime.ExplainConversationId().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(),5000);
        QFile notes(runtime.notesFilePath());QVERIFY(notes.open(QIODevice::ReadOnly));QCOMPARE(notes.readAll().count("<div class=\"note-body\">"),1);
        QFile proof(fixture.directory.path()+"/launch.json");QVERIFY(proof.open(QIODevice::ReadOnly));const auto args=proof.readAll();
        QVERIFY(args.contains("mcp_servers={}"));QVERIFY(args.contains("shell_tool"));QVERIFY(!args.contains("fixture-secret"));
    }

    void scopedCodexPreflightFailsClosed_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::newRow("version")<<QByteArray("bad-version");QTest::newRow("features")<<QByteArray("bad-features");QTest::newRow("inventory")<<QByteArray("bad-mcp");
    }
    void scopedCodexPreflightFailsClosed() {
        QFETCH(QByteArray,mode);CodexFixture fixture("explain-threads");
        okuflow::AssistiveRuntime runtime;runtime.SetConfig(fixture.ScopedConfig(mode));
        bool done=false,success=true;QSignalSpy overlay(&runtime,&okuflow::AssistiveRuntime::OverlayUpdated);
        const auto before=runtime.ChatSession().Snapshot();
        QVERIFY(runtime.SubmitScopedScene("jpeg",[]{return true;},[&](bool ok){done=true;success=ok;}));
        QTRY_VERIFY_WITH_TIMEOUT(done,5000);QVERIFY(!success);QCOMPARE(overlay.size(),0);
        QVERIFY(!QFileInfo::exists(fixture.directory.path()+"/launch.json"));
        QCOMPARE(runtime.ChatSession().Snapshot(),before);QVERIFY(runtime.notesFilePath().isEmpty());
    }
    void codingPreflightFailsClosed_data() { scopedCodexPreflightFailsClosed_data(); }
    void codingPreflightFailsClosed() {
        QFETCH(QByteArray,mode);
        CodexFixture fixture("permission-mask");
        const auto config=fixture.ScopedConfig(mode);
        qputenv("OKUFLOW_FAKE_SCENE_EXPECT_RESTRICTED","0");
        okuflow::CodexAppServerClient client;
        client.Configure(config.codexExecutablePath,{},{},{},false,true,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        client.RequestVisionTurn("Coding request",{},{},true);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);
        QVERIFY(!finished.first()[3].toString().isEmpty());
        QVERIFY(!QFileInfo::exists(fixture.directory.path()+"/launch.json"));
    }
    void ordinaryCodexLaunchUsesConstrainedProfile() {
        CodexFixture fixture("explain-threads");auto cfg=fixture.ScopedConfig();
        qputenv("OKUFLOW_FAKE_SCENE_EXPECT_RESTRICTED","0");
        okuflow::CodexAppServerClient client;
        client.Configure(cfg.codexExecutablePath,cfg.codexModel,cfg.codexReasoningEffort,{},false,false,{});
        QTemporaryFile image;QVERIFY(image.open());image.setAutoRemove(false);const auto path=image.fileName();image.close();
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        client.RequestVisionTurn("Describe",path,{},false);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);QVERIFY(finished.first().at(3).toString().isEmpty());
        QFile proof(fixture.directory.path()+"/launch.json");QVERIFY(proof.open(QIODevice::ReadOnly));
        const auto args=QJsonDocument::fromJson(proof.readAll()).array();
        QVERIFY(args.contains("shell_tool"));QVERIFY(args.contains("view_image"));
        QVERIFY(args.contains("sandbox_mode=\"read-only\""));
        QVERIFY(args.contains("mcp_servers={}"));
    }

    void sharedExplainAcpFollowupReadAndNotesOwnership()
    {
        QTemporaryDir directory; QVERIFY(directory.isValid()); AcpFixture endpoint(directory);
        okuflow::AssistiveRuntime runtime; okuflow::AssistiveRuntimeConfig config;
        endpoint.configure(config);
        runtime.SetConfig(config);
        QVERIFY(RunAcpFrame(runtime,endpoint,false));
        const auto beforeRead=runtime.ChatSession().Snapshot();
        QCOMPARE(beforeRead["messages"].toArray().size(),2);
        const auto previewBytes=QByteArray::fromBase64(beforeRead["messages"].toArray()[0].toObject()["imagePreviewJpeg"].toString().toLatin1());
        const auto preview=QImage::fromData(previewBytes,"JPG");
        QVERIFY(!preview.isNull());QVERIFY(preview.width()<=320 && preview.height()<=320);
        QCOMPARE(preview.width()*3,preview.height()*4);
        QVERIFY(RunAcpFrame(runtime,endpoint,true));
        QCOMPARE(runtime.ChatSession().Snapshot(),beforeRead);
        QVERIFY(runtime.PrepareChatTurn("Why is it dark?",okuflow::ChatBackendKind::Explain));
        runtime.SubmitExplainFollowup("Why is it dark?");
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.IsBusy() && !runtime.ChatSession().Busy(),5000);
        const auto turns = endpoint.requests("session/prompt");
        QCOMPARE(turns.size(),3);
        QCOMPARE(endpoint.requests("session/new").size(),2);
        QCOMPARE(turns.first()["prompt"].toArray().last().toObject()["mimeType"].toString(),"image/jpeg");
        QCOMPARE(turns.last()["prompt"].toArray().size(),1);
        const auto rows=runtime.ChatSession().Snapshot()["messages"].toArray(); QCOMPARE(rows.size(),4);
        QVERIFY(!rows[2].toObject().contains("imagePreviewJpeg"));
        QCOMPARE(rows[2].toObject()["text"].toString(),"Why is it dark?"); QCOMPARE(rows[3].toObject()["text"].toString(),"Hello world");
        QSignalSpy overlay(&runtime,&okuflow::AssistiveRuntime::OverlayUpdated);
        runtime.RefreshOverlay(); QVERIFY(!overlay.isEmpty());
        QVERIFY(!overlay.last()[1].toString().contains("Hello world"));
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(),5000);
        QFile notes(runtime.notesFilePath()); QVERIFY(notes.open(QIODevice::ReadOnly)); const auto html=notes.readAll();
        QCOMPARE(html.count("<div class=\"note-body\">"),3);
        QVERIFY(html.contains("Hello world"));
        notes.close(); runtime.FinalizeNotesFile();
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(),5000);
    }
    void controlFramePreviewIsBoundedAndRejectsRetiredTickets()
    {
        okuflow::AssistiveRuntime runtime;
        QImage frame(800,600,QImage::Format_RGB32);frame.fill(Qt::green);
        QByteArray jpeg;QBuffer buffer(&jpeg);QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(frame.save(&buffer,"JPG"));
        QVERIFY(runtime.PrepareChatTurn("Describe",okuflow::ChatBackendKind::Agent));
        QVERIFY(runtime.BeginControlAnswer("Describe",{}));
        int continuations=0;
        runtime.PrepareControlImagePreview(jpeg,[&] {++continuations;});
        QTRY_COMPARE(continuations,1);
        const auto user=runtime.ChatSession().Snapshot()["messages"].toArray()[0].toObject();
        const auto bytes=QByteArray::fromBase64(user["imagePreviewJpeg"].toString().toLatin1());
        QVERIFY(bytes.size()<=64*1024);
        const auto preview=QImage::fromData(bytes,"JPG");QVERIFY(!preview.isNull());
        QCOMPARE(preview.size(),QSize(320,240));
        QVERIFY(!QJsonDocument(runtime.ChatSession().TextContext()).toJson().contains("imagePreviewJpeg"));
        runtime.CompleteControlAnswer({}, {},"Done",{},false);
        QVERIFY(runtime.PrepareChatTurn("Old turn",okuflow::ChatBackendKind::Agent));
        QVERIFY(runtime.BeginControlAnswer("Old turn",{}));
        runtime.PrepareControlImagePreview(jpeg,[&] {++continuations;});
        // Retire the ticket before delivering the queued result. It cannot
        // update or start a different turn even if its worker already finished.
        runtime.imagePreparationPool_->waitForDone();
        runtime.CompleteControlAnswer({}, {},{},"canceled",true);
        runtime.ResetVisibleChat();
        QVERIFY(runtime.PrepareChatTurn("New turn",okuflow::ChatBackendKind::Agent));
        QVERIFY(runtime.BeginControlAnswer("New turn",{}));
        QCoreApplication::processEvents();
        QCOMPARE(continuations,1);
        QVERIFY(!runtime.ChatSession().Snapshot()["messages"].toArray()[0].toObject().contains("imagePreviewJpeg"));
        runtime.PrepareControlImagePreview("invalid JPEG",[&] {++continuations;});
        QTRY_COMPARE(continuations,2);
        QVERIFY(!runtime.ChatSession().Snapshot()["messages"].toArray()[0].toObject().contains("imagePreviewJpeg"));
        runtime.CompleteControlAnswer({}, {},"Done",{},false);
    }
    void sharedChatControlStreamingHasOneAuthoritativeAnswer()
    {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        okuflow::AssistiveRuntime runtime; auto config=okuflow::AssistiveRuntimeConfig{};
        config.aiProvider=okuflow::ParseAssistantProvider(u"openai"); config.notesDirectory=directory.path(); runtime.SetConfig(config);
        QVERIFY(runtime.PrepareChatTurn("Increase contrast",okuflow::ChatBackendKind::Agent));
        QVERIFY(runtime.BeginControlAnswer("Increase contrast",{}));
        runtime.ControlAnswerStarted("private-agent-id","turn-1"); runtime.ControlAnswerDelta("private-agent-id","turn-1","partial");
        runtime.CompleteControlAnswer("private-agent-id","turn-1","Contrast increased",{},false);
        runtime.CompleteControlAnswer("private-agent-id","turn-1","duplicate",{},false);
        const auto rows=runtime.ChatSession().Snapshot()["messages"].toArray(); QCOMPARE(rows.size(),2);
        QCOMPARE(rows[1].toObject()["text"].toString(),"Contrast increased");
        QVERIFY(!QJsonDocument(runtime.ChatSession().TextContext()).toJson().contains("private-agent-id"));
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(),5000);
        QFile notes(runtime.notesFilePath()); QVERIFY(notes.open(QIODevice::ReadOnly)); const auto html=notes.readAll();
        QCOMPARE(html.count("<div class=\"note-body\">"),1);
        QVERIFY(html.contains("Contrast increased"));
        QVERIFY(!html.contains("duplicate"));
    }
    void sharedChatResetRejectsHeldAcpAnswer()
    {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        AcpFixture endpoint(directory);
        okuflow::AssistiveRuntime runtime; okuflow::AssistiveRuntimeConfig config;
        endpoint.configure(config,"hold");runtime.SetConfig(config);
        QVERIFY(runtime.PrepareChatTurn("old question",okuflow::ChatBackendKind::Explain)); runtime.SubmitExplainFollowup("old question");
        QTRY_COMPARE_WITH_TIMEOUT(endpoint.requests("session/prompt").size(),1,5000);
        // The child can log the prompt before Qt reports pipe completion.
        // This case checks the cancellation notice for a delivered prompt.
        // Queued media is covered separately and must be discarded immediately.
        QPointer<QProcess> agent=runtime.acpClient_->findChild<QProcess*>();
        QTRY_VERIFY_WITH_TIMEOUT(agent && agent->state()==QProcess::Running && agent->bytesToWrite()==0,5000);
        runtime.ResetVisibleChat();
        QTRY_COMPARE_WITH_TIMEOUT(endpoint.requests("session/cancel").size(),1,5000);
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.IsBusy(),5000);
        QVERIFY(runtime.ChatSession().Snapshot()["messages"].toArray().isEmpty()); QVERIFY(runtime.ChatSession().TextContext().isEmpty());
    }
    void settingsRetirePreparedCaptureAndPermitNextAdmission()
    {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        AcpFixture endpoint(directory); okuflow::AssistiveRuntime runtime; okuflow::AssistiveRuntimeConfig config;
        endpoint.configure(config,"hold");runtime.SetConfig(config);
        QVERIFY(runtime.PrepareChatTurn("Explain",okuflow::ChatBackendKind::Explain,okuflow::ChatRequestOrigin::ExplainButton));
        endpoint.configure(config);config.lectureNotesEnabled=false;runtime.SetConfig(config);
        QVERIFY(!runtime.HasChatTurn()); QVERIFY(!runtime.ChatSession().Busy());
        QVERIFY(runtime.PrepareChatTurn("new question",okuflow::ChatBackendKind::Explain));
        runtime.SubmitExplainFollowup("new question");
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.IsBusy()&&!runtime.ChatSession().Busy(),5000);
        QCOMPARE(endpoint.requests("session/prompt").size(),1);
        const auto sent=endpoint.requests("session/prompt").first()["prompt"].toArray().first().toObject()["text"].toString();
        QVERIFY(sent.startsWith("You are the assistant inside OkuFlow"));
        QVERIFY(sent.contains("no OkuFlow control tools"));
        QVERIFY(sent.contains("\n\nnew question"));
        QVERIFY(!sent.contains("\n\nExplain"));
    }
    void logicalHistoryRestoreNeverReplaysProviderNotesOrAttachment()
    {
        QTemporaryDir directory;QVERIFY(directory.isValid()); AcpFixture endpoint(directory);
        okuflow::AssistiveRuntime runtime;okuflow::AssistiveRuntimeConfig config;
        endpoint.configure(config);runtime.SetConfig(config);
        QVERIFY(RunAcpFrame(runtime,endpoint,false));
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(),5000);
        QFile before(runtime.notesFilePath());QVERIFY(before.open(QIODevice::ReadOnly));const auto oldBytes=before.readAll();before.close();
        auto rows=runtime.ChatSession().Snapshot()["messages"].toArray();runtime.ChatSession().SetAttachCurrentView(true);
        QSignalSpy writes(&runtime,&okuflow::AssistiveRuntime::NotesWriteFinished);
        runtime.ResetVisibleChat();runtime.ChatSession().RestoreLogical(QString(32,'b'),rows,"saved draft");
        QCoreApplication::processEvents();QVERIFY(!runtime.HasPendingNotesWrites());QCOMPARE(writes.size(),0);
        QFile after(runtime.notesFilePath());QVERIFY(after.open(QIODevice::ReadOnly));QCOMPARE(after.readAll(),oldBytes);
        QCOMPARE(endpoint.requests("session/prompt").size(),1);QVERIFY(!runtime.ChatSession().AttachCurrentView());
        QVERIFY(runtime.ChatSession().BackendThread(okuflow::ChatBackendKind::Agent).isEmpty());
        QVERIFY(runtime.ChatSession().BackendThread(okuflow::ChatBackendKind::Explain).isEmpty());
        after.close(); runtime.FinalizeNotesFile();
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(),5000);
    }
    void nonCodingChildIsConfinedBeforeAnyTurnNotification()
    {
        CodexFixture fixture("vision-happy");QVERIFY(fixture.directory.isValid());
        const auto path=fixture.directory.filePath("launches.jsonl");
        const auto old=qgetenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG");
        const auto cleanup=qScopeGuard([&] {if(old.isNull())qunsetenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG");else qputenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG",old);});
        qputenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG",path.toLocal8Bit());
        okuflow::CodexAppServerClient client;
        client.Configure(QCoreApplication::applicationDirPath()+"/fake_codex_app_server.exe",{},{},{},false,false,{});
        QSignalSpy notices(&client,&okuflow::CodexAppServerClient::ProviderAdvisory);
        QSignalSpy states(&client,&okuflow::CodexAppServerClient::ServerStateChanged);
        QSignalSpy models(&client,&okuflow::CodexAppServerClient::ModelCatalogChanged);
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        client.RequestVisionTurn("Describe",{}, {},false);
        QTRY_COMPARE(finished.size(),1);
        QCOMPARE(models.count(),1);
        QCOMPARE(models.first().at(1).toString(),QString("gpt-6-luna"));
        QCOMPARE(notices.count(),2);
        for (const auto& state:states) {
            QVERIFY(!state.at(1).toString().contains("Under-development"));
            QVERIFY(!state.at(1).toString().contains("skills context"));
        }
        QFile log(path);QVERIFY(log.open(QIODevice::ReadOnly));
        const auto args=QJsonDocument::fromJson(log.readLine()).array();
        const auto has=[&](const char* value) {return args.contains(QString::fromLatin1(value));};
        for(const auto* capability:{"shell_tool","code_mode","view_image","apps","plugins","computer_use","hooks"})QVERIFY2(has(capability),capability);
        QVERIFY(has("sandbox_mode=\"read-only\""));QVERIFY(has("web_search=\"disabled\""));
        QVERIFY(has("mcp_servers={}"));
    }
    void codingToVisionAndInternetChangesReplaceTheChildProfile()
    {
        CodexFixture fixture("vision-happy");QVERIFY(fixture.directory.isValid());
        const auto path=fixture.directory.filePath("launches.jsonl");
        const auto old=qgetenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG");
        const auto cleanup=qScopeGuard([&] {if(old.isNull())qunsetenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG");else qputenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG",old);});
        qputenv("OKUFLOW_FAKE_CODEX_LAUNCH_LOG",path.toLocal8Bit());
        const auto executable=QCoreApplication::applicationDirPath()+"/fake_codex_app_server.exe";
        okuflow::CodexAppServerClient client;
        client.Configure(executable,{},{},{},true,true,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        client.RequestVisionTurn("Coding question",{},{},true);QTRY_COMPARE(finished.size(),1);
        client.RequestVisionTurn("Read",{},{},false);QTRY_COMPARE(finished.size(),2);
        client.Configure(executable,{},{},{},true,false,{});
        client.RequestVisionTurn("Internet question",{},{},true);QTRY_COMPARE(finished.size(),3);
        client.Configure(executable,{},{},{},false,false,{});
        client.RequestVisionTurn("Offline question",{},{},true);QTRY_COMPARE(finished.size(),4);
        QFile log(path);QVERIFY(log.open(QIODevice::ReadOnly));QList<QJsonArray> launches;
        while(!log.atEnd())launches.append(QJsonDocument::fromJson(log.readLine()).array());
        QCOMPARE(launches.size(),4);
        QVERIFY(!launches[0].contains("shell_tool"));
        QVERIFY(launches[0].contains("sandbox_mode=\"workspace-write\""));
        QVERIFY(launches[0].contains("sandbox_workspace_write.network_access=true"));
        for(const auto& launch:launches) {
            QVERIFY(launch.contains("apps")); QVERIFY(launch.contains("plugins"));
            QVERIFY(launch.contains("mcp_servers.fixture-private={enabled=false,command=\"codex.exe\"}"));
        }
        for(int index=1;index<launches.size();++index)QVERIFY(launches[index].contains("shell_tool"));
        QVERIFY(launches[1].contains("web_search=\"disabled\""));
        QVERIFY(launches[2].contains("web_search=\"live\""));
        QVERIFY(launches[3].contains("web_search=\"disabled\""));
    }
    void explainTextFollowupRetainsThreadWithoutCodingPermissions()
    {
        CodexFixture fixture("explain-threads"); QVERIFY(fixture.directory.isValid());
        okuflow::AssistiveRuntime runtime; runtime.SetConfig(fixture.Config());
        const auto first=RunCameraTurn(runtime,false); QVERIFY(!first.isEmpty()); const auto thread=runtime.ExplainConversationId();
        QVERIFY(runtime.PrepareChatTurn("Text-only follow-up",okuflow::ChatBackendKind::Explain));
        QSignalSpy finished(&runtime,&okuflow::AssistiveRuntime::AssistantTurnFinished);
        runtime.SubmitExplainFollowup("Text-only follow-up");
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000); QCOMPARE(finished.first()[3].toString(),QString());
        QCOMPARE(finished.first()[0].toString(),thread); QVERIFY(!finished.first()[5].toBool());
        QCOMPARE(runtime.ChatSession().Snapshot()["messages"].toArray().size(),4);
    }
    void savedAssistantForcesReadOnlyWhenGlobalCodingIsOn()
    {
        CodexFixture fixture("explain-threads"); QVERIFY(fixture.directory.isValid());
        auto config=fixture.Config(); config.codexInternetEnabled=false;
        okuflow::AssistiveRuntime runtime; runtime.SetConfig(config);
        QImage frame(128,96,QImage::Format_ARGB32); frame.fill(Qt::white);
        QVERIFY(runtime.PrepareChatTurn("Existing assistant",okuflow::ChatBackendKind::Assistant));
        QSignalSpy created(&runtime,&okuflow::AssistiveRuntime::AssistantConversationCreated);
        QSignalSpy finished(&runtime,&okuflow::AssistiveRuntime::AssistantTurnFinished);
        runtime.SubmitAssistantPrompt("Existing assistant",{},frame.constBits(),frame.width(),frame.height(),true,false);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000); QCOMPARE(finished.first()[3].toString(),QString());
        QCOMPARE(created.size(),1); QCOMPARE(created.first()[0].toJsonObject()["kind"].toString(),"assistant");
    }
    void explainExplicitlyResetsCodingNewAndStillUsesRestrictedBackend()
    {
        CodexFixture fixture("explain-threads"); QVERIFY(fixture.directory.isValid());
        auto config=fixture.Config(); okuflow::AssistiveRuntime runtime; runtime.SetConfig(config);
        runtime.ResetVisibleChat(okuflow::VisibleChatSession::NewConversationKind(true,false,config.codexCodingEnabled));
        QCOMPARE(runtime.ChatSession().Snapshot()["kind"].toString(),"coding");
        const auto turn=RunCameraTurn(runtime,false); QVERIFY(!turn.isEmpty());
        QCOMPARE(turn[3].toString(),QString()); QVERIFY(!turn[5].toBool());
        QCOMPARE(runtime.ChatSession().Snapshot()["kind"].toString(),"explain");
        QCOMPARE(runtime.ChatSession().Snapshot()["messages"].toArray().size(),2);
        runtime.ResetVisibleChat(okuflow::VisibleChatSession::NewConversationKind(true,true,true));
        QCOMPARE(runtime.ChatSession().Snapshot()["kind"].toString(),"explain");
        QVERIFY(runtime.PrepareChatTurn("Control request",okuflow::ChatBackendKind::Agent));
        QCOMPARE(runtime.ChatSession().Snapshot()["kind"].toString(),"explain");
        runtime.FailPreparedChat("fixture canceled");
    }
    void ordinaryPermissionChangeRetiresOpeningTurnWithoutWidening()
    {
        CodexFixture fixture("permission-mask"); QVERIFY(fixture.directory.isValid());
        const auto config=fixture.Config(); okuflow::CodexAppServerClient client;
        client.Configure(config.codexExecutablePath,{},{},{},false,false,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        QSignalSpy created(&client,&okuflow::CodexAppServerClient::ConversationCreated);
        client.RequestVisionTurn("Text-only follow-up",{}, {},true,false,true);
        // No event dispatch has occurred: the admitted request is still opening.
        client.Configure(config.codexExecutablePath,{},{},{},false,true,fixture.directory.path());
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);
        QVERIFY(finished.first()[4].toBool());QCOMPARE(created.size(),0);
        client.RequestVisionTurn("Explicit new coding request",{},{},true,false,true);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),2,5000);
        QCOMPARE(finished[1][3].toString(),QString());
        QCOMPARE(created.size(),1);QCOMPARE(created.first()[0].toJsonObject()["kind"].toString(),"coding");
    }
    void codingRejectsUnverifiedIntegrations_data()
    {
        QTest::addColumn<QByteArray>("mode");
        for (const auto* mode : {"active","unknown","tools","resources","templates","partial",
                                 "malformed","rpc-error","resume-active","notification","elicitation"})
            QTest::newRow(mode) << QByteArray(mode);
    }
    void codingRejectsUnverifiedIntegrations()
    {
        QFETCH(QByteArray,mode);
        CodexFixture fixture("permission-mask");
        qputenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE",mode);
        okuflow::CodexAppServerClient client;
        client.Configure(fixture.Config().codexExecutablePath,{},{},{},false,true,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        QSignalSpy created(&client,&okuflow::CodexAppServerClient::ConversationCreated);
        QString thread;
        if (mode=="resume-active") {
            client.RequestVisionTurn("First",{},{},true);
            QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);
            QVERIFY(finished.takeFirst()[3].toString().isEmpty());
            QCOMPARE(created.size(),1);
            thread=created.takeFirst()[0].toJsonObject()["id"].toString();
        }
        bool authorized=false;
        client.RequestVisionTurn("Held",{},thread,true,false,true,[&]{authorized=true;return true;});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);
        QVERIFY(finished[0][3].toString().contains("integrations"));
        QVERIFY(!finished[0][3].toString().contains("fixture-private"));
        QVERIFY(!client.IsReady());
        QCOMPARE(created.size(),0); QVERIFY(!authorized);
    }
    void codingChecksWorkspaceWithNoIntegrations()
    {
        CodexFixture fixture("permission-mask");
        qputenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE","empty");
        okuflow::CodexAppServerClient client;
        client.Configure(fixture.Config().codexExecutablePath,{},{},{},false,true,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        client.RequestVisionTurn("Empty inventory",{},{},true);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);
        QCOMPARE(finished.first()[3].toString(),QString());
    }
    void canceledCodingCheckRetiresChild()
    {
        CodexFixture fixture("permission-mask");
        qputenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE","hold-status");
        okuflow::CodexAppServerClient client;
        client.Configure(fixture.Config().codexExecutablePath,{},{},{},false,true,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        QSignalSpy created(&client,&okuflow::CodexAppServerClient::ConversationCreated);
        client.RequestVisionTurn("Held",{},{},true);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(fixture.directory.filePath("status-requested")),5000);
        client.InterruptTurn();
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000);
        QVERIFY(finished.first()[4].toBool());
        QCOMPARE(created.size(),0);
        QVERIFY(!client.IsReady());
        qputenv("OKUFLOW_FAKE_SCENE_PROFILE_MODE","empty");
        client.RequestVisionTurn("Fresh session",{},{},true);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),2,5000);
        QCOMPARE(finished.last()[3].toString(),QString());
        QCOMPARE(created.size(),1);
    }
    void codingAndAssistantMasksStartDistinctConversationKinds()
    {
        CodexFixture fixture("permission-mask"); QVERIFY(fixture.directory.isValid());
        const auto config=fixture.Config(); okuflow::CodexAppServerClient client;
        client.Configure(config.codexExecutablePath,{},{},{},false,true,fixture.directory.path());
        QSignalSpy finished(&client,&okuflow::CodexAppServerClient::TurnFinished);
        QSignalSpy created(&client,&okuflow::CodexAppServerClient::ConversationCreated);
        client.RequestVisionTurn("Coding turn",{}, {},true,false,true);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),1,5000); QCOMPARE(finished.first()[3].toString(),QString());
        QCOMPARE(created.size(),1); QCOMPARE(created.first()[0].toJsonObject()["kind"].toString(),"coding");
        const auto codingId=created.first()[0].toJsonObject()["id"].toString();
        client.Configure(config.codexExecutablePath,{},{},{},false,false,fixture.directory.path());
        client.RequestVisionTurn("New assistant turn",{}, {},true,false,true);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(),2,5000); QCOMPARE(finished.last()[3].toString(),QString());
        QCOMPARE(created.size(),2); QCOMPARE(created.last()[0].toJsonObject()["kind"].toString(),"assistant");
        QVERIFY(created.last()[0].toJsonObject()["id"].toString()!=codingId);
    }

    void periodicDisableKeepsExplicitUserPreparation()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        okuflow::AssistiveRuntime runtime;
        runtime.config_.notesDirectory = directory.path();
        runtime.vlmEnabled_ = true;
        runtime.vlmForcedVisible_ = true;
        runtime.vlmText_ = QStringLiteral("retained user answer");
        Begin(runtime, QStringLiteral("explicit user request"));
        const auto generation = runtime.vlmPreparationGeneration_;
        const auto image = runtime.pendingAssistantNoteImagePath_;
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        runtime.SetPeriodicAnalysisEnabled(false);
        QVERIFY(!runtime.WantsAnalysis());
        QVERIFY(runtime.vlmPreparationPending_);
        QCOMPARE(runtime.vlmPreparationGeneration_, generation);
        QCOMPARE(runtime.pendingAssistantNoteImagePath_, image);
        QVERIFY(runtime.noteImages_.contains(image));
        QCOMPARE(runtime.vlmText_, QStringLiteral("retained user answer"));
        QVERIFY(runtime.vlmForcedVisible_);
        QCOMPARE(finished.count(), 0);
        runtime.StopAssistant();
        QCOMPARE(finished.count(), 1);
    }

    void controlAnswerHasOneOwnerAndOneTerminal()
    {
        okuflow::AssistiveRuntime runtime;
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        int stops = 0;
        QVERIFY(runtime.BeginControlAnswer(QStringLiteral("zoom in"), [&] {
            ++stops;
            runtime.CompleteControlAnswer("agent-thread", "agent-turn", {}, "canceled", true);
        }));
        QVERIFY(runtime.IsBusy());
        QVERIFY(!runtime.BeginControlAnswer(QStringLiteral("replacement"), {}));
        runtime.SetPeriodicAnalysisEnabled(false);
        QVERIFY(runtime.IsBusy());
        QCOMPARE(stops, 0);
        runtime.ControlAnswerDelta("agent-thread", "agent-turn", "working");
        QCOMPARE(runtime.vlmText_, "working");
        runtime.StopAssistant();
        QCOMPARE(stops, 1);
        QCOMPARE(finished.size(), 1);
        QVERIFY(!runtime.IsBusy());
        runtime.CompleteControlAnswer("agent-thread", "agent-turn", "late", {}, false);
        runtime.ControlAnswerDelta("agent-thread", "agent-turn", "late");
        QCOMPARE(finished.size(), 1);
        QVERIFY(runtime.vlmText_.isEmpty());
    }
    void periodicDisableCancelsOnlyPeriodicPreparation()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        okuflow::AssistiveRuntime runtime;
        runtime.config_.notesDirectory = directory.path();
        runtime.vlmEnabled_ = true;
        runtime.visionRequestPeriodic_ = true;
        runtime.vlmPreparationPending_ = true;
        QImage frame(8, 8, QImage::Format_ARGB32);
        frame.fill(Qt::white);
        const auto image = runtime.SaveAnalyzedImageForNotes(frame);
        runtime.pendingVlmNoteImagePath_ = image;
        const auto generation = runtime.vlmPreparationGeneration_;
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        runtime.SetPeriodicAnalysisEnabled(false);
        QVERIFY(!runtime.vlmPreparationPending_);
        QCOMPARE(runtime.vlmPreparationGeneration_, generation + 1);
        QVERIFY(!runtime.noteImages_.contains(image));
        QCOMPARE(finished.count(), 0); // No fabricated persistent user completion.
    }
    void staleHistory_data()
    {
        QTest::addColumn<bool>("newTurn");
        QTest::addColumn<bool>("failHistory");
        QTest::newRow("A-after-B") << false << false;
        QTest::newRow("A-during-new-answer") << true << false;
        QTest::newRow("failed-A-after-B") << false << true;
        QTest::newRow("failed-A-during-new-answer") << true << true;
    }
    void staleHistory()
    {
        QFETCH(bool, newTurn);
        QFETCH(bool, failHistory);
        const QByteArray previous = qgetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
        const auto restore = qScopeGuard([previous]() {
            if (previous.isNull()) qunsetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
            else qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", previous);
        });
        qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", failHistory
                    ? "vision-lifecycle-history-error" : "vision-lifecycle-history");
        okuflow::CodexAppServerClient client;
        client.Configure(QCoreApplication::applicationDirPath() + QStringLiteral("/fake_codex_app_server.exe"),
                         {}, {}, {}, false, false, {});
        QSignalSpy account(&client, &okuflow::CodexAppServerClient::AccountChanged);
        QSignalSpy status(&client, &okuflow::CodexAppServerClient::ServerStateChanged);
        QSignalSpy loaded(&client, &okuflow::CodexAppServerClient::ConversationTranscriptLoaded);
        QSignalSpy failed(&client, &okuflow::CodexAppServerClient::ConversationTranscriptLoadFailed);
        QSignalSpy finished(&client, &okuflow::CodexAppServerClient::TurnFinished);
        client.Start();
        QTRY_VERIFY(!account.isEmpty());
        QVERIFY(account.last().at(0).toBool());
        client.LoadConversation(QStringLiteral("A"));
        auto hasStatus = [&](const QString& text) {
            for (const auto& row : status) if (row.at(1).toString() == text) return true;
            return false;
        };
        QTRY_VERIFY(hasStatus(QStringLiteral("held history")));
        if (newTurn) client.RequestVisionTurn(QStringLiteral("new answer"), {}, QStringLiteral("A"), true);
        else client.LoadConversation(QStringLiteral("B"));
        QTRY_VERIFY(hasStatus(QStringLiteral("released history")));
        QCOMPARE(failed.count(), 0);
        if (newTurn) {
            QTRY_COMPARE(finished.count(), 1);
            QCOMPARE(finished.first().at(2).toString(), QStringLiteral("new answer"));
            QCOMPARE(finished.first().at(0).toString(), QStringLiteral("A"));
            QCOMPARE(loaded.count(), 0);
        } else {
            QCOMPARE(loaded.count(), 1);
            QCOMPARE(loaded.first().at(0).toString(), QStringLiteral("B"));
            QCOMPARE(loaded.first().at(1).toJsonArray().first().toObject().value(QStringLiteral("text")).toString(),
                     QStringLiteral("B history"));
        }
    }

    void historyFailure_data()
    {
        QTest::addColumn<QString>("threadId");
        QTest::addColumn<QString>("expectedError");
        QTest::newRow("provider-error") << QStringLiteral("error")
                                         << QStringLiteral("fake history read failure");
        QTest::newRow("empty-error") << QStringLiteral("empty-error")
                                      << QStringLiteral("Could not load conversation.");
    }

    void historyFailure()
    {
        QFETCH(QString, threadId);
        QFETCH(QString, expectedError);
        const QByteArray previous = qgetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
        const auto restore = qScopeGuard([previous]() {
            if (previous.isNull()) qunsetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
            else qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", previous);
        });
        qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", "vision-lifecycle-history");
        okuflow::CodexAppServerClient client;
        client.Configure(QCoreApplication::applicationDirPath() + QStringLiteral("/fake_codex_app_server.exe"),
                         {}, {}, {}, false, false, {});
        QSignalSpy account(&client, &okuflow::CodexAppServerClient::AccountChanged);
        QSignalSpy loaded(&client, &okuflow::CodexAppServerClient::ConversationTranscriptLoaded);
        QSignalSpy failed(&client, &okuflow::CodexAppServerClient::ConversationTranscriptLoadFailed);
        client.Start();
        QTRY_VERIFY(!account.isEmpty());
        client.LoadConversation(threadId);
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(0).toString(), threadId);
        QCOMPARE(failed.first().at(1).toString(), expectedError);
        QCOMPARE(loaded.count(), 0);
        QVERIFY(client.IsReady());
        QVERIFY(!client.IsTurnActive());
    }

    void historyLoadBeforeReadyReportsFailure()
    {
        okuflow::CodexAppServerClient client;
        QSignalSpy loaded(&client, &okuflow::CodexAppServerClient::ConversationTranscriptLoaded);
        QSignalSpy failed(&client, &okuflow::CodexAppServerClient::ConversationTranscriptLoadFailed);
        client.LoadConversation(QStringLiteral("A"));
        QCOMPARE(loaded.count(), 0);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.first().at(0).toString(), QStringLiteral("A"));
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("Could not load conversation."));
    }

    void runtimeHistoryFailure_data()
    {
        QTest::addColumn<bool>("newPrompt");
        QTest::newRow("forward-current-error") << false;
        QTest::newRow("cancel-pending-A-before-prompt") << true;
    }

    void runtimeHistoryFailure()
    {
        QFETCH(bool, newPrompt);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto oldTemp = qgetenv("TEMP");
        const auto oldTmp = qgetenv("TMP");
        const auto previousScenario = qgetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
        const auto restore = qScopeGuard([oldTemp, oldTmp, previousScenario]() {
            if (oldTemp.isNull()) qunsetenv("TEMP"); else qputenv("TEMP", oldTemp);
            if (oldTmp.isNull()) qunsetenv("TMP"); else qputenv("TMP", oldTmp);
            if (previousScenario.isNull()) qunsetenv("OKUFLOW_FAKE_CODEX_SCENARIO");
            else qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", previousScenario);
        });
        qputenv("TEMP", directory.path().toLocal8Bit());
        qputenv("TMP", directory.path().toLocal8Bit());
        qputenv("OKUFLOW_FAKE_CODEX_SCENARIO", "vision-lifecycle-history-error");
        okuflow::AssistiveRuntime runtime;
        runtime.config_.lectureNotesEnabled = false;
        runtime.codexClient_->Configure(
            QCoreApplication::applicationDirPath() + QStringLiteral("/fake_codex_app_server.exe"),
            {}, {}, {}, false, false, {});
        QSignalSpy account(&runtime, &okuflow::AssistiveRuntime::CodexAccountChanged);
        QSignalSpy status(&runtime, &okuflow::AssistiveRuntime::CodexServerStateChanged);
        QSignalSpy loaded(&runtime, &okuflow::AssistiveRuntime::AssistantTranscriptLoaded);
        QSignalSpy failed(&runtime, &okuflow::AssistiveRuntime::AssistantTranscriptLoadFailed);
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        runtime.codexClient_->Start();
        QTRY_VERIFY(!account.isEmpty());
        if (!newPrompt) {
            runtime.LoadAssistantConversation(QStringLiteral("error"));
            QTRY_COMPARE(failed.count(), 1);
            QCOMPARE(failed.first().at(0).toString(), QStringLiteral("error"));
            QCOMPARE(failed.first().at(1).toString(), QStringLiteral("fake history read failure"));
            QVERIFY(!runtime.IsCodexTurnActive());
            QCOMPARE(finished.count(), 0);
        } else {
            runtime.LoadAssistantConversation(QStringLiteral("A"));
            auto hasStatus = [&](const QString& text) {
                for (const auto& row : status) if (row.at(1).toString() == text) return true;
                return false;
            };
            QTRY_VERIFY(hasStatus(QStringLiteral("held history")));
            runtime.SubmitAssistantPrompt(QStringLiteral("new answer"), QStringLiteral("A"),
                                          nullptr, 0, 0, false);
            QTRY_VERIFY(hasStatus(QStringLiteral("released history")));
            QTRY_COMPARE(finished.count(), 1);
            QCOMPARE(failed.count(), 0);
            QCOMPARE(finished.first().at(0).toString(), QStringLiteral("A"));
            QCOMPARE(finished.first().at(2).toString(), QStringLiteral("new answer"));
            QVERIFY(!runtime.IsCodexTurnActive());
        }
        QCOMPARE(loaded.count(), 0);
    }
    void cancellation_data()
    {
        QTest::addColumn<bool>("modeOff");
        QTest::newRow("mode-off") << true;
        QTest::newRow("explicit-stop") << false;
    }
    void cancellation()
    {
        QFETCH(bool, modeOff);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto oldTemp = qgetenv("TEMP");
        const auto oldTmp = qgetenv("TMP");
        const auto restoreTemp = qScopeGuard([oldTemp, oldTmp] {
            if (oldTemp.isNull()) qunsetenv("TEMP"); else qputenv("TEMP", oldTemp);
            if (oldTmp.isNull()) qunsetenv("TMP"); else qputenv("TMP", oldTmp);
        });
        qputenv("TEMP", directory.path().toLocal8Bit());
        qputenv("TMP", directory.path().toLocal8Bit());
        okuflow::AssistiveRuntime runtime;
        runtime.config_.notesDirectory = directory.path();
        runtime.vlmEnabled_ = true;
        Begin(runtime, QStringLiteral("question A"));
        const auto generationA = runtime.vlmPreparationGeneration_;
        const auto imageA = runtime.pendingAssistantNoteImagePath_;
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        if (modeOff) runtime.SetModes(false);
        else runtime.StopAssistant();
        QCOMPARE(finished.count(), 1);
        QVERIFY(finished.at(0).at(4).toBool());
        QVERIFY(finished.at(0).at(5).toBool());
        QVERIFY(!runtime.IsCodexTurnActive());
        QVERIFY(!runtime.noteImages_.contains(imageA));
        runtime.SetModes(false);
        QCOMPARE(finished.count(), 1);
        // B has acquired the same notes slot before A's queued completion.
        Begin(runtime, QStringLiteral("question B"));
        const auto imageB = runtime.pendingAssistantNoteImagePath_;
        const QString temporaryA = directory.filePath(QStringLiteral("late-A.jpg"));
        QFile file(temporaryA);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("fixture");
        file.close();
        runtime.CompleteAssistantPreparation(generationA, true, temporaryA,
                                              QStringLiteral("question A"), QStringLiteral("fixture-thread"));
        QVERIFY(!QFile::exists(temporaryA));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(runtime.pendingAssistantNotePrompt_, QStringLiteral("question B"));
        QCOMPARE(runtime.pendingAssistantNoteImagePath_, imageB);
        QVERIFY(runtime.noteImages_.contains(imageB));
        runtime.vlmPreparationPending_ = false;
        runtime.vlmPreparationPersistent_ = false;
        runtime.vlmPreparationThreadId_.clear();
        runtime.FinishAssistantTurnSuccess(QStringLiteral("fixture-thread"), QStringLiteral("answer B"));
        QTRY_VERIFY(!runtime.HasPendingNotesWrites());
        QFile notes(runtime.notesFilePath());
        QVERIFY(notes.open(QIODevice::ReadOnly));
        const auto html = notes.readAll();
        QVERIFY(html.contains("question B"));
        QVERIFY(html.contains("answer B"));
        QVERIFY(!html.contains("question A"));
        QVERIFY(QFile::exists(imageB));
    }

    void explainContinuesOneThreadAndReadAlwaysStartsNew()
    {
        CodexFixture fixture("explain-threads");
        QVERIFY(fixture.directory.isValid());
        okuflow::AssistiveRuntime runtime;
        runtime.SetConfig(fixture.Config());
        QSignalSpy created(&runtime, &okuflow::AssistiveRuntime::ExplainConversationCreated);
        QSignalSpy changed(&runtime, &okuflow::AssistiveRuntime::ExplainConversationChanged);
        QSignalSpy privacy(&runtime, &okuflow::AssistiveRuntime::PrivacyNotice);

        const QList<QVariant> explainA = RunCameraTurn(runtime, false);
        QVERIFY(!explainA.isEmpty());
        const auto previewBytes=QByteArray::fromBase64(runtime.ChatSession().Snapshot()["messages"].toArray()[0].toObject()["imagePreviewJpeg"].toString().toLatin1());
        QVERIFY(!QImage::fromData(previewBytes,"JPG").isNull());
        QCOMPARE(explainA.at(3).toString(), QString());
        QVERIFY(!explainA.at(5).toBool()); // Not an Assistant chat turn.
        const QString explainThread = explainA.at(0).toString();
        QVERIFY(explainThread.startsWith(QStringLiteral("keep_")));
        QCOMPARE(explainA.at(2).toString(), explainThread + QStringLiteral(" explain first"));
        QCOMPARE(runtime.ExplainConversationId(), explainThread);
        QCOMPARE(created.size(), 1);
        QCOMPARE(created.first().at(0).toJsonObject().value(QStringLiteral("id")).toString(), explainThread);
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.first().at(0).toString(), explainThread);
        QVERIFY(privacy.last().at(0).toString().contains(QStringLiteral("saved Explain conversation")));

        const QList<QVariant> readA = RunCameraTurn(runtime, true);
        QVERIFY(!readA.isEmpty());
        QCOMPARE(readA.at(3).toString(), QString());
        const QString readThreadA = readA.at(0).toString();
        QVERIFY(readThreadA.startsWith(QStringLiteral("tmp_")));
        QCOMPARE(readA.at(2).toString(), readThreadA + QStringLiteral(" read first"));
        QVERIFY(privacy.last().at(0).toString().contains(QStringLiteral("temporary, new for each Read")));

        const QList<QVariant> explainB = RunCameraTurn(runtime, false);
        QVERIFY(!explainB.isEmpty());
        QCOMPARE(explainB.at(0).toString(), explainThread);
        QCOMPARE(explainB.at(2).toString(), explainThread + QStringLiteral(" explain continued"));

        const QList<QVariant> readB = RunCameraTurn(runtime, true);
        QVERIFY(!readB.isEmpty());
        const QString readThreadB = readB.at(0).toString();
        QVERIFY(readThreadB.startsWith(QStringLiteral("tmp_")));
        QVERIFY(readThreadB != readThreadA);
        QVERIFY(readThreadB != explainThread);
        QCOMPARE(readB.at(2).toString(), readThreadB + QStringLiteral(" read first"));

        QCOMPARE(created.size(), 1);
        QCOMPARE(changed.size(), 1);
        QCOMPARE(runtime.ExplainConversationId(), explainThread);

        // Both Explains still reach the lecture notes as scene explanations.
        QTRY_VERIFY_WITH_TIMEOUT(!runtime.HasPendingNotesWrites(), 5000);
        QFile notes(runtime.notesFilePath());
        QVERIFY(notes.open(QIODevice::ReadOnly));
        const QString html = QString::fromUtf8(notes.readAll());
        QVERIFY(html.contains(explainThread + QStringLiteral(" explain first")));
        QVERIFY(html.contains(explainThread + QStringLiteral(" explain continued")));
        QVERIFY(html.contains(QStringLiteral("Scene explanation")));
        QVERIFY(html.contains(readThreadB + QStringLiteral(" read first")));
    }

    void missingRememberedExplainThreadStartsANewOne()
    {
        CodexFixture fixture("explain-threads");
        QVERIFY(fixture.directory.isValid());
        okuflow::AssistiveRuntime runtime;
        runtime.SetConfig(fixture.Config());
        // Restored from settings, but unknown to this app-server.
        runtime.SetExplainConversationId(QStringLiteral("keep_from_previous_launch"));
        QSignalSpy created(&runtime, &okuflow::AssistiveRuntime::ExplainConversationCreated);
        QSignalSpy changed(&runtime, &okuflow::AssistiveRuntime::ExplainConversationChanged);

        const QList<QVariant> explain = RunCameraTurn(runtime, false);
        QVERIFY(!explain.isEmpty());
        QCOMPARE(explain.at(3).toString(), QString()); // Fallback is transparent.
        const QString replacement = explain.at(0).toString();
        QVERIFY(replacement.startsWith(QStringLiteral("keep_")));
        QVERIFY(replacement != QStringLiteral("keep_from_previous_launch"));
        QCOMPARE(created.size(), 1);
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.first().at(0).toString(), replacement);
        QCOMPARE(runtime.ExplainConversationId(), replacement);

        // The replacement is remembered and continued by the next Explain.
        const QList<QVariant> next = RunCameraTurn(runtime, false);
        QVERIFY(!next.isEmpty());
        QCOMPARE(next.at(0).toString(), replacement);
        QCOMPARE(next.at(2).toString(), replacement + QStringLiteral(" explain continued"));
        QCOMPARE(created.size(), 1);
    }

    void readDiscardsASuppliedConversationId()
    {
        CodexFixture fixture("explain-threads");
        QVERIFY(fixture.directory.isValid());
        const QString imagePath = fixture.directory.filePath(QStringLiteral("read.jpg"));
        QImage frame(128, 96, QImage::Format_ARGB32);
        frame.fill(Qt::white);
        QVERIFY(frame.save(imagePath, "JPG"));
        const auto config = fixture.Config();
        okuflow::CodexAppServerClient client;
        client.Configure(config.codexExecutablePath, {}, {}, {}, true, true,
                         fixture.directory.path());
        QSignalSpy finished(&client, &okuflow::CodexAppServerClient::TurnFinished);
        QSignalSpy created(&client, &okuflow::CodexAppServerClient::RetainedThreadStarted);
        client.RequestVisionTurn(QStringLiteral("Transcribe all readable text"), imagePath,
                                 QStringLiteral("keep_existing"), false);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 5000);
        QCOMPARE(finished.first().at(3).toString(), QString());
        QVERIFY(finished.first().at(0).toString().startsWith(QStringLiteral("tmp_")));
        QCOMPARE(created.size(), 0);
        QVERIFY(!QFile::exists(imagePath));
    }

    void explainAndReadPreserveTheAssistantConversation()
    {
        CodexFixture fixture("explain-threads");
        QVERIFY(fixture.directory.isValid());
        okuflow::AssistiveRuntime runtime;
        auto config = fixture.Config();
        config.codexInternetEnabled = false;
        config.codexCodingEnabled = false;
        runtime.SetConfig(config);
        QSignalSpy chatCreated(&runtime, &okuflow::AssistiveRuntime::AssistantConversationCreated);
        QSignalSpy explainCreated(&runtime, &okuflow::AssistiveRuntime::ExplainConversationCreated);
        auto chat = [&](const QString& threadId) -> QList<QVariant> {
            QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
            QImage frame(128, 96, QImage::Format_ARGB32);
            frame.fill(Qt::white);
            runtime.SubmitAssistantPrompt(QStringLiteral("Assistant question"), threadId,
                                          frame.constBits(), frame.width(), frame.height(), true);
            if (!QTest::qWaitFor([&]() { return finished.size() == 1 && !runtime.IsBusy(); }, 5000)) {
                return {};
            }
            return finished.first();
        };
        const auto firstChat = chat({});
        QVERIFY(!firstChat.isEmpty());
        QCOMPARE(firstChat.at(3).toString(), QString());
        QVERIFY(firstChat.at(5).toBool());
        const QString chatThread = firstChat.at(0).toString();
        QVERIFY(!chatThread.isEmpty());
        QCOMPARE(chatCreated.size(), 1);
        QCOMPARE(runtime.ExplainConversationId(), QString());
        const auto firstExplain = RunCameraTurn(runtime, false);
        QVERIFY(!firstExplain.isEmpty());
        const QString explainThread = firstExplain.at(0).toString();
        QVERIFY(explainThread != chatThread);
        QCOMPARE(explainCreated.size(), 1);
        QVERIFY(!RunCameraTurn(runtime, true).isEmpty());
        const auto secondChat = chat(chatThread);
        QVERIFY(!secondChat.isEmpty());
        QCOMPARE(secondChat.at(3).toString(), QString());
        QCOMPARE(secondChat.at(0).toString(), chatThread);
        QVERIFY(secondChat.at(5).toBool());
        QCOMPARE(chatCreated.size(), 1);
        QCOMPARE(runtime.ExplainConversationId(), explainThread);
        const auto secondExplain = RunCameraTurn(runtime, false);
        QVERIFY(!secondExplain.isEmpty());
        QCOMPARE(secondExplain.at(0).toString(), explainThread);
        QCOMPARE(explainCreated.size(), 1);
        QCOMPARE(chatCreated.size(), 1);
    }

    void deletingOrResettingExplainConversationStartsFresh()
    {
        CodexFixture fixture("explain-threads");
        QVERIFY(fixture.directory.isValid());
        okuflow::AssistiveRuntime runtime;
        runtime.SetConfig(fixture.Config());
        QSignalSpy changed(&runtime, &okuflow::AssistiveRuntime::ExplainConversationChanged);
        QSignalSpy deleted(&runtime, &okuflow::AssistiveRuntime::AssistantConversationDeleted);

        const QString first = RunCameraTurn(runtime, false).value(0).toString();
        QVERIFY(first.startsWith(QStringLiteral("keep_")));
        runtime.DeleteAssistantConversation(first);
        QTRY_COMPARE_WITH_TIMEOUT(deleted.size(), 1, 5000);
        QCOMPARE(runtime.ExplainConversationId(), QString());
        QCOMPARE(changed.last().at(0).toString(), QString());

        const QList<QVariant> second = RunCameraTurn(runtime, false);
        QVERIFY(!second.isEmpty());
        QVERIFY(second.at(0).toString() != first);
        QCOMPARE(second.at(2).toString(), second.at(0).toString() + QStringLiteral(" explain first"));

        const qsizetype changesBeforeReset = changed.size();
        runtime.StartNewExplainConversation();
        QCOMPARE(runtime.ExplainConversationId(), QString());
        QCOMPARE(changed.size(), changesBeforeReset + 1);
        const QList<QVariant> third = RunCameraTurn(runtime, false);
        QVERIFY(!third.isEmpty());
        QVERIFY(third.at(0).toString() != second.at(0).toString());
        QCOMPARE(third.at(2).toString(), third.at(0).toString() + QStringLiteral(" explain first"));
    }

    void cancelledExplainOpeningCannotPublishAThread_data()
    {
        QTest::addColumn<QByteArray>("scenario");
        QTest::addColumn<QString>("rememberedThread");
        QTest::newRow("new-thread") << QByteArray("vision-lifecycle-hold-start") << QString();
        QTest::newRow("resumed-thread") << QByteArray("vision-lifecycle-hold-resume")
                                         << QStringLiteral("thr_saved");
    }

    void cancelledExplainOpeningCannotPublishAThread()
    {
        QFETCH(QByteArray, scenario);
        QFETCH(QString, rememberedThread);
        CodexFixture fixture(scenario);
        QVERIFY(fixture.directory.isValid());
        okuflow::AssistiveRuntime runtime;
        runtime.SetConfig(fixture.Config());
        runtime.SetExplainConversationId(rememberedThread);
        QSignalSpy status(&runtime, &okuflow::AssistiveRuntime::CodexServerStateChanged);
        QSignalSpy created(&runtime, &okuflow::AssistiveRuntime::ExplainConversationCreated);
        QSignalSpy changed(&runtime, &okuflow::AssistiveRuntime::ExplainConversationChanged);
        QSignalSpy finished(&runtime, &okuflow::AssistiveRuntime::AssistantTurnFinished);
        QImage frame(128, 96, QImage::Format_ARGB32);
        frame.fill(Qt::white);
        runtime.SubmitFrameForced(frame.constBits(), frame.width(), frame.height(), false);
        auto held = [&]() {
            for (const auto& row : status) {
                if (row.at(1).toString() == QStringLiteral("held opening")) return true;
            }
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(held(), 5000);
        runtime.StopAssistant();
        QCOMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(4).toBool());
        QVERIFY(!runtime.IsBusy());
        QCOMPARE(runtime.ExplainConversationId(), rememberedThread);
        // The next Read releases the stale opening reply while creating its
        // own request. Neither reply is allowed to change Explain's anchor.
        const QList<QVariant> read = RunCameraTurn(runtime, true);
        QVERIFY(!read.isEmpty());
        QCOMPARE(read.at(3).toString(), QString());
        QCOMPARE(created.size(), 0);
        QCOMPARE(changed.size(), 0);
        QCOMPARE(runtime.ExplainConversationId(), rememberedThread);
    }

};
QTEST_GUILESS_MAIN(AssistivePreparationTests)
#include "assistive_preparation_tests.moc"
