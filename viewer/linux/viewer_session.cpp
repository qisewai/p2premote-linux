#include "port_forward_policy.h"
#include "viewer_session.h"
#include <p2premote/lan_device.h>
#include <p2premote/machine_auth.h>
#include <p2premote/lan_file_channel.h>
#include "audio.h"

#include "minirtc_desktop_video.h"
#include "plugin_host.h"
#include "tcp_tunnel.h"

#include <p2premote/plugin_protocol.h>
#include <p2premote/tunnel_protocol.h>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageAuthenticationCode>
#include <QStandardPaths>
#include <QSslConfiguration>
#include <QSysInfo>
#include <QtEndian>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string_view>
#include <utility>

namespace {

using p2premote::ClassifySignalTermination;
using p2premote::ClassifyViewerSignal;
using p2premote::DecodeInput;
using p2premote::InputKind;
using p2premote::IsLanNonce;
using p2premote::LanProofMessage;
using p2premote::LanProofRole;
using p2premote::ParseSessionMode;
using p2premote::ReconnectWindow;
using p2premote::SessionMode;
using p2premote::SignalTermination;
using p2premote::ViewerSignal;
using p2premote::ViewerSignalStage;

constexpr qsizetype max_frame_bytes = 256 * 1024;
constexpr qsizetype max_signal_bytes = 64 * 1024;
constexpr qsizetype frame_prefix_bytes = sizeof(quint32);
constexpr int ws_ping_interval_ms = 15'000;
constexpr char video_stream[] = "desktop";
constexpr char control_stream[] = "control-v3";
const auto viewer_media_caps = p2premote::StandardVideoCapabilities(2560, 1440, 2560 * 1440, 60);
constexpr char pointer_stream[] = "pointer";
constexpr char cursor_stream[] = "cursor";
constexpr char plugin_stream[] = "plugin";
constexpr char desktop_audio_stream[] = "desktop_audio";
constexpr char microphone_stream[] = "mic_audio";

bool hasSdpChannel(const QString& sdp, const char* channel) {
    const QString suffix = QStringLiteral(" name:") + QString::fromLatin1(channel);
    for (const auto& entry : sdp.split(u'\n', Qt::SkipEmptyParts)) {
        const auto line = entry.trimmed();
        if (line.startsWith(QStringLiteral("a=ssrc:")) && line.endsWith(suffix)) return true;
    }
    return false;
}

QByteArray authenticationMac(const QByteArray& key, const QByteArray& message) {
    return QMessageAuthenticationCode::hash(message, key, QCryptographicHash::Sha256).toHex();
}

bool supportsSession(const QString& sdp, bool diagnostics) {
    bool control{}, plugin{}, other_sender{}, encrypted_data{}, fingerprint{};
    for (const auto& entry : sdp.split(u'\n', Qt::SkipEmptyParts)) {
        const auto line = entry.trimmed();
        control |= line.startsWith("a=ssrc:") && line.endsWith(" name:control-v3");
        if (line.startsWith("a=ssrc:") && line.contains(" name:")) {
            plugin |= line.endsWith(" name:plugin");
            other_sender |= !line.endsWith(" name:plugin");
        }
        encrypted_data |= line == "a=x-minirtc-audio-data-srtp:1";
        fingerprint |= line.startsWith("a=fingerprint:sha-256 ");
    }
    return (diagnostics ? plugin && !other_sender : control) && encrypted_data && fingerprint;
}

TurnMode turnPolicy(const CloudConnection& cloud) {
    bool udp{}, tcp{};
    for (const auto& item : cloud.ice_servers) {
        const auto value = item.toObject().value("urls");
        for (const auto& entry : value.isString() ? QJsonArray{value} : value.toArray()) {
            const auto url = entry.toString();
            if (!url.startsWith("turn:")) continue;
            if (url.endsWith("transport=tcp")) tcp = true;
            else udp = true;
        }
    }
    if (cloud.relay_only) return udp ? TurnForceUdp : TurnForceTcp;
    return udp || tcp ? TurnAutoUdpTcp : TurnDisabled;
}

std::uint64_t monotonicMilliseconds() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

ViewerSession::ViewerSession() : api_(P2PRemoteMiniRtcApi(p2premote::native_minirtc::abi_version)),
    overlay_(std::make_shared<p2premote::PluginOverlays>()) {
    socket_.setReadBufferSize(max_frame_bytes + frame_prefix_bytes);
    socket_.setProtocol(QSsl::TlsV1_2OrLater);
    // The connection-code proof binds the server's certificate to the session.
    socket_.setPeerVerifyMode(QSslSocket::VerifyNone);
    connect(&socket_, &QTcpSocket::readyRead, this, [this] { receiveFrames(); });
    connect(&socket_, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
        if (state_ != State::idle && state_ != State::reconnecting && error != QAbstractSocket::RemoteHostClosedError) {
            recover(QStringLiteral("信令连接失败 · %1").arg(socket_.errorString()));
        }
    });
    connect(&socket_, &QTcpSocket::disconnected, this, [this] {
        if (state_ != State::idle && state_ != State::reconnecting) {
            recover(QStringLiteral("已断开，可以重新连接。"));
        }
    });
    web_socket_.setMaxAllowedIncomingMessageSize(max_frame_bytes);
    web_socket_.setMaxAllowedIncomingFrameSize(max_frame_bytes);
    connect(&web_socket_, &QWebSocket::connected, this, [this] {
        if (!cloud_ || state_ == State::idle || state_ == State::reconnecting) return;
        if (!cloudPeerMatches(cloud_->signal_url, web_socket_.sslConfiguration().peerCertificate())) {
            stop(QStringLiteral("云端信令服务身份校验失败"));
            return;
        }
        const bool machine = !cloud_->machine_code.empty();
        const auto kind = machine ? "join_machine" : diagnostics_ ? "join_diagnostics" : "join_internet";
        if (!sendFrame({{"type", kind}, {"payload", cloud_device_}, {"observers", machine}})) {
            recover(QStringLiteral("无法请求远程会话"));
            return;
        }
        ws_ping_timer_.start();
    });
    connect(&web_socket_, &QWebSocket::textMessageReceived, this, [this](const QString& text) {
        if (state_ == State::idle || state_ == State::reconnecting || !cloud_) return;
        const auto document = QJsonDocument::fromJson(text.toUtf8());
        if (document.isObject()) handleFrame(document.object());
        else stop(QStringLiteral("收到无效的云端信令"));
    });
    connect(&web_socket_, &QWebSocket::disconnected, this, [this] {
        if (cloud_ && state_ != State::idle && state_ != State::reconnecting) {
            recover(QStringLiteral("云端信令已断开"));
        }
    });
    connect(&web_socket_, &QWebSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
        if (cloud_ && state_ != State::idle && state_ != State::reconnecting) {
            const auto detail = error == QAbstractSocket::RemoteHostClosedError
                ? QStringLiteral("云端信令连接已关闭")
                : QStringLiteral("云端信令连接失败 · %1").arg(web_socket_.errorString());
            recover(detail);
        }
    });

    timeout_.setSingleShot(true);
    connect(&timeout_, &QTimer::timeout, this, [this] {
        if (state_ == State::streaming) {
            if (!diagnostics_ && !metrics_.width && statusChanged) {
                statusChanged(QStringLiteral("已连接，但暂未收到被控端画面。"));
            }
            return;
        }
        const auto reason = state_ == State::approval
            ? QStringLiteral("等待被控端授权超时。")
            : (state_ == State::negotiation ? QStringLiteral("媒体协商超时。") : QStringLiteral("连接或认证超时。"));
        if (reconnect_) recover(reason);
        else stop(reason);
    });
    reconnect_timer_.setSingleShot(true);
    connect(&reconnect_timer_, &QTimer::timeout, this, [this] { attemptReconnect(); });
    ws_ping_timer_.setInterval(ws_ping_interval_ms);
    connect(&ws_ping_timer_, &QTimer::timeout, this, [this] {
        if (cloud_ && web_socket_.state() == QAbstractSocket::ConnectedState) {
            web_socket_.ping();
        }
    });
    plugin_timer_.setInterval(50);
    connect(&plugin_timer_, &QTimer::timeout, this, [this] { processPluginActions(); });
    lan_file_timer_.setInterval(15);
    connect(&lan_file_timer_, &QTimer::timeout, this, [this] { flushLanFiles(); });
}

ViewerSession::~ViewerSession() {
    statusChanged = {};
    clearReconnect();
    stop({});
    tunnel_.reset();
}

bool ViewerSession::tunnelSupported() const {
    return state_ == State::streaming && !diagnostics_ && control_allowed_ && tunnel_channel_ && tunnel_ && tunnel_->Enabled();
}

std::uint32_t ViewerSession::addTunnelRule(std::uint16_t local_port, std::uint16_t remote_port,
    const QString& label, QString* error, std::uint16_t* assigned_port,
    std::string listen_address, std::string target_address) {
    if (diagnostics_ || !control_allowed_) {
        if (error) *error = QStringLiteral("当前会话模式不支持端口转发");
        return 0;
    }
    if (!tunnel_channel_ || !tunnel_) {
        if (error) *error = QStringLiteral("当前远端尚未就绪或不支持原生端口转发");
        return 0;
    }
    std::string err;
    const auto utf8_label = label.toUtf8();
    const std::uint32_t id = tunnel_->AddForwardRule(local_port, remote_port,
        std::string(utf8_label.constData(), utf8_label.size()), assigned_port, &err,
        std::move(listen_address), std::move(target_address));
    if (id == 0 && error) *error = QString::fromUtf8(err);
    return id;
}

bool ViewerSession::removeTunnelRule(std::uint32_t rule_id) {
    return tunnel_ && tunnel_->RemoveForwardRule(rule_id);
}

std::vector<p2premote::TunnelRuleSnapshot> ViewerSession::tunnelRules() const {
    return tunnel_ ? tunnel_->Rules() : std::vector<p2premote::TunnelRuleSnapshot>{};
}

std::filesystem::path lanViewerIdentityDirectory() {
    const auto path = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (path.isEmpty()) throw std::runtime_error("无法打开本机局域网身份目录");
    return std::filesystem::path(path.toStdString()) / "lan-viewer";
}

void ViewerSession::open(const QString& host, quint16 port, const QString& code, std::string expected_id) {
    expected_lan_id_ = std::move(expected_id);
    lan_device_id_.clear();
    lan_device_name_.clear();
    if (isOpen()) close();
    else clearReconnect();
    if (!api_) {
        stop(QStringLiteral("MiniRTC 库版本不匹配。"));
        return;
    }
    const auto address = host.trimmed();
    if (address.isEmpty() || !port || (!code.isEmpty() && (code.size() < 6 || code.size() > 64))) {
        stop(QStringLiteral("请输入有效的被控端地址。独立测试主机的验证码为 6 至 64 位。"));
        return;
    }

    const auto key = code.isEmpty() ? QByteArray{} :
        QCryptographicHash::hash(p2premote::lan_access_key_prefix + code.toUtf8(), QCryptographicHash::Sha256);
    openWithKey(address, port, key, false);
}

void ViewerSession::openWithKey(const QString& host, quint16 port, const QByteArray& key, bool reconnecting) {
    if (!api_) {
        stop(QStringLiteral("MiniRTC 库版本不匹配。"));
        return;
    }
    lan_host_ = host;
    lan_port_ = port;
    lan_key_ = key;
    key_ = key;
    metrics_ = {};
    decoded_frames_.store(0, std::memory_order_relaxed);
    draw_to_present_ms_ = 0;
    state_ = State::challenge;
    if (!reconnecting && statusChanged) statusChanged(QStringLiteral("正在连接 %1:%2…").arg(host).arg(port));
    timeout_.start(8000);
    if (!key.isEmpty()) {
        socket_.connectToHost(host, port);
        return;
    }
    using Client = p2premote::LanTrustClient;
    try {
        auto files = std::make_shared<p2premote::LanFileChannel>();
        trusted_lan_ = std::make_unique<Client>(host.toStdString(), port, QSysInfo::machineHostName().toStdString(),
            lanViewerIdentityDirectory(), [this, generation = generation_, files](Client::Event event, std::string text) {
                QMetaObject::invokeMethod(this, [this, generation, event, text = std::move(text), files] {
                    if (generation != generation_) return;
                    if (event == Client::Event::file_frame) {
                        if (lan_files_ && plugins_ && p2premote::IsFileTransferFrame(text)) plugins_->Receive(text);
                        return;
                    }
                    const auto status = QString::fromStdString(text);
                    switch (event) {
                    case Client::Event::confirm_host:
                        lan_pairing_code_ = text;
                        [[fallthrough]];
                    case Client::Event::waiting:
                        state_ = State::approval;
                        timeout_.start(34000);
                        if (statusChanged) statusChanged(lan_pairing_code_.empty()
                            ? QStringLiteral("请让被控端确认连接。核对数字 %1。").arg(status)
                            : QStringLiteral("请核对两端的配对数字，并在被控端确认。"));
                        break;
                    case Client::Event::accepted_file_tcp:
                        lan_files_ = files;
                        [[fallthrough]];
                    case Client::Event::accepted:
                        lan_pairing_code_.clear();
                        accept(status);
                        break;
                    case Client::Event::message: {
                        const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(text));
                        if (doc.isObject()) handleFrame(doc.object());
                        else stop(QStringLiteral("收到无效的局域网信令。"));
                        break;
                    }
                    case Client::Event::denied: stop(status); break;
                    case Client::Event::lost: recover(status); break;
                    case Client::Event::file_frame: break;
                    }
                }, Qt::QueuedConnection);
            }, !reconnecting, files);
    } catch (const std::exception& error) {
        stop(QString::fromUtf8(error.what()));
    }
}

void ViewerSession::openCloud(CloudConnection connection, const QString& device, bool diagnostics) {
    if (isOpen()) close();
    else clearReconnect();
    openCloudInternal(std::move(connection), device, diagnostics, false);
}

void ViewerSession::openCloudInternal(CloudConnection connection, const QString& device, bool diagnostics,
    bool reconnecting) {
    if (web_socket_.state() != QAbstractSocket::UnconnectedState) web_socket_.abort();
    if (!api_) {
        stop(QStringLiteral("MiniRTC 库版本不匹配。"));
        return;
    }
    diagnostics_ = diagnostics;
    cloud_ = std::move(connection);
    machine_proof_sent_ = false;
    if (!cloud_->machine_code.empty()) cloud_->ice_servers = {};
    cloud_device_ = device;
    metrics_ = {};
    decoded_frames_.store(0, std::memory_order_relaxed);
    draw_to_present_ms_ = 0;
    state_ = State::approval;
    if (!reconnecting && statusChanged) statusChanged(QStringLiteral("正在连接云端信令…"));
    timeout_.start(15000);
    const auto request = cloudRequest(cloud_->signal_url, cloud_->token);
    if (request.url().scheme() == "wss") web_socket_.setSslConfiguration(request.sslConfiguration());
    web_socket_.open(request);
}

int ViewerSession::state() const {
    switch (state_) {
    case State::idle: return P2P_STOPPED;
    case State::challenge:
    case State::authentication: return P2P_WAITING;
    case State::approval: return P2P_APPROVAL;
    case State::negotiation: return P2P_NEGOTIATING;
    case State::streaming: return P2P_STREAMING;
    case State::reconnecting: return P2P_RECONNECTING;
    }
    return P2P_STOPPED;
}

void ViewerSession::close() {
    if (!isOpen()) return;
    sendInput(InputKind::reset);
    if (trusted_lan_) trusted_lan_->End(R"({"type":"ended","payload":"Viewer ended the session"})");
    if (socket_.state() == QAbstractSocket::ConnectedState) {
        sendFrame({{"type", "ended"}, {"payload", "Viewer ended the session"}});
        socket_.flush();
    }
    if (cloud_ && web_socket_.state() == QAbstractSocket::ConnectedState) {
        sendFrame({{"type", "stop"}});
        web_socket_.flush();
    }
    clearReconnect();
    stop(QStringLiteral("已断开。"));
}

bool ViewerSession::confirmLanHost(bool verified) {
    if (!trusted_lan_ || lan_pairing_code_.empty()) return false;
    trusted_lan_->Confirm(verified);
    lan_pairing_code_.clear();
    return true;
}

void ViewerSession::clearReconnect() {
    reconnect_timer_.stop();
    if (reconnect_) {
        reconnect_->lan_key.fill('\0');
        reconnect_->lan_key.clear();
        reconnect_.reset();
    }
}

void ViewerSession::teardownTransport() {
    ++generation_;
    lan_file_timer_.stop();
    if (lan_files_) lan_files_->Close();
    lan_files_.reset();
    lan_tls_requested_ = false;
    trusted_lan_.reset();
    lan_pairing_code_.clear();
    tunnel_recv_generation_.store(0, std::memory_order_release);
    timeout_.stop();
    plugin_timer_.stop();
    ws_ping_timer_.stop();
    std::shared_ptr<ViewerAudio> old_sound;
    {
        const std::lock_guard lock(sound_mutex_);
        sound_generation_ = 0;
        old_sound = std::exchange(sound_, {});
    }
    old_sound.reset();
    if (plugins_) plugins_->Stop();
    plugins_.reset();
    overlay_plugins_.reset();
    overlay_ = std::make_shared<p2premote::PluginOverlays>();
    socket_.abort();
    if (web_socket_.state() == QAbstractSocket::ConnectedState) web_socket_.close();
    else if (web_socket_.state() != QAbstractSocket::UnconnectedState) web_socket_.abort();
    incoming_.clear();
    key_.fill('\0');
    key_.clear();
    expected_host_mac_.clear();
    expected_identity_mac_.clear();
    pending_lan_id_.clear();
    pending_lan_name_.clear();
    control_allowed_ = false;
    transport_ready_ = false;
    diagnostics_ = false;
    cloud_.reset();
    cloud_device_.clear();
    plugin_channel_ = plugin_ready_ = tunnel_channel_ = false;
    workspace_attempts_ = 0;
    workspace_retry_.invalidate();
    input_send_.Reset();
    sequence_ = 0;
    confirmed_bitrate_ = 0;
    video_settings_.Reset();
    media_.Reset();
    native_rate_ = {};
    if (requested_media_) native_rate_.Configure(*requested_media_, monotonicMilliseconds());
    cursor_separate_ = false;
    cursor_retry_.invalidate();
    active_bitrate_ = requested_bitrate_;
    notice_.clear();
    ice_path_ = P2P_ICE_UNKNOWN;
    ice_protocol_.clear();
    srtp_active_ = false;
    {
        const std::lock_guard lock(tunnel_send_mutex_);
        tunnel_send_active_ = false;
    }
    if (tunnel_) tunnel_->SetTransport({}, false);
    if (peer_) {
        api_->destroy(&peer_);
        peer_ = nullptr;
    }
    context_.reset();
    {
        const std::lock_guard lock(frame_mutex_);
        pending_frame_ = {};
        preceding_frame_ = {};
        recycled_frame_ = {};
        latest_frame_size_ = {};
        frame_wait_sum_ms_ = 0;
        frame_wait_samples_ = 0;
    }
}

void ViewerSession::stop(const QString& status) {
    clearReconnect();
    lan_host_.clear();
    lan_port_ = 0;
    lan_key_.fill('\0');
    lan_key_.clear();
    state_ = State::idle;
    teardownTransport();
    tunnel_.reset();
    if (statusChanged) statusChanged(status);
}

void ViewerSession::recover(const QString& reason) {
    const bool watching_machine = cloud_ && !cloud_->machine_code.empty() && !control_allowed_ &&
        (state_ == State::negotiation || state_ == State::streaming);
    if (watching_machine || (!reconnect_ && state_ != State::streaming)) {
        stop(reason);
        return;
    }
    if (!reconnect_) {
        ReconnectState next;
        next.diagnostics = diagnostics_;
        if (cloud_) {
            next.is_cloud = true;
            next.cloud = *cloud_;
            next.cloud_device = cloud_device_;
        } else {
            next.is_cloud = false;
            next.lan_host = lan_host_;
            next.lan_port = lan_port_;
            next.lan_key = lan_key_;
        }
        next.window = ReconnectWindow(monotonicMilliseconds());
        reconnect_ = std::move(next);
    }
    if (reconnect_->window.Expired(monotonicMilliseconds())) {
        stop(QStringLiteral("自动重连超时 · %1").arg(reason));
        return;
    }
    const int delay_sec = reconnect_->window.Schedule(monotonicMilliseconds());
    reconnect_->reason = reason;
    state_ = State::reconnecting;
    teardownTransport();
    if (statusChanged) {
        statusChanged(QStringLiteral("将在 %1 秒后重连 · %2").arg(delay_sec).arg(reason));
    }
    reconnect_timer_.start(delay_sec * 1000);
}

void ViewerSession::attemptReconnect() {
    if (!reconnect_ || state_ != State::reconnecting) return;
    if (reconnect_->window.Expired(monotonicMilliseconds())) {
        stop(QStringLiteral("自动重连超时 · %1").arg(reconnect_->reason));
        return;
    }
    reconnect_->window.BeginAttempt();
    if (statusChanged) {
        statusChanged(QStringLiteral("自动重连第 %1 次 · %2").arg(reconnect_->window.Attempts()).arg(reconnect_->reason));
    }
    if (reconnect_->is_cloud) {
        openCloudInternal(reconnect_->cloud, reconnect_->cloud_device, reconnect_->diagnostics, true);
    } else {
        openWithKey(reconnect_->lan_host, reconnect_->lan_port, reconnect_->lan_key, true);
    }
}

bool ViewerSession::sendFrame(const QJsonObject& message) {
    const auto json = QJsonDocument(message).toJson(QJsonDocument::Compact);
    if (trusted_lan_) {
        try { trusted_lan_->Send(json.toStdString()); return true; }
        catch (...) { return false; }
    }
    if (cloud_) {
        if (web_socket_.state() != QAbstractSocket::ConnectedState || json.size() > max_frame_bytes ||
            web_socket_.bytesToWrite() > max_frame_bytes) return false;
        return web_socket_.sendTextMessage(QString::fromUtf8(json)) == json.size();
    }
    return sendLanFrame(json);
}

bool ViewerSession::sendLanFrame(const QByteArray& body) {
    if (socket_.state() != QAbstractSocket::ConnectedState ||
        body.size() > max_frame_bytes || socket_.bytesToWrite() + socket_.encryptedBytesToWrite() > max_frame_bytes)
        return false;
    QByteArray packet(frame_prefix_bytes, Qt::Uninitialized);
    qToBigEndian(static_cast<quint32>(body.size()), packet.data());
    packet.append(body);
    return socket_.write(packet) == packet.size();
}

void ViewerSession::flushLanFiles() {
    for (std::size_t i = 0; i < p2premote::lan_file_batch; ++i) {
        if (socket_.bytesToWrite() + socket_.encryptedBytesToWrite() > max_frame_bytes) return;
        const auto frame = lan_files_->Take();
        if (frame.empty()) return;
        if (!sendLanFrame(QByteArray::fromStdString(frame))) {
            recover(QStringLiteral("局域网文件连接已断开。"));
            return;
        }
    }
}

void ViewerSession::receiveFrames() {
    incoming_.append(socket_.readAll());
    while (isOpen() && incoming_.size() >= frame_prefix_bytes) {
        const auto size = qFromBigEndian<quint32>(incoming_.constData());
        if (!size || size > max_frame_bytes) {
            stop(QStringLiteral("收到无效的信令帧长度。"));
            return;
        }
        const auto packet_size = frame_prefix_bytes + size;
        if (incoming_.size() < packet_size) return;
        const auto frame = incoming_.mid(frame_prefix_bytes, size);
        incoming_.remove(0, packet_size);
        const std::string_view bytes(frame.constData(), frame.size());
        if (socket_.isEncrypted() && p2premote::IsLanFileFrame(bytes)) {
            if (lan_files_ && plugins_ && p2premote::IsFileTransferFrame(bytes)) plugins_->Receive(bytes);
            continue;
        }
        const auto document = QJsonDocument::fromJson(frame);
        if (!document.isObject()) {
            stop(QStringLiteral("收到无效的信令消息。"));
            return;
        }
        handleFrame(document.object());
    }
}

void ViewerSession::handleFrame(const QJsonObject& message) {
    if (lan_tls_requested_ && state_ == State::challenge && !socket_.isEncrypted()) {
        const auto type = message.value("type").toString().toStdString();
        if (type != p2premote::lan_file_tls_upgrade || !incoming_.isEmpty() || socket_.mode() != QSslSocket::UnencryptedMode) {
            stop(QStringLiteral("局域网 TLS 协商失败。"));
            return;
        }
        socket_.startClientEncryption();
        return;
    }
    const auto type = message.value("type").toString();
    const auto payload = message.value("payload").toString();
    if (cloud_ && !cloud_->machine_code.empty() && state_ == State::approval) {
        if (type == "machine_challenge" && !machine_proof_sent_) {
            const auto proof = p2premote::MachineAccessProof(cloud_device_.toStdString(), payload.toStdString(), cloud_->machine_code);
            if (proof.empty() || !sendFrame({{"type", "machine_proof"}, {"payload", QString::fromStdString(proof)}})) {
                stop(QStringLiteral("公网连接挑战无效"));
                return;
            }
            machine_proof_sent_ = true;
            if (statusChanged) statusChanged(QStringLiteral("等待被控端验证连接码"));
            return;
        }
        if (type == "machine_ice" && machine_proof_sent_) {
            cloud_->ice_servers = QJsonDocument::fromJson(payload.toUtf8()).array();
            const auto ice = parseIceServers(cloud_->ice_servers)
                ? tuneCloudIce(*cloud_, cloud_->stun_override, cloud_->stun_only) : std::nullopt;
            if (!ice) { stop(QStringLiteral("公网中继配置无效")); return; }
            cloud_->ice_servers = ice->ice_servers;
            return;
        }
        if (type == "accepted" && cloud_->ice_servers.isEmpty()) {
            stop(QStringLiteral("公网连接缺少已授权的媒体配置"));
            return;
        }
    }
    if (type == "error" || type == "ended") {
        const bool retryable = message.value("retryable").toBool();
        if (ClassifySignalTermination(type.toStdString(), payload.toStdString(), retryable, reconnect_.has_value())
                == SignalTermination::reconnect) {
            recover(payload.isEmpty() ? QStringLiteral("对端信令连接中断") : payload);
        } else {
            stop(payload.isEmpty() ? QStringLiteral("被控端已关闭连接。") : payload);
        }
        return;
    }

    auto stage = ViewerSignalStage::inactive;
    switch (state_) {
    case State::challenge: stage = ViewerSignalStage::challenge; break;
    case State::authentication: stage = ViewerSignalStage::authentication; break;
    case State::approval: if (cloud_) stage = ViewerSignalStage::approval; break;
    case State::negotiation:
    case State::streaming: stage = ViewerSignalStage::media; break;
    default: break;
    }
    const auto action = ClassifyViewerSignal(stage, type.toStdString());
    if (action == ViewerSignal::waiting) {
        if (statusChanged) statusChanged(cloud_ && !cloud_->machine_code.empty()
            ? QStringLiteral("验证码已通过，正在建立公网连接") : QStringLiteral("等待被控端授权…"));
        timeout_.start(60000);
        return;
    }
    if (action == ViewerSignal::accepted && stage == ViewerSignalStage::approval) {
        accept(payload);
        return;
    }
    if (action == ViewerSignal::challenge) {
        if (!cloud_ && !lan_tls_requested_ && message.value("file_tls").toBool()) {
            lan_tls_requested_ = true;
            if (!sendFrame({{"type", QString::fromLatin1(p2premote::lan_file_tls_upgrade)}})) {
                stop(QStringLiteral("局域网 TLS 协商失败。"));
            }
            return;
        }
        std::string tls_digest;
        if (lan_tls_requested_) {
            const auto certificate = socket_.peerCertificate();
            if (certificate.isNull()) {
                stop(QStringLiteral("局域网 TLS 握手失败。"));
                return;
            }
            tls_digest = certificate.digest(QCryptographicHash::Sha256).toHex().toStdString();
        }
        const auto host_nonce = message.value("nonce").toString().toLatin1();
        QByteArray random(32, Qt::Uninitialized);
        if (!IsLanNonce(host_nonce.toStdString()) || RAND_bytes(reinterpret_cast<unsigned char*>(random.data()), random.size()) != 1) {
            stop(QStringLiteral("无法完成验证码挑战。"));
            return;
        }
        const auto viewer_nonce = random.toHex();
        const auto host = host_nonce.toStdString();
        const auto viewer = viewer_nonce.toStdString();
        pending_lan_id_ = message.value("host_id").toString().toStdString();
        pending_lan_name_ = message.value("host_name").toString().left(256).toStdString();
        if ((!pending_lan_id_.empty() && !p2premote::ValidLanHostId(pending_lan_id_)) ||
            (!expected_lan_id_.empty() && pending_lan_id_ != expected_lan_id_)) {
            stop(QStringLiteral("目标地址上的设备与收藏设备不一致。"));
            return;
        }
        if (!pending_lan_id_.empty()) expected_identity_mac_ = authenticationMac(key_,
            QByteArray::fromStdString(p2premote::LanHostIdentityProof(host, viewer, pending_lan_id_)));
        const auto role = !reconnect_ && message.value("code_takeover").toBool()
            ? LanProofRole::viewer_takeover : LanProofRole::viewer;
        const auto proof = authenticationMac(key_, QByteArray::fromStdString(LanProofMessage(host, viewer, role, tls_digest)));
        expected_host_mac_ = authenticationMac(key_,
            QByteArray::fromStdString(LanProofMessage(host, viewer, LanProofRole::host, tls_digest)));
        key_.fill('\0');
        key_.clear();
        state_ = State::authentication;
        if (!sendFrame({{"type", "auth"}, {"nonce", QString::fromLatin1(viewer_nonce)},
                {"hmac", QString::fromLatin1(proof)}})) {
            stop(QStringLiteral("无法发送验证码认证。"));
        }
        return;
    }
    if (action == ViewerSignal::accepted) {
        const auto mac = message.value("hmac").toString().toLatin1();
        if (mac.size() != expected_host_mac_.size() || CRYPTO_memcmp(mac.data(), expected_host_mac_.data(), mac.size())) {
            stop(QStringLiteral("被控端身份校验失败。"));
            return;
        }
        expected_host_mac_.clear();
        if (!pending_lan_id_.empty()) {
            const auto identity_mac = message.value("host_id_hmac").toString().toLatin1();
            if (identity_mac.size() != expected_identity_mac_.size() ||
                CRYPTO_memcmp(identity_mac.data(), expected_identity_mac_.data(), identity_mac.size())) {
                stop(QStringLiteral("被控端设备标识校验失败。"));
                return;
            }
            lan_device_id_ = std::exchange(pending_lan_id_, {});
            lan_device_name_ = std::exchange(pending_lan_name_, {});
            expected_identity_mac_.clear();
        }
        accept(payload);
        return;
    }
    if (action == ViewerSignal::minirtc) {
        receiveSignal(payload.toUtf8());
        return;
    }
    stop(QStringLiteral("收到与当前会话状态不符的信令。"));
}

void ViewerSession::accept(const QString& mode) {
    const auto accepted = ParseSessionMode(mode.toStdString());
    if (accepted == SessionMode::invalid || diagnostics_ != (accepted == SessionMode::diagnostics)) {
        stop(QStringLiteral("被控端未接受请求的会话类型。"));
        return;
    }
    control_allowed_ = accepted == SessionMode::control;
    if (control_allowed_ && socket_.isEncrypted()) lan_files_ = std::make_shared<p2premote::LanFileChannel>();
    state_ = State::negotiation;
    if (statusChanged) statusChanged(QStringLiteral("认证成功，正在协商连接…"));
    timeout_.start(20000);
    if (!startPeer()) stop(QStringLiteral("MiniRTC 初始化失败。"));
}

bool ViewerSession::startPeer() {
    const auto dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/minirtc";
    if (!QDir().mkpath(dir)) return false;
    const auto log_path = dir.toUtf8();
    Params params{};
    if (log_path.size() >= static_cast<qsizetype>(sizeof(params.log_path))) return false;
    std::memcpy(params.log_path, log_path.constData(), log_path.size());
    context_ = std::make_unique<PeerContext>(PeerContext{*this, generation_});
    params.user_id = "viewer";
    params.user_data = context_.get();
    params.turn_mode = cloud_ ? turnPolicy(*cloud_) : TurnDisabled;
    params.enable_srtp = true;
    params.hardware_acceleration = true;
    p2premote::ConfigureMiniRtcDesktopVideo(params, 60);
    params.on_signal_status = [](SignalStatus, const char*, size_t, void*) {};
    params.on_connection_status = connectionChanged;
    params.on_net_status_report = reportTraffic;
    params.on_receive_video_frame = diagnostics_ ? nullptr : receiveVideo;
    params.on_receive_audio_buffer = diagnostics_ ? nullptr : receiveAudio;
    params.on_receive_data_buffer = receiveData;

    if (!diagnostics_ && control_allowed_ && !tunnel_) {
        tunnel_ = std::make_unique<p2premote::TcpTunnelEndpoint>(
            p2premote::TcpTunnelEndpoint::Mode::viewer, p2premote::TcpTunnelEndpoint::SendFrame{},
            p2premote::TcpTunnelEndpoint::OnChange{}, p2premote::PortForwardPolicy(false));
    }
    peer_ = api_->create(&params);
    return peer_ && (diagnostics_ || (api_->add_video(peer_, video_stream) == 0
        && api_->add_data(peer_, control_stream, true) == 0
        && api_->add_data(peer_, pointer_stream, false) == 0
        && api_->add_data(peer_, cursor_stream, true) == 0 && AddAudioStream(peer_, microphone_stream) == 0))
        && (!(control_allowed_ || diagnostics_) || api_->add_data(peer_, plugin_stream, true) == 0)
        && ((diagnostics_ || !control_allowed_) || api_->add_data(peer_, p2premote::tunnel_channel_name, true) == 0)
        && api_->init(peer_, sendSignal, context_.get()) == 0
        && api_->join(peer_, "host") == 0;
}

void ViewerSession::sendSignal(const char* data, size_t size, void* context) noexcept {
    if (!data || !size || size > max_signal_bytes) return;
    auto& peer = *static_cast<PeerContext*>(context);
    try {
        QMetaObject::invokeMethod(&peer.session, [&session = peer.session, generation = peer.generation,
                                                 bytes = QByteArray(data, size)] {
            if (session.generation_ == generation) session.forwardSignal(bytes);
        }, Qt::QueuedConnection);
    } catch (...) {}
}

void ViewerSession::forwardSignal(const QByteArray& data) {
    const auto type = QJsonDocument::fromJson(data).object().value("type").toString();
    if (type != "join_transmission" && type != "answer" && type != "new_candidate" && type != "new_candidate_mid") return;
    if (!sendFrame({{"type", "minirtc"}, {"payload", QString::fromUtf8(data)}})) {
        stop(QStringLiteral("无法发送媒体信令。"));
    }
}

void ViewerSession::receiveSignal(const QByteArray& data) {
    if (!peer_ || data.size() > max_signal_bytes) {
        stop(QStringLiteral("收到无效的媒体信令。"));
        return;
    }
    const auto request = QJsonDocument::fromJson(data).object();
    const auto type = request.value("type").toString();
    QJsonObject notice{{"type", type}, {"transmission_id", "host"}, {"remote_user_id", "host"}};
    if (type == "offer") {
        const auto sdp = request.value("sdp").toString();
        if (!supportsSession(sdp, diagnostics_)) {
            stop(QStringLiteral("被控端缺少当前版本的加密视频或控制协议。"));
            return;
        }
        const auto expires = QDateTime::currentSecsSinceEpoch() + 600;
        plugin_channel_ = (control_allowed_ || diagnostics_) && sdp.contains(QStringLiteral(" name:plugin"));
        tunnel_channel_ = !diagnostics_ && control_allowed_ && hasSdpChannel(sdp, p2premote::tunnel_channel_name);
        QJsonArray ice;
        if (cloud_) {
            for (const auto& item : cloud_->ice_servers) {
                auto server = item.toObject();
                if (server.value("urls").isString()) server.insert("urls", QJsonArray{server.value("urls")});
                if (server.contains("username")) server.insert("expires_at", expires);
                ice.append(server);
            }
        }
        notice.insert("sdp", sdp);
        notice.insert("ice", QJsonObject{{"version", 1}, {"id", QString::number(expires)},
            {"expires_at", expires}, {"servers", ice}});
    } else if (type == "new_candidate" || type == "new_candidate_mid") {
        if (type == "new_candidate") {
            notice.insert("sdp", request.value("sdp").toString());
        } else {
            notice.insert("mid", request.value("mid").toString());
            notice.insert("candidate", request.value("candidate").toString());
        }
        if (request.contains("ufrag")) notice.insert("ufrag", request.value("ufrag").toString());
    } else {
        stop(QStringLiteral("收到未知的媒体信令。"));
        return;
    }

    const auto json = QJsonDocument(notice).toJson(QJsonDocument::Compact);
    if (api_->receive_signal(peer_, json.constData(), json.size()) != 0) {
        stop(QStringLiteral("MiniRTC 拒绝了媒体信令。"));
    }
}

void ViewerSession::connectionChanged(ConnectionStatus status, const char*, size_t, void* context) {
    auto& peer = *static_cast<PeerContext*>(context);
    QMetaObject::invokeMethod(&peer.session, [&session = peer.session, generation = peer.generation, status] {
        if (generation != session.generation_) return;
        if (status == Connected && session.state_ == State::negotiation) {
            session.transport_ready_ = true;
            session.startStreaming();
        } else if (status == Closed || status == Failed || status == Disconnected) {
            session.recover(QStringLiteral("媒体连接已断开"));
        } else if (status == IncorrectPassword || status == NoSuchTransmissionId || status == RemoteUnavailable) {
            session.stop(QStringLiteral("媒体连接已断开，可以重新连接。"));
        }
    }, Qt::QueuedConnection);
}

void ViewerSession::startStreaming() {
    clearReconnect();
    state_ = State::streaming;
    timeout_.stop();
    if (!diagnostics_ && !metrics_.width) timeout_.start(8000);
    connected_since_.start();
    if (!diagnostics_) {
        overlay_plugins_ = std::make_unique<p2premote::PluginHost>(false, p2premote::PluginHost::SendFrame{},
            std::filesystem::path{}, p2premote::PluginHost::Notify{}, std::filesystem::path{}, true, overlay_);
        overlay_plugins_->SetConnected(true);
        auto created_sound = std::make_shared<ViewerAudio>([this, generation = generation_](QByteArray pcm) {
            QMetaObject::invokeMethod(this, [this, generation, pcm = std::move(pcm)] {
                if (generation != generation_ || !canControl() || !audio_.mic_enabled) return;
                const MiniRtcAudioFrame frame{pcm.constData(), static_cast<std::size_t>(pcm.size()), 0};
                SendAudioFrame(peer_, &frame, microphone_stream);
            }, Qt::QueuedConnection);
        });
        {
            const std::lock_guard lock(sound_mutex_);
            sound_ = std::move(created_sound);
            sound_generation_ = generation_;
        }
    }
    if (plugin_channel_) {
        plugins_ = std::make_unique<p2premote::PluginHost>(false, [api = api_, peer = peer_, files = lan_files_](std::string_view bytes) {
            if (files && p2premote::IsFileTransferFrame(bytes)) return files->Send(bytes);
            return api->send_reliable(peer, bytes.data(), bytes.size(), plugin_stream) == 0;
        }, std::filesystem::path{}, p2premote::PluginHost::Notify{}, std::filesystem::path{},
            false, overlay_, diagnostics_);
        plugins_->SetConnected(true);
        if (lan_files_ && !trusted_lan_) lan_file_timer_.start();
        plugin_timer_.start();
    }
    if (tunnel_channel_ && tunnel_ && peer_) {
        {
            const std::lock_guard lock(tunnel_send_mutex_);
            tunnel_send_active_ = true;
        }
        tunnel_recv_generation_.store(generation_, std::memory_order_release);
        tunnel_->SetTransport([this](std::string_view bytes) {
            const std::lock_guard lock(tunnel_send_mutex_);
            if (!tunnel_send_active_ || !peer_) return false;
            return api_->send_reliable(peer_, bytes.data(), bytes.size(), p2premote::tunnel_channel_name) == 0;
        }, true);
    }
    applyMediaSettings();
    if (canControl()) sendCursorReady();
    tick();
    if (statusChanged) {
        if (diagnostics_) {
            statusChanged(QStringLiteral("已连接 · 只读诊断"));
        } else if (metrics_.width) {
            statusChanged(control_allowed_ ? QStringLiteral("已连接 · H.264") : QStringLiteral("已连接 · H.264 · 仅观看"));
        } else {
            statusChanged(QStringLiteral("已建立媒体通道，等待被控端画面…"));
        }
    }
}

void ViewerSession::receiveVideo(const MiniRtcVideoFrame* frame, const char*, size_t, const char* stream,
    size_t stream_size, void* context) {
    if (!frame || !stream || std::string_view(stream, stream_size) != video_stream ||
        !frame->width || !frame->height || frame->width > 2560 || frame->height > 1440 ||
        ((frame->width | frame->height) & 1u)) return;

    const auto width = static_cast<int>(frame->width);
    const auto height = static_cast<int>(frame->height);
    const auto luma = static_cast<std::size_t>(width) * height;
    const auto nv12_size = luma + luma / 2;
    if (!frame->data || frame->size < nv12_size) return;

    auto& peer = *static_cast<PeerContext*>(context);
    peer.session.queueFrame(frame->data, width, height, nv12_size, peer.generation);
}

void ViewerSession::queueFrame(const char* data, int width, int height, std::size_t size, std::uint64_t generation) {
    const auto decoded_at = std::chrono::steady_clock::now();
    VideoFrame buffer;
    {
        const std::lock_guard lock(frame_mutex_);
        buffer = std::exchange(recycled_frame_, {});
    }
    if (buffer.nv12.size() != static_cast<qsizetype>(size)) {
        buffer.nv12.resize(static_cast<qsizetype>(size));
    }
    std::memcpy(buffer.nv12.data(), data, size);
    buffer.width = width;
    buffer.height = height;
    buffer.decoded_at = decoded_at;

    bool notify{};
    {
        const std::lock_guard lock(frame_mutex_);
        if (!preceding_frame_.nv12.isEmpty() && recycled_frame_.nv12.isEmpty()) {
            recycled_frame_ = std::move(preceding_frame_);
        }
        // Retain at most one earlier frame when fast arrivals share a paint.
        // Resolution changes and slow streams keep the newest-frame behavior.
        if (!pending_frame_.nv12.isEmpty() && generation == latest_frame_generation_ &&
            pending_frame_.width == width && pending_frame_.height == height &&
            decoded_at - pending_frame_.decoded_at <= std::chrono::milliseconds(22)) {
            preceding_frame_ = std::move(pending_frame_);
        } else {
            preceding_frame_ = {};
            if (recycled_frame_.nv12.isEmpty()) recycled_frame_ = std::move(pending_frame_);
        }
        pending_frame_ = std::move(buffer);
        latest_frame_size_ = {width, height};
        latest_frame_generation_ = generation;
        decoded_frames_.fetch_add(1, std::memory_order_relaxed);
        notify = !std::exchange(frame_update_pending_, true);
    }
    if (!notify) return;

    // Wake the UI without taking the frame. Painting consumes the pending buffers.
    QMetaObject::invokeMethod(this, [this] {
        QSize size;
        bool has_frame{};
        {
            const std::lock_guard lock(frame_mutex_);
            frame_update_pending_ = false;
            if (latest_frame_generation_ != generation_) return;
            size = latest_frame_size_;
            has_frame = !pending_frame_.nv12.isEmpty();
        }
        if (size.isEmpty()) return;
        const bool first_frame = !metrics_.width;
        metrics_.width = size.width();
        metrics_.height = size.height();
        if (has_frame && frameReady) frameReady();
        if (transport_ready_ && state_ == State::negotiation) startStreaming();
        else if (first_frame && state_ == State::streaming && !diagnostics_) {
            timeout_.stop();
            if (statusChanged) {
                statusChanged(control_allowed_ ? QStringLiteral("已连接 · H.264") : QStringLiteral("已连接 · H.264 · 仅观看"));
            }
        }
    }, Qt::QueuedConnection);
}

bool ViewerSession::takeNextFrame(VideoFrame& frame) {
    const std::lock_guard lock(frame_mutex_);
    if (latest_frame_generation_ != generation_ || pending_frame_.nv12.isEmpty()) return false;
    const bool timely = !preceding_frame_.nv12.isEmpty() &&
        std::chrono::steady_clock::now() - preceding_frame_.decoded_at <= std::chrono::milliseconds(25);
    if (!timely) {
        if (recycled_frame_.nv12.isEmpty()) recycled_frame_ = std::move(preceding_frame_);
        preceding_frame_ = {};
    }
    auto& next = timely ? preceding_frame_ : pending_frame_;
    std::swap(frame, next);
    if (recycled_frame_.nv12.isEmpty()) recycled_frame_ = std::move(next);
    next = {};
    return true;
}

bool ViewerSession::hasPendingFrame() {
    const std::lock_guard lock(frame_mutex_);
    return latest_frame_generation_ == generation_ && !pending_frame_.nv12.isEmpty();
}

void ViewerSession::recordFrameSwapped(double wait_ms, double draw_to_swap_ms) {
    frame_wait_sum_ms_ += wait_ms;
    ++frame_wait_samples_;
    draw_to_present_ms_ += (draw_to_swap_ms - draw_to_present_ms_) / static_cast<double>(++metrics_.presented);
    native_rate_.FramePresented(wait_ms, monotonicMilliseconds());
}

bool ViewerSession::sendInput(InputKind kind, std::uint16_t code, std::uint16_t x, std::uint16_t y) {
    if (!canControl()) return false;
    const p2premote::InputPacket packet{kind, code, x, y, ++sequence_, monotonicMilliseconds()};
    return input_send_.Send(packet,
        [this](const p2premote::InputBytes& bytes) {
            return api_->send_data(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), pointer_stream) == 0;
        },
        [this](const p2premote::InputBytes& bytes) {
            return sendReliable({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, control_stream);
        });
}

bool ViewerSession::updateKeyboardLocks(bool caps_lock, bool num_lock) {
    if (!plugins_) return false;
    plugins_->UpdateLockState(caps_lock, num_lock);
    return plugins_->CapturesLockKeys();
}

bool ViewerSession::sendReliable(std::string_view data, const char* channel) {
    return peer_ && api_->send_reliable(peer_, data.data(), data.size(), channel) == 0;
}

void ViewerSession::receiveData(const char* data, size_t size, const char*, size_t, const char* source,
    size_t source_size, void* context) {
    if (!data || !source || size > max_frame_bytes || source_size > 32) return;
    auto& peer = *static_cast<PeerContext*>(context);
    const QByteArray label(source, source_size);
    if (label == p2premote::tunnel_channel_name) {
        if (peer.session.tunnel_recv_generation_.load(std::memory_order_acquire) == peer.generation &&
            peer.session.tunnel_) {
            peer.session.tunnel_->ReceiveFrame(std::string_view(data, size));
        }
        return;
    }
    if (label != control_stream && label != plugin_stream && label != cursor_stream) return;
    if (label == cursor_stream && size > linux_cursor_max_packet) return;
    QMetaObject::invokeMethod(&peer.session, [&session = peer.session, generation = peer.generation,
        bytes = QByteArray(data, size), label] {
        if (session.generation_ != generation) return;
        session.processData(bytes, label);
    }, Qt::QueuedConnection);
}

void ViewerSession::receiveAudio(const char* data, size_t size, const char*, size_t, const char* source,
    size_t source_size, void* context) {
    if (!data || !source || !size || size > 8192 || std::string_view(source, source_size) != desktop_audio_stream) return;
    auto& peer = *static_cast<PeerContext*>(context);
    std::shared_ptr<ViewerAudio> sound;
    {
        const std::lock_guard lock(peer.session.sound_mutex_);
        if (peer.session.sound_generation_ == peer.generation) sound = peer.session.sound_;
    }
    if (sound) sound->play(data, size);
}

void ViewerSession::processData(QByteArray data, const QByteArray& label) {
    if (state_ != State::streaming) return;
    if (label == control_stream && !diagnostics_) {
        const auto bytes = std::span(reinterpret_cast<const std::uint8_t*>(data.constData()), data.size());
        if (auto message = p2premote::DecodeMediaMessage(bytes)) {
            if (auto* caps = std::get_if<p2premote::MediaCapabilities>(&*message)) {
                media_.Receive(std::move(*caps));
                sendVideoSettings();
            } else if (const auto* reply = std::get_if<p2premote::MediaSettingsReply>(&*message)) {
                if (media_.Acknowledge(*reply)) confirmed_bitrate_ = reply->settings.bitrate;
            }
            return;
        }
        if (const auto packet = DecodeInput(bytes)) {
            if (const auto reply = video_settings_.Acknowledge(*packet)) {
                confirmed_bitrate_ = reply->applied_bitrate;
                sendAudioSettings();
            }
        }
    } else if (label == cursor_stream && !diagnostics_ && control_allowed_) {
        if (auto cursor = decodeRemoteCursor({data.constData(), static_cast<std::size_t>(data.size())})) {
            if (!std::exchange(cursor_separate_, true)) qInfo("P2P Remote: received separate cursor");
            if (cursorChanged) cursorChanged(std::move(*cursor));
        }
    } else if (label == plugin_stream && plugins_) {
        const std::string_view frame(data.constData(), data.size());
        const auto packet = p2premote::DecodePluginPacket(frame);
        if (!packet || (lan_files_ && p2premote::IsFileTransferPacket(*packet))) return;
        if (packet->id == p2premote::workspace_protocol_id) {
            if (packet->type == "ready" && packet->payload == "1") plugin_ready_ = true;
        } else if (!diagnostics_ || packet->id == "ai-agent") {
            plugins_->Receive(frame);
        }
    }
}

void ViewerSession::reportTraffic(const char*, size_t, TraversalMode route, const MiniRtcNetTrafficStats* stats,
    const char*, size_t, void* context) {
    if (!stats || route == UnknownMode) return;
    auto& peer = *static_cast<PeerContext*>(context);
    const auto path = stats->selected_path;
    const auto rtt = stats->rtt_ms;
    const auto srtp = stats->srtp_active;
    const auto loss = stats->video_inbound_stats.loss_rate;
    const auto received = stats->video_inbound_stats.rtp_packet_count;
    const auto download = stats->total_inbound_stats.bitrate;
    const auto upload = stats->total_outbound_stats.bitrate;
    QMetaObject::invokeMethod(&peer.session, [&session = peer.session, generation = peer.generation, route, path, rtt, srtp,
        loss, received, download, upload] {
        if (session.generation_ != generation) return;
        using Path = MiniRtcNetTrafficStats::Path;
        int ice = route == Relay ? P2P_ICE_RELAY : (session.cloud_ ? P2P_ICE_NAT : P2P_ICE_HOST);
        QByteArray proto;
        if (path == Path::Relay) {
            ice = P2P_ICE_RELAY;
        } else if (path != Path::Unknown) {
            ice = (path == Path::HostUdp || path == Path::HostTcp) ? P2P_ICE_HOST : P2P_ICE_NAT;
            proto = (path == Path::HostUdp || path == Path::DirectUdp) ? QByteArrayLiteral("udp") : QByteArrayLiteral("tcp");
        }
        session.ice_path_ = ice;
        session.ice_protocol_ = proto;
        session.srtp_active_ = srtp;
        auto& metrics = session.metrics_;
        metrics.route = static_cast<p2premote::IcePath>(ice);
        metrics.protocol = proto.toStdString();
        metrics.rtt_ms = rtt >= 0 ? std::optional<double>{rtt} : std::nullopt;
        metrics.loss = received && loss >= 0 ? std::optional<double>{loss} : std::nullopt;
        metrics.download_bps = download;
        metrics.upload_bps = upload;
        if (session.requested_media_ && session.requested_media_->automatic) {
            const auto route = ice == P2P_ICE_RELAY ? p2premote::BrowserVideoPath::relay
                : p2premote::BrowserVideoPath::direct;
            session.native_rate_.Update(monotonicMilliseconds(), route, metrics.rtt_ms, metrics.loss);
        }
    }, Qt::QueuedConnection);
}

void ViewerSession::setQuality(int resolution, int bitrate) {
    if (!requested_media_ && resolution == requested_quality_ && bitrate == requested_bitrate_) return;
    requested_media_.reset();
    native_rate_ = {};
    requested_quality_ = resolution;
    requested_bitrate_ = bitrate;
    active_bitrate_ = bitrate;
    video_settings_.Reset();
    if (isViewable()) sendVideoSettings();
}

void ViewerSession::setMediaSettings(p2premote::MediaSettings settings) {
    if (requested_media_ == settings) return;
    requested_media_ = settings;
    native_rate_.Configure(settings, monotonicMilliseconds());
    media_.RequestAgain();
    if (isViewable()) sendVideoSettings();
}

p2premote::MediaState ViewerSession::mediaState() const {
    if (!isViewable()) return {};
    return p2premote::ViewerMediaState(media_.Remote(), viewer_media_caps,
        metrics_.presented ? media_.Applied() : std::nullopt);
}

void ViewerSession::setAudio(p2p_audio_options_v1 options) {
    audio_ = options;
    if (isViewable()) sendAudioSettings();
}

void ViewerSession::applyMediaSettings() {
    if (!isViewable()) return;
    sendVideoSettings();
    sendAudioSettings();
}

void ViewerSession::sendCursorReady() {
    cursor_retry_.start();
    sendInput(InputKind::cursor_ready);
}

void ViewerSession::sendVideoSettings() {
    using namespace p2premote;
    const auto now = monotonicMilliseconds();
    const auto send = [this](const MediaMessage& message) {
        const auto bytes = EncodeMediaMessage(message);
        return !bytes.empty() &&
            sendReliable({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, control_stream);
    };
    media_.Publish(viewer_media_caps, now, send);
    if (requested_media_) {
        if (const auto selected = SelectMediaSettings(*requested_media_, mediaState())) {
            media_.Request(native_rate_.Request(*selected), now, send);
        }
        return;
    }
    video_settings_.Update({static_cast<StreamQuality>(requested_quality_),
            VideoBitrateLimit(static_cast<VideoBitratePreset>(active_bitrate_))}, now, sequence_,
        [this](const InputPacket& packet) {
            const auto bytes = EncodeInput(packet);
            return sendReliable({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, control_stream);
        });
}

void ViewerSession::sendAudioSettings() {
    using namespace p2premote;
    std::uint16_t flags{};
    if (audio_.speaker_enabled) flags |= audio_flag_speaker;
    if (audio_.mic_enabled && canControl()) flags |= audio_flag_mic;
    if (audio_.mic_speaker_fallback) flags |= audio_flag_mic_fallback;
    const auto bytes = EncodeInput({InputKind::set_audio_settings, flags, 0, 0, ++sequence_, monotonicMilliseconds()});
    sendReliable({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, control_stream);
    if (sound_) sound_->configure(audio_.speaker_enabled, audio_.mic_enabled && canControl(), audio_.speaker_volume);
    SetAudioSendPaused(peer_, "host", 4, !(audio_.mic_enabled && canControl()));
}

void ViewerSession::tick() {
    if (state_ != State::streaming) return;
    metrics_.seconds = connected_since_.elapsed() / 1000.0;
    const auto wait_samples = std::exchange(frame_wait_samples_, 0);
    const auto wait_sum = std::exchange(frame_wait_sum_ms_, 0.0);
    if (wait_samples > 0) metrics_.frame_wait_ms = wait_sum / static_cast<double>(wait_samples);
    if (!notice_.isEmpty() && notice_age_.elapsed() >= 3500) notice_.clear();
    if (isViewable()) sendVideoSettings();
    const auto cursor_retry_ms = connected_since_.elapsed() < 12'000 ? 1000 : 4000;
    if (canControl() && !cursor_separate_ && cursor_retry_.isValid() && cursor_retry_.hasExpired(cursor_retry_ms)) {
        sendCursorReady();
    }
    if (overlay_plugins_) overlay_plugins_->UpdateMetrics(metrics_);
    if (!plugins_) return;
    plugins_->UpdateMetrics(metrics_);
    if (!diagnostics_ && !plugin_ready_ && workspace_attempts_ < 12 &&
        (!workspace_retry_.isValid() || workspace_retry_.hasExpired(1000))) {
        if (const auto hello = p2premote::EncodePluginPacket({p2premote::workspace_protocol_id, "hello", "1"})) {
            sendReliable(*hello, plugin_stream);
        }
        ++workspace_attempts_;
        workspace_retry_.start();
    }
}

void ViewerSession::processPluginActions() {
    if (!plugins_) return;
    for (auto& action : plugins_->TakeActions()) {
        using Kind = p2premote::PluginAction::Kind;
        if (action.kind == Kind::notice) {
            if (action.notice.toast) {
                notice_ = QString::fromStdWString(action.notice.text);
                notice_age_.start();
            }
            pending_notices_.push(std::move(action.notice));
        } else if (action.kind == Kind::bitrate && isViewable() && requested_bitrate_ == P2P_AUTOMATIC) {
            const auto requested = static_cast<int>(action.bitrate);
            if (active_bitrate_ == requested) continue;
            active_bitrate_ = requested;
            video_settings_.Reset();
            sendVideoSettings();
        } else if (action.kind == Kind::input && canControl() && plugin_ready_) {
            action.input.sent_ms = monotonicMilliseconds();
            const auto bytes = p2premote::EncodeInputCommand(action.input);
            if (!bytes.empty()) sendReliable({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, control_stream);
        }
    }
}
