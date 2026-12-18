#pragma once
#include <QString>

namespace okuflow {
inline QString ReasoningLabel(const QString& effort)
{
    const QString normalized = effort.trimmed().toLower();
    if (normalized == QStringLiteral("xhigh")) {
        return QStringLiteral("Extra high");
    }
    if (normalized == QStringLiteral("none")) {
        return QStringLiteral("None");
    }
    if (normalized == QStringLiteral("minimal")) {
        return QStringLiteral("Minimal");
    }
    if (normalized.isEmpty()) {
        return QStringLiteral("Default");
    }
    if (normalized == QStringLiteral("low")) {
        return QStringLiteral("Low");
    }
    if (normalized == QStringLiteral("medium")) {
        return QStringLiteral("Medium");
    }
    if (normalized == QStringLiteral("high")) {
        return QStringLiteral("High");
    }
    if (normalized=="max") return QStringLiteral("Max");
    if (normalized=="ultra") return QStringLiteral("Ultra");
    if (normalized=="persistent") return QStringLiteral("Persistent");
    return normalized;
}
} // namespace okuflow
