#pragma once

#include "app_settings.h"
#include "frameless_chrome.h"

#include <QJsonValue>
#include <QVector>

#include <functional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QSlider;
class QStackedWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QVBoxLayout;
class UpdateClient;

class SettingsDialog final : public FramelessDialog {
    Q_OBJECT

public:
    using RegistrationResult = std::function<void(QString)>;
    using RegistrationWriter = std::function<void(const QString&, p2premote::PluginRegistration, RegistrationResult)>;
    explicit SettingsDialog(QWidget* parent = nullptr, UpdateClient* updater = nullptr, RegistrationWriter writer = {});

private:
    struct PluginFieldBinding {
        PluginSettingField field;
        QWidget* row{};
        QWidget* widget{};
        QJsonValue initial;
        bool reset{};
    };

    struct PluginCardBinding {
        QString id;
        QWidget* card{};
        QScrollArea* plugin_page{};
        QVBoxLayout* plugin_layout{};
        QVBoxLayout* contributed_layout{};
        bool host{};
        QVector<PluginFieldBinding> fields;
    };

    QScrollArea* buildAppearancePage(bool font_page);
    QScrollArea* buildWindowPage();
    QScrollArea* buildAccountPage();
    QScrollArea* buildUpdatePage();
    QScrollArea* buildPicturePage();
    QScrollArea* buildAudioPage();
    QScrollArea* buildOverlayPage();
    QTreeWidgetItem* ensureNavItem(const QStringList& path);
    void addPage(const QStringList& path, QScrollArea* page);
    QScrollArea* addPluginListEntry(QScrollArea* list, const PluginSettingSpec& plugin);
    void addPluginCard(const PluginSettingSpec& spec, const PluginSettingsEntry& entry, QScrollArea* plugin_page);
    void showPage(QTreeWidgetItem* item);
    void showContent(QWidget* page);
    void showPluginConfig(qsizetype index);
    void indexNavigation();
    void filterNavigation(const QString& query);
    void updatePluginConditions();
    static QJsonValue fieldValue(const PluginFieldBinding& binding);
    static void setFieldValue(const PluginFieldBinding& binding, const QJsonValue& value);
    void loadAppControls(const AppSettingsData& data);
    AppSettingsData collectAppSettings() const;
    void previewAppearance();
    bool saveAll();
    void resetAll();

    QTreeWidget* nav_{};
    QLineEdit* search_{};
    QStackedWidget* pages_{};
    QTreeWidgetItem* extensions_{};
    QLabel* no_results_{};
    QLabel* save_hint_{};

    // Appearance controls
    QComboBox* theme_combo_{};
    QComboBox* accent_combo_{};
    QComboBox* font_combo_{};

    // General controls
    QCheckBox* close_to_tray_{};
    QCheckBox* auto_receive_{};
    QLineEdit* default_server_{};
    QString initial_server_;

    // Update controls
    UpdateClient* updater_{};
    RegistrationWriter write_registration_;
    QCheckBox* auto_check_updates_{};
    QCheckBox* auto_download_updates_{};
    QLineEdit* update_mirror_url_{};
    QLabel* update_status_label_{};
    QPushButton* check_update_btn_{};
    void syncUpdateStatus();

    // Stream & Audio controls
    QComboBox* fps_combo_{};
    QComboBox* bitrate_combo_{};
    QSlider* custom_bitrate_{};
    QCheckBox* show_diagnostics_{};
    QCheckBox* speaker_enabled_{};
    QComboBox* volume_combo_{};
    QCheckBox* mic_fallback_{};

    QVector<PluginCardBinding> plugin_cards_;
    bool loading_{};
};
