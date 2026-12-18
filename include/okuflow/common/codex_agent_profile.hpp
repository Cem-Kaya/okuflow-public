#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <optional>

namespace okuflow {

// Offline compatibility gate shared by vision, Assistant, coding and agent children.
struct CodexAgentLaunchProfile {
    bool available{};
    QString errorCode;
    QStringList arguments;
    bool audioInput{};
};

class CodexAgentProfile final {
public:
    static constexpr auto Version = "0.178.0";
    static CodexAgentLaunchProfile Validate(const QString& versionOutput,
                                            const QString& featureOutput,
                                            const QJsonArray& mcpInventory,
                                            bool allowWebSearch = false,
                                            std::optional<QString> codingWorkspace = std::nullopt);
    static QString FeatureInventoryDigest(const QString& featureOutput);
    static QJsonObject Initialization();
    static QStringList DisabledFeatures();
};

} // namespace okuflow
