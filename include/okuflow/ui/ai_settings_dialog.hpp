#pragma once

#if defined(_WIN32) || defined(Q_MOC_RUN)

#include <QDialog>
#include <QJsonArray>
#include <QList>

#include "okuflow/app/settings_store.hpp"

QT_BEGIN_NAMESPACE
class QCheckBox;
class QComboBox;
class QEvent;
class QFormLayout;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QSlider;
class QToolButton;
#if OKUFLOW_HAS_TTS
class QTextToSpeech;
#endif
QT_END_NAMESPACE

namespace okuflow {

// Modal editor for direct Codex and local ACP provider preferences.
class AiSettingsDialog : public QDialog {
    Q_OBJECT
public:
    explicit AiSettingsDialog(const okuflow::settings::AssistiveSettings& initial,
                              QWidget* parent = nullptr);

    okuflow::settings::AssistiveSettings result() const;
    void SetCodexModelCatalog(const QJsonArray& models,
                              const QString& selectedModel);
    void AddAcpAgent(const settings::AcpProfile& preset={});
    void FocusControl();

protected:
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void UpdateProviderFields();
    void RefreshProviderIcons();
    void UpdateFormWrapping();
    void PopulateSpeechVoices();
    void UpdateSpeechRateLabel();
    void ApplySpeechPreviewSettings();
    void PreviewSpeech();
    void UpdateCodexReasoningOptions();
    void EditAcpProfile(int index);
    settings::AcpProfile EditedAcpProfile() const;

    // Carry values outside the active form through result() unchanged.
    okuflow::settings::AssistiveSettings initial_;
    QScrollArea* scrollArea_{};
    QList<QFormLayout*> forms_;
    QLabel* providerHintLabel_{};
    QLabel* restrictedNotice_{};
    QLabel* controlNotice_{};
    QGroupBox* codexGroup_{};
    QGroupBox* permissionsGroup_{};
    QGroupBox* acpGroup_{};
    QComboBox* providerCombo_{};
    QLineEdit* codexPathEdit_{};
    QComboBox* codexModelCombo_{};
    QComboBox* codexReasoningCombo_{};
    QCheckBox* codexInternetCheckbox_{};
    QCheckBox* codexCodingCheckbox_{};
    QCheckBox* agentControlCheckbox_{};
    QCheckBox* externalMcpCheckbox_{};
    QLineEdit* codexWorkspaceEdit_{};
    QPushButton* codexWorkspaceBrowseButton_{};
    QPlainTextEdit* assistantInstructionsEdit_{};
    QToolButton* builtInInstructionsToggle_{};
    QPlainTextEdit* builtInInstructionsEdit_{};
    QJsonArray codexModelCatalog_;
    QString preferredReasoningEffort_;
    QLineEdit* acpExecutableEdit_{};
    QComboBox* acpProfiles_{};
    QLineEdit* acpName_{};
    QPushButton *newAcp_{}, *removeAcp_{};
    std::vector<settings::AcpProfile> profiles_;
    int editingProfile_{};
    QPlainTextEdit* acpArgumentsEdit_{};
    QCheckBox* acpTools_{};
    QPlainTextEdit* promptEdit_{};
    QComboBox* ttsVoiceCombo_{};
    QSlider* ttsRateSlider_{};
    QLabel* ttsRateValueLabel_{};
    QPushButton* ttsPreviewButton_{};
    QString ttsEngine_;
    QString preferredVoiceName_;
    QString preferredVoiceLocale_;
    bool speechVoicesLoaded_{false};
    bool populatingSpeechVoices_{false};
#if OKUFLOW_HAS_TTS
    QTextToSpeech* speechPreview_{};
#endif
    QCheckBox* lectureNotesCheckbox_{};
};

} // namespace okuflow

#endif // _WIN32
