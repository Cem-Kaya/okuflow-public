#pragma once

#include <QString>

namespace okuflow {

enum class AssistantProvider { Codex, Acp, Unsupported };
inline constexpr auto kDefaultAssistantProvider = AssistantProvider::Codex;

struct AssistantProviderEntry {
    AssistantProvider provider;
    QLatin1StringView id;
};
inline constexpr AssistantProviderEntry kAssistantProviders[]{
    {AssistantProvider::Codex, QLatin1StringView("codex")},
    {AssistantProvider::Acp, QLatin1StringView("acp")},
};

// Exact settings and wire tokens only. The caller owns migration or rejection.
inline AssistantProvider ParseAssistantProvider(QStringView id)
{
    for (const auto& entry : kAssistantProviders)
        if (id == entry.id) return entry.provider;
    return AssistantProvider::Unsupported;
}

inline QString AssistantProviderId(AssistantProvider provider)
{
    for (const auto& entry : kAssistantProviders)
        if (entry.provider == provider) return entry.id.toString();
    return {};
}

} // namespace okuflow
