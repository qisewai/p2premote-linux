#include "port_forward_policy.h"
#include "host_session.h"
#include <p2premote/lan_file_channel.h>
#include "service_support.h"

#include "minirtc_desktop_video.h"
#include <p2premote/plugin_protocol.h>
#include <p2premote/tunnel_protocol.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <utility>

namespace p2premote::linux_host {
namespace {

constexpr char kVideoStream[] = "desktop";
constexpr char kAudioStream[] = "desktop_audio";
constexpr char kControlStream[] = "control-v3";
constexpr char kPointerStream[] = "pointer";
constexpr char kCursorStream[] = "cursor";

std::uint64_t MonotonicMs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::int64_t UnixSeconds() noexcept {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

int QualityMaxHeight(StreamQuality quality) noexcept {
    switch (quality) {
    case StreamQuality::p720: return 720;
    case StreamQuality::p1440: return 1440;
    case StreamQuality::p1080:
    default: return 1080;
    }
}

std::string InjectEmptyLanIce(const std::string& json) {
    const auto kind = ExtractJsonString(json, "type");
    if (kind != "offer" && kind != "user_join_transmission") return json;
    const auto close = json.rfind('}');
    if (close == std::string::npos) return json;
    const auto expires = std::to_string(UnixSeconds() + 600);
    const std::string ice = ",\"ice\":{\"version\":1,\"id\":\"" + expires + "\",\"expires_at\":" + expires + ",\"servers\":[]}";
    return json.substr(0, close) + ice + "}";
}

} // namespace

LinuxHostSession::LinuxHostSession(HostConfig config, std::unique_ptr<DesktopSession> desktop,
    std::optional<CloudCallbacks> cloud)
    : config_(std::move(config)),
      cloud_(std::move(cloud)),
      api_(P2PRemoteMiniRtcApi(p2premote::native_minirtc::abi_version)),
      desktop_(std::move(desktop)),
      max_height_(config_.max_height) {
    if (!api_) {
        std::cerr << "[host] MiniRTC ABI version mismatch\n";
        return;
    }
    if (!desktop_ || !desktop_->Start()) {
        std::cerr << "[host] No usable desktop backend\n";
        return;
    }
    desktop_access_.Attach(*desktop_);
    if (!desktop_access_.CanInject()) {
        std::cerr << "[host] Input unavailable, desktop viewing remains available\n";
    }

    if (!cloud_) {
        LanSignalServer::Callbacks cb;
        cb.allow_control = [this] { return SupportsControl(); };
        cb.on_client_authed = [this](const std::string& ip, bool control, std::shared_ptr<LanFileChannel> files) {
            OnClientAuthed(ip, control, std::move(files));
        };
        cb.on_lan_file = [this](std::string_view frame) {
            const std::lock_guard lock(clipboard_mutex_);
            if (clipboard_ && lan_files_ && ClipboardAllowed()) clipboard_->Receive(frame);
        };
        cb.on_minirtc = [this](const std::string& payload) { OnMiniRtcSignal(payload); };
        cb.on_ended = [this](const std::string& reason) { OnClientEnded(reason); };
        server_ = std::make_unique<LanSignalServer>(
            config_.display_name, config_.port, config_.access_code, std::move(cb), config_.discovery_port, config_.lan_trust,
            nullptr, config_.lan_host_id, config_.lan_code_expires_at, config_.connection_code);
        if (!server_->Start()) return;
    }
    capture_thread_ = std::jthread([this](std::stop_token stop) { CaptureLoop(stop); });
    audio_thread_ = std::jthread([this](std::stop_token stop) {
        auto audio = CreateDesktopAudio();
        audio->Capture(stop, [this] { return AudioState(); },
            [this](DesktopAudioState state, const char* data, std::size_t size) { SendDesktopAudio(state, data, size); });
    });
}

LinuxHostSession::~LinuxHostSession() {
    if (audio_thread_.joinable()) {
        audio_thread_.request_stop();
        audio_thread_.join();
    }
    if (capture_thread_.joinable()) {
        capture_thread_.request_stop();
        capture_thread_.join();
    }
    if (server_) server_->Stop();
    StopPeer();
    if (desktop_) desktop_->Stop();
}

void LinuxHostSession::OnClientAuthed(const std::string& peer_ip, bool control, std::shared_ptr<LanFileChannel> lan_files) {
    std::cout << "[host] viewer authenticated from " << peer_ip << "\n" << std::flush;
    if (StartPeer(TurnDisabled, control, false, std::move(lan_files))) PublishState("negotiating");
    else server_->EndActiveClient("本机正在被远控或无法建立连接");
}

void LinuxHostSession::OnMiniRtcSignal(const std::string& payload) {
    const std::lock_guard lock(peer_mutex_);
    if (!peer_) return;
    const auto wire = InjectEmptyLanIce(payload);
    if (api_->receive_signal(peer_, wire.data(), wire.size()) != 0) {
        server_->EndActiveClient("MiniRTC rejected signaling payload");
    }
}

void LinuxHostSession::OnClientEnded(const std::string& reason) {
    std::cout << "[host] session ended: " << reason << "\n" << std::flush;
    StopPeer();
    PublishState("waiting");
}

void LinuxHostSession::PublishState(std::string_view state) {
    if (cloud_) cloud_->status(state, PeerGeneration());
    else NotifyHostState(state, config_.port);
}

bool LinuxHostSession::StartCloudPeer(TurnMode turn, bool control, bool browser) {
    return cloud_ && StartPeer(turn, control, browser);
}

bool LinuxHostSession::ReceiveCloudSignal(const std::string& payload) {
    const std::lock_guard lock(peer_mutex_);
    return cloud_ && peer_ && api_->receive_signal(peer_, payload.data(), payload.size()) == 0;
}

void LinuxHostSession::StopCloudPeer() {
    if (cloud_) StopPeer();
}

void LinuxHostSession::SetLanMachineNumber(std::string_view number) {
    if (server_) server_->SetMachineNumber(number);
}

std::string_view LinuxHostSession::RemotePeerId() const noexcept {
    return browser_peer_.load() ? "viewer-web" : "viewer";
}

bool LinuxHostSession::StartPeer(TurnMode turn, bool control, bool browser, std::shared_ptr<LanFileChannel> lan_files) {
    StopPeer();
    const std::lock_guard lock(peer_mutex_);
    if (!api_) return false;
    media_.Reset();
    browser_rate_ = {};
    browser_target_ = 0;
    reported_browser_target_.reset();
    browser_relay_ = turn == TurnForceUdp || turn == TurnForceTcp;
    next_browser_feedback_ = 0;
    media_caps_ = StandardVideoCapabilities(2560, static_cast<std::uint16_t>(config_.max_height),
        2560u * static_cast<unsigned>(config_.max_height), static_cast<std::uint8_t>(config_.fps));
    max_height_.store(config_.max_height);
    capture_fps_.store(config_.fps);
    const auto lock_path = config_.log_dir + "/console.lock";
    console_lock_ = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (console_lock_ < 0) return false;
    const auto unlock = [&] { close(std::exchange(console_lock_, -1)); };
    struct stat stat{};
    if (fstat(console_lock_, &stat) != 0 || !S_ISREG(stat.st_mode) || stat.st_uid != geteuid() ||
        (stat.st_mode & 0077) != 0 || flock(console_lock_, LOCK_EX | LOCK_NB) != 0) {
        unlock();
        return false;
    }

    Params params{};
    const auto copy_len = std::min(config_.log_dir.size(), sizeof(params.log_path) - 1);
    std::memcpy(params.log_path, config_.log_dir.data(), copy_len);
    params.user_id = "host";
    params.user_data = this;
    params.turn_mode = turn;
    params.enable_srtp = true;
    ConfigureMiniRtcDesktopVideo(params, config_.fps);
    params.hardware_acceleration = config_.system_service ? IsServiceHardwareEncodingEnabled() : true;
    params.native_video_output = false;
    params.on_signal_status = [](SignalStatus, const char*, size_t, void*) {};
    params.on_signal_message = [](const char*, size_t, void*) {};
    params.on_connection_status = ConnectionStatusCb;
    params.on_net_status_report = [](const char*, size_t, TraversalMode, const MiniRtcNetTrafficStats*,
                                     const char*, size_t, void*) {};
    params.on_receive_video_frame = [](const MiniRtcVideoFrame*, const char*, size_t, const char*, size_t, void*) {};
    params.on_receive_data_buffer = DataCb;

    PeerPtr* peer = api_->create(&params);
    if (!peer) {
        unlock();
        return false;
    }
    const bool kms_console = config_.backend == BackendPreference::kms;
    const bool allow_tunnel = !browser && control && SupportsControl();
    if (api_->add_video(peer, kVideoStream) != 0 ||
        api_->add_data(peer, kControlStream, true) != 0 ||
        ((!browser || control) && AddAudioStream(peer, kAudioStream) != 0) ||
        (!browser && (api_->add_data(peer, kPointerStream, false) != 0 ||
            api_->add_data(peer, kCursorStream, true) != 0)) ||
        api_->add_data(peer, "plugin", true) != 0 ||
        (allow_tunnel && api_->add_data(peer, p2premote::tunnel_channel_name, true) != 0) ||
        api_->init(peer, SignalOut, this) != 0) {
        api_->destroy(&peer);
        unlock();
        return false;
    }
    peer_ = peer;
    browser_peer_.store(browser);
    if (allow_tunnel) {
        const std::lock_guard tlock(tunnel_mutex_);
        tunnel_ = std::make_unique<p2premote::TcpTunnelEndpoint>(
            p2premote::TcpTunnelEndpoint::Mode::host, p2premote::TcpTunnelEndpoint::SendFrame{},
            p2premote::TcpTunnelEndpoint::OnChange{}, PortForwardPolicy(true, config_.system_service));
        tunnel_->SetTransport([this](std::string_view frame) {
            const std::lock_guard lock(peer_mutex_);
            return peer_ && connected_.load(std::memory_order_acquire) &&
                api_->send_reliable(peer_, frame.data(), frame.size(), p2premote::tunnel_channel_name) == 0;
        }, false);
    }
    if (control && desktop_->Capabilities().user_plugin_bridge) {
        ClipboardBridge::SetKeyboardLocks set_keyboard_locks;
        if (kms_console) {
            set_keyboard_locks = [this](bool caps, bool num) {
                const std::lock_guard lock(input_mutex_);
                if (connected_.load(std::memory_order_acquire) && DesktopCurrentLocked() &&
                    desktop_access_.ControlEnabled() && desktop_access_.UserTarget()) {
                    desktop_->Input()->SetKeyboardLocks(caps, num);
                }
            };
        }
        const std::lock_guard guard(clipboard_mutex_);
        lan_files_ = lan_files;
        clipboard_ = CreateClipboardBridge([this] { return ClipboardAllowed(); },
            [this] { return desktop_->UserTarget(desktop_->Target()).value_or(DesktopTarget{}); },
            [this, browser, lan_files = std::move(lan_files)](std::string_view frame) {
                if (browser) {
                    const auto packet = DecodePluginPacket(frame);
                    if (!packet || !BrowserClipboardPacket(*packet, false)) return true;
                }
                if (lan_files && IsFileTransferFrame(frame)) return ClipboardAllowed() && lan_files->Send(frame);
                const std::lock_guard lock(peer_mutex_);
                return peer_ && ClipboardAllowed() && api_->send_reliable(peer_, frame.data(), frame.size(), "plugin") == 0;
            }, [this] {
                auto active = ActiveUserDesktop();
                const auto* bound = desktop_->BoundLogin();
                if (bound && active && !bound->SameLogin(*active)) active.reset();
                return active;
            }, {}, std::move(set_keyboard_locks));
    }
    connected_.store(false, std::memory_order_release);
    cursor_ready_.store(false, std::memory_order_release);
    force_cursor_.store(true, std::memory_order_release);
    {
        const std::lock_guard ilock(input_mutex_);
        desktop_access_.Clear();
        desktop_access_.SetPeerControl(control);
        if (kms_console && desktop_access_.ControlEnabled()) desktop_->Input()->WakeDisplay();
        peer_active_.store(true, std::memory_order_release);
    }
    return true;
}

void LinuxHostSession::StopPeer() {
    {
        const std::lock_guard ilock(input_mutex_);
        peer_active_.store(false, std::memory_order_release);
        connected_.store(false, std::memory_order_release);
        if (cursor_ready_.exchange(false, std::memory_order_acq_rel)) desktop_->SetSeparateCursor(false);
        ++peer_generation_;
        speaker_enabled_ = false;
        ++audio_revision_;
        desktop_access_.Clear();
    }
    std::unique_ptr<ClipboardBridge> clipboard;
    {
        const std::lock_guard lock(clipboard_mutex_);
        lan_files_.reset();
        clipboard = std::move(clipboard_);
    }
    clipboard.reset();
    PeerPtr* old = nullptr;
    {
        const std::lock_guard lock(peer_mutex_);
        old = std::exchange(peer_, nullptr);
    }
    std::unique_ptr<p2premote::TcpTunnelEndpoint> tunnel;
    {
        const std::lock_guard lock(tunnel_mutex_);
        tunnel = std::move(tunnel_);
    }
    tunnel.reset();
    if (old && api_) {
        api_->destroy(&old);
    }
    if (console_lock_ >= 0) close(std::exchange(console_lock_, -1));
}

void LinuxHostSession::SignalOut(const char* data, std::size_t size, void* ctx) noexcept {
    auto* self = static_cast<LinuxHostSession*>(ctx);
    if (!self || !data || !size || size > 64 * 1024) return;
    try {
        if (self->cloud_) self->cloud_->send_signal(std::string(data, size), self->PeerGeneration());
        else if (self->server_) self->server_->Send("minirtc", std::string(data, size));
    } catch (...) {}
}

void LinuxHostSession::ConnectionStatusCb(ConnectionStatus status, const char*, std::size_t, void* ctx) {
    auto* self = static_cast<LinuxHostSession*>(ctx);
    if (!self) return;
    const std::lock_guard ilock(self->input_mutex_);
    if (!self->peer_active_.load(std::memory_order_acquire)) return;
    if (status == Connected) {
        if (!self->connected_.exchange(true, std::memory_order_acq_rel)) {
            if (self->server_) self->server_->SetMediaConnected(true);
            self->PublishState("display");
            self->force_cursor_.store(true, std::memory_order_release);
            const std::lock_guard tlock(self->tunnel_mutex_);
            if (self->tunnel_) self->tunnel_->SetTransportReady(true);
        }
    } else if (status == Closed || status == Failed || status == Disconnected ||
               status == IncorrectPassword || status == NoSuchTransmissionId || status == RemoteUnavailable) {
        self->connected_.store(false, std::memory_order_release);
        self->speaker_enabled_ = false;
        ++self->audio_revision_;
        self->desktop_access_.Clear();
        {
            const std::lock_guard tlock(self->tunnel_mutex_);
            if (self->tunnel_) self->tunnel_->SetTransportReady(false);
        }
        if (self->cloud_) self->cloud_->disconnected(self->PeerGeneration());
        else self->server_->EndActiveClient("MiniRTC disconnected");
    }
}

void LinuxHostSession::DataCb(const char* data, std::size_t size, const char* remote_peer_id,
    std::size_t remote_peer_id_size, const char* source, std::size_t source_size, void* ctx) {
    auto* self = static_cast<LinuxHostSession*>(ctx);
    if (!self || !data || !source || !self->connected_.load(std::memory_order_acquire)) return;
    self->HandleData(data, size, remote_peer_id, remote_peer_id_size, source, source_size);
}

void LinuxHostSession::HandleData(const char* data, std::size_t size, const char* remote_peer_id,
    std::size_t remote_peer_id_size, const char* source, std::size_t source_size) {
    const std::string_view label(source, source_size);
    if (label == p2premote::tunnel_channel_name) {
        if (!SupportsControl()) return;
        const std::lock_guard lock(tunnel_mutex_);
        if (tunnel_) tunnel_->ReceiveFrame(std::string_view(data, size));
        return;
    }
    if (label == "plugin") {
        const std::string_view frame(data, size);
        const auto packet = DecodePluginPacket(frame);
        if (browser_peer_.load() && (!packet || !BrowserClipboardPacket(*packet, true))) return;
        if (packet && packet->id == "_workspace" && packet->type == "hello") {
            if (const auto reply = EncodePluginPacket({"_workspace", "ready", "1"})) {
                const std::lock_guard lock(peer_mutex_);
                if (peer_ && connected_.load(std::memory_order_acquire)) {
                    api_->send_reliable(peer_, reply->data(), reply->size(), "plugin");
                }
            }
            return;
        }
        const std::lock_guard lock(clipboard_mutex_);
        if (lan_files_ && packet && IsFileTransferPacket(*packet)) return;
        if (clipboard_) clipboard_->Receive(frame);
        return;
    }
    if (label != kControlStream && label != kPointerStream) return;

    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(data), size);
    if (label == kControlStream) {
        if (auto message = DecodeMediaMessage(bytes)) {
            const std::lock_guard lock(peer_mutex_);
            if (!peer_ || !connected_.load(std::memory_order_acquire)) return;
            if (auto* caps = std::get_if<MediaCapabilities>(&*message)) {
                media_.Receive(std::move(*caps));
                if (browser_peer_.load()) reported_browser_target_ = BrowserVideoTarget{};
            } else if (const auto* feedback = std::get_if<BrowserVideoFeedback>(&*message)) {
                const auto now = MonotonicMs();
                if (browser_rate_.Active() && now >= next_browser_feedback_) {
                    next_browser_feedback_ = now + 150;
                    browser_rate_.Update(*feedback, now, BrowserVideoSentBytes());
                }
            } else if (const auto* request = std::get_if<MediaSettingsRequest>(&*message)) {
                media_.ApplyRequest(*request, [&](MediaSettings settings) {
                    const bool browser = browser_peer_.load();
                    const MediaSettings rejected{0, settings.fps, settings.color, settings.automatic};
                    if (settings.automatic && !browser) return rejected;
                    const auto colors = CommonVideoColors(media_caps_, media_.Remote(),
                        media_caps_.source_width, media_caps_.source_height, settings.fps);
                    const auto old_fps = static_cast<int>(capture_fps_.load());
                    const auto peer_id = RemotePeerId();
                    const auto set_fps = [&](int fps) {
                        return UpdateVideoSettings(peer_, peer_id.data(), peer_id.size(), QualityHigh, fps,
                            VideoDegradationPreference::MaintainResolution) == 0;
                    };
                    if (!(colors & ColorMask(settings.color)) || (settings.fps != old_fps && !set_fps(settings.fps))) {
                        return rejected;
                    }
                    auto rate = browser_rate_;
                    const int cap = static_cast<int>(settings.bitrate);
                    if (!settings.automatic) rate = {};
                    else if (rate.Cap() != cap) rate.Start(cap, MonotonicMs());
                    const bool applied = browser ? SetBrowserVideoTarget(rate.Active() ? rate.Target() : cap)
                        : api_->set_bitrate(peer_, peer_id.data(), peer_id.size(), cap) == 0;
                    if (!applied) {
                        if (settings.fps != old_fps) set_fps(old_fps);
                        return rejected;
                    }
                    browser_rate_ = rate;
                    capture_fps_.store(settings.fps);
                    max_height_.store(config_.max_height);
                    return settings;
                }, [&](const MediaMessage& reply) { return SendMedia(reply); });
            }
            return;
        }
    }
    const auto packet = DecodeInput(bytes);
    if (!packet) {
        if (label == kControlStream) {
            if (const auto command = DecodeInputCommand(bytes)) {
                const std::lock_guard ilock(input_mutex_);
                if (connected_.load(std::memory_order_acquire) && DesktopCurrentLocked()) {
                    desktop_access_.Apply(*command, MonotonicMs());
                }
            }
        }
        return;
    }

    const auto now = MonotonicMs();
    if (packet->kind == InputKind::set_video_settings && label == kControlStream) {
        const std::lock_guard lock(peer_mutex_);
        if (!peer_ || media_.Applied()) return;
        const auto quality = static_cast<StreamQuality>(packet->code);
        const auto bitrate = VideoSettingsBitrate(*packet);
        max_height_.store(std::min(config_.max_height, QualityMaxHeight(quality)), std::memory_order_release);
        const char* peer_id = (remote_peer_id && remote_peer_id_size > 0) ? remote_peer_id : "viewer";
        const std::size_t peer_id_len = (remote_peer_id && remote_peer_id_size > 0) ? remote_peer_id_size : 6u;
        const auto applied = browser_peer_.load() ? SetBrowserVideoTarget(static_cast<int>(bitrate))
            : api_->set_bitrate(peer_, peer_id, peer_id_len, static_cast<int>(bitrate)) == 0;
        const auto reply = EncodeInput(VideoSettingsPacket(
            InputKind::video_settings_reply, quality, applied ? bitrate : 0, packet->sequence, now));
        api_->send_reliable(peer_, reinterpret_cast<const char*>(reply.data()), reply.size(), kControlStream);
        return;
    }

    if (packet->kind == InputKind::cursor_ready && label == kControlStream) {
        const auto generation = peer_generation_.load(std::memory_order_acquire);
        const std::lock_guard lock(input_mutex_);
        if (!connected_.load(std::memory_order_acquire) || generation != peer_generation_.load() ||
            !desktop_access_.ControlEnabled()) return;
        if (!cursor_ready_.exchange(true, std::memory_order_acq_rel)) desktop_->SetSeparateCursor(true);
        force_cursor_.store(true, std::memory_order_release);
        return;
    }

    if (packet->kind == InputKind::set_audio_settings) {
        if (label != kControlStream) return;
        const std::lock_guard lock(input_mutex_);
        if (browser_peer_.load() && (!desktop_access_.ControlEnabled() || (packet->code & ~audio_flag_speaker) != 0)) return;
        const bool enabled = (packet->code & audio_flag_speaker) != 0;
        if (connected_.load(std::memory_order_acquire) && speaker_enabled_ != enabled) {
            speaker_enabled_ = enabled;
            ++audio_revision_;
        }
        return;
    }

    if (label == kPointerStream && packet->kind != InputKind::move) return;

    const std::lock_guard ilock(input_mutex_);
    if (!connected_.load(std::memory_order_acquire)) return;
    if (DesktopCurrentLocked()) {
        desktop_access_.Apply(*packet, now);
    } else if (config_.backend == BackendPreference::kms && desktop_access_.ControlEnabled() &&
        desktop_->State() == DesktopSessionState::waiting_desktop && (packet->kind == InputKind::move ||
            packet->kind == InputKind::button_down || packet->kind == InputKind::key_down)) {
        desktop_->Input()->WakeDisplay();
    }
}

bool LinuxHostSession::DesktopCurrentLocked() const {
    return desktop_access_.Target().valid() && desktop_access_.Matches(desktop_->State(), desktop_->Target());
}

bool LinuxHostSession::ClipboardAllowed() const {
    return connected_.load(std::memory_order_acquire) && SupportsControl() && desktop_->Capabilities().user_plugin_bridge;
}

std::optional<DesktopAudioState> LinuxHostSession::AudioState() {
    const std::lock_guard lock(input_mutex_);
    if (!connected_.load() || !speaker_enabled_ || !DesktopCurrentLocked()) return {};
    if (auto target = desktop_access_.UserTarget()) return DesktopAudioState{audio_revision_, std::move(*target)};
    return {};
}

void LinuxHostSession::SendDesktopAudio(DesktopAudioState state, const char* data, std::size_t size) {
    const std::lock_guard lock(peer_mutex_);
    if (!peer_ || AudioState() != state) return;
    const MiniRtcAudioFrame frame{data, size, 0};
    SendAudioFrame(peer_, &frame, kAudioStream);
}

bool LinuxHostSession::SendMedia(const MediaMessage& message) {
    const auto bytes = EncodeMediaMessage(message);
    return !bytes.empty() &&
        api_->send_reliable(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), kControlStream) == 0;
}

std::optional<std::uint64_t> LinuxHostSession::BrowserVideoSentBytes() {
    const auto peer_id = RemotePeerId();
    std::uint64_t bytes{};
    if (GetBrowserVideoSentBytes(peer_, peer_id.data(), peer_id.size(), &bytes) != 0) return std::nullopt;
    return bytes;
}

bool LinuxHostSession::SetBrowserVideoTarget(int bitrate) {
    if (browser_target_ == bitrate) return true;
    const auto remote = RemotePeerId();
    if (SetLiveVideoTargetBitrate(peer_, remote.data(), remote.size(), bitrate) != 0) return false;
    browser_target_ = bitrate;
    return true;
}

void LinuxHostSession::CaptureLoop(std::stop_token stop) {
    auto last_cursor_poll = std::chrono::steady_clock::now();
    auto last_stats_log = std::chrono::steady_clock::now();
    std::uint64_t frames_sent = 0;
    std::uint64_t previous_generation = 0;
    bool submitted_frame = false;
    bool video_paused = false;
    bool logged_first_frame = false;
    std::string_view published_status = "display";

    while (!stop.stop_requested()) {
        const auto generation = peer_generation_.load(std::memory_order_acquire);
        if (previous_generation != generation) {
            previous_generation = generation;
            submitted_frame = false;
            video_paused = false;
            logged_first_frame = false;
            published_status = "display";
            frames_sent = 0;
        }
        if (!connected_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        const auto tick_start = std::chrono::steady_clock::now();
        bool desktop_lost = false;

        const auto recheck_desktop = [&] {
            const auto state = desktop_->State();
            const auto status = WaitingDesktopStatus(state);
            const std::lock_guard ilock(input_mutex_);
            if (!connected_.load(std::memory_order_acquire) || generation != peer_generation_.load()) return false;
            const bool display_lost = desktop_access_.Recheck(state, desktop_->Target(), MonotonicMs());
            if (display_lost) {
                desktop_lost = true;
                submitted_frame = false;
                force_cursor_.store(true, std::memory_order_release);
            }
            if (desktop_access_.Target().valid()) {
                const std::string_view active_status = desktop_access_.ControlEnabled() ? "streaming" : "viewing";
                if (active_status != published_status) {
                    published_status = active_status;
                    PublishState(active_status);
                }
            } else if (display_lost || status != published_status) {
                published_status = status;
                PublishState(status);
            }
            return state != DesktopSessionState::waiting_permission && state != DesktopSessionState::revoked &&
                state != DesktopSessionState::error;
        };

        const bool can_capture = recheck_desktop();
        const auto frame = can_capture ? desktop_->AcquireLatestFrame() : std::nullopt;
        const bool desktop_allowed = can_capture && recheck_desktop();
        if ((!desktop_allowed || desktop_lost) && !video_paused) {
            const std::lock_guard lock(peer_mutex_);
            if (peer_ && generation == peer_generation_.load()) {
                const auto peer_id = RemotePeerId();
                video_paused = SetVideoSendPaused(peer_, peer_id.data(), peer_id.size(), true) == 0;
                media_caps_.source_width = media_caps_.source_height = 0;
            }
        }
        if (frame && desktop_allowed && (!frame->local_cursor || cursor_ready_.load(std::memory_order_acquire)) &&
            ValidFrame(*frame)) {
            const int cap_h = max_height_.load(std::memory_order_acquire);
            int dst_w = frame->width;
            int dst_h = frame->height;
            if (cap_h > 0 && dst_h > cap_h) {
                dst_w = static_cast<int>(static_cast<std::int64_t>(dst_w) * cap_h / dst_h);
                dst_h = cap_h;
            }
            if (dst_w > 2560) {
                dst_h = static_cast<int>(static_cast<std::int64_t>(dst_h) * 2560 / dst_w);
                dst_w = 2560;
            }
            dst_w &= ~1;
            dst_h &= ~1;

            if (dst_w >= 64 && dst_h >= 64 && nv12_.Convert(*frame, dst_w, dst_h)) {
                MiniRtcVideoFrame vf{};
                vf.data = reinterpret_cast<const char*>(nv12_.Pixels().data());
                vf.size = nv12_.Pixels().size();
                vf.width = static_cast<std::uint32_t>(dst_w);
                vf.height = static_cast<std::uint32_t>(dst_h);
                const std::lock_guard lock(peer_mutex_);
                const bool current = peer_ && connected_.load(std::memory_order_acquire) &&
                    generation == peer_generation_.load() && desktop_->IsFrameCurrent(*frame);
                if (current && video_paused) {
                    const auto peer_id = RemotePeerId();
                    video_paused = SetVideoSendPaused(peer_, peer_id.data(), peer_id.size(), false) != 0;
                }
                if (current && browser_peer_.load() && !browser_target_) {
                    SetBrowserVideoTarget(BrowserVideoRate::BootstrapRate(browser_relay_));
                }
                if (current && !video_paused && api_->send_video(peer_, &vf, kVideoStream) == 0) {
                    media_caps_.source_width = static_cast<std::uint16_t>(dst_w);
                    media_caps_.source_height = static_cast<std::uint16_t>(dst_h);
                    desktop_->MarkFrameSent(*frame);
                    submitted_frame = true;
                    {
                        const std::lock_guard ilock(input_mutex_);
                        if (connected_.load(std::memory_order_acquire) &&
                            desktop_access_.Activate(desktop_->Target())) {
                            published_status = desktop_access_.ControlEnabled() ? "streaming" : "viewing";
                            PublishState(published_status);
                        }
                    }
                    ++frames_sent;
                    if (!logged_first_frame) {
                        logged_first_frame = true;
                        last_stats_log = tick_start;
                        std::cout << "[host] first frame submitted: " << dst_w << "x" << dst_h
                                  << " (" << desktop_->Describe() << ")\n" << std::flush;
                    } else if (tick_start - last_stats_log >= std::chrono::seconds(10)) {
                        last_stats_log = tick_start;
                        std::cout << "[host] streaming: " << frames_sent << " frames submitted, "
                                  << dst_w << "x" << dst_h << " (" << desktop_->Describe() << ")\n" << std::flush;
                    }
                }
            }
        }

        if (desktop_allowed && submitted_frame && cursor_ready_.load(std::memory_order_acquire) &&
            (tick_start - last_cursor_poll >= std::chrono::milliseconds(33) ||
             force_cursor_.load(std::memory_order_acquire))) {
            last_cursor_poll = tick_start;
            const bool force = force_cursor_.exchange(false, std::memory_order_acq_rel);
            if (const auto cursor = desktop_->PollCursor(force)) {
                const std::lock_guard lock(peer_mutex_);
                if (peer_ && connected_.load(std::memory_order_acquire) && generation == peer_generation_.load()) {
                    const char* channel = browser_peer_.load() ? kControlStream : kCursorStream;
                    if (api_->send_reliable(peer_, cursor->packet.data(), cursor->packet.size(), channel) != 0) {
                        force_cursor_.store(true, std::memory_order_release);
                    }
                }
            }
        }

        {
            const std::lock_guard lock(peer_mutex_);
            if (peer_ && connected_.load(std::memory_order_acquire) && generation == peer_generation_.load()) {
                const auto now = MonotonicMs();
                if (browser_rate_.Active()) {
                    if (browser_rate_.FeedbackTimedOut(now)) {
                        browser_rate_.CheckFeedbackTimeout(now, BrowserVideoSentBytes());
                    }
                    SetBrowserVideoTarget(browser_rate_.Target());
                }
                if (reported_browser_target_ && browser_target_ > 0 &&
                    (!browser_rate_.Active() || browser_target_ == browser_rate_.Target())) {
                    const BrowserVideoTarget status{static_cast<std::uint32_t>(browser_target_)};
                    if (status != *reported_browser_target_ && SendMedia(status)) reported_browser_target_ = status;
                }
                media_.Publish(media_caps_, now, [&](const MediaMessage& message) {
                    if (browser_peer_.load()) SendMedia(BrowserVideoRateSupport{});
                    return SendMedia(message);
                });
            }
        }
        const auto frame_interval = std::chrono::microseconds(1'000'000 / std::clamp(capture_fps_.load(), 5u, 60u));
        const auto wake = tick_start + frame_interval;
        const auto now = std::chrono::steady_clock::now();
        if (wake > now) {
            desktop_->WaitForActivity(std::chrono::ceil<std::chrono::microseconds>(wake - now), stop);
        }
    }
}

} // namespace p2premote::linux_host
