#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QStringList>

namespace okuflow::codex {

inline const QString kDefaultModel = QStringLiteral("gpt-6-luna");
inline const QString kDefaultEffort = QStringLiteral("low");

inline QString ConfiguredModel(const QString& saved)
{
    const auto model = saved.trimmed();
    return model.isEmpty() ? kDefaultModel : model;
}

// Current app-server models can declare additional effort tokens (including
// max, ultra and persistent). An effort is a wire id, never a command.
inline QString EffortId(const QString& raw)
{
    const auto value=raw.trimmed().toLower();
    if (value.isEmpty() || value.size()>32) return {};
    for (const auto c : value) {
        if ((c<'a' || c>'z') && (c<'0' || c>'9') && c!='_' && c!='-') return {};
    }
    return value;
}

inline QString EffectiveEffort(const QString& raw)
{
    const auto id = EffortId(raw);
    return id.isEmpty() ? kDefaultEffort : id;
}

struct ReasoningOptions {
    QStringList ids;
    QMap<QString, QString> descriptions;
    QString defaultId;

    QString select(const QString& preferred) const
    {
        if (ids.contains(preferred)) return preferred;
        if (ids.contains(defaultId)) return defaultId;
        return ids.value(0);
    }
};

// Preserve the first matching model and the server's option order. Both
// string and object entries must pass the same check used when sending a turn.
inline ReasoningOptions SupportedEfforts(const QJsonArray& models, const QString& model)
{
    ReasoningOptions result;
    for (const auto& value : models) {
        const auto row = value.toObject();
        if (row.value("id") != model) continue;
        result.defaultId = EffortId(row.value("defaultReasoningEffort").toString());
        for (const auto& option : row.value("supportedReasoningEfforts").toArray()) {
            const auto object = option.toObject();
            const auto id = EffortId(option.isString() ? option.toString() : object.value("reasoningEffort").toString());
            if (id.isEmpty() || result.ids.contains(id)) continue;
            result.ids.append(id);
            const auto description = object.value("description").toString();
            if (!description.isEmpty()) result.descriptions.insert(id, description);
        }
        break;
    }
    return result;
}

} // namespace okuflow::codex
