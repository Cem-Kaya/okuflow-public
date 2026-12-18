#pragma once

#include "okuflow/ui/theme_contrast.hpp"
#include <QDir>
#include <QHash>
#include <QRegularExpression>

namespace okuflow::assistant_icons {

enum class Mark {
    Local, OpenAI, Claude, Grok, Antigravity, OpenCode, Gemini, Mistral, Meta, DeepSeek, Qwen, Search
};

// Only use bundled resources. Never fetch a model-supplied icon, query the
// Windows shell, or open an executable while drawing a picker.
inline Mark Harness(const QString& executable)
{
    auto name=QDir::fromNativeSeparators(executable.trimmed()).section('/',-1).toLower();
    if (name.endsWith(".exe")) name.chop(4);
    if (name=="grok") return Mark::Grok;
    if (name=="agy" || name=="antigravity") return Mark::Antigravity;
    if (name=="opencode") return Mark::OpenCode;
    if (name=="claude" || name=="claude-agent-acp" || name=="claude-code-acp") return Mark::Claude;
    if (name=="gemini" || name=="gemini-cli") return Mark::Gemini;
    if (name=="codex" || name=="codex-acp") return Mark::OpenAI;
    if (name=="vibe" || name=="mistral-vibe") return Mark::Mistral;
    if (name=="qwen") return Mark::Qwen;
    return Mark::Local;
}

// A multi-provider harness can run another vendor's model. Prefer the model
// family in "provider/model" over the host, then try the display name.
inline Mark Model(const QString& id, const QString& label, Mark fallback)
{
    static const QRegularExpression separator(QStringLiteral("[^a-z0-9]+"));
    for (const auto& value : {id, label}) {
        const auto key=value.section('/',-1).trimmed().toLower().section(separator,0,0);
        if (key=="gpt" || key=="openai" || key=="codex" || key=="o1" || key=="o3" || key=="o4")
            return Mark::OpenAI;
        if (key=="claude" || key=="anthropic") return Mark::Claude;
        if (key=="grok" || key=="xai") return Mark::Grok;
        if (key=="gemini" || key=="gemma") return Mark::Gemini;
        if (key=="antigravity") return Mark::Antigravity;
        if (key=="mistral" || key=="mixtral" || key=="devstral" || key=="codestral")
            return Mark::Mistral;
        if (key=="meta" || key.startsWith("llama")) return Mark::Meta;
        if (key=="deepseek") return Mark::DeepSeek;
        if (key.startsWith("qwen")) return Mark::Qwen;
    }
    return fallback;
}

// Share one rendering per mark for the whole catalog. Build a fresh set
// when the palette changes so light and dark windows can coexist.
class Icons {
public:
    explicit Icons(const QPalette& palette,QPalette::ColorRole role=QPalette::ButtonText)
        : ink_(palette.color(role)),disabled_(palette.color(QPalette::Disabled,role)) {}

    QIcon operator()(Mark mark)
    {
        auto& icon=icons_[mark];
        if (icon.isNull()) {
            // Let Qt cache the displayed size of full-color artwork instead
            // of rasterizing the gradients at every scale up front.
            if (mark==Mark::Antigravity || mark==Mark::Gemini || mark==Mark::Meta ||
                mark==Mark::DeepSeek || mark==Mark::Claude) {
                icon=QIcon(Resource(mark));
            } else {
                icon=theme_contrast::ThemedIcon(Resource(mark),ink_,disabled_);
            }
        }
        return icon;
    }

private:
    static QString Resource(Mark mark)
    {
        switch (mark) {
        case Mark::OpenAI: return QStringLiteral(":/okuflow/providers/openai.svg");
        case Mark::Claude: return QStringLiteral(":/okuflow/providers/claude.svg");
        case Mark::Grok: return QStringLiteral(":/okuflow/providers/grok.svg");
        case Mark::Antigravity: return QStringLiteral(":/okuflow/providers/antigravity.svg");
        case Mark::OpenCode: return QStringLiteral(":/okuflow/providers/opencode.svg");
        case Mark::Gemini: return QStringLiteral(":/okuflow/providers/gemini.svg");
        case Mark::Mistral: return QStringLiteral(":/okuflow/providers/mistral.svg");
        case Mark::Meta: return QStringLiteral(":/okuflow/providers/meta.svg");
        case Mark::DeepSeek: return QStringLiteral(":/okuflow/providers/deepseek.svg");
        case Mark::Qwen: return QStringLiteral(":/okuflow/providers/qwen.svg");
        case Mark::Local: return QStringLiteral(":/okuflow/icons/chat-agent.svg");
        case Mark::Search: return QStringLiteral(":/okuflow/icons/search.svg");
        }
        return {};
    }
    QColor ink_,disabled_;
    QHash<Mark,QIcon> icons_;
};
} // namespace okuflow::assistant_icons
