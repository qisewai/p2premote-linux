#include "app_settings.h"

#include <p2premote/core_api.h>

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

#include <algorithm>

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

void AppSettings::save(const AppSettingsData& next) {
    QSettings s;
    s.setValue(QStringLiteral("ui/theme"), next.theme);
    s.setValue(QStringLiteral("ui/accent"), next.accent);
    s.setValue(QStringLiteral("ui/fontSize"), next.font_size);

    s.setValue(QStringLiteral("general/closeToTray"), next.close_to_tray);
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
    if (data_ != saved) {
        data_ = std::move(saved);
        emit changed(data_);
    }
}

QString AppSettings::pluginConfigDirectory() {
    const auto local_app = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (local_app.isEmpty()) return {};
    return QDir(local_app).filePath(QStringLiteral("P2PRemote/plugin-config"));
}

QVector<PluginSettingSpec> AppSettings::builtInFeatures() {
    QVector<PluginSettingSpec> result;
    const auto root = configRoot(pluginConfigDirectory());
    const auto add = [&](QString id, QString name, QString description) -> PluginSettingSpec& {
        PluginSettingSpec spec;
        spec.id = id;
        spec.name = name;
        spec.description = description;
        spec.enabled = p2premote::ReadPluginRegistration(root, id.toStdString()) == p2premote::PluginRegistration::installed;
        result.append(std::move(spec));
        return result.last();
    };
    add("clipboard-sync", "文本剪贴板", "在主控端与被控端之间同步纯文本。");
    add("file-clipboard", "文件剪贴板", "跨设备复制粘贴文件和文件夹，在粘贴时传输内容。");
    add("file-transfer", "文件传输", "在双栏文件管理器中上传和下载文件，并校验 SHA-256。");
    add("port-forward", "端口转发", "通过当前控制会话转发 TCP 连接。");

    PluginSettingsEntry input;
    input.path = {"远控与媒体", "输入与控制"};
    PluginSettingField locks;
    locks.key = "enabled";
    locks.type = "bool";
    locks.label = "默认启用键盘锁定键状态同步";
    locks.default_value = false;
    input.fields = {locks};
    add("keyboard-sync", "键盘状态同步", "同步 CapsLock 和 NumLock 的状态。").entries.append(input);
    PluginSettingField reply;
    reply.key = "template";
    reply.type = "string";
    reply.label = "常用回复模板文本";
    reply.default_value = reply.placeholder = "您好，已收到。";
    input.fields = {reply};
    add("shortcut-macros", "快捷输入", "向远端发送快捷键和常用回复。").entries.append(input);

    auto& overlay = add("connection-status", "画面浮层", "在远程画面上显示连接状态和会话秒表。");
    for (bool clock : {false, true}) {
        const QString prefix = clock ? "clock_" : "";
        PluginSettingsEntry entry;
        entry.path = {"远控与媒体", "画面浮层"};
        entry.section = clock ? "会话秒表" : "连接状态";
        entry.order = clock ? 20 : 10;
        PluginSettingField size;
        size.key = prefix + "font_size";
        size.type = "int";
        size.label = clock ? "字号" : "浮层字号";
        size.min_value = 9;
        size.max_value = 20;
        size.suffix = " px";
        size.default_value = clock ? 12 : 11;
        PluginSettingField opacity;
        opacity.key = prefix + "opacity";
        opacity.type = "int";
        opacity.label = "不透明度";
        opacity.max_value = 255;
        opacity.default_value = 190;
        PluginSettingField anchor;
        anchor.key = prefix + "anchor";
        anchor.type = "select";
        anchor.label = "显示位置";
        anchor.default_value = QStringLiteral("plugin");
        anchor.options = {{"plugin", "默认位置"}, {"top-left", "左上"}, {"top-center", "上方居中"},
            {"top-right", "右上"}, {"bottom-left", "左下"}, {"bottom-center", "下方居中"}, {"bottom-right", "右下"}};
        entry.fields = {size, opacity, anchor};
        overlay.entries.append(std::move(entry));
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
