#pragma once

#include <p2premote/plugin_registration.h>

#include <QJsonObject>
#include <QObject>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVector>
#include <optional>

enum class VideoBitrateMode { automatic, original, ultra, high, custom };

inline constexpr VideoBitrateMode video_bitrate_modes[]{
    VideoBitrateMode::automatic, VideoBitrateMode::original, VideoBitrateMode::ultra,
    VideoBitrateMode::high, VideoBitrateMode::custom
};

QString videoBitrateLabel(VideoBitrateMode mode);
int videoBitrateMbps(VideoBitrateMode mode, int custom_mbps);

struct AppSettingsData {
    // Appearance
    QString theme{QStringLiteral("dark")};     // "dark" | "midnight" | "light"
    QString accent{QStringLiteral("blue")};    // "blue" | "emerald" | "violet" | "amber"
    int font_size{14};                         // 13 | 14 | 15

    // General
    bool close_to_tray{true};
    bool auto_receive_on_login{true};
    QString default_server;

    // Updates
    bool auto_check_updates{true};
    bool auto_download_updates{true};
    QString update_mirror_url;

    // Stream & Audio defaults
    VideoBitrateMode default_bitrate_mode{VideoBitrateMode::automatic};
    int custom_bitrate_mbps{14};
    int default_fps{60};
    bool show_diagnostics{true};
    bool speaker_enabled{true};
    int speaker_volume{100};       // 25 | 50 | 75 | 100
    bool mic_fallback{true};

    bool operator==(const AppSettingsData&) const = default;
};

struct PluginSettingField {
    struct Condition {
        QString key;
        QJsonValue equals;
    };

    QString key;
    QString type;
    QString label;
    QString description;
    QString placeholder;
    QString suffix;
    bool secret{};
    QVariant default_value;
    double min_value{0.0};
    double max_value{100.0};
    double step_value{1.0};
    int decimals{1};
    QVector<QPair<QString, QString>> options; // (value, label)
    std::optional<Condition> visible_when;
    std::optional<Condition> enabled_when;
};

struct PluginSettingsEntry {
    QStringList path;
    QString section;
    std::optional<QString> description;
    int order{50};
    bool host_config{};
    QVector<PluginSettingField> fields;
};

struct PluginSettingSpec {
    QString id;
    QString name;
    QString version;
    QString description;
    bool enabled{true};
    bool can_enable{true};
    QStringList roles;
    QStringList permissions;
    QVector<PluginSettingsEntry> entries;
};

class AppSettings final : public QObject {
    Q_OBJECT

public:
    static AppSettings& instance();

    const AppSettingsData& data() const noexcept { return data_; }
    void reload();
    void save(const AppSettingsData& next, bool update_server = false);

    static QString pluginsDirectory();
    static QString pluginConfigDirectory();
    static QVector<PluginSettingSpec> discoverPlugins();
    static bool portForwardEnabled();
    static bool setPluginRegistration(const QString& plugin_id, p2premote::PluginRegistration state);
    static QJsonObject loadPluginConfig(const QString& plugin_id, bool host = false);
    static bool savePluginConfig(const QString& plugin_id, const QJsonObject& config, bool host);
    static std::optional<bool> overlayVisibility(const QString& plugin_id);
    static void setOverlayVisibility(const QString& plugin_id, bool visible);

signals:
    void changed(const AppSettingsData& settings);
    void pluginRegistrationChanged(const QString& id, bool enabled);
    void pluginConfigChanged(const QString& plugin_id);

private:
    AppSettings();
    AppSettingsData data_;
};
