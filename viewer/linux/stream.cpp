#include "viewer_session.h"
#include <p2premote/lan_device.h>
#include "tcp_tunnel.h"
#include "video_surface.h"
#include "plugin_host.h"
#include "plugin_platform.h"
#include <p2premote/core_api.h>
#include <p2premote/lan_trust.h>
#include <p2premote/machine_auth.h>
#include <p2premote/session_policy.h>

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTextStream>
#include <QWidget>

#include <openssl/crypto.h>

#include <cstring>
#include <deque>
#include <utility>

using namespace p2premote;

struct p2p_stream {
    struct Lan {
        QString host, code;
        quint16 port{};
        std::string expected_id{};
    };

    explicit p2p_stream(QWidget* widget) : video(widget) {
        if (video) attachVideoSession(video, &session);
        session.frameReady = [this] {
            events |= P2P_STREAM_EVENT_PRESENT;
            if (video) notifyVideoFrameReady(video);
        };
        session.cursorChanged = [this](DecodedCursor cursor) {
            if (video) setVideoCursor(video, std::move(cursor));
        };
        session.statusChanged = [this](const QString& text) {
            status = text;
            events |= P2P_STREAM_EVENT_SESSION;
            const int next_state = p2p_stream_state(this);
            if (video && next_state != last_video_state && (next_state == P2P_STOPPED || next_state == P2P_RECONNECTING)) {
                attachVideoSession(video, &session);
            }
            last_video_state = next_state;
        };
    }

    ~p2p_stream() {
        if (video) {
            setVideoFullscreenCallback(video, {});
            attachVideoSession(video, nullptr);
        }
        session.cursorChanged = {};
        session.statusChanged = {};
        session.close();
    }

    QWidget* video{};
    ViewerSession session;
    std::optional<Lan> lan;
    std::optional<CloudConnection> machine;
    const p2p_account* account{};
    QString device;
    std::string stun;
    bool stun_only{};
    bool diagnostics{};
    bool started{};
    int last_video_state{P2P_IDLE};
    int quality{P2P_1080P}, bitrate{P2P_AUTOMATIC};
    QString status;
    QByteArray status_utf8, notice_utf8, ice_protocol_utf8;
    PluginNotice current_notice;
    QByteArray current_notice_utf8;
    int reported_state{P2P_IDLE};
    bool reported_input{};
    uint32_t events{};
    PluginOverlaySnapshot overlays;
    std::vector<PluginMenuItem> menu;
    std::deque<PluginUiCommand> commands;
    PluginUiCommand current_command;
    AgentSummary summary;
    std::vector<p2premote::TunnelRuleSnapshot> tunnel_rules;
};

namespace {

int fail(const QString& message) {
    setCoreError(message);
    return P2P_ERROR;
}

QString fromWide(const wchar_t* text) { return text ? QString::fromWCharArray(text) : QString{}; }

} // namespace

namespace {

p2p_stream* createCloud(const p2p_account* account, int32_t host, const QString& device, QWidget* video,
    const char* stun, bool stun_only, bool diagnostics) {
    if (host || device.isEmpty() || !cloudConnection(account)) {
        fail(QStringLiteral("请登录后选择远程设备"));
        return nullptr;
    }
    auto stream = std::make_unique<p2p_stream>(video);
    stream->account = account;
    stream->device = device;
    if (stun) stream->stun = stun;
    stream->stun_only = stun_only;
    stream->diagnostics = diagnostics;
    return stream.release();
}

p2p_stream* createLan(int32_t host, QWidget* video, const QString& address, const QString& code, quint16 port) {
    if (host || address.isEmpty()) {
        fail(QStringLiteral("请输入远程设备地址"));
        return nullptr;
    }
    auto stream = std::make_unique<p2p_stream>(video);
    stream->lan = p2p_stream::Lan{address, code, port ? port : static_cast<quint16>(P2P_LAN_DEFAULT_PORT)};
    return stream.release();
}

bool resolveVideoParent(const p2p_render_target_v2* target, QWidget*& video) {
    if (!target || (target->kind == P2P_RENDER_TARGET_NONE && !target->native_target)) return true;
    if (target->kind != P2P_RENDER_TARGET_QT_VIDEO_SURFACE || !target->native_target) {
        fail(QStringLiteral("此平台不支持指定的视频渲染目标"));
        return false;
    }
    video = reinterpret_cast<QWidget*>(target->native_target);
    return true;
}

p2p_stream* bindFullscreen(p2p_stream* stream, const p2p_render_target_v2* target) {
    if (stream && stream->video && target && target->request_fullscreen) {
        setVideoFullscreenCallback(stream->video, [invoke = target->request_fullscreen, context = target->context] {
            invoke(context);
        });
    }
    return stream;
}

int32_t closeStream(p2p_stream* stream, const QString& reason) {
    if (!stream) return P2P_ERROR;
    stream->session.close();
    if (!reason.isEmpty()) stream->status = reason;
    stream->events |= P2P_STREAM_EVENT_SESSION;
    stream->commands.clear();
    return P2P_OK;
}

} // namespace

p2p_stream* p2p_stream_create_v2(const p2p_account* account, int32_t host, const char* device,
    const p2p_render_target_v2* target, const p2p_connection_options_v2* options) {
    QWidget* video{};
    if (!resolveVideoParent(target, video)) return nullptr;
    if (device && !QByteArrayView(device).isValidUtf8()) {
        fail(QStringLiteral("输入必须使用有效的 UTF-8"));
        return nullptr;
    }
    return bindFullscreen(createCloud(account, host, QString::fromUtf8(device), video, options ? options->stun_url : nullptr,
        options && options->stun_only, options && options->diagnostics), target);
}

p2p_stream* p2p_stream_create_lan_v2(int32_t host, const p2p_render_target_v2* target, const p2p_lan_options_v2* options) {
    QWidget* video{};
    if (!resolveVideoParent(target, video)) return nullptr;
    if (!options || !options->host_address) {
        fail(QStringLiteral("请输入远程设备地址"));
        return nullptr;
    }
    if (!QByteArrayView(options->host_address).isValidUtf8() ||
        (options->access_code && !QByteArrayView(options->access_code).isValidUtf8())) {
        fail(QStringLiteral("输入必须使用有效的 UTF-8"));
        return nullptr;
    }
    if (!ValidLanAccessCode(options->access_code ? options->access_code : "")) {
        fail(QStringLiteral("请输入 6 至 64 位局域网验证码"));
        return nullptr;
    }
    return bindFullscreen(createLan(host, video, QString::fromUtf8(options->host_address),
        QString::fromUtf8(options->access_code), options->port), target);
}

const char* p2p_stream_lan_pairing_code(const p2p_stream* stream) {
    if (!stream || stream->session.lanPairingCode().empty()) return nullptr;
    return stream->session.lanPairingCode().c_str();
}

p2p_stream* p2p_stream_create_machine_v1(int32_t, const p2p_render_target_v2*,
    const p2p_machine_options_v1*, const p2p_connection_options_v2*) {
    fail(QStringLiteral("请先登录公网服务的账号"));
    return nullptr;
}

p2p_stream* p2p_stream_create_machine_viewer(const p2p_account* account, const p2p_render_target_v2* target,
    const p2p_machine_options_v1* machine, const p2p_connection_options_v2* options) {
    QWidget* video{};
    if (!resolveVideoParent(target, video)) return nullptr;
    if (!machine || !video) {
        fail(QStringLiteral("请选择机器号和视频窗口"));
        return nullptr;
    }
    const std::string_view number = machine->machine_number ? machine->machine_number : "";
    const std::string_view code = machine->access_code ? machine->access_code : "";
    const auto url = machineSignalUrl(QUrl(QString::fromUtf8(machine->server), QUrl::StrictMode));
    const auto* login = cloudConnection(account);
    auto accountOrigin = login ? login->signal_url : QUrl{};
    accountOrigin.setScheme(accountOrigin.scheme() == "wss" ? "https" : "http");
    accountOrigin.setPath("/");
    if (!login || machineSignalUrl(accountOrigin) != url) {
        fail(QStringLiteral("请先登录该公网服务的账号"));
        return nullptr;
    }
    if (!ValidMachineNumber(number) || !ValidMachineCode(code) || url.isEmpty()) {
        fail(QStringLiteral("请输入 HTTPS 服务地址、九位机器号和 8 至 64 位连接码"));
        return nullptr;
    }
    if (machine->relay_only && options && options->stun_only) {
        fail(QStringLiteral("强制中继不能同时启用仅 STUN"));
        return nullptr;
    }
    auto stream = std::make_unique<p2p_stream>(video);
    stream->device = QString::fromUtf8(machine->machine_number);
    auto& connection = stream->machine.emplace();
    connection.signal_url = url;
    connection.token = login->token;
    connection.machine_code = code;
    connection.relay_only = machine->relay_only != 0;
    if (options) {
        if (options->stun_url) connection.stun_override = options->stun_url;
        connection.stun_only = options->stun_only != 0;
    }
    return bindFullscreen(stream.release(), target);
}

int32_t p2p_stream_confirm_lan_host(p2p_stream* stream, int32_t verified) {
    return stream && stream->session.confirmLanHost(verified != 0) ? P2P_OK : P2P_PENDING;
}

int32_t p2p_lan_forget_host(const char* address, uint16_t port) {
    if (!address || !*address) return fail(QStringLiteral("请输入局域网设备地址"));
    try {
        std::filesystem::remove(LanHostPin(lanViewerIdentityDirectory(), address,
            port ? port : static_cast<uint16_t>(P2P_LAN_DEFAULT_PORT)));
        return P2P_OK;
    } catch (const std::exception& error) {
        return fail(QString::fromUtf8(error.what()));
    }
}

void p2p_stream_destroy(p2p_stream* stream) { delete stream; }

int32_t p2p_stream_start(p2p_stream* stream, void*, uint32_t) {
    if (!stream) return P2P_ERROR;
    if (stream->session.isOpen()) return P2P_OK;
    stream->started = true;
    stream->commands.clear();
    if (stream->lan) {
        const auto& target = *stream->lan;
        stream->session.open(target.host, target.port, target.code, target.expected_id);
    } else if (stream->machine) {
        stream->session.openCloud(*stream->machine, stream->device, false);
    } else {
        const auto* connection = cloudConnection(stream->account);
        if (!connection) return fail(QStringLiteral("登录已失效，请重新登录"));
        auto options = tuneCloudIce(*connection, stream->stun, stream->stun_only);
        if (!options) return fail(QStringLiteral("云端会话缺少可用的 STUN 或 TURN 配置"));
        stream->session.openCloud(std::move(*options), stream->device, stream->diagnostics);
    }
    return P2P_OK;
}

int32_t p2p_stream_set_lan_code(p2p_stream* stream, const char* access_code) {
    if (!stream || !stream->lan || (p2p_stream_state(stream) != P2P_IDLE && p2p_stream_state(stream) != P2P_STOPPED) ||
        !ValidLanAccessCode(access_code ? access_code : "")) return P2P_ERROR;
    stream->lan->code.fill(u'\0');
    stream->lan->code = QString::fromUtf8(access_code);
    return P2P_OK;
}

int32_t p2p_lan_device_number(const char* id, char number[10]) {
    if (!id || !number) return P2P_ERROR;
    const auto value = p2premote::LanHostNumber(id);
    if (value.empty()) return P2P_ERROR;
    std::memcpy(number, value.c_str(), 10);
    return P2P_OK;
}

int32_t p2p_stream_expect_lan_device(p2p_stream* stream, const char* id) {
    if (!stream || !stream->lan || !id || !ValidLanHostId(id)) return P2P_ERROR;
    stream->lan->expected_id = id;
    return P2P_OK;
}

const char* p2p_stream_lan_device_id(const p2p_stream* stream) {
    return stream ? stream->session.lanDeviceId().c_str() : "";
}

const char* p2p_stream_lan_device_name(const p2p_stream* stream) {
    return stream ? stream->session.lanDeviceName().c_str() : "";
}

int32_t p2p_stream_set_machine_code(p2p_stream* stream, const char* access_code) {
    const std::string_view code = access_code ? access_code : "";
    if (!stream || !stream->machine || stream->session.isOpen() || !ValidMachineCode(code)) {
        return fail(QStringLiteral("只能更新已断开的机器号连接的连接码"));
    }
    auto& previous = stream->machine->machine_code;
    OPENSSL_cleanse(previous.data(), previous.size());
    previous.assign(code);
    return P2P_OK;
}

int32_t p2p_stream_stop_v2(p2p_stream* stream, const char* reason) {
    if (reason && !QByteArrayView(reason).isValidUtf8()) return fail(QStringLiteral("输入必须使用有效的 UTF-8"));
    return closeStream(stream, QString::fromUtf8(reason));
}

int32_t p2p_stream_quality(p2p_stream* stream, uint32_t quality) {
    if (!stream || quality < P2P_720P || quality > P2P_1440P) return P2P_ERROR;
    stream->quality = quality;
    stream->session.setQuality(stream->quality, stream->bitrate);
    return P2P_OK;
}

int32_t p2p_stream_bitrate(p2p_stream* stream, uint32_t bitrate) {
    if (!stream || bitrate < P2P_ECONOMY || bitrate > P2P_DETAIL) return P2P_ERROR;
    stream->bitrate = bitrate;
    stream->session.setQuality(stream->quality, stream->bitrate);
    return P2P_OK;
}

int32_t p2p_stream_set_media(p2p_stream* stream, uint32_t bitrate_bps, uint32_t fps, uint32_t color) {
    return p2p_stream_set_media_v2(stream, bitrate_bps, fps, color, 0);
}

int32_t p2p_stream_set_media_v2(p2p_stream* stream, uint32_t bitrate_bps, uint32_t fps, uint32_t color,
    int32_t automatic) {
    using namespace p2premote;
    if (!stream || (fps != 30 && fps != 60) || color < P2P_COLOR_STANDARD || color > P2P_COLOR_HDR) return P2P_ERROR;
    const MediaSettings settings{bitrate_bps, static_cast<std::uint8_t>(fps), static_cast<VideoColor>(color), automatic != 0};
    if (!ValidMediaSettings(settings)) return P2P_ERROR;
    stream->session.setMediaSettings(settings);
    return P2P_OK;
}

int32_t p2p_stream_read_media(const p2p_stream* stream, p2p_stream_media_state_v1* state) {
    if (!stream || !state) return P2P_ERROR;
    const auto media = stream->session.mediaState();
    *state = {media.colors_at_30_fps, media.colors_at_60_fps, 0, 0, 0};
    if (media.applied) {
        state->applied_bitrate_bps = media.applied->bitrate;
        state->applied_fps = media.applied->fps;
        state->applied_color = static_cast<std::uint32_t>(media.applied->color);
    }
    return P2P_OK;
}

int32_t p2p_stream_relay_state(const p2p_stream*) { return P2P_RELAY_UNAVAILABLE; }

int32_t p2p_stream_toggle_relay(p2p_stream*) { return fail(QStringLiteral("此会话当前无法切换中转")); }

int32_t p2p_stream_set_audio(p2p_stream* stream, const p2p_audio_options_v1* values) {
    if (!stream || !values) return P2P_ERROR;
    stream->session.setAudio(*values);
    return P2P_OK;
}

int32_t p2p_stream_resize(p2p_stream* stream, int32_t) { return stream ? P2P_OK : P2P_ERROR; }

int32_t p2p_stream_tick(p2p_stream* stream) {
    if (!stream) return P2P_ERROR;
    stream->session.tick();
    return P2P_OK;
}

int32_t p2p_stream_state(const p2p_stream* stream) {
    return stream && stream->started ? stream->session.state() : P2P_IDLE;
}

int32_t p2p_stream_input_ready(const p2p_stream* stream) { return stream && stream->session.canControl(); }

int32_t p2p_stream_snapshot_v2_read(p2p_stream* stream, p2p_stream_snapshot_v2* out) {
    if (!stream || !out) return fail(QStringLiteral("缺少核心接口参数"));
    stream->status_utf8 = stream->status.toUtf8();
    stream->notice_utf8 = stream->session.notice().toUtf8();
    stream->ice_protocol_utf8 = stream->session.iceProtocol();
    const auto& session = stream->session;
    const auto& m = session.metrics();
    const auto decoded = session.decodedFrames();
    const auto* plugins = session.plugins();
    *out = {stream->status_utf8.constData(), "H264 (MiniRTC)", stream->notice_utf8.constData(),
        stream->ice_protocol_utf8.constData(),
        0, 0, decoded, decoded, m.presented, m.width, m.height, m.upload_bps.value_or(0),
        m.download_bps.value_or(0), session.confirmedBitrate(), p2p_stream_state(stream), session.icePath(),
        session.canControl(), session.canControl(), plugins && plugins->HasMenu(), session.srtpActive(), 0, 0,
        m.seconds, m.rtt_ms.value_or(-1), m.loss.value_or(-1), -1, session.drawToPresentMs(), -1,
        m.frame_wait_ms.value_or(-1)};
    return P2P_OK;
}

int32_t p2p_stream_poll_events(p2p_stream* stream, p2p_stream_events_v2* events) {
    if (!stream || !events) return fail(QStringLiteral("缺少核心接口参数"));
    const auto state = p2p_stream_state(stream);
    const auto input = p2p_stream_input_ready(stream) != 0;
    auto ready = std::exchange(stream->events, 0);
    if (state != stream->reported_state || input != stream->reported_input || !stream->commands.empty()) {
        ready |= P2P_STREAM_EVENT_SESSION;
    }
    stream->reported_state = state;
    stream->reported_input = input;
    *events = {ready, state, input};
    return P2P_OK;
}

size_t p2p_stream_read_overlays(p2p_stream* stream) {
    if (!stream) return 0;
    stream->session.overlays()->Read(stream->overlays);
    return stream->overlays.items.size();
}

uint64_t p2p_stream_overlay_revision(const p2p_stream* stream) { return stream ? stream->overlays.revision : 0; }

int32_t p2p_stream_overlay_item(const p2p_stream* stream, size_t index, p2p_overlay_item_v1* item) {
    if (!stream || !item || index >= stream->overlays.items.size()) return P2P_ERROR;
    const auto& entry = stream->overlays.items[index];
    *item = {entry.id.c_str(), entry.plugin_id.c_str(), entry.title.c_str(), entry.text.c_str(),
        static_cast<int32_t>(entry.anchor), entry.priority, entry.font_size, entry.bg_rgb, entry.text_rgb,
        entry.opacity, entry.monospace, entry.visible, entry.default_visible};
    return P2P_OK;
}

size_t p2p_stream_read_menu(p2p_stream* stream) {
    if (!stream) return 0;
    auto* plugins = stream->session.plugins();
    stream->menu = plugins ? plugins->Menu() : std::vector<PluginMenuItem>{};
    return stream->menu.size();
}

int32_t p2p_stream_menu_item(const p2p_stream* stream, size_t index, p2p_menu_item* item) {
    if (!stream || !item || index >= stream->menu.size()) return P2P_ERROR;
    const auto& entry = stream->menu[index];
    *item = {entry.label.c_str(), entry.plugin_id.c_str(), entry.menu.c_str(), entry.menu_title.c_str(),
        entry.path.c_str(), entry.section.c_str(), entry.id, entry.checked ? static_cast<int32_t>(*entry.checked) : -1,
        entry.menu_order, entry.order, entry.toolbar_button};
    return P2P_OK;
}

int32_t p2p_stream_invoke_menu(p2p_stream* stream, uint32_t id) {
    if (stream && stream->session.plugins()) stream->session.plugins()->Invoke(id);
    return P2P_OK;
}

int32_t p2p_stream_poll_notice(p2p_stream* stream, p2p_stream_notice_v1* notice) {
    if (!stream || !notice) return P2P_ERROR;
    *notice = {};
    auto next = stream->session.takeNotice();
    if (!next) return P2P_PENDING;
    auto& item = stream->current_notice;
    item = std::move(*next);
    stream->current_notice_utf8 = QString::fromStdWString(item.text).toUtf8();
    *notice = {stream->current_notice_utf8.constData(), item.source.c_str(), item.detail.c_str(),
        static_cast<int32_t>(item.level), item.toast};
    return P2P_OK;
}

int32_t p2p_stream_poll_ui_command(p2p_stream* stream, p2p_ui_command* command) {
    if (!stream || !command) return P2P_ERROR;
    if (stream->commands.empty()) {
        if (auto* plugins = stream->session.plugins()) {
            for (auto& item : plugins->TakeUiCommands()) stream->commands.push_back(std::move(item));
        }
    }
    if (stream->commands.empty()) return P2P_PENDING;
    auto& item = stream->current_command;
    item = std::move(stream->commands.front());
    stream->commands.pop_front();
    *command = {item.dialog_id, item.kind.c_str(), item.json.c_str()};
    return P2P_OK;
}

int32_t p2p_stream_send_ui_event(p2p_stream* stream, uint32_t dialog, const char* control,
    const char* event, const char* json) {
    if (!stream || !dialog || !event || !*event || !stream->session.plugins()) return P2P_ERROR;
    stream->session.plugins()->SendUiEvent({dialog, control ? control : "", event, json ? json : ""});
    return P2P_OK;
}

int32_t p2p_plugin_update_config(const char* id, int32_t role, const char* updates) {
    const auto key = QString::fromUtf8(id);
    static const QRegularExpression pattern(QStringLiteral("^[a-zA-Z0-9_-]{1,64}$"));
    const auto json = QJsonDocument::fromJson(updates ? QByteArray(updates) : QByteArray{});
    const auto directory = DefaultPluginSettingsDirectory();
    if (role != P2P_PLUGIN_CONFIG_VIEWER || !pattern.match(key).hasMatch() || !json.isObject() ||
        directory.empty()) return P2P_ERROR;
    PluginSettings settings(directory / (key.toStdString() + ".viewer.json"));
    return settings.merge(json.object()) ? P2P_OK : P2P_ERROR;
}

int32_t p2p_stream_export_csv(p2p_stream* stream, const wchar_t* name) {
    if (!stream || !name || !*name) return fail(QStringLiteral("缺少 CSV 文件路径"));
    QSaveFile file(fromWide(name));
    if (!file.open(QIODevice::WriteOnly)) return fail(file.errorString());
    const auto& stats = stream->session.metrics();
    QTextStream out(&file);
    out << "seconds,width,height,presented,ice_path,rtt_ms,loss_fraction,download_bps,upload_bps,"
           "decoded,decoded_frame_wait_ms,draw_to_present_ms\n"
        << stats.seconds << ',' << stats.width << ',' << stats.height << ',' << stats.presented << ','
        << static_cast<int>(stats.route) << ',' << stats.rtt_ms.value_or(-1) << ',' << stats.loss.value_or(-1) << ','
        << stats.download_bps.value_or(0) << ',' << stats.upload_bps.value_or(0) << ','
        << stream->session.decodedFrames() << ',' << stats.frame_wait_ms.value_or(-1) << ','
        << stream->session.drawToPresentMs() << '\n';
    out.flush();
    return out.status() == QTextStream::Ok && file.commit() ? P2P_OK : fail(file.errorString());
}

uint32_t p2p_stream_request_agent_summary(p2p_stream* stream, int32_t tool) {
    if (!stream || !stream->session.plugins()) return 0;
    if (tool == P2P_AGENT_SYSTEM_INFO) return stream->session.plugins()->RequestAgentSummary(AgentTool::system_info);
    if (tool == P2P_AGENT_SCREEN_SNAPSHOT) return stream->session.plugins()->RequestAgentSummary(AgentTool::screen_snapshot);
    return 0;
}

int32_t p2p_stream_take_agent_summary(p2p_stream* stream, uint32_t id, p2p_agent_summary* out) {
    if (!stream || !out || !stream->session.plugins()) return P2P_ERROR;
    auto summary = stream->session.plugins()->TakeAgentSummary(id);
    if (!summary) return P2P_PENDING;
    stream->summary = std::move(*summary);
    const auto& item = stream->summary;
    *out = {item.status.c_str(), item.snapshot.c_str(), item.image.data(), item.image.size()};
    return P2P_OK;
}

int32_t p2p_stream_cancel_agent_summary(p2p_stream* stream, uint32_t id) {
    if (!stream || !stream->session.plugins()) return P2P_ERROR;
    stream->session.plugins()->CancelAgentSummary(id);
    return P2P_OK;
}

int32_t p2p_stream_tunnel_supported(const p2p_stream* stream) {
    return stream && stream->session.tunnelSupported() ? 1 : 0;
}

uint32_t p2p_stream_tunnel_add(p2p_stream* stream, uint16_t local_port, uint16_t remote_port,
    const char* label, uint16_t* assigned_local_port) {
    return p2p_stream_tunnel_add_at(stream, "127.0.0.1", local_port, "127.0.0.1", remote_port, label, assigned_local_port);
}

uint32_t p2p_stream_tunnel_add_at(p2p_stream* stream, const char* listen_address, uint16_t local_port,
    const char* target_address, uint16_t remote_port, const char* label, uint16_t* assigned_local_port) {
    if (!stream) {
        setCoreError(QStringLiteral("会话指针为空"));
        return 0;
    }
    QString error;
    const std::uint32_t id = stream->session.addTunnelRule(local_port, remote_port,
        label ? QString::fromUtf8(label) : QString{}, &error, assigned_local_port, listen_address ? listen_address : "", target_address ? target_address : "");
    if (id == 0) {
        setCoreError(error.isEmpty() ? QStringLiteral("添加端口转发规则失败") : error);
    }
    return id;
}

int32_t p2p_stream_tunnel_remove(p2p_stream* stream, uint32_t rule_id) {
    if (!stream || !stream->session.removeTunnelRule(rule_id)) return P2P_ERROR;
    return P2P_OK;
}

size_t p2p_stream_tunnel_read(p2p_stream* stream) {
    if (!stream) return 0;
    stream->tunnel_rules = stream->session.tunnelRules();
    return stream->tunnel_rules.size();
}

int32_t p2p_stream_tunnel_addresses(const p2p_stream* stream, size_t index, const char** listen_address,
    const char** target_address) {
    if (!stream || index >= stream->tunnel_rules.size() || !listen_address || !target_address) return P2P_ERROR;
    const auto& rule = stream->tunnel_rules[index];
    *listen_address = rule.listen_address.c_str();
    *target_address = rule.target_address.c_str();
    return P2P_OK;
}

int32_t p2p_stream_tunnel_item(const p2p_stream* stream, size_t index, p2p_tunnel_rule_v2* item) {
    if (!stream || !item || index >= stream->tunnel_rules.size()) return P2P_ERROR;
    const auto& rule = stream->tunnel_rules[index];
    *item = {};
    item->id = rule.id;
    item->local_port = rule.local_port;
    item->remote_port = rule.remote_port;
    item->active_connections = rule.active_connections;
    item->bytes_sent = rule.bytes_sent;
    item->bytes_received = rule.bytes_received;
    item->listening = rule.listening ? 1 : 0;
    item->label = rule.label.c_str();
    item->last_error = rule.last_error.c_str();
    return P2P_OK;
}
