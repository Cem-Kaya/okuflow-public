#pragma once

#include "okuflow/app/settings_store.hpp"

#include <optional>
#include <functional>
#include <QStringList>

namespace okuflow {

class SettingsController {
public:
    struct StorageOperations {
        std::function<settings::SaveStatus(const QString&, const settings::PersistentSettings&)> saveSettings;
    };
    explicit SettingsController(QString settingsPath = {});
    SettingsController(QString settingsPath, StorageOperations storage);

    const settings::PersistentSettings& Settings() const noexcept;
    settings::PersistentSettings& MutableSettings() noexcept;
    // Last known valid persisted state, separate from live staging. Missing on
    // first run until a commit succeeds.
    const std::optional<settings::PersistentSettings>& LastCommittedSettings() const noexcept;

    // Successful automatic starts initialize index-only legacy profiles once.
    // An existing preferred device survives a temporary fallback.
    bool InitializeLegacyCameraIdentity(int openedIndex, const QString& openedLink);

    settings::AdvancedConfig DecorateLiveConfig(
        settings::AdvancedConfig config) const;
    QString MatchPreset(const settings::AdvancedConfig& current,
                        bool preserveCurrentSelection);
    std::optional<settings::AdvancedConfig> ResolvePreset(
        const QString& presetId) const;
    QString DefaultPromotedPresetName() const;
    std::optional<settings::PresetDefinition> PromoteCurrentConfig(
        settings::AdvancedConfig config, const QString& name);

    bool Save(const settings::AdvancedConfig& current);
    bool SaveModelSelection(const settings::AdvancedConfig& current,const uct::ModelSettings& models);
    QString TakeStartupNotice();
    QString LastError() const;

private:
    void InitializeDefaults();
    void RememberCommittedSettings(const settings::PersistentSettings& value);

    StorageOperations storage_;
    QString settingsPath_;
    settings::PersistentSettings settings_;
    std::optional<settings::PersistentSettings> lastCommittedSettings_;
    QString startupNotice_;
    QString lastError_;
};

} // namespace okuflow
