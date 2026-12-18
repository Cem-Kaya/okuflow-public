#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QThread>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QJsonObject>
#include <cstdio>
#include <iostream>
#include <string>

static void Write(QJsonObject message)
{
    message["jsonrpc"] = "2.0";
    std::cout << QJsonDocument(message).toJson(QJsonDocument::Compact).constData() << std::endl;
}

// Discovery uses a synthetic selector. Only the opt-in native fixture supplies
// a live instance for a reviewed zoom or reading-color change.
static QJsonObject Reply(QProcess& bridge)
{
    while (!bridge.canReadLine()) if (!bridge.waitForReadyRead(4000)) return {};
    return QJsonDocument::fromJson(bridge.readLine()).object()["result"].toObject();
}

static bool Discover(QProcess& bridge, const QJsonObject& server)
{
    const auto env=server["env"].toArray();
    if (server["name"]!="okuflow" || env.size()!=1) return false;
    const auto binding=env.first().toObject();
    if(binding["name"]!="OKUFLOW_ACP_SESSION" || binding["value"].toString().size()!=32) return false;
    auto vars=QProcessEnvironment::systemEnvironment();
    vars.insert(binding["name"].toString(),binding["value"].toString());
    bridge.setProcessEnvironment(vars);
    bridge.start(server["command"].toString(),server["args"].toVariant().toStringList());
    if (!bridge.waitForStarted(2500)) return false;
    bridge.write(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"fixture","version":"1"}}})" "\n");
    if (Reply(bridge).isEmpty()) return false;
    bridge.write(R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n"
                 R"({"jsonrpc":"2.0","method":"tools/list","id":2,"params":{}})" "\n");
    const auto tools = Reply(bridge)["tools"].toArray();
    bool zoom=false,custom=false;
    for (const auto& value : tools) {
        const auto tool=value.toObject();
        if (tool["name"]=="view.zoom.set") zoom=true;
        if (tool["name"]!="display.reading_colors.set") continue;
        const auto fields=tool["inputSchema"].toObject()["properties"].toObject();
        custom=fields["intent"].toObject()["enum"].toArray().contains("custom") &&
            fields.contains("textColor") && fields.contains("backgroundColor");
    }
    return zoom && custom;
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc,argv);
    const auto args = app.arguments();
    const auto mode = args.value(2);
    if (args.value(3) != "literal & spaces" || qEnvironmentVariableIsSet("OKUFLOW_VLM_API_KEY")) return 1;
    QFile log(args.value(1));
    QProcess bridge;
    const bool colors = mode=="linked-colors";
    const bool linked = mode=="linked" || colors;
    const bool picker=mode.startsWith("picker");
    QString model="base",effort="medium";
    const auto configuration=[&] {
        // Deliberately put a permissions selector first. Only the model and
        // reasoning categories belong in the chat controls.
        const QJsonArray modelItems{
            QJsonObject{{"value","base"},{"name","Base"}},
            QJsonObject{{"value","full"},{"name","Full"}},
            QJsonObject{{"value","base"},{"name","Duplicate"}}};
        const QJsonArray levels{QJsonObject{{"value","medium"},{"name","Normal"}},
            QJsonObject{{"value","persistent"},{"name","Persistent"}}};
        return QJsonArray{
            QJsonObject{{"type","select"},{"id","model"},{"category","mode"},{"currentValue","ask"},
                {"options",QJsonArray{QJsonObject{{"value","bypass"}}}}},
            QJsonObject{{"type","select"},{"id","engine"},{"category","model"},{"currentValue",model},
                {"options",QJsonArray{QJsonObject{{"group","fixture"},{"options",modelItems}}}}},
            QJsonObject{{"type","select"},{"id","level"},{"category","thought_level"},
                {"currentValue",effort},{"options",levels}}};
    };
    for (std::string line; std::getline(std::cin,line);) {
        const auto message = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
        if (message.value("jsonrpc") != "2.0") return 3;
        // Read uses a second process while the conversation is still open.
        if (!log.open(QIODevice::WriteOnly | QIODevice::Append) || !log.seek(log.size())) return 13;
        log.write(QByteArray::fromStdString(line) + '\n');
        log.close();
        const auto method = message["method"].toString();
        const auto params = message["params"].toObject();
        const auto id = message["id"];
        if (method == "initialize") {
            if (!params["clientCapabilities"].toObject().isEmpty() || params["protocolVersion"] != 1) return 4;
            QJsonObject capabilities{{"promptCapabilities",QJsonObject{{"image",mode != "text"},{"audio",mode != "text"}}}};
            if (picker) capabilities["sessionCapabilities"]=QJsonObject{{"options",QJsonObject{}}};
            Write({{"id",id},{"result",QJsonObject{{"protocolVersion",mode == "version" ? 99 : 1},
                                                     {"agentCapabilities",capabilities}}}});
        } else if (method=="session/options" && picker) {
            if (QDir(params["cwd"].toString())!=QDir::current() || params.contains("mcpServers")) return 24;
            Write({{"id",id},{"result",QJsonObject{{"configOptions",configuration()}}}});
        } else if (method=="session/set_config_option" && picker) {
            if (params["sessionId"]!="fixture") return 25;
            if (params["configId"]=="engine") {
                if (mode!="picker-decline") model=params["value"].toString();
                if (mode=="picker-reset") {
                    const QJsonObject update{{"sessionUpdate","config_option_update"},{"configOptions",QJsonArray{}}};
                    Write({{"method","session/update"},{"params",QJsonObject{{"sessionId","fixture"},{"update",update}}}});
                }
            } else if (params["configId"]=="level") {
                if (mode!="picker-no-effort") effort=params["value"].toString();
                if (mode=="picker-drift") model="base";
            } else return 26;
            QJsonObject answer{{"configOptions",configuration()}};
            if (mode=="picker-reset") answer={};
            Write({{"id",id},{"result",answer}});
        } else if (method=="session/set_model" && mode=="legacy") {
            if (params["sessionId"]!="fixture" || params["modelId"]!="full") return 27;
            Write({{"id",id},{"result",QJsonObject{}}});
        } else if (method == "session/new") {
            if (mode=="bridge" || linked) {
                const auto servers=params["mcpServers"].toArray();
                if (servers.size()!=1 || !Discover(bridge,servers.at(0).toObject())) return 14;
                if (!linked) {
                    bridge.closeWriteChannel();
                    if (!bridge.waitForFinished(2500)) return 17;
                }
            }
            if (QDir(params["cwd"].toString()) != QDir::current()) return 5;
            QJsonObject result{{"sessionId","fixture"}};
            if (picker) result["configOptions"]=configuration();
            if (mode=="legacy") result["models"]=QJsonObject{{"currentModelId","base"},
                {"availableModels",QJsonArray{QJsonObject{{"modelId","base"}},QJsonObject{{"modelId","full"}}}}};
            Write({{"id",id},{"result",result}});
        } else if (method == "session/prompt") {
            if (params["sessionId"] != "fixture") return 6;
            if (mode == "hold") continue;
            if (mode == "broken") { std::cout << "broken" << std::endl; continue; }
            if (mode == "exit") return 7;
            if (mode == "oversize") { std::cout << std::string(5*1024*1024,'a') << std::endl; continue; }
            if (linked) {
                bridge.write(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"app.state.get","arguments":{}}})" "\n");
                if (!Reply(bridge)["isError"].toBool()) return 18;
            }
            const QString tool=colors?"display.reading_colors.set":"view.zoom.set";
            const QJsonObject arguments=colors
                ? QJsonObject{{"intent","custom"},{"textColor","#FF69b4"},{"backgroundColor","#000000"}}
                : QJsonObject{{"magnification",3}};
            if (mode.startsWith("review") || linked) {
                QJsonObject call{{"title",tool},{"toolCallId","call"},{"rawInput",arguments}};
                if (mode=="review-shell") call["kind"]="execute";
                if (mode=="review-bad-kind") call["kind"]=42;
                QJsonArray options{QJsonObject{{"kind","allow_always"},{"optionId","always"}},
                                         QJsonObject{{"kind","allow_once"},{"optionId","once"}}};
                if (mode=="review-duplicate") options.append(QJsonObject{{"kind","allow_once"},{"optionId","also"}});
                Write({{"id","ask"},{"method","session/request_permission"},{"params",QJsonObject{
                    {"sessionId","fixture"},{"toolCall",call},{"options",options}}}});
                std::string reply;
                if (!std::getline(std::cin,reply)) return 15;
                const auto answer = QJsonDocument::fromJson(QByteArray::fromStdString(reply)).object();
                const auto outcome = answer["result"].toObject()["outcome"].toObject();
                if (answer["id"] != "ask" || ((mode=="review-yes" || linked) ?
                    (outcome["outcome"] != "selected" || outcome["optionId"] != "once") :
                    outcome["outcome"] != "cancelled")) return 16;
            }
            if (linked) {
                const QJsonObject request{{"jsonrpc","2.0"},{"id",4},{"method","tools/call"},
                    {"params",QJsonObject{{"name",tool},{"arguments",arguments}}}};
                bridge.write(QJsonDocument(request).toJson(QJsonDocument::Compact)+'\n');
                if (!Reply(bridge)["structuredContent"].toObject()["ok"].toBool()) return 19;
            }
            if (mode == "permissions") {
                for (const auto& request : {"session/request_permission","fs/read_text_file","terminal/create"}) {
                    Write({{"method",request},{"id",request},{"params",QJsonObject{{"sessionId","fixture"}}}});
                    std::string reply;
                    if (!std::getline(std::cin,reply)) return 8;
                    const auto answer = QJsonDocument::fromJson(QByteArray::fromStdString(reply)).object();
                    if (answer["id"] != request) return 9;
                    if (answer["id"] == "session/request_permission") {
                        if (answer["result"].toObject()["outcome"].toObject()["outcome"] != "cancelled") return 10;
                    } else if (answer["error"].toObject()["code"] != -32601) return 11;
                }
            }
            const auto chunk = [](QString session, QString kind, QString text) {
                QJsonObject update{{"sessionUpdate",kind},{"content",QJsonObject{{"type","text"},{"text",text}}}};
                Write({{"method","session/update"},{"params",QJsonObject{{"sessionId",session},{"update",update}}}});
            };
            chunk("wrong","agent_message_chunk","stale");
            chunk("fixture","agent_thought_chunk","private");
            chunk("fixture","agent_message_chunk","Hello ");
            chunk("fixture","agent_message_chunk","world");
            Write({{"id",id},{"result",QJsonObject{{"stopReason",mode=="cancel" ? "cancelled" : "end_turn"}}}});
            if (linked) {
                // The fixture host signals when the reply is consumed, so this
                // tests an idle call without depending on transport timing.
                QElapsedTimer timer; timer.start();
                while (!QFile::exists(log.fileName()+".idle") && timer.elapsed()<5000) QThread::msleep(10);
                bridge.write(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"view.zoom.set","arguments":{"magnification":4}}})" "\n");
                if (!Reply(bridge)["isError"].toBool()) return 20;
                QFile refused(log.fileName()+".refused");
                if (!refused.open(QIODevice::WriteOnly)) return 21;
            }
        } else if (method == "session/cancel") return 0;
        else return 12;
    }
    if (bridge.state() == QProcess::Running) {
        bridge.closeWriteChannel();
        bridge.waitForFinished(2500);
    }
    return 0;
}
