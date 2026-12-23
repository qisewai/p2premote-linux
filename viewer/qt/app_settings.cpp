#include "app_settings.h"

#include <p2premote/core_api.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

#include <algorithm>
#include <limits>

namespace {

std::filesystem::path configRoot(const QString& directory) {
#if defined(Q_OS_WIN)
    return directory.toStdWString();
#else
    return directory.toStdString();
#endif
}

bool isValidPluginId(const QString& id) {
    if (id.isEmpty() || id.size() > 32) return false;
    for (const QChar ch : id) {
        const bool ok = (ch >= QLatin1Char('a') && ch <= QLatin1Char('z'))
            || (ch >= QLatin1Char('0') && ch <= QLatin1Char('9'))
            || ch == QLatin1Char('-') || ch == QLatin1Char('_');
        if (!ok) return false;
    }
    return true;
}

QVariant jsonToVariant(const QJsonValue& value, const QString& type) {
    if (type == QStringLiteral("bool")) return value.toBool(false);
    if (type == QStringLiteral("int") || type == QStringLiteral("slider")) return value.toInt(0);
    if (type == QStringLiteral("number")) return value.toDouble(0.0);
    return value.toString();
}

std::optional<PluginSettingField::Condition> settingCondition(const QJsonValue& value) {
    const auto condition = value.toObject();
    const auto key = condition.value(QStringLiteral("key")).toString();
    const auto equals = condition.value(QStringLiteral("equals"));
    if (!isValidPluginId(key) || !(equals.isBool() || equals.isDouble() || equals.isString())) return std::nullopt;
    return PluginSettingField::Condition{key, equals};
}

QStringList legacySettingsPath(const QJsonObject& ui) {
    const auto mode = ui.value(QStringLiteral("mode")).toString();
    const auto page = ui.value(QStringLiteral("page")).toString();
    if (mode == QStringLiteral("embed")) {
        if (page == QStringLiteral("appearance")) return {QStringLiteral("外观"), QStringLiteral("主题与配色")};
        if (page == QStringLiteral("general")) return {QStringLiteral("常规"), QStringLiteral("使用与窗口")};
        if (page == QStringLiteral("stream-audio")) return {QStringLiteral("远控与媒体"), QStringLiteral("画面与画质")};
    }
    const auto title = ui.value(QStringLiteral("page_title")).toString().trimmed();
    if (mode != QStringLiteral("page") || !isValidPluginId(page) || title.isEmpty() || title.size() > 64) return {};
    const auto group = ui.value(QStringLiteral("nav_group")).toString(QStringLiteral("软件设置"));
    if (group == QStringLiteral("插件与扩展")) return {group, title};
    if (group != QStringLiteral("软件设置")) return {};
    if (page == QStringLiteral("overlays") || page == QStringLiteral("input")) return {QStringLiteral("远控与媒体"), title};
    return {QStringLiteral("常规"), title};
}

void readSettingsEntries(const QJsonObject& manifest, PluginSettingSpec& spec) {
    const auto entries = manifest.value(QStringLiteral("settings_entries"));
    QJsonArray declarations = entries.toArray();
    if (entries.isUndefined()) {
        auto legacy = manifest.value(QStringLiteral("settings_ui")).toObject();
        if (!legacy.isEmpty()) {
            const auto path = legacySettingsPath(legacy);
            if (path.isEmpty()) return;
            legacy.insert(QStringLiteral("path"), QJsonArray::fromStringList(path));
        }
        legacy.insert(QStringLiteral("fields"), manifest.value(QStringLiteral("settings")));
        declarations.append(legacy);
    }

    QSet<QString> viewer_keys;
    QSet<QString> host_keys;
    for (const auto& value : declarations) {
        const auto declaration = value.toObject();
        const auto role = declaration.value(QStringLiteral("role")).toString(QStringLiteral("viewer"));
        PluginSettingsEntry entry;
        entry.host_config = role == QStringLiteral("host");
        if ((role != QStringLiteral("viewer") && !entry.host_config) || !spec.roles.contains(role)) continue;
#if !defined(Q_OS_WIN)
        if (entry.host_config) continue;
#endif
        const auto path = declaration.value(QStringLiteral("path"));
        if (!path.isUndefined() && !path.isArray()) continue;
        const auto elements = path.toArray();
        if (elements.size() > 2) continue;
        for (const auto& element : elements) {
            const auto label = element.toString().trimmed();
            if (label.isEmpty() || label.size() > 64) break;
            entry.path.append(label);
        }
        if (entry.path.size() != elements.size()) continue;
        entry.section = declaration.value(QStringLiteral("section")).toString().trimmed();
        if (entry.section.isEmpty()) entry.section = spec.name;
        const auto description = declaration.value(QStringLiteral("description"));
        if (description.isString()) entry.description = description.toString().trimmed();
        entry.order = std::clamp(declaration.value(QStringLiteral("order")).toInt(50), -10000, 10000);
        auto& keys = entry.host_config ? host_keys : viewer_keys;
        for (const auto& item : declaration.value(QStringLiteral("fields")).toArray()) {
            if (!item.isObject()) continue;
            const auto f = item.toObject();
            PluginSettingField field;
            field.key = f.value(QStringLiteral("key")).toString();
            field.type = f.value(QStringLiteral("type")).toString(QStringLiteral("string"));
            field.label = f.value(QStringLiteral("label")).toString(field.key);
            if (field.type != QStringLiteral("notice")) {
                if (!isValidPluginId(field.key) || keys.contains(field.key)) continue;
                keys.insert(field.key);
            }
            field.description = f.value(QStringLiteral("description")).toString();
            field.placeholder = f.value(QStringLiteral("placeholder")).toString();
            field.suffix = f.value(QStringLiteral("suffix")).toString();
            field.secret = f.value(QStringLiteral("secret")).toBool(false);
            if (field.secret && field.type == QStringLiteral("textarea")) field.type = QStringLiteral("string");
            field.default_value = jsonToVariant(f.value(QStringLiteral("default")), field.type);
            field.min_value = f.value(QStringLiteral("min")).toDouble(0.0);
            field.max_value = f.value(QStringLiteral("max")).toDouble(100.0);
            field.step_value = f.value(QStringLiteral("step")).toDouble(1.0);
            if (field.type == QStringLiteral("int") || field.type == QStringLiteral("slider")) {
                constexpr double minimum = std::numeric_limits<int>::min();
                constexpr double maximum = std::numeric_limits<int>::max();
                field.min_value = std::clamp(field.min_value, minimum, maximum);
                field.max_value = std::clamp(field.max_value, minimum, maximum);
                field.step_value = std::clamp(field.step_value, 1.0, maximum);
            }
            field.max_value = std::max(field.min_value, field.max_value);
            field.decimals = std::clamp(f.value(QStringLiteral("decimals")).toInt(1), 0, 4);
            field.visible_when = settingCondition(f.value(QStringLiteral("visible_when")));
            field.enabled_when = settingCondition(f.value(QStringLiteral("enabled_when")));
            for (const auto& opt : f.value(QStringLiteral("options")).toArray()) {
                if (opt.isObject()) {
                    const auto option = opt.toObject();
                    const auto value = option.value(QStringLiteral("value")).toString();
                    field.options.append({value, option.value(QStringLiteral("label")).toString(value)});
                } else if (opt.isString()) {
                    field.options.append({opt.toString(), opt.toString()});
                }
            }
            entry.fields.append(std::move(field));
        }
        if (!entry.fields.isEmpty()) spec.entries.append(std::move(entry));
    }
}

} // namespace

QString videoBitrateLabel(VideoBitrateMode mode) {
    switch (mode) {
    case VideoBitrateMode::original: return QStringLiteral("原画 30 Mbps");
    case VideoBitrateMode::ultra: return QStringLiteral("超清 14 Mbps");
    case VideoBitrateMode::high: return QStringLiteral("高清 8 Mbps");
    case VideoBitrateMode::custom: return QStringLiteral("自定义");
    }
    return {};
}

int videoBitrateMbps(VideoBitrateMode mode, int custom_mbps) {
    switch (mode) {
    case VideoBitrateMode::high: return 8;
    case VideoBitrateMode::ultra: return 14;
    case VideoBitrateMode::custom: return std::clamp(custom_mbps, 2, 30);
    case VideoBitrateMode::original: return 30;
    }
    return 30;
}

AppSettings& AppSettings::instance() {
    static AppSettings s;
    return s;
}

AppSettings::AppSettings() {
    reload();
}

void AppSettings::reload() {
    QSettings s;
    AppSettingsData next;
    next.theme = s.value(QStringLiteral("ui/theme"), QStringLiteral("dark")).toString();
    if (next.theme != QStringLiteral("dark") && next.theme != QStringLiteral("midnight")
        && next.theme != QStringLiteral("light")) {
        next.theme = QStringLiteral("dark");
    }
    next.accent = s.value(QStringLiteral("ui/accent"), QStringLiteral("blue")).toString();
    if (next.accent != QStringLiteral("blue") && next.accent != QStringLiteral("emerald")
        && next.accent != QStringLiteral("violet") && next.accent != QStringLiteral("amber")) {
        next.accent = QStringLiteral("blue");
    }
    next.font_size = std::clamp(s.value(QStringLiteral("ui/fontSize"), 14).toInt(), 12, 18);

    next.close_to_tray = s.value(QStringLiteral("general/closeToTray"), true).toBool();
    next.auto_receive_on_login = s.value(QStringLiteral("general/autoReceiveOnLogin"), true).toBool();
    next.default_server = s.value(QStringLiteral("lastServer"), QString{}).toString();

    next.auto_check_updates = s.value(QStringLiteral("updater/autoCheck"), true).toBool();
    next.auto_download_updates = s.value(QStringLiteral("updater/autoDownload"), true).toBool();
    next.update_mirror_url = s.value(QStringLiteral("updater/mirrorUrl"), QString{}).toString();

    const auto mode_key = QStringLiteral("stream/defaultBitrateMode");
    if (s.contains(mode_key)) {
        next.default_bitrate_mode = static_cast<VideoBitrateMode>(
            s.value(mode_key).toInt());
        if (next.default_bitrate_mode < VideoBitrateMode::original || next.default_bitrate_mode > VideoBitrateMode::custom)
            next.default_bitrate_mode = VideoBitrateMode::ultra;
        next.custom_bitrate_mbps = std::clamp(s.value(QStringLiteral("stream/customBitrateMbps"), 14).toInt(), 2, 30);
    } else {
        const auto previous = s.value(QStringLiteral("stream/defaultBitrate"), 1).toInt();
        if (previous == 0 || previous == 2) {
            next.default_bitrate_mode = VideoBitrateMode::custom;
            next.custom_bitrate_mbps = previous == 0 ? 2 : 24;
        }
    }
    next.default_fps = s.value(QStringLiteral("stream/defaultFps"), 60).toInt() == 30 ? 30 : 60;
    next.show_diagnostics = s.value(QStringLiteral("stream/showDiagnostics"), true).toBool();
    next.speaker_enabled = s.value(QStringLiteral("audio/speakerEnabled"), true).toBool();
    next.speaker_volume = std::clamp(s.value(QStringLiteral("audio/speakerVolume"), 100).toInt(), 25, 100);
    next.mic_fallback = s.value(QStringLiteral("audio/micFallback"), true).toBool();
    data_ = std::move(next);
}

void AppSettings::save(const AppSettingsData& next, bool update_server) {
    QSettings s;
    s.setValue(QStringLiteral("ui/theme"), next.theme);
    s.setValue(QStringLiteral("ui/accent"), next.accent);
    s.setValue(QStringLiteral("ui/fontSize"), next.font_size);

    s.setValue(QStringLiteral("general/closeToTray"), next.close_to_tray);
    s.setValue(QStringLiteral("general/autoReceiveOnLogin"), next.auto_receive_on_login);
    const auto server_key = QStringLiteral("lastServer");
    if (update_server) {
        const auto server = next.default_server.trimmed();
        if (server.isEmpty()) s.remove(server_key);
        else s.setValue(server_key, server);
    }
    s.setValue(QStringLiteral("updater/autoCheck"), next.auto_check_updates);
    s.setValue(QStringLiteral("updater/autoDownload"), next.auto_download_updates);
    s.setValue(QStringLiteral("updater/mirrorUrl"), next.update_mirror_url.trimmed());

    s.setValue(QStringLiteral("stream/defaultBitrateMode"), static_cast<int>(next.default_bitrate_mode));
    s.setValue(QStringLiteral("stream/customBitrateMbps"), std::clamp(next.custom_bitrate_mbps, 2, 30));
    s.setValue(QStringLiteral("stream/defaultFps"), next.default_fps);
    s.setValue(QStringLiteral("stream/showDiagnostics"), next.show_diagnostics);
    s.setValue(QStringLiteral("audio/speakerEnabled"), next.speaker_enabled);
    s.setValue(QStringLiteral("audio/speakerVolume"), std::clamp(next.speaker_volume, 25, 100));
    s.setValue(QStringLiteral("audio/micFallback"), next.mic_fallback);
    s.sync();

    auto saved = next;
    saved.default_server = s.value(server_key).toString();
    if (data_ != saved) {
        data_ = std::move(saved);
        emit changed(data_);
    }
}

QString AppSettings::pluginsDirectory() {
    const auto app_dir = QCoreApplication::applicationDirPath();
    const auto beside_exe = QDir(app_dir).filePath(QStringLiteral("plugins"));
    if (QFileInfo(beside_exe).isDir()) return beside_exe;
#if defined(P2PREMOTE_LINUX_PLUGIN_DIR)
    const auto installed = QStringLiteral(P2PREMOTE_LINUX_PLUGIN_DIR);
    if (QFileInfo(installed).isDir()) return installed;
#endif
    return QDir::current().filePath(QStringLiteral("plugins"));
}

QString AppSettings::pluginConfigDirectory() {
    const auto local_app = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (local_app.isEmpty()) return {};
    return QDir(local_app).filePath(QStringLiteral("P2PRemote/plugin-config"));
}

QVector<PluginSettingSpec> AppSettings::discoverPlugins() {
    QVector<PluginSettingSpec> result;
    const QDir root(pluginsDirectory());
    if (!root.exists()) return result;

    const auto entries = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    const auto config_root = configRoot(pluginConfigDirectory());
    for (const auto& dir_name : entries) {
        if (!isValidPluginId(dir_name)) continue;
        const auto registration = p2premote::ReadPluginRegistration(config_root, dir_name.toStdString());
        if (registration == p2premote::PluginRegistration::removed) continue;
        QFile file(root.filePath(dir_name + QStringLiteral("/plugin.json")));
        if (!file.open(QIODevice::ReadOnly)) continue;
        const auto doc = QJsonDocument::fromJson(file.read(32 * 1024));
        if (!doc.isObject()) continue;
        const auto obj = doc.object();

        PluginSettingSpec spec;
        spec.id = obj.value(QStringLiteral("id")).toString();
        if (spec.id != dir_name) continue;
        spec.name = obj.value(QStringLiteral("name")).toString().trimmed();
        if (spec.name.isEmpty()) spec.name = spec.id;
        spec.version = obj.value(QStringLiteral("version")).toString(QStringLiteral("1.0.0"));
        spec.description = obj.value(QStringLiteral("description")).toString();
        spec.can_enable = obj.value(QStringLiteral("enabled")).toBool(false);
        spec.enabled = spec.can_enable && registration == p2premote::PluginRegistration::installed;

        for (const auto& r : obj.value(QStringLiteral("roles")).toArray()) {
            if (r.isString()) spec.roles.append(r.toString());
        }
        for (const auto& p : obj.value(QStringLiteral("permissions")).toArray()) {
            if (p.isString()) spec.permissions.append(p.toString());
        }

        readSettingsEntries(obj, spec);
        result.append(std::move(spec));
    }
    return result;
}

bool AppSettings::portForwardEnabled() {
    return p2premote::ReadPluginRegistration(configRoot(pluginConfigDirectory()), "port-forward") ==
        p2premote::PluginRegistration::installed;
}

bool AppSettings::setPluginRegistration(const QString& plugin_id, p2premote::PluginRegistration state) {
    using p2premote::PluginRegistration;
    if (!isValidPluginId(plugin_id)) return false;
    const auto dir = pluginConfigDirectory();
    if (dir.isEmpty() || !QDir().mkpath(dir)) return false;
    const auto path = p2premote::PluginRegistrationFile({}, plugin_id.toStdString());
    QSaveFile file(QDir(dir).filePath(QString::fromStdString(path.string())));
    const QByteArray value = state == PluginRegistration::removed ? "removed"
        : state == PluginRegistration::disabled ? "disabled" : "installed";
    if (!file.open(QIODevice::WriteOnly) || file.write(value) != value.size() || !file.commit()) return false;
    emit instance().pluginRegistrationChanged(plugin_id, state == PluginRegistration::installed);
    return true;
}

QJsonObject AppSettings::loadPluginConfig(const QString& plugin_id, bool host) {
    if (!isValidPluginId(plugin_id)) return {};
    const auto dir = pluginConfigDirectory();
    if (dir.isEmpty()) return {};
    const auto extension = host ? QStringLiteral(".host.json") : QStringLiteral(".viewer.json");
    const auto read = [&](const QString& id) {
        QFile file(QDir(dir).filePath(id + extension));
        if (!file.open(QIODevice::ReadOnly)) return QJsonObject{};
        return QJsonDocument::fromJson(file.read(16 * 1024)).object();
    };
    auto config = read(plugin_id);
    if (!host && plugin_id == QStringLiteral("connection-status")) {
        const auto legacy = read(QString::fromLatin1(p2premote::retired_stopwatch_plugin));
        for (const auto& key : {QStringLiteral("font_size"), QStringLiteral("opacity"), QStringLiteral("anchor")}) {
            const auto clock_key = QStringLiteral("clock_") + key;
            if (!config.contains(clock_key) && legacy.contains(key)) config.insert(clock_key, legacy.value(key));
        }
    }
    return config;
}

bool AppSettings::savePluginConfig(const QString& plugin_id, const QJsonObject& updates, bool host) {
    const auto data = QJsonDocument(updates).toJson(QJsonDocument::Compact);
    const auto role = host ? P2P_PLUGIN_CONFIG_HOST : P2P_PLUGIN_CONFIG_VIEWER;
    if (p2p_plugin_update_config(plugin_id.toUtf8().constData(), role, data.constData()) != P2P_OK) return false;
    if (!host) emit instance().pluginConfigChanged(plugin_id);
    return true;
}

std::optional<bool> AppSettings::overlayVisibility(const QString& plugin_id) {
    if (!isValidPluginId(plugin_id)) return std::nullopt;
    const auto value = QSettings().value(QStringLiteral("overlay/%1/visible").arg(plugin_id));
    return value.isValid() ? std::optional<bool>(value.toBool()) : std::nullopt;
}

void AppSettings::setOverlayVisibility(const QString& plugin_id, bool visible) {
    if (!isValidPluginId(plugin_id)) return;
    QSettings().setValue(QStringLiteral("overlay/%1/visible").arg(plugin_id), visible);
    emit instance().pluginConfigChanged(plugin_id);
}
