#include "okuflow/common/codex_agent_profile.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>

namespace okuflow {
namespace {
struct ReviewedRelease {
    const char* version;
    qsizetype featureCount;
    const char* digest;
};
constexpr ReviewedRelease kReleases[] = {
    {"0.160.1", 154, "8559a983f25b11c3eb4d8de7c208439826556ceec3b261d1b84c9ef4e2477fcb"},
    {CodexAgentProfile::Version, 254, "f36510b1737c5e7a10a400219dc93589d062da627350dd29bf90f8b963ff672b"}
};
const QRegularExpression kFeatureRow(
    QStringLiteral("^([A-Za-z0-9_.-]+)\\s+(.+?)\\s+(true|false)\\s*$"));
const QRegularExpression kBareMcpName(QStringLiteral("^[A-Za-z0-9_-]{1,64}\\z"));

CodexAgentLaunchProfile Unavailable(const char* code)
{
    return {false, QString::fromLatin1(code), {}};
}
} // namespace

QString CodexAgentProfile::FeatureInventoryDigest(const QString& output)
{
    if (output.size() > 128 * 1024) return {};
    QStringList rows;
    QSet<QString> names;
    for (const QString& row : output.split(QLatin1Char('\n'))) {
        if (row.trimmed().isEmpty()) continue;
        const auto match = kFeatureRow.match(row);
        if (!match.hasMatch() || names.contains(match.captured(1))) return {};
        names.insert(match.captured(1));
        rows.append(match.captured(1) + QLatin1Char('|') + match.captured(2).trimmed());
    }
    if (std::none_of(std::begin(kReleases), std::end(kReleases),
                     [&](const auto& release) { return rows.size() == release.featureCount; })) return {};
    std::sort(rows.begin(), rows.end());
    return QString::fromLatin1(QCryptographicHash::hash(
        rows.join(QLatin1Char('\n')).toUtf8(), QCryptographicHash::Sha256).toHex());
}

QStringList CodexAgentProfile::DisabledFeatures()
{
    // Include optional variants so user-enabled features cannot widen this
    // child. The complete name/stability inventory is pinned above.
    return {QStringLiteral("apps"), QStringLiteral("plugins"),
        QStringLiteral("image_generation"), QStringLiteral("view_image"), QStringLiteral("multi_agent"),
        QStringLiteral("multi_agent_v2"), QStringLiteral("tool_suggest"),
        QStringLiteral("shell_tool"),
        QStringLiteral("code_mode"), QStringLiteral("code_mode_only"),
        QStringLiteral("computer_use"), QStringLiteral("browser_use"),
        QStringLiteral("browser_use_external"), QStringLiteral("browser_use_full_cdp_access"),
        QStringLiteral("in_app_browser"), QStringLiteral("in_app_local_automation"),
        QStringLiteral("hooks"), QStringLiteral("plugin_hooks"),
        QStringLiteral("remote_plugin"), QStringLiteral("skill_search"),
        QStringLiteral("skill_mcp_dependency_install")};
}

CodexAgentLaunchProfile CodexAgentProfile::Validate(
    const QString& version, const QString& features, const QJsonArray& mcp, bool allowWebSearch,
    std::optional<QString> codingWorkspace)
{
    const auto cli = version.trimmed();
    const auto release = std::find_if(std::begin(kReleases), std::end(kReleases),
        [&](const auto& entry) { return cli == QStringLiteral("codex-cli ") + QLatin1String(entry.version); });
    if (release == std::end(kReleases))
        return Unavailable("unsupported_codex_version");
    if (FeatureInventoryDigest(features) != QLatin1String(release->digest))
        return Unavailable("unsupported_codex_features");
    if (mcp.size() > 128) return Unavailable("invalid_mcp_inventory");
    if (codingWorkspace && !QDir::isAbsolutePath(*codingWorkspace))
        return Unavailable("invalid_coding_workspace");
    QStringList args{QStringLiteral("app-server"), QStringLiteral("--listen"),
                     QStringLiteral("stdio://")};
    for (const QString& feature : DisabledFeatures()) {
        if (codingWorkspace && feature == QStringLiteral("shell_tool")) continue;
        args << QStringLiteral("--disable") << feature;
    }
    if (QLatin1String(release->version) == QLatin1String("0.178.0")) {
        // Do not share MCP connections with other sessions or import host tools.
        for (const char* feature : {"agent_message_board_mcp", "apps_early_resource_discovery",
                                    "config_tools", "enable_mcp_apps", "host_skills_read",
                                    "mcp_connection_sharing", "multi_agent_v2_dynamic_tools",
                                    "multi_environment_mcp", "plugin_sharing", "tool_call_mcp_elicitation"})
            args << QStringLiteral("--disable") << QString::fromLatin1(feature);
        args << QStringLiteral("--enable") << QStringLiteral("skip_host_skill_discovery");
        args << QStringLiteral("--enable") << QStringLiteral("omit_app_server_notification_media");
    }
    // The selected model may require code_mode_only in its catalog metadata.
    // Its host only routes declared tools. Coding keeps its workspace shell.
    // Explicitly enable the host even when the user's ordinary CLI disables it.
    args << QStringLiteral("--enable") << QStringLiteral("code_mode_host");
    args << QStringLiteral("-c") << (allowWebSearch ? QStringLiteral("web_search=\"live\"") : QStringLiteral("web_search=\"disabled\""))
         << QStringLiteral("-c") << QStringLiteral("approval_policy=\"never\"");
    if (codingWorkspace) {
        const auto roots = QJsonDocument(QJsonArray{*codingWorkspace}).toJson(QJsonDocument::Compact);
        args << QStringLiteral("-c") << QStringLiteral("sandbox_mode=\"workspace-write\"")
             << QStringLiteral("-c") << QStringLiteral("sandbox_workspace_write.writable_roots=") + QString::fromUtf8(roots)
             << QStringLiteral("-c") << (allowWebSearch ? QStringLiteral("sandbox_workspace_write.network_access=true")
                                                       : QStringLiteral("sandbox_workspace_write.network_access=false"));
    } else {
        // A temporary folder can sit below a repository. Keep its AGENTS.md
        // out of camera questions, transcription and OkuFlow control turns.
        args << QStringLiteral("-c") << QStringLiteral("sandbox_mode=\"read-only\"")
             << QStringLiteral("-c") << QStringLiteral("project_doc_max_bytes=0");
    }
    // Apply the table override first: a later {} would erase the explicit
    // child disables before Codex merges configured servers into the table.
    args << QStringLiteral("-c") << QStringLiteral("mcp_servers={}");
    QSet<QString> seen;
    for (const QJsonValue& value : mcp) {
        if (!value.isObject()) return Unavailable("invalid_mcp_inventory");
        const auto object = value.toObject();
        const auto nameValue = object.value(QStringLiteral("name"));
        if (!nameValue.isString()) return Unavailable("invalid_mcp_inventory");
        const QString name = nameValue.toString();
        if (!kBareMcpName.match(name).hasMatch() || seen.contains(name))
            return Unavailable("invalid_mcp_server_name");
        seen.insert(name);
        args << QStringLiteral("-c")
             << QStringLiteral("mcp_servers.%1={enabled=false,command=\"codex.exe\"}").arg(name);
    }
    // CLI table overrides merge with configured tables: {} alone does not
    // remove ambient servers. Explicitly disable every inventoried bare key.
    // Supply a complete inert transport: enabled=false alone can replace a
    // configured transport with an invalid partial record. This command is
    // never started. Never copy configured transports or edit config.toml.
    return {true, {}, args, QLatin1String(release->version) == QLatin1String("0.178.0")};
}

QJsonObject CodexAgentProfile::Initialization()
{
    return {{QStringLiteral("clientInfo"), QJsonObject{
        {QStringLiteral("name"), QStringLiteral("okuflow_agent_control")},
        {QStringLiteral("title"), QStringLiteral("OkuFlow Assistant control")},
        {QStringLiteral("version"), QStringLiteral("1")}}},
        {QStringLiteral("capabilities"), QJsonObject{
            {QStringLiteral("experimentalApi"), true}}}};
}
} // namespace okuflow
