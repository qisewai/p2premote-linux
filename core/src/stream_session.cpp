#include "port_forward_policy.h"
#include <p2premote/machine_auth.h>
#include <p2premote/session_policy.h>
#include <p2premote/stream_session.h>

#include "audio_engine.h"
#include "browser_video_rate.h"
#include "capture_pixels.h"
#include "cursor_shape.h"
#include "d3d11_preview.h"
#include "d3d11_video.h"
#include "desktop_input.h"
#include "desktop_switch.h"
#include "direct_signal.h"
#include <p2premote/lan_device.h>
#include "dxgi_capturer.h"
#include "machine_observers.h"
#include "minirtc_call.h"
#include "plugin_host.h"
#include "qpc.h"
#include "signal_socket.h"
#include "stream_events.h"
#include "tcp_tunnel.h"
#include "video_frame.h"
#include "win_desktop_channel.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <format>
#include <fstream>
#include <iomanip>
#include <locale>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace p2premote {
namespace {

constexpr ULONGLONG close_grace_ms = 1'000;
constexpr std::int64_t first_frame_timeout_seconds = 8;

struct VideoLimits {
    int width;
    int height;
};

constexpr VideoLimits LimitsFor(StreamQuality quality) {
    switch (quality) {
    case StreamQuality::source: return {desktop_video_max_dimension, desktop_video_max_dimension};
    case StreamQuality::p1440: return {2560, 1440};
    case StreamQuality::p1080: return {1920, 1080};
    case StreamQuality::p720: return {1280, 720};
    }
    return {1920, 1080};
}

HMONITOR ResolveValidMonitor(HMONITOR monitor) noexcept {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor && GetMonitorInfoW(monitor, &info)) return monitor;
    return MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

std::uint8_t ClampByte(int value) noexcept {
    return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

void ConvertNv12ToBgraCpu(const DecodedFrame& frame, std::vector<std::uint8_t>& bgra) {
    bgra.resize(static_cast<std::size_t>(frame.width) * frame.height * 4);
    for (int y = 0; y < frame.height; ++y) {
        const auto* y_row = frame.y_plane + static_cast<std::size_t>(y) * frame.stride_y;
        const auto* uv_row = frame.uv_plane + static_cast<std::size_t>(y / 2) * frame.stride_uv;
        auto* dst = bgra.data() + static_cast<std::size_t>(y) * frame.width * 4;
        for (int x = 0; x < frame.width; ++x) {
            const int c = static_cast<int>(y_row[x]) - 16;
            const int d = static_cast<int>(uv_row[x & ~1]) - 128;
            const int e = static_cast<int>(uv_row[(x & ~1) + 1]) - 128;
            dst[x * 4] = ClampByte((298 * c + 541 * d + 128) >> 8);
            dst[x * 4 + 1] = ClampByte((298 * c - 55 * d - 136 * e + 128) >> 8);
            dst[x * 4 + 2] = ClampByte((298 * c + 459 * e + 128) >> 8);
            dst[x * 4 + 3] = 255;
        }
    }
}

struct ActiveStream {
    struct PendingRelay {
        std::string id;
        std::shared_ptr<StreamEvents> events;
        std::unique_ptr<MiniRtcCall> rtc;
        bool connected{};
        bool relay_only{true};
        bool commit_sent{};

        bool ViewerReady() const {
            if (!connected || !rtc->InputReady()) return false;
            const auto path = rtc->SelectedIcePath();
            return relay_only ? path == IcePath::relay : (path == IcePath::host || path == IcePath::nat);
        }
    };

    explicit ActiveStream(std::shared_ptr<LatencyTrace> trace)
        : events(std::make_shared<StreamEvents>(std::move(trace))) {}

    ~ActiveStream() {
        events->SetDesktopInput(nullptr);
        if (console_frames) console_frames->Stop();
        if (previous_execution_state) SetThreadExecutionState(ES_CONTINUOUS | previous_execution_state);
        if (audio_capture) audio_capture->Stop();
        audio_capture.reset();
        if (rtc) rtc->SetAudioReceiver({});
        if (audio_player) audio_player->Stop();
        audio_player.reset();
        DestroyDecodedCursor(remote_cursor);
    }

    std::shared_ptr<StreamEvents> events;
    EXECUTION_STATE previous_execution_state{};
    std::unique_ptr<ISignalTransport> signal;
    std::shared_ptr<LanFileChannel> lan_files;
    std::string lan_pairing_code;
    std::unique_ptr<MachineHostAuth> machine_auth;
    std::unique_ptr<MachineObservers> observers;
    bool machine_challenge_seen{};
    bool machine_verified{};
    std::unique_ptr<MiniRtcCall> rtc;
    std::unique_ptr<PluginHost> overlay_plugin;
    std::shared_ptr<PluginOverlays> overlays;
    std::unique_ptr<AudioCapture> audio_capture;
    std::unique_ptr<AudioPlayer> audio_player;
    bool remote_speaker_enabled{true};
    bool remote_mic_enabled{false};
    bool remote_mic_fallback{true};
    std::unique_ptr<DesktopInput> desktop;
    std::shared_ptr<WinDesktopChannel> console_frames;
    std::string console_cursor;
    std::shared_ptr<Nv12Frame> desktop_frame;
    ULONGLONG desktop_refresh_at{};
    bool browser_viewer{};
    BrowserVideoRate browser_rate;
    NativeVideoRate native_rate;
    std::uint64_t last_rate_sample{};
    int browser_target{};
    std::optional<BrowserVideoTarget> reported_browser_target;
    std::optional<PendingRelay> pending_relay;
    std::string relay_id;
    bool relay_available{};
    bool relay_requested{};
    std::uint64_t relay_deadline{};
    bool machine_view_only{};
    winrt::com_ptr<ID3D11Device> device;
    std::unique_ptr<IVideoCapturer> capture;
    std::unique_ptr<CapturePixels> pixels;
    std::int64_t quality_refresh_due{};
    bool console_frame_submitted{};
    bool console_capture{};
    bool diagnostics{};
    std::unique_ptr<D3d11VideoConverter> converter;
    bool gpu_conversion_failed{};
    bool gpu_texture_conversion_failed{};
    std::unique_ptr<D3d11Preview> renderer;
    std::vector<std::uint8_t> bgra;
    HMONITOR monitor{};
    HWND surface{};
    StreamFrameRate requested_frame_rate{StreamFrameRate::fps60};
    std::int64_t negotiation_start{};
    DesktopCapturePacing capture_pacing;
    HRESULT dxgi_source_error{S_OK};
    HRESULT dxgi_open_error{S_OK};
    ULONGLONG capture_retry_due{};
    ULONGLONG last_desktop_check{};
    bool redraw{};
    bool host_registered{};
    ULONGLONG transport_close_deadline{};
    StreamQuality quality{StreamQuality::source};
    VideoSettingsNegotiation video_settings{{1'500, 3'000, 2}};
    MediaSettingsExchange media;
    VideoBitratePreset plugin_bitrate{VideoBitratePreset::automatic};
    std::wstring plugin_notice;
    ULONGLONG plugin_notice_until{};
    StreamInputMode input_mode{};
    bool input_ready{};
    bool cursor_requested{};
    bool cursor_separate{};
    bool cursor_frame_pending{};
    bool cursor_sent{};
    bool cursor_visible{};
    HCURSOR last_cursor{};
    HCURSOR remote_cursor{};
    std::uint32_t outgoing_input_sequence{};

    std::wstring SharingStatus() const {
        if (console_capture) {
            return console_frame_submitted ? L"正在共享控制台桌面 · DXGI 桌面复制" : L"等待控制台桌面画面";
        }
        std::wstring status = L"正在共享所选显示器 · ";
        if (capture) {
            status += L"DXGI 桌面复制";
        } else if (FAILED(dxgi_source_error)) {
            status += std::format(L"DXGI 采集源失效 0x{:08X}",
                static_cast<std::uint32_t>(dxgi_source_error));
        } else if (FAILED(dxgi_open_error)) {
            status += std::format(L"DXGI 初始化失败 0x{:08X}",
                static_cast<std::uint32_t>(dxgi_open_error));
        } else {
            status += L"等待 DXGI 桌面复制";
        }
        if (input_mode == StreamInputMode::desktop) {
            if (cursor_frame_pending) status += L" · 等待无光标帧";
            else if (cursor_separate) status += L" · 本地光标";
            else status += L" · 视频光标";
        }
        return status;
    }

    void ResetInput() {
        if (desktop) desktop->Submit({InputKind::reset});
    }

    void StartDesktopAudio() {
        if (!remote_speaker_enabled) return;
        audio_capture = std::make_unique<AudioCapture>(AudioCapture::Mode::desktop_loopback,
            [call = rtc.get()](const char* data, std::size_t size) {
                call->SendAudio(data, size, "desktop_audio");
            });
    }

    void SendRtcSignal(std::string payload) {
        if (relay_id.empty()) signal->Send("minirtc", std::move(payload));
        else signal->Send("relay_signal", relay_id + '\n' + payload);
    }

    void CancelRelay() noexcept {
        if (pending_relay) {
            try { signal->Send("relay_cancel", pending_relay->id); } catch (...) {}
        }
        pending_relay.reset();
        relay_deadline = 0;
    }

    bool HandleRelay(std::string_view kind, std::string_view body, const ConnectionOptions& connection,
        const StreamStatistics& stats, bool host) {
        const auto separator = body.find('\n');
        const auto id = body.substr(0, separator);
        const auto payload = separator == std::string_view::npos ? std::string_view{} : body.substr(separator + 1);
        if (kind == "relay_failed" && (pending_relay ? pending_relay->id == id : id.empty())) {
            pending_relay.reset();
            relay_deadline = 0;
            return false;
        }
        if (id.size() != 22) return false;
        if (kind == "relay_prepare" || kind == "relay_direct_prepare") {
            if (pending_relay) {
                signal->Send("relay_cancel", std::string(id));
                return false;
            }
            const bool relay_only = kind == "relay_prepare";
            if ((!relay_only && connection.relay_only) || (!host && (!relay_deadline || relay_requested != relay_only))) {
                signal->Send("relay_cancel", std::string(id));
                return false;
            }
            try {
                auto options = connection;
                options.relay_only = relay_only;
                options.ice_servers = ParseMachineIce(payload, relay_only);
                if (!relay_only) ApplyIceOverrides(options, connection.stun_override, false);
                PendingRelay relay{std::string(id), std::make_shared<StreamEvents>(), {}, false, relay_only};
                relay.rtc = std::make_unique<MiniRtcCall>(host, relay.events, options, true,
                    stats.target_fps, device.get(), overlays, false, browser_viewer);
                pending_relay.emplace(std::move(relay));
            } catch (...) {
                signal->Send("relay_cancel", std::string(id));
                relay_deadline = 0;
            }
        } else if (kind == "relay_signal" && id == relay_id) {
            rtc->ReceiveSignal(std::string(payload));
        } else if (pending_relay && pending_relay->id == id) {
            try {
                if (kind == "relay_signal") {
                    pending_relay->rtc->ReceiveSignal(std::string(payload));
                } else if (kind == "relay_commit") {
                    if (host && pending_relay->connected && pending_relay->rtc->InputReady()) {
                        signal->Send("relay_commit", pending_relay->id);
                        return true;
                    }
                    if (!host && pending_relay->commit_sent && pending_relay->ViewerReady()) return true;
                    CancelRelay();
                }
            } catch (...) {
                CancelRelay();
            }
        }
        return false;
    }

    void PumpRelay(int bitrate, bool host) {
        if (!pending_relay) return;
        try {
            for (const auto& event : pending_relay->events->Drain()) {
                if (event.type == StreamEventType::minirtc_signal && MiniRtcCall::IsSessionSignal(event.payload)) {
                    signal->Send("relay_signal", pending_relay->id + '\n' + event.payload);
                } else if (event.type == StreamEventType::connected) {
                    pending_relay->connected = true;
                    if (!host) continue;
                    const int startup = BrowserVideoRate::BootstrapRate(pending_relay->relay_only);
                    const int limit = browser_rate.Active() ? browser_rate.Target() : bitrate;
                    const int target = limit > 0 ? std::min(startup, limit) : startup;
                    if (pending_relay->rtc->SupportsLiveVideoTarget()) {
                        // Both paths share the uplink until commit. Send the initial keyframe
                        // with the startup budget, then apply the session target after handoff.
                        pending_relay->rtc->SetLiveVideoTarget(target);
                    } else {
                        pending_relay->rtc->SetVideoBitrate(target);
                    }
                } else if (event.type == StreamEventType::media_lost || event.type == StreamEventType::error) {
                    CancelRelay();
                    return;
                }
            }
            // A browser console session already repeats idle frames in Capture().
            if (host && pending_relay->connected && desktop_frame &&
                GetTickCount64() >= desktop_refresh_at &&
                (!console_frames || (!browser_viewer && !console_frames->IsFrameCleared()))) {
                pending_relay->rtc->Submit(*desktop_frame, QpcNow());
                desktop_refresh_at = GetTickCount64() + 2000 / static_cast<unsigned>(requested_frame_rate);
            }
        } catch (...) {
            CancelRelay();
        }
    }

    void SubmitFrame(const Nv12Frame& frame, std::int64_t captured_at) {
        rtc->Submit(frame, captured_at);
        if (!pending_relay || !pending_relay->connected) return;
        try { pending_relay->rtc->Submit(frame, captured_at); } catch (...) { CancelRelay(); }
    }

    std::shared_ptr<Nv12Frame> ConvertToGpuNv12(const CapturedFrame& frame, int width, int height) {
        if (gpu_texture_conversion_failed) return {};
        try {
            if (!converter) converter = std::make_unique<D3d11VideoConverter>(device.get());
            auto nv12 = std::make_shared<Nv12Frame>();
            nv12->width = width;
            nv12->height = height;
            nv12->texture = converter->Convert(frame.texture.get(), 0, frame.metadata.width, frame.metadata.height,
                width, height, DXGI_FORMAT_NV12);
            return nv12;
        } catch (const winrt::hresult_error&) {
            gpu_texture_conversion_failed = true;
            return {};
        }
    }

    std::shared_ptr<Nv12Frame> ConvertOnGpuToCpuNv12(const CapturedFrame& frame, int width, int height) {
        if (gpu_conversion_failed || !pixels) return {};
        try {
            if (!converter) converter = std::make_unique<D3d11VideoConverter>(device.get());
            return pixels->ConvertNv12OnGpu(frame, *converter, width, height);
        } catch (const winrt::hresult_error&) {
            converter.reset();
            pixels->ResetGpuNv12();
            gpu_conversion_failed = true;
            return {};
        }
    }
};

const char* IcePathName(IcePath path) {
    switch (path) {
    case IcePath::host: return "host";
    case IcePath::nat: return "nat";
    case IcePath::relay: return "relay";
    case IcePath::unknown: return "";
    }
    return "";
}

} // namespace

struct StreamSession::Impl {
    struct Reconnect {
        HMONITOR monitor{};
        HWND surface{};
        StreamFrameRate frame_rate{};
        ReconnectWindow window;
        bool desktop{};
    };

    bool agent_prompt_input_blocked{};
    std::string machine_number;
    std::string lan_device_id, lan_device_name;

    Impl(bool is_host, ConnectionOptions options) : host(is_host), connection(std::move(options)) {
        if (connection.signal_url.empty()) connection.signal_url = L"ws://127.0.0.1:8787/signal";
    }

    bool StartCapture(ActiveStream& stream, bool capture_cursor) noexcept {
        if (stream.console_capture) return false;
        SyncThreadToInputDesktop(attached_desktop, desktop_name);
        if (const auto resolved = ResolveValidMonitor(stream.monitor); resolved && resolved != stream.monitor) {
            stream.monitor = resolved;
        }
        // DXGI allows only one duplication per output in this process.
        if (stream.capture && stream.rtc) stream.rtc->PauseVideo();
        if (stream.observers) stream.observers->ClearFrame();
        if (stream.pending_relay) stream.pending_relay->rtc->PauseVideo();
        stream.desktop_frame.reset();
        stream.capture.reset();
        try {
            stream.capture = StartDesktopDuplication(stream.monitor, stream.device.get(),
                capture_cursor && !stream.browser_viewer);
            stream.dxgi_source_error = stream.dxgi_open_error = S_OK;
            stream.capture_pacing = DesktopCapturePacing::ForDisplay(
                stream.monitor, static_cast<unsigned>(stream.requested_frame_rate));
            stream.capture_retry_due = 0;
            return true;
        } catch (const winrt::hresult_error& error) {
            stream.dxgi_open_error = error.code().value;
        } catch (...) {
            stream.dxgi_open_error = E_FAIL;
        }
        stream.capture_retry_due = GetTickCount64() + 200;
        return false;
    }

    bool ApplyVideoSettings(ActiveStream& stream, StreamQuality resolution, int bitrate, bool automatic = false) {
        if (stream.rtc->SupportsLiveVideoTarget()) {
            auto rate = stream.browser_rate;
            if (!automatic) rate = {};
            else if (rate.Cap() != bitrate) rate.Start(bitrate, GetTickCount64());
            if (!ApplyBrowserVideoTarget(stream, automatic ? rate.Target() : bitrate)) return false;
            stream.browser_rate = rate;
            stats.video_bitrate_limit_bps = bitrate;
        } else if (stats.video_bitrate_limit_bps != bitrate) {
            if (!stream.rtc->SetVideoBitrate(bitrate)) return false;
            stats.video_bitrate_limit_bps = bitrate;
        }
        if (stream.quality != resolution) {
            stream.quality = resolution;
            stream.quality_refresh_due = QpcNow() + QpcFrequency();
        }
        detail = stream.SharingStatus();
        return true;
    }

    static bool ApplyBrowserVideoTarget(ActiveStream& stream, int bitrate) {
        if (stream.browser_target == bitrate) return true;
        if (!stream.rtc->SetLiveVideoTarget(bitrate)) return false;
        stream.browser_target = bitrate;
        if (const auto& trace = stream.events->Trace()) {
            trace->Record("browser_video_target", bitrate, stream.browser_rate.Target(), 0);
        }
        return true;
    }

    MediaCapabilities MediaCapabilitiesFor(const ActiveStream& stream) const {
        auto caps = StandardVideoCapabilities(desktop_video_max_dimension, desktop_video_max_dimension,
            desktop_video_max_pixels, !host || stream.rtc->SupportsVideoFrameRateChange()
                ? 60 : static_cast<std::uint8_t>(stream.requested_frame_rate));
        if (host && ValidDesktopVideoSize(stats.width, stats.height)) {
            caps.source_width = static_cast<std::uint16_t>(stats.width);
            caps.source_height = static_cast<std::uint16_t>(stats.height);
        }
        return caps;
    }

    MediaSettings ApplyMediaSettings(ActiveStream& stream, MediaSettings requested) {
        const MediaSettings rejected{0, requested.fps, requested.color, requested.automatic};
        if (requested.automatic && !stream.rtc->SupportsLiveVideoTarget()) return rejected;
        const auto local = MediaCapabilitiesFor(stream);
        const auto colors = CommonVideoColors(local, stream.media.Remote(),
            local.source_width, local.source_height, requested.fps);
        const auto previous_fps = stream.requested_frame_rate;
        const auto fps = static_cast<StreamFrameRate>(requested.fps);
        if (!(colors & ColorMask(requested.color)) ||
            (fps != previous_fps && !stream.rtc->SetVideoFrameRate(requested.fps))) {
            return rejected;
        }
        if (!ApplyVideoSettings(stream, StreamQuality::source, static_cast<int>(requested.bitrate), requested.automatic)) {
            if (fps != previous_fps) stream.rtc->SetVideoFrameRate(static_cast<unsigned>(previous_fps));
            return rejected;
        }
        if (fps != previous_fps) {
            stream.requested_frame_rate = fps;
            stats.target_fps = requested.fps;
            if (!stream.console_capture)
                stream.capture_pacing = DesktopCapturePacing::ForDisplay(stream.monitor, requested.fps);
            if (stream.console_frames) stream.console_frames->SetFrameRate(requested.fps);
        }
        return requested;
    }

    bool host;
    bool console_capture{};
    ConnectionOptions connection;
    HostConnectionCodeSource host_connection_code;
    bool drawable{true};
    StreamState state{StreamState::idle};
    std::wstring detail;
    HDESK attached_desktop{};
    std::wstring desktop_name;
    struct TunnelBridge {
        std::mutex mutex;
        MiniRtcCall* rtc{};
    };
    std::shared_ptr<TunnelBridge> tunnel_bridge{std::make_shared<TunnelBridge>()};
    std::unique_ptr<TcpTunnelEndpoint> tunnel;
    std::unique_ptr<ActiveStream> active;
    std::optional<Reconnect> reconnect;
    StreamStatistics stats;
    StreamQuality requested_quality{StreamQuality::p1080};
    VideoBitratePreset requested_bitrate{VideoBitratePreset::automatic};
    std::optional<MediaSettings> requested_media;
    StreamAudioOptions audio_options{};
    std::int64_t start{};
    double capture_to_submit_total{};
    double draw_to_present_total{};
    std::int64_t decoded_frame_wait_ticks{};
    std::deque<StreamStatistics> samples;
    std::deque<PluginUiCommand> pending_ui_commands;
    PluginNotices pending_notices;

    ~Impl() {
        if (tunnel_bridge) {
            const std::lock_guard lock(tunnel_bridge->mutex);
            tunnel_bridge->rtc = nullptr;
        }
        if (tunnel) tunnel->SetTransport({}, false);
        if (active && active->rtc) active->rtc->SetTunnelReceiver({});
        active.reset();
        if (!connection.machine_code.empty()) SecureZeroMemory(connection.machine_code.data(), connection.machine_code.size());
        tunnel.reset();
        if (attached_desktop) CloseDesktop(attached_desktop);
    }
};

StreamSession::StreamSession(bool host, ConnectionOptions connection)
    : impl_(std::make_unique<Impl>(host, std::move(connection))) {}
StreamSession::~StreamSession() = default;

void StreamSession::Start(HMONITOR monitor, HWND surface, StreamFrameRate frame_rate) {
    if (impl_->active) return;
    impl_->reconnect.reset();
    impl_->lan_device_id.clear();
    impl_->lan_device_name.clear();
    Open(monitor, surface, frame_rate);
}

void StreamSession::UseConsoleCapture() {
    if (!impl_->host || impl_->active) throw std::logic_error("只能在被控会话启动前配置控制台采集");
    impl_->console_capture = true;
}

void StreamSession::EnableLanBrowser(bool enabled, std::filesystem::path certificate_dir) {
    if (!impl_->host || !impl_->connection.lan_direct || impl_->active) {
        throw std::logic_error("浏览器访问只能在启动局域网被控前配置");
    }
    impl_->connection.lan_browser_enabled = enabled;
    impl_->connection.lan_browser_certificate_dir = std::move(certificate_dir);
}

const char* StreamSession::MachineNumber() const noexcept {
    return impl_->machine_number.empty() ? nullptr : impl_->machine_number.c_str();
}

const char* StreamSession::LanDeviceId() const noexcept { return impl_->lan_device_id.c_str(); }
const char* StreamSession::LanDeviceName() const noexcept { return impl_->lan_device_name.c_str(); }

void StreamSession::SetLanHostIdentity(std::filesystem::path directory, std::int64_t expires_at) {
    if (!impl_->host || impl_->active || !impl_->connection.lan_direct) throw std::logic_error("Invalid LAN host configuration");
    impl_->connection.lan_identity_directory = std::move(directory);
    impl_->connection.lan_code_expires_at = expires_at;
}

void StreamSession::SetHostConnectionCodeSource(HostConnectionCodeSource source) {
    if (!impl_->host || impl_->active) throw std::logic_error("Invalid host connection code source");
    impl_->host_connection_code = std::move(source);
}

void StreamSession::SetLanMachineNumber(std::string_view number) {
    auto* server = impl_->active ? dynamic_cast<DirectSignalServer*>(impl_->active->signal.get()) : nullptr;
    if (server) server->SetMachineNumber(number);
}

void StreamSession::SetLanCode(std::wstring_view code) {
    if (impl_->host || impl_->active || !impl_->connection.lan_direct ||
        !ValidLanAccessCode(winrt::to_string(code))) throw std::invalid_argument("Invalid LAN access code update");
    auto& previous = impl_->connection.lan_access_code;
    SecureZeroMemory(previous.data(), previous.size() * sizeof(wchar_t));
    previous.assign(code);
}

void StreamSession::SetExpectedLanId(std::string_view id) {
    if (impl_->host || impl_->active || !impl_->connection.lan_direct || !ValidLanHostId(id)) {
        throw std::invalid_argument("Invalid LAN device identity");
    }
    impl_->connection.expected_lan_id = id;
}

void StreamSession::SetMachineCode(std::string_view code) {
    auto& previous = impl_->connection.machine_code;
    if (impl_->host || previous.empty() || !ValidMachineCode(code) ||
        (impl_->state != StreamState::idle && impl_->state != StreamState::stopped)) {
        throw std::invalid_argument("只能更新已断开的机器号连接的连接码");
    }
    SecureZeroMemory(previous.data(), previous.size());
    previous.assign(code);
}

std::uint16_t StreamSession::LanBrowserPort() const noexcept {
    const auto* server = impl_->active ? dynamic_cast<const DirectSignalServer*>(impl_->active->signal.get()) : nullptr;
    return server ? server->BrowserPort() : 0;
}

const char* StreamSession::LanBrowserAuthority() const noexcept {
    const auto* server = impl_->active ? dynamic_cast<const DirectSignalServer*>(impl_->active->signal.get()) : nullptr;
    return server ? server->BrowserAuthority() : "";
}

const wchar_t* StreamSession::AttachConsoleCapture() {
    auto* active = impl_->active.get();
    if (!active || !active->console_capture || impl_->state != StreamState::streaming ||
        active->transport_close_deadline) return nullptr;
    if (active->console_frames) return active->console_frames->Name().c_str();
    auto frames = WinDesktopChannel::Create();
    if (!frames) throw std::runtime_error("无法创建控制台桌面采集通道");
    const auto limits = LimitsFor(active->quality);
    frames->SetFrameRate(static_cast<unsigned>(active->requested_frame_rate));
    if (!frames->SetCaptureSize(limits.width, limits.height)) throw std::runtime_error("无法设置控制台采集分辨率");
    active->console_frames = std::move(frames);
    active->rtc->SetAudioReceiver([weak = std::weak_ptr(active->console_frames)](
        std::string_view source, const char* data, std::size_t size) {
        if (source.empty() || source == "mic_audio") {
            if (const auto channel = weak.lock()) channel->WriteAudio({data, size});
        }
    });
    UpdateConsoleOptions();
    active->rtc->SetAudioSendPaused(!active->remote_speaker_enabled);
    return active->console_frames->Name().c_str();
}

void StreamSession::DetachConsoleCapture() {
    if (auto* active = impl_->active.get(); active && active->console_frames) {
        active->events->SetDesktopInput(nullptr);
        active->console_frames->Stop();
        if (active->rtc) {
            active->rtc->PauseVideo();
            active->rtc->SetAudioReceiver({});
            active->rtc->SetAudioSendPaused(true);
        }
        if (active->pending_relay) active->pending_relay->rtc->PauseVideo();
        active->console_frames.reset();
        if (active->observers) active->observers->ClearFrame();
        active->console_cursor.clear();
        active->desktop_frame.reset();
        active->console_frame_submitted = false;
        impl_->detail = active->SharingStatus();
    }
}

void StreamSession::UpdateConsoleOptions() {
    if (!impl_->active || !impl_->active->console_frames) return;
    auto& active = *impl_->active;
    const bool input = InputReady() && active.input_mode == StreamInputMode::desktop;
    if (!input) active.events->SetDesktopInput(nullptr);
    const bool available = impl_->state == StreamState::streaming && !active.transport_close_deadline;
    if (active.console_frames->SetOptions({input, available && active.remote_speaker_enabled,
            input && active.remote_mic_enabled, active.remote_mic_fallback,
            active.browser_viewer || (input && active.cursor_requested)}) && input) {
        active.events->SetDesktopInput(active.console_frames.get());
    }
}

void StreamSession::Open(HMONITOR monitor, HWND surface, StreamFrameRate frame_rate,
    std::unique_ptr<DirectSignalServer> listener) {
    auto& connection = impl_->connection;
    if (!connection.machine_code.empty()) connection.ice_servers.clear();
    if (!MiniRtcCall::Available(connection)) {
        throw std::runtime_error("MiniRTC 模块不可用或包含不支持的 turns: 地址");
    }
    auto trace = connection.latency_trace_dir.empty() ? nullptr
        : std::make_shared<LatencyTrace>(connection.latency_trace_dir, impl_->host);
    auto active = std::make_unique<ActiveStream>(std::move(trace));
    if (impl_->requested_media) active->native_rate.Configure(*impl_->requested_media, GetTickCount64());
    active->diagnostics = !impl_->host && connection.diagnostics;
    active->console_capture = impl_->console_capture;
    active->monitor = impl_->host && !active->console_capture ? ResolveValidMonitor(monitor) : monitor;
    active->surface = surface;
    active->requested_frame_rate = frame_rate;
    const auto target_fps = static_cast<unsigned>(frame_rate);
    const auto target = !impl_->host ? winrt::to_string(connection.remote_device) : std::string{};
    if (connection.lan_direct) {
        if (impl_->host) {
            if (listener) {
                listener->ReplacePeerEvents(active->events);
                active->signal = std::move(listener);
            } else {
                active->signal = std::make_unique<DirectSignalServer>(active->events, connection.lan_host,
                    connection.lan_port, connection.lan_access_code, kLanDiscoveryPort, connection.lan_browser_enabled,
                    nullptr, connection.lan_browser_certificate_dir,
                    impl_->lan_device_id = LoadLanHostId(connection.lan_identity_directory), connection.lan_code_expires_at,
                    impl_->host_connection_code);
            }
        } else {
            active->signal = std::make_unique<DirectSignalClient>(active->events, connection.lan_host,
                connection.lan_port, connection.lan_access_code, !impl_->reconnect, connection.expected_lan_id);
        }
    } else if (!connection.machine_code.empty()) {
        if (impl_->host) active->machine_auth = std::make_unique<MachineHostAuth>(connection.machine_identity);
        if (impl_->host && connection.auto_control) {
            active->observers = std::make_unique<MachineObservers>();
        }
        active->signal = std::make_unique<SignalSocket>(active->events, connection.signal_url,
            impl_->host ? "listen_machine_web" : "join_machine",
            impl_->host ? active->machine_auth->PublicKey() : target, connection.access_token,
            !impl_->host || active->observers != nullptr,
            impl_->host ? active->observers != nullptr : !connection.stun_only && !connection.relay_only);
    } else {
        active->signal = std::make_unique<SignalSocket>(active->events, connection.signal_url,
            impl_->host ? "listen_internet" : active->diagnostics ? "join_diagnostics" : "join_internet",
            target, connection.access_token);
    }
    impl_->samples.clear();
    impl_->stats = {};
    impl_->stats.target_fps = impl_->host ? target_fps : 0;
    impl_->capture_to_submit_total = impl_->draw_to_present_total = 0;
    impl_->decoded_frame_wait_ticks = 0;
    impl_->active = std::move(active);
    if (connection.lan_direct) {
        impl_->detail = impl_->host
            ? (L"正在启动局域网直连监听 · 端口 " + std::to_wstring(connection.lan_port))
            : (L"正在直连 " + connection.lan_host + L":" + std::to_wstring(connection.lan_port));
    } else {
        impl_->detail = L"正在连接信令服务 · " + connection.signal_url;
    }
    impl_->state = StreamState::waiting;
}

const char* StreamSession::LanPairingCode() const noexcept {
    return impl_->active && !impl_->active->lan_pairing_code.empty() ? impl_->active->lan_pairing_code.c_str() : nullptr;
}

bool StreamSession::ConfirmLanHost(bool verified) noexcept {
    if (!LanPairingCode()) return false;
    impl_->active->signal->ConfirmLanHost(verified);
    impl_->active->lan_pairing_code.clear();
    return true;
}

void StreamSession::Approve(StreamInputMode input) {
    if (!impl_->host || impl_->state != StreamState::approval) return;
    auto& active = *impl_->active;
    if (active.diagnostics) {
        active.negotiation_start = QpcNow();
        impl_->state = StreamState::negotiating;
        impl_->detail = L"正在建立只读诊断连接";
        active.rtc = std::make_unique<MiniRtcCall>(true, active.events, impl_->connection,
            false, 30, nullptr, nullptr, true);
        active.signal->Send("accept", "diagnostics");
        return;
    }
    active.input_mode = input;
    if (input == StreamInputMode::desktop && !active.console_capture && !impl_->agent_prompt_input_blocked) {
        active.desktop = std::make_unique<DesktopInput>(active.monitor, active.events->Trace().get());
    }
    active.negotiation_start = QpcNow();
    impl_->state = StreamState::negotiating;
    impl_->detail = L"已授权，正在建立视频连接";
    const bool allow_input = input == StreamInputMode::desktop;
    try {
        // Console capture supplies NV12 pixels through shared memory. The
        // service can still use its own D3D11 device to encode those pixels.
        active.device = CreateD3d11Device(true);
    } catch (const winrt::hresult_error& error) {
        if (!active.console_capture) throw;
        if (const auto& trace = active.events->Trace()) {
            trace->Record("console_encoder_device_failed", static_cast<std::uint32_t>(error.code().value));
        }
    }
    active.rtc = std::make_unique<MiniRtcCall>(true, active.events, impl_->connection, allow_input,
        impl_->stats.target_fps, active.device.get(), nullptr, false, active.browser_viewer,
        allow_input ? active.lan_files : nullptr);
    active.signal->Send("accept", allow_input ? "control" : "view");
}

void StreamSession::SetQuality(StreamQuality quality) {
    impl_->requested_media.reset();
    impl_->requested_quality = quality;
    if (impl_->active) {
        impl_->active->native_rate = {};
        impl_->active->video_settings.RequestAgain();
    }
    UpdateVideoSettings();
}

void StreamSession::SetVideoBitratePreset(VideoBitratePreset preset) {
    impl_->requested_media.reset();
    impl_->requested_bitrate = preset;
    if (impl_->active) {
        impl_->active->native_rate = {};
        impl_->active->video_settings.RequestAgain();
    }
    UpdateVideoSettings();
}

void StreamSession::SetMediaSettings(MediaSettings settings) {
    if (!ValidMediaSettings(settings)) throw std::invalid_argument("Invalid media settings");
    if (impl_->requested_media == settings) return;
    impl_->requested_media = settings;
    if (impl_->active) {
        impl_->active->native_rate.Configure(settings, GetTickCount64());
        impl_->active->media.RequestAgain();
    }
    UpdateVideoSettings();
}

MediaState StreamSession::CurrentMediaState() const {
    if (impl_->host || impl_->state != StreamState::streaming || !impl_->active || !impl_->active->rtc) return {};
    const auto& active = *impl_->active;
    return ViewerMediaState(active.media.Remote(), impl_->MediaCapabilitiesFor(active),
        impl_->stats.presented ? active.media.Applied() : std::nullopt);
}

RelayState StreamSession::CurrentRelayState() const noexcept {
    const auto* active = impl_->active.get();
    if (!active || impl_->host || impl_->state != StreamState::streaming || !active->relay_available ||
        active->transport_close_deadline) return RelayState::unavailable;
    if (active->relay_deadline) return RelayState::switching;
    if (!active->rtc->InputReady() || !impl_->stats.presented) return RelayState::unavailable;
    const auto path = active->rtc->SelectedIcePath();
    if (path == IcePath::unknown) return RelayState::unavailable;
    return path == IcePath::relay ? RelayState::relay : RelayState::direct;
}

void StreamSession::ToggleRelay() {
    const auto state = CurrentRelayState();
    if (state != RelayState::direct && state != RelayState::relay) {
        throw std::runtime_error("此会话当前无法切换中转");
    }
    auto& active = *impl_->active;
    active.relay_requested = state == RelayState::direct;
    active.signal->Send(active.relay_requested ? "relay_start" : "relay_stop");
    active.relay_deadline = GetTickCount64() + 20'000;
}

void StreamSession::SetAudioOptions(StreamAudioOptions options) {
    options.speaker_volume = std::clamp(options.speaker_volume, 0.0f, 1.0f);
    impl_->audio_options = options;
    ApplyAudioOptions();
}

StreamAudioOptions StreamSession::AudioOptions() const noexcept {
    return impl_->audio_options;
}

void StreamSession::ApplyAudioOptions() {
    if (impl_->host || impl_->state != StreamState::streaming || !impl_->active) return;
    auto& active = *impl_->active;
    if (active.diagnostics || active.machine_view_only) return;
    if (!active.rtc || active.transport_close_deadline) return;
    const auto& opt = impl_->audio_options;

    if (active.audio_player) {
        active.audio_player->SetMuted(!opt.speaker_enabled);
        active.audio_player->SetVolume(opt.speaker_volume);
    }
    if (opt.mic_enabled) {
        if (!active.audio_capture) {
            active.audio_capture = std::make_unique<AudioCapture>(AudioCapture::Mode::microphone,
                [rtc = active.rtc.get()](const char* data, std::size_t size) {
                    rtc->SendAudio(data, size, "mic_audio");
                });
        }
        active.audio_capture->SetPaused(false);
        active.rtc->SetAudioSendPaused(false);
    } else {
        if (active.audio_capture) {
            active.audio_capture->Stop();
            active.audio_capture.reset();
        }
        active.rtc->SetAudioSendPaused(true);
    }

    std::uint16_t flags{};
    if (opt.speaker_enabled) flags |= audio_flag_speaker;
    if (opt.mic_enabled) flags |= audio_flag_mic;
    if (opt.mic_speaker_fallback) flags |= audio_flag_mic_fallback;
    const InputPacket packet{InputKind::set_audio_settings, flags, 0, 0,
        ++active.outgoing_input_sequence, GetTickCount64()};
    active.rtc->SendAudioSettings(packet);
}

void StreamSession::BindTunnel() {
    auto& active = *impl_->active;
    if (active.diagnostics || !active.rtc->TunnelSupported()) return;
    if (!impl_->tunnel) {
        impl_->tunnel = std::make_unique<TcpTunnelEndpoint>(
            impl_->host ? TcpTunnelEndpoint::Mode::host : TcpTunnelEndpoint::Mode::viewer,
            TcpTunnelEndpoint::SendFrame{}, TcpTunnelEndpoint::OnChange{}, PortForwardPolicy(impl_->host));
    }
    {
        const std::lock_guard lock(impl_->tunnel_bridge->mutex);
        impl_->tunnel_bridge->rtc = active.rtc.get();
    }
    impl_->tunnel->SetTransport([bridge = impl_->tunnel_bridge](std::string_view bytes) {
        const std::lock_guard lock(bridge->mutex);
        return bridge->rtc && bridge->rtc->SendTunnelFrame(bytes);
    }, true);
    active.rtc->SetTunnelReceiver([tunnel = impl_->tunnel.get()](std::string_view frame) {
        tunnel->ReceiveFrame(frame);
    });
}

void StreamSession::CommitRelay() {
    auto& active = *impl_->active;
    auto& relay = *active.pending_relay;
    const bool relayed = relay.relay_only;
    active.rtc->Retire();
    active.rtc->SetPluginsConnected(false);
    active.ResetInput();
    if (active.console_frames) active.console_frames->Submit({InputKind::reset});
    if (active.audio_capture) active.audio_capture->Stop();
    active.audio_capture.reset();
    auto audio_receiver = active.rtc->TakeAudioReceiver();
    active.rtc->SetTunnelReceiver({});
    {
        const std::lock_guard lock(impl_->tunnel_bridge->mutex);
        impl_->tunnel_bridge->rtc = nullptr;
    }
    if (impl_->tunnel) impl_->tunnel->SetTransport({}, false);
    relay.events->ForwardTo(active.events);
    active.rtc = std::move(relay.rtc);
    active.relay_id = std::move(relay.id);
    active.pending_relay.reset();
    active.relay_deadline = 0;
    active.input_ready = active.rtc->InputReady();
    if (!active.console_capture) active.events->SetDesktopInput(InputReady() ? active.desktop.get() : nullptr);
    UpdateConsoleOptions();
    active.rtc->SetAudioReceiver(std::move(audio_receiver));
    if (impl_->host) {
        if (!active.console_capture) active.StartDesktopAudio();
        active.rtc->SetAudioSendPaused(!active.remote_speaker_enabled || (active.console_capture && !active.console_frames));
        if (active.rtc->SupportsLiveVideoTarget()) {
            active.browser_target = 0;
            active.reported_browser_target.reset();
            if (active.browser_rate.Active()) active.browser_rate.ResetLink(GetTickCount64());
        } else if (const auto limit = impl_->stats.video_bitrate_limit_bps) {
            active.rtc->SetVideoBitrate(*limit);
        }
        active.cursor_sent = false;
    } else {
        active.native_rate.ResetLink(GetTickCount64());
        active.last_rate_sample = 0;
        active.cursor_requested = false;
        ApplyAudioOptions();
        PollCursor();
        impl_->pending_notices.push({relayed ? L"已切换至 TURN 中转" : L"已切回直连", "", {}, NoticeLevel::info});
    }
    active.rtc->SetPluginsConnected(true);
    BindTunnel();
}

void StreamSession::ReportRelayFailure() {
    auto& active = *impl_->active;
    if (!active.rtc->InputReady()) {
        Recover(L"中转切换失败，原连接已断开");
        return;
    }
    impl_->pending_notices.push({L"切换失败，继续使用原连接", "", {}, NoticeLevel::warning});
}

void StreamSession::UpdateVideoSettings() {
    if (impl_->state != StreamState::streaming) return;
    auto& active = *impl_->active;
    if (!active.rtc || active.diagnostics || active.machine_view_only || active.transport_close_deadline) return;
    const auto now = GetTickCount64();
    const auto local = impl_->MediaCapabilitiesFor(active);
    const auto send = [&](const MediaMessage& message) {
        if (impl_->host && active.rtc->SupportsLiveVideoTarget() && std::holds_alternative<MediaCapabilities>(message)) {
            active.rtc->SendMedia(BrowserVideoRateSupport{});
        }
        return active.rtc->SendMedia(message);
    };
    active.media.Publish(local, now, send);
    if (impl_->host) return;
    if (impl_->requested_media) {
        const auto settings = SelectMediaSettings(*impl_->requested_media,
            ViewerMediaState(active.media.Remote(), local, active.media.Applied()));
        if (settings) active.media.Request(active.native_rate.Request(*settings), now, send);
        return;
    }
    const auto resolution = impl_->requested_quality;
    const auto preset = impl_->requested_bitrate == VideoBitratePreset::automatic ? active.plugin_bitrate : impl_->requested_bitrate;
    const auto bitrate = VideoBitrateLimit(preset);

    if (active.video_settings.Update({resolution, bitrate}, now, active.outgoing_input_sequence,
            [&](const InputPacket& request) { return active.rtc->SendVideoSettings(request); })) {
        impl_->detail = L"画质设置未获确认";
    }
}

void StreamSession::Stop(std::wstring status) {
    impl_->reconnect.reset();
    Close(std::move(status), true);
}

void StreamSession::Close(std::wstring status, bool intentional) {
    impl_->machine_number.clear();
    DetachConsoleCapture();
    if (impl_->tunnel_bridge) {
        const std::lock_guard lock(impl_->tunnel_bridge->mutex);
        impl_->tunnel_bridge->rtc = nullptr;
    }
    if (impl_->tunnel) impl_->tunnel->SetTransport({}, false);
    if (auto active = std::move(impl_->active)) {
        if (active->audio_capture) active->audio_capture->Stop();
        active->audio_capture.reset();
        if (active->rtc) {
            active->rtc->SetAudioReceiver({});
            active->rtc->SetTunnelReceiver({});
            active->rtc->SetPluginsConnected(false);
            if (!impl_->host) {
                if (auto* plugins = active->rtc->Plugins()) {
                    plugins->Stop();
                    for (auto& command : plugins->TakeUiCommands()) {
                        impl_->pending_ui_commands.push_back(std::move(command));
                    }
                }
            }
        }
        if (active->audio_player) active->audio_player->Stop();
        active->audio_player.reset();
        active->events->SetDesktopInput(nullptr);
        active->desktop.reset();
        active->capture.reset();
        active->pixels.reset();
        if (intentional && active->signal) active->signal->EndSession();
        active->signal.reset();
        active->rtc.reset();
    }
    if (intentional) impl_->tunnel.reset();
    impl_->state = StreamState::stopped;
    impl_->detail = std::move(status);
}

void StreamSession::Recover(std::wstring status) {
    auto& retry = impl_->reconnect;
    const auto& active = *impl_->active;
    if (active.machine_view_only) {
        Stop(std::move(status));
        return;
    }
    if (!retry && impl_->state != StreamState::streaming && !active.host_registered) {
        Close(std::move(status), false);
        return;
    }
    const auto now = GetTickCount64();
    if (!retry) {
        retry.emplace(Impl::Reconnect{active.monitor, active.surface, active.requested_frame_rate,
            ReconnectWindow(now), DesktopControl()});
    }
    retry->window.Schedule(now);
    Close(std::move(status), false);
    impl_->state = StreamState::reconnecting;
}

void StreamSession::Resize(bool drawable) noexcept {
    impl_->drawable = drawable;
    if (impl_->active) impl_->active->redraw = true;
}

void StreamSession::DisplayChanged() noexcept {
    if (impl_->host && impl_->active) {
        if (const auto resolved = ResolveValidMonitor(impl_->active->monitor)) {
            impl_->active->monitor = resolved;
        }
    }
}

HANDLE StreamSession::Event() const noexcept {
    return impl_->active ? impl_->active->events->Ready() : nullptr;
}

HANDLE StreamSession::CaptureEvent() const noexcept {
    const auto* active = impl_->active.get();
    if (!active) return nullptr;
    if (active->console_frames) return active->console_frames->Ready();
    return active->capture ? active->capture->ReadyEvent() : nullptr;
}

HANDLE StreamSession::PresentEvent() const {
    if (impl_->active && impl_->active->renderer && impl_->drawable) {
        const auto& active = *impl_->active;
            if (active.rtc->HasFrame() || (active.pending_relay && active.pending_relay->ViewerReady() &&
                active.pending_relay->rtc->HasFrame()) || (active.redraw && active.renderer->HasImage())) {
            return active.renderer->PresentEvent();
        }
    }
    return nullptr;
}

bool StreamSession::CanPresent() const noexcept {
    return impl_->active && impl_->active->renderer && impl_->active->renderer->HasImage();
}

void StreamSession::ProcessEvents() {
    bool poll_cursor{};
    for (auto& event : impl_->active->events->Drain()) {
        auto& active = *impl_->active;
        switch (event.type) {
        case StreamEventType::signal_lost:
            impl_->machine_number.clear();
            [[fallthrough]];
        case StreamEventType::media_lost:
            // The old peer can report its close after the new peer has been promoted.
            if (event.type == StreamEventType::media_lost && active.rtc &&
                (active.rtc->IsConnected() || (!impl_->host && active.pending_relay && active.pending_relay->commit_sent))) break;
            if (impl_->state == StreamState::streaming) {
                if (!active.transport_close_deadline) {
                    active.transport_close_deadline = GetTickCount64() + close_grace_ms;
                    if (active.rtc) {
                        active.rtc->SetPluginsConnected(false);
                        active.rtc->SetTunnelReceiver({});
                    }
                    if (impl_->tunnel_bridge) {
                        const std::lock_guard lock(impl_->tunnel_bridge->mutex);
                        impl_->tunnel_bridge->rtc = nullptr;
                    }
                    if (impl_->tunnel) impl_->tunnel->SetTransport({}, false);
                    active.events->SetDesktopInput(nullptr);
                    active.ResetInput();
                    DetachConsoleCapture();
                    impl_->detail = winrt::to_hstring(event.payload).c_str();
                }
                break;
            }
            Recover(winrt::to_hstring(event.payload).c_str());
            return;
        case StreamEventType::error:
            Stop(winrt::to_hstring(event.payload).c_str());
            return;
        case StreamEventType::signal: {
            if (!impl_->host && event.name == "relay_available") {
                active.relay_available = !impl_->connection.machine_code.empty() && !active.machine_view_only;
                break;
            }
            if (!impl_->connection.machine_code.empty() && event.name.starts_with("relay_")) {
                const bool can_switch = impl_->host ? active.input_mode == StreamInputMode::desktop : active.relay_available;
                if (can_switch && impl_->state == StreamState::streaming && !active.transport_close_deadline) {
                    const bool switching = !impl_->host && active.relay_deadline != 0;
                    if (active.HandleRelay(event.name, event.payload, impl_->connection, impl_->stats, impl_->host)) {
                        CommitRelay();
                    } else if (switching && !active.relay_deadline) {
                        ReportRelayFailure();
                        if (impl_->state != StreamState::streaming) return;
                    }
                }
                break;
            }
            if (event.name == "observer" && active.observers) {
                if (active.host_registered && !impl_->machine_number.empty() && !active.transport_close_deadline) {
                    active.observers->Receive(event.payload, *active.signal, *active.machine_auth,
                        impl_->machine_number, impl_->connection, active.device.get());
                }
                break;
            }
            if (event.name == "lan_identity") {
                impl_->lan_device_id = event.payload;
                break;
            }
            if (event.name == "lan_name") {
                impl_->lan_device_name = event.payload;
                break;
            }
            auto& connection = impl_->connection;
            if (!connection.machine_code.empty() && impl_->state == StreamState::waiting) {
                if (event.name == "machine_identity_challenge" && active.machine_auth && !active.machine_challenge_seen) {
                    const auto proof = active.machine_auth->SignChallenge(event.payload);
                    if (proof.empty()) { Stop(L"公网设备身份挑战无效"); return; }
                    active.machine_challenge_seen = true;
                    active.signal->Send("machine_identity_proof", proof);
                    break;
                }
                if (event.name == "machine_challenge" && !impl_->host && !active.machine_challenge_seen) {
                    const auto proof = MachineAccessProof(winrt::to_string(connection.remote_device), event.payload,
                        connection.machine_code);
                    if (proof.empty()) { Stop(L"公网连接挑战无效"); return; }
                    active.machine_challenge_seen = true;
                    active.signal->Send("machine_proof", proof);
                    impl_->detail = L"等待被控端验证连接码";
                    break;
                }
                if (event.name == "machine_verify" && active.machine_auth && active.host_registered) {
                    const auto nonce = event.payload.substr(0, event.payload.find('\n'));
                    if (!ValidMachineNonce(nonce)) { Stop(L"公网连接挑战无效"); return; }
                    if (impl_->host_connection_code) {
                        auto code = impl_->host_connection_code();
                        active.machine_verified = ValidMachineCode(code.code) && active.machine_auth->Verify(
                            impl_->machine_number, event.payload, code.code, code.expires_at);
                        SecureZeroMemory(code.code.data(), code.code.size());
                    } else {
                        active.machine_verified = active.machine_auth->Verify(impl_->machine_number,
                            event.payload, connection.machine_code, connection.machine_code_expires_at);
                    }
                    active.signal->Send(active.machine_verified ? "machine_allow" : "machine_deny", nonce);
                    break;
                }
                if (event.name == "machine_ice") {
                    if (!active.machine_challenge_seen || (impl_->host && !active.machine_verified)) {
                        Stop(L"公网连接尚未授权");
                        return;
                    }
                    connection.ice_servers = ParseMachineIce(event.payload, connection.relay_only);
                    ApplyIceOverrides(connection, connection.stun_override, connection.stun_only);
                    if (!MiniRtcCall::Available(connection)) { Stop(L"公网中继配置不受支持"); return; }
                    break;
                }
                if (impl_->host && event.name == "ready") {
                    if (!active.machine_challenge_seen || !ValidMachineNumber(event.payload)) {
                        Stop(L"服务器返回的机器号无效");
                        return;
                    }
                    impl_->machine_number = event.payload;
                } else if ((event.name == "request" || event.name == "request_browser" || event.name == "accepted") &&
                    connection.ice_servers.empty()) {
                    Stop(L"公网连接缺少已授权的媒体配置");
                    return;
                }
            }
            if (!impl_->host && impl_->state == StreamState::waiting && event.name == "lan_confirm_host") {
                active.lan_pairing_code = event.payload;
                impl_->detail = L"请核对局域网配对码 · " + std::wstring(winrt::to_hstring(event.payload));
                break;
            }
            if (ClassifySignalTermination(event.name, event.payload, event.retryable, impl_->reconnect.has_value())
                == SignalTermination::reconnect) {
                Recover(winrt::to_hstring(event.payload).c_str());
                return;
            }
            auto signal_stage = ViewerSignalStage::inactive;
            if (!impl_->host && impl_->state == StreamState::waiting) signal_stage = ViewerSignalStage::approval;
            else if (active.rtc && (impl_->state == StreamState::negotiating || impl_->state == StreamState::streaming)) {
                signal_stage = ViewerSignalStage::media;
            }
            const auto signal = ClassifyViewerSignal(signal_stage, event.name);
            if (event.name == "lan_peer_closed" && impl_->host && impl_->connection.lan_direct) {
                const auto monitor = active.monitor;
                const auto frame_rate = active.requested_frame_rate;
                auto listener = std::unique_ptr<DirectSignalServer>(
                    static_cast<DirectSignalServer*>(active.signal.release()));
                Stop(winrt::to_hstring(event.payload).c_str());
                Open(monitor, nullptr, frame_rate, std::move(listener));
                return;
            }
            if (event.name == "ended" && impl_->host && impl_->connection.auto_control) {
                const auto monitor = active.monitor;
                const auto frame_rate = static_cast<StreamFrameRate>(impl_->stats.target_fps);
                Stop(L"Viewer 已结束会话");
                Start(monitor, nullptr, frame_rate);
                return;
            }
            if (event.name == "error" || event.name == "ended") {
                Stop(winrt::to_hstring(event.payload).c_str());
                return;
            }
            if (impl_->host && impl_->state == StreamState::waiting && event.name == "ready") {
                active.host_registered = true;
                impl_->reconnect.reset();
                if (impl_->connection.lan_direct) {
                    impl_->detail = L"局域网无人值守等待连接 · 端口 " + std::to_wstring(impl_->connection.lan_port);
                } else if (!connection.machine_code.empty()) {
                    impl_->detail = L"公网接收已上线 · 机器号 " + std::wstring(winrt::to_hstring(impl_->machine_number));
                } else {
                    impl_->detail = L"等待同账号设备连接";
                }
                if (impl_->connection.auto_control) impl_->detail += L" · 自动允许整桌面控制";
            } else if (impl_->host && impl_->state == StreamState::waiting &&
                (event.name == "request" || event.name == "request_diagnostics" ||
                    ((impl_->connection.lan_browser_enabled || active.machine_auth) && event.name == "request_browser"))) {
                if (event.name == "request_diagnostics") {
                    active.signal->Send("reject", {});
                    break;
                }
                active.diagnostics = false;
                active.browser_viewer = event.name == "request_browser";
                active.lan_files = std::move(event.lan_files);
                if (active.browser_viewer) active.remote_speaker_enabled = false;
                impl_->state = StreamState::approval;
                if (impl_->connection.auto_control) Approve(StreamInputMode::desktop);
                else impl_->detail = L"收到同账号设备连接请求，请确认授权";
            } else if (signal == ViewerSignal::waiting) {
                impl_->detail = connection.machine_code.empty()
                    ? L"等待被控端确认 · 核对码 " + std::wstring(winrt::to_hstring(event.payload))
                    : L"验证码已通过，正在建立公网连接";
            } else if (signal == ViewerSignal::accepted) {
                const auto mode = ParseSessionMode(event.payload);
                if (mode == SessionMode::invalid || active.diagnostics != (mode == SessionMode::diagnostics)) {
                    Stop(L"对端未接受所选连接模式");
                    return;
                }
                active.machine_view_only = !connection.machine_code.empty() && mode == SessionMode::view;
                impl_->state = StreamState::negotiating;
                active.negotiation_start = QpcNow();
                if (active.diagnostics) {
                    impl_->detail = L"正在建立只读诊断连接";
                    active.rtc = std::make_unique<MiniRtcCall>(false, active.events, impl_->connection,
                        false, 30, nullptr, nullptr, true);
                    break;
                }
                impl_->detail = L"Host 已允许，正在建立视频连接";
                active.device = CreateD3d11Device(true);
                active.overlays = std::make_shared<PluginOverlays>();
                active.rtc = std::make_unique<MiniRtcCall>(false, active.events, impl_->connection,
                    mode == SessionMode::control, 60, active.device.get(), active.overlays,
                    false, false, std::move(event.lan_files));
            } else if (signal == ViewerSignal::minirtc) {
                if (active.relay_id.empty()) active.rtc->ReceiveSignal(event.payload);
            } else {
                Stop(L"收到与当前会话状态不符的信令");
                return;
            }
            break;
        }
        case StreamEventType::lan_file_transfer:
            if (active.rtc) active.rtc->ReceiveLanFile(event.payload);
            break;
        case StreamEventType::minirtc_signal:
            if (MiniRtcCall::IsSessionSignal(event.payload)) {
                active.SendRtcSignal(std::move(event.payload));
            }
            break;
        case StreamEventType::connected:
            if (impl_->state == StreamState::negotiating) {
                if (active.diagnostics) {
                    impl_->start = QpcNow();
                    impl_->state = StreamState::streaming;
                    impl_->reconnect.reset();
                    impl_->detail = L"只读诊断已连接";
                    active.rtc->SetPluginsConnected(true);
                    break;
                }
                if (impl_->host) impl_->ApplyVideoSettings(active, active.quality, active.rtc->SupportsLiveVideoTarget()
                    ? BrowserVideoRate::BootstrapRate(false) : VideoBitrateLimit(VideoBitratePreset::automatic));
                if (impl_->host && !active.console_capture) {
                    if (!active.device) active.device = CreateD3d11Device(true);
                    active.pixels = std::make_unique<CapturePixels>(active.device.get());
                    // Reset the display idle timer now, then keep the display on for the session.
                    SetThreadExecutionState(ES_DISPLAY_REQUIRED);
                    active.previous_execution_state = SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
                    if (!impl_->StartCapture(active, !active.browser_viewer)) {
                        DisplayChanged();
                    }
                } else if (!impl_->host) {
                    active.renderer = std::make_unique<D3d11Preview>(active.surface, active.device);
                    try {
                        active.overlay_plugin = std::make_unique<PluginHost>(false, PluginHost::SendFrame{},
                            std::filesystem::path{}, PluginHost::Notify{}, std::filesystem::path{}, true, active.overlays);
                        active.overlay_plugin->SetConnected(true);
                    } catch (...) {
                        OutputDebugStringW(L"P2PRemote: could not start connection status plugin\n");
                    }
                }
                impl_->start = QpcNow();
                impl_->state = StreamState::streaming;
                impl_->reconnect.reset();
                if (active.input_ready) active.events->SetDesktopInput(active.desktop.get());
                impl_->detail = impl_->host ? active.SharingStatus() :
                    active.rtc->InputReady() ? L"正在接收视频" : L"正在接收视频 · 仅观看";
                if (impl_->host && !active.console_capture) {
                    active.StartDesktopAudio();
                } else if (impl_->host) {
                    active.rtc->SetAudioSendPaused(true);
                } else if (!impl_->host && !active.machine_view_only) {
                    active.audio_player = std::make_unique<AudioPlayer>(AudioPlayer::Target::default_speaker);
                    active.rtc->SetAudioReceiver([player = active.audio_player.get()](
                        std::string_view source, const char* data, std::size_t size) {
                        if (source.empty() || source == "desktop_audio") player->PushPcm(data, size);
                    });
                    ApplyAudioOptions();
                }
                active.rtc->SetPluginsConnected(true);
                BindTunnel();
            }
            break;
        case StreamEventType::stats: {
            const auto& rtc = event.counters;
            auto& stats = impl_->stats;
            stats.received = rtc.received;
            stats.decoded = rtc.decoded;
            stats.video_packets_received = rtc.video_packets_received;
            stats.upload_bps = rtc.upload_bps;
            stats.download_bps = rtc.download_bps;
            stats.video_loss_fraction = rtc.video_loss_fraction;
            stats.srtp_active = rtc.srtp_active;
            if (!rtc.video_codec.empty()) {
                stats.video_codec = winrt::to_hstring(rtc.video_codec);
            }
            if (rtc.sent_packets) {
                stats.packet_send_queue_ms = rtc.packet_send_queue_seconds * 1000 / static_cast<double>(rtc.sent_packets);
            }
            stats.ice_path = rtc.ice_path;
            stats.ice_protocol = rtc.ice_protocol;
            stats.ice_rtt_ms = rtc.ice_rtt_ms;
            if (!impl_->host && impl_->requested_media && impl_->requested_media->automatic &&
                rtc.network_sample && rtc.network_sample != active.last_rate_sample) {
                active.last_rate_sample = rtc.network_sample;
                const auto now_ms = GetTickCount64();
                const auto path = rtc.ice_path == IcePath::relay ? BrowserVideoPath::relay
                    : rtc.ice_path == IcePath::unknown ? BrowserVideoPath::unknown : BrowserVideoPath::direct;
                active.native_rate.Update(now_ms, path, rtc.ice_rtt_ms, rtc.video_loss_fraction);
            }
            if (impl_->state == StreamState::streaming) {
                if (!impl_->host) stats.decoded_replaced = active.rtc->ReplacedFrames();
                stats.seconds = QpcMilliseconds(QpcNow() - impl_->start) / 1000;
                impl_->samples.push_back(stats);
                if (impl_->samples.size() > 3600) impl_->samples.pop_front();
            }
            const PluginMetrics metrics{stats.ice_path, stats.ice_rtt_ms, stats.video_loss_fraction, stats.download_bps,
                stats.upload_bps, stats.decoded_frame_wait_ms, stats.ice_protocol, stats.width, stats.height,
                stats.seconds, stats.presented};
            if (active.rtc && active.rtc->Plugins()) active.rtc->Plugins()->UpdateMetrics(metrics);
            if (active.overlay_plugin) active.overlay_plugin->UpdateMetrics(metrics);
            break;
        }
        case StreamEventType::input_ready:
            active.input_ready = active.rtc && active.rtc->InputReady();
            if (!active.console_capture) active.events->SetDesktopInput(InputReady() ? active.desktop.get() : nullptr);
            if (!active.input_ready) {
                active.ResetInput();
                const bool was_separate = active.cursor_separate;
                active.cursor_requested = active.cursor_separate = active.cursor_frame_pending = active.cursor_sent = false;
                if (impl_->host && was_separate) {
                    active.capture_pacing.Reset();
                    if (active.capture && !active.capture->SetCursorCapture(true)) {
                        impl_->StartCapture(active, true);
                    }
                    impl_->detail = active.SharingStatus();
                }
                DestroyDecodedCursor(std::exchange(active.remote_cursor, nullptr));
            }
            UpdateConsoleOptions();
            break;
        case StreamEventType::cursor:
            if (!impl_->host && active.cursor_requested) {
                DestroyDecodedCursor(std::exchange(active.remote_cursor, DecodeCursor(event.payload)));
                active.cursor_visible = event.payload.size() != 1;
                active.cursor_separate = true;
            }
            break;
        case StreamEventType::video_settings: {
            if (impl_->state != StreamState::streaming || active.transport_close_deadline) break;
            const auto& settings = event.input;
            const auto resolution = static_cast<StreamQuality>(settings.code);
            const auto bitrate = VideoSettingsBitrate(settings);
            if (impl_->host) {
                if (active.media.Applied() || settings.kind != InputKind::set_video_settings) break;
                const auto applied = impl_->ApplyVideoSettings(active, resolution, static_cast<int>(bitrate))
                    ? impl_->stats.video_bitrate_limit_bps.value_or(0) : 0;
                active.rtc->SendVideoSettings(VideoSettingsPacket(InputKind::video_settings_reply, resolution,
                    static_cast<std::uint32_t>(applied), settings.sequence, settings.sent_ms));
            } else {
                const auto reply = active.video_settings.Acknowledge(settings);
                if (!reply) break;
                if (reply->applied_bitrate) {
                    active.quality = reply->settings.quality;
                    impl_->stats.video_bitrate_limit_bps = static_cast<int>(reply->applied_bitrate);
                    impl_->detail = L"正在接收视频";
                } else {
                    impl_->detail = L"画质设置未生效";
                }
            }
            break;
        }
        case StreamEventType::media_settings: {
            if (!event.media || impl_->state != StreamState::streaming || active.transport_close_deadline) break;
            if (auto* capabilities = std::get_if<MediaCapabilities>(&*event.media)) {
                if (const auto& trace = active.events->Trace(); trace && *capabilities != active.media.Remote()) {
                    trace->Record("media_peer_source", capabilities->source_width, capabilities->source_height);
                    for (const auto& capability : capabilities->video) {
                        trace->Record("media_peer_format", static_cast<unsigned>(capability.format),
                            (static_cast<std::uint32_t>(capability.max_width) << 16) | capability.max_height,
                            capability.max_pixels, capability.max_fps);
                    }
                }
                active.media.Receive(std::move(*capabilities));
                if (active.rtc->SupportsLiveVideoTarget()) active.reported_browser_target = BrowserVideoTarget{};
            } else if (impl_->host) {
                if (const auto* feedback = std::get_if<BrowserVideoFeedback>(&*event.media)) {
                    active.browser_rate.Update(*feedback, GetTickCount64(), active.rtc->BrowserVideoSentBytes());
                } else if (const auto* request = std::get_if<MediaSettingsRequest>(&*event.media)) {
                    active.media.ApplyRequest(*request,
                        [&](MediaSettings requested) { return impl_->ApplyMediaSettings(active, requested); },
                        [&](const MediaMessage& reply) { return active.rtc->SendMedia(reply); });
                }
            } else if (const auto* reply = std::get_if<MediaSettingsReply>(&*event.media)) {
                if (active.media.Acknowledge(*reply)) {
                    impl_->stats.video_bitrate_limit_bps = static_cast<int>(reply->settings.bitrate);
                    impl_->stats.target_fps = reply->settings.fps;
                    if (const auto& trace = active.events->Trace()) {
                        trace->Record("media_settings_applied", reply->sequence, reply->settings.fps,
                            reply->settings.bitrate, static_cast<unsigned>(reply->settings.color));
                    }
                }
            }
            break;
        }
        case StreamEventType::audio_settings: {
            if (!impl_->host || impl_->state != StreamState::streaming || active.transport_close_deadline) break;
            const auto flags = event.input.code;
            active.remote_speaker_enabled = (flags & audio_flag_speaker) != 0;
            const bool want_mic = (flags & audio_flag_mic) != 0 && active.input_mode == StreamInputMode::desktop;
            const bool want_fallback = (flags & audio_flag_mic_fallback) != 0;
            if (active.console_capture) {
                active.remote_mic_enabled = want_mic;
                active.remote_mic_fallback = want_fallback;
                UpdateConsoleOptions();
                active.rtc->SetAudioSendPaused(!active.console_frames || !active.remote_speaker_enabled);
                break;
            }
            if (active.audio_capture) active.audio_capture->SetPaused(!active.remote_speaker_enabled);
            else active.StartDesktopAudio();
            if (active.rtc) active.rtc->SetAudioSendPaused(!active.remote_speaker_enabled);
            if (want_mic) {
                if (!active.audio_player || active.remote_mic_fallback != want_fallback) {
                    active.rtc->SetAudioReceiver({});
                    active.audio_player.reset();
                    active.audio_player = std::make_unique<AudioPlayer>(
                        AudioPlayer::Target::virtual_mic_or_speaker, want_fallback);
                    active.rtc->SetAudioReceiver([player = active.audio_player.get()](
                        std::string_view source, const char* data, std::size_t size) {
                        if (source.empty() || source == "mic_audio") player->PushPcm(data, size);
                    });
                }
            } else {
                if (active.rtc) active.rtc->SetAudioReceiver({});
                active.audio_player.reset();
            }
            active.remote_mic_enabled = want_mic;
            active.remote_mic_fallback = want_fallback;
            break;
        }
        case StreamEventType::input:
            if (impl_->host && active.input_mode == StreamInputMode::desktop &&
                    event.input.kind == InputKind::cursor_ready) {
                active.cursor_requested = true;
                // A retry also asks for the current shape if the first reply never reached the Viewer.
                active.cursor_sent = false;
                poll_cursor = true;
                if (const auto& trace = active.events->Trace()) trace->Record("cursor_ready_received", event.input.sequence);
            }
            break;
        }
    }
    if (poll_cursor) PollCursor();
    if (impl_->active && impl_->active->rtc) impl_->active->rtc->ProbeWorkspace();
    ProcessPluginActions();
    UpdateVideoSettings();
}

bool StreamSession::HasPluginMenu() const {
    if (impl_->host || !InputReady()) return false;
    const auto* plugins = impl_->active->rtc->Plugins();
    return plugins && plugins->HasMenu();
}

std::vector<PluginMenuItem> StreamSession::PluginMenu() const {
    if (impl_->host || !InputReady()) return {};
    const auto* plugins = impl_->active->rtc->Plugins();
    return plugins ? plugins->Menu() : std::vector<PluginMenuItem>{};
}

void StreamSession::InvokePluginMenu(unsigned id) {
    if (impl_->host || !InputReady()) return;
    if (auto* plugins = impl_->active->rtc->Plugins()) plugins->Invoke(id);
}

std::uint32_t StreamSession::PendingAgentApproval(AgentTool* tool) const {
    if (!impl_->host || !impl_->active || !impl_->active->rtc) return 0;
    const auto* plugins = impl_->active->rtc->Plugins();
    return plugins ? plugins->PendingAgentApproval(tool) : 0;
}

void StreamSession::DecideAgentApproval(std::uint32_t id, bool approved, std::string_view image) {
    if (!impl_->host || !impl_->active || !impl_->active->rtc) return;
    if (auto* plugins = impl_->active->rtc->Plugins()) plugins->DecideAgentApproval(id, approved, image);
}

void StreamSession::RevokeAgentApproval(bool pause) {
    if (!impl_->host || !impl_->active || !impl_->active->rtc) return;
    if (auto* plugins = impl_->active->rtc->Plugins()) plugins->RevokeAgentApproval(pause);
}

void StreamSession::SetAgentPromptInputBlocked(bool blocked) {
    if (!impl_->host || impl_->agent_prompt_input_blocked == blocked) return;
    impl_->agent_prompt_input_blocked = blocked;
    auto* active = impl_->active.get();
    if (!active || active->input_mode != StreamInputMode::desktop) return;
    if (active->console_capture) {
        UpdateConsoleOptions();
        return;
    }
    if (blocked) {
        active->events->SetDesktopInput(nullptr);
        // Join the input worker before presenting the local approval buttons.
        active->desktop.reset();
    } else if (!active->desktop) {
        active->desktop = std::make_unique<DesktopInput>(active->monitor, active->events->Trace().get());
        if (InputReady()) active->events->SetDesktopInput(active->desktop.get());
    }
}

std::uint32_t StreamSession::RequestAgentSummary(AgentTool tool) {
    if (impl_->host || !impl_->active || !impl_->active->rtc || impl_->state != StreamState::streaming) return 0;
    auto* plugins = impl_->active->rtc->Plugins();
    return plugins ? plugins->RequestAgentSummary(tool) : 0;
}

std::optional<AgentSummary> StreamSession::TakeAgentSummary(std::uint32_t id) {
    if (!impl_->host && impl_->active && impl_->active->rtc) {
        if (auto* plugins = impl_->active->rtc->Plugins()) return plugins->TakeAgentSummary(id);
    }
    return AgentSummary{"disconnected", {}, {}};
}

void StreamSession::CancelAgentSummary(std::uint32_t id) {
    if (!impl_->host && impl_->active && impl_->active->rtc) {
        if (auto* plugins = impl_->active->rtc->Plugins()) plugins->CancelAgentSummary(id);
    }
}

std::vector<PluginUiCommand> StreamSession::TakePluginUiCommands() {
    if (!impl_->host && impl_->active && impl_->active->rtc) {
        if (auto* plugins = impl_->active->rtc->Plugins()) {
            for (auto& command : plugins->TakeUiCommands()) {
                impl_->pending_ui_commands.push_back(std::move(command));
            }
        }
    }
    std::vector<PluginUiCommand> result;
    result.reserve(impl_->pending_ui_commands.size());
    while (!impl_->pending_ui_commands.empty()) {
        result.push_back(std::move(impl_->pending_ui_commands.front()));
        impl_->pending_ui_commands.pop_front();
    }
    return result;
}

void StreamSession::SendPluginUiEvent(PluginUiEvent event) {
    if (impl_->host || !InputReady()) return;
    if (auto* plugins = impl_->active->rtc->Plugins()) plugins->SendUiEvent(std::move(event));
}

void StreamSession::UpdatePluginLockState(bool caps, bool num) {
    if (impl_->host || !InputReady()) return;
    if (auto* plugins = impl_->active->rtc->Plugins()) plugins->UpdateLockState(caps, num);
}

bool StreamSession::PluginCapturesLockKeys() const noexcept {
    if (impl_->host || !InputReady()) return false;
    const auto* plugins = impl_->active->rtc->Plugins();
    return plugins && plugins->CapturesLockKeys();
}

std::wstring_view StreamSession::PluginNotice() const noexcept {
    const auto* active = impl_->active.get();
    if (active && GetTickCount64() < active->plugin_notice_until) return active->plugin_notice;
    return {};
}

std::optional<p2premote::PluginNotice> StreamSession::TakePluginNotice() {
    return impl_->pending_notices.take();
}

void StreamSession::ReadOverlays(PluginOverlaySnapshot& snapshot) const {
    const auto* active = impl_->active.get();
    if (active && active->overlays && impl_->state == StreamState::streaming) {
        active->overlays->Read(snapshot);
    } else if (snapshot.revision) {
        snapshot = {};
    }
}

void StreamSession::ProcessPluginActions() {
    if (impl_->host || !InputReady()) return;
    auto& active = *impl_->active;
    auto* plugins = active.rtc->Plugins();
    if (!plugins) return;
    for (auto& action : plugins->TakeActions()) {
        switch (action.kind) {
        case PluginAction::Kind::notice:
            if (action.notice.toast) {
                active.plugin_notice = action.notice.text;
                active.plugin_notice_until = GetTickCount64() + 4'000;
            }
            impl_->pending_notices.push(std::move(action.notice));
            break;
        case PluginAction::Kind::input:
            action.input.sent_ms = GetTickCount64();
            if (!active.rtc->SendInputCommand(action.input)) {
                active.plugin_notice = L"未能发送快捷输入，请确认对端支持办公插件";
                active.plugin_notice_until = GetTickCount64() + 4'000;
                impl_->pending_notices.push({active.plugin_notice, "shortcut-macros", {}, NoticeLevel::error});
            }
            break;
        case PluginAction::Kind::bitrate:
            if (active.plugin_bitrate != action.bitrate) {
                active.plugin_bitrate = action.bitrate;
                if (impl_->requested_bitrate == VideoBitratePreset::automatic) active.video_settings.RequestAgain();
            }
            break;
        }
    }
}

bool StreamSession::InputReady() const noexcept {
    return impl_->state == StreamState::streaming && impl_->active && impl_->active->input_ready
        && !impl_->active->transport_close_deadline && !impl_->agent_prompt_input_blocked
        && (!impl_->active->console_capture || impl_->active->console_frames);
}

bool StreamSession::LocalCursor(HCURSOR& cursor) const noexcept {
    if (impl_->host || !InputReady() || !impl_->active->cursor_separate) return false;
    const auto& active = *impl_->active;
    cursor = active.cursor_visible
        ? (active.remote_cursor ? active.remote_cursor : LoadCursorW(nullptr, IDC_ARROW)) : nullptr;
    return true;
}

void StreamSession::PollCursor() {
    if (!InputReady()) return;
    auto& active = *impl_->active;
    if (!impl_->host) {
        if (!impl_->connection.video_cursor && !active.cursor_requested) {
            active.cursor_requested = SubmitInput({InputKind::cursor_ready});
        }
        return;
    }
    if (active.console_capture) {
        UpdateConsoleOptions();
        return;
    }
    if (!active.cursor_requested || !active.capture) return;
    if (!active.cursor_separate) {
        active.cursor_separate = active.capture->SetCursorCapture(false);
        if (!active.cursor_separate) {
            active.cursor_requested = false;
            return;
        }
        // Browser capture already excludes the cursor before the viewer requests its shape.
        active.cursor_frame_pending = !active.browser_viewer;
        active.capture_pacing.Reset();
        impl_->detail = active.SharingStatus();
    }
    if (active.cursor_frame_pending) return;

    CURSORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetCursorInfo(&info)) return;
    const bool visible = (info.flags & CURSOR_SHOWING) != 0 && info.hCursor;
    if (active.cursor_sent && visible == active.cursor_visible && (!visible || info.hCursor == active.last_cursor)) return;
    auto packet = visible ? EncodeCursor(info.hCursor) : std::string(1, cursor_marker);
    if (packet.empty()) packet = {cursor_marker, 'A'};
    if (active.rtc->SendCursor(packet)) {
        if (!active.cursor_sent) {
            if (const auto& trace = active.events->Trace()) trace->Record("cursor_shape_sent", packet.size());
        }
        active.cursor_sent = true;
        active.cursor_visible = visible;
        active.last_cursor = info.hCursor;
    }
}

bool StreamSession::DesktopControl() const noexcept {
    return (impl_->active && impl_->active->input_mode == StreamInputMode::desktop)
        || (impl_->reconnect && impl_->reconnect->desktop);
}

bool StreamSession::SubmitInput(InputPacket input) {
    if (impl_->host || !InputReady()) return false;
    auto& active = *impl_->active;
    input.sequence = ++active.outgoing_input_sequence;
    input.sent_ms = GetTickCount64();
    if (const auto& trace = active.events->Trace()) trace->Pointer("input_generated", input);
    return active.rtc->SendInput(input);
}

void StreamSession::Capture() {
    auto& active = *impl_->active;
    if (active.console_frames) {
        if (active.transport_close_deadline) return;
        const auto refresh_interval = 2000 / std::max(1u, static_cast<unsigned>(active.requested_frame_rate));
        const auto tick = GetTickCount64();
        if (const auto frame = active.console_frames->TakeLatest()) {
            auto& stats = impl_->stats;
            ++stats.captured;
            ++stats.submitted;
            stats.width = static_cast<unsigned>(frame->pixels->width);
            stats.height = static_cast<unsigned>(frame->pixels->height);
            const auto now = QpcNow();
            impl_->capture_to_submit_total += QpcMilliseconds(std::max<std::int64_t>(0, now - frame->capture_qpc));
            stats.capture_to_submit_ms = impl_->capture_to_submit_total / static_cast<double>(stats.submitted);
            active.SubmitFrame(*frame->pixels, frame->capture_qpc);
            if (active.observers) active.observers->SetFrame(frame->pixels, frame->capture_qpc);
            if (active.browser_viewer || active.observers) {
                active.desktop_frame = frame->pixels;
                active.desktop_refresh_at = tick + refresh_interval;
            }
            active.console_frame_submitted = true;
            impl_->detail = active.SharingStatus();
        } else if (active.console_frame_submitted && active.console_frames->IsFrameCleared()) {
            active.rtc->PauseVideo();
            if (active.pending_relay) active.pending_relay->rtc->PauseVideo();
            if (active.observers) active.observers->ClearFrame();
            active.desktop_frame.reset();
            active.console_frame_submitted = false;
            impl_->detail = active.SharingStatus();
        } else if (active.browser_viewer && active.desktop_frame && tick >= active.desktop_refresh_at) {
            active.SubmitFrame(*active.desktop_frame, QpcNow());
            active.desktop_refresh_at = tick + refresh_interval;
        }
        if (active.observers) active.observers->Submit();
        auto updates = active.console_frames->TakeUpdates();
        if (active.remote_speaker_enabled) {
            for (const auto& pcm : updates.speaker) active.rtc->SendAudio(pcm.data(), pcm.size(), "desktop_audio");
        }
        if (!updates.cursor.empty()) {
            active.console_cursor = std::move(updates.cursor);
            active.cursor_sent = false;
        }
        if (InputReady() && active.cursor_requested && !active.cursor_sent && !active.console_cursor.empty()) {
            active.cursor_sent = active.rtc->SendCursor(active.console_cursor);
        }
        return;
    }
    if (!active.capture) return;
    if (active.capture->IsSourceClosed()) {
        active.dxgi_source_error = active.capture->SourceError();
        if (const auto& trace = active.events->Trace()) {
            trace->Record("capture_dxgi_failed", static_cast<std::uint32_t>(active.dxgi_source_error));
        }
        if (impl_->StartCapture(active, !active.cursor_separate)) {
            impl_->detail = active.SharingStatus();
        } else {
            impl_->detail = L"正在重连桌面采集源…";
        }
        return;
    }
    if (!active.capture_pacing.PollDue(QpcNow())) return;
    impl_->stats.captured += active.capture->Poll().acquired;
    const auto frame = active.capture->TakeFrame();
    if (!frame) return;
    const auto& trace = active.events->Trace();
    if (trace) {
        if (frame->metadata.source_qpc) {
            trace->Record("frame_source", frame->metadata.frame_id, 0, 0, 0, frame->metadata.source_qpc);
        }
        trace->Record("frame_captured", frame->metadata.frame_id, 0, 0, 0, frame->metadata.capture_qpc);
    }
    active.capture_pacing.Captured(frame->metadata);

    const auto limits = LimitsFor(active.quality);
    const auto [width, height] = ScaledCaptureSize(static_cast<int>(frame->metadata.width),
        static_cast<int>(frame->metadata.height), limits.width, limits.height);
    auto nv12 = active.ConvertToGpuNv12(*frame, width, height);
    if (!nv12) nv12 = active.ConvertOnGpuToCpuNv12(*frame, width, height);
    const bool gpu_converted = static_cast<bool>(nv12);
    if (!nv12) nv12 = active.pixels->ConvertNv12Cpu(*frame, width, height);
    impl_->stats.gpu_conversion = gpu_converted;
    impl_->stats.gpu_native = nv12->texture != nullptr;
    active.quality_refresh_due = 0;
    if (trace) trace->Record("frame_submitted", frame->metadata.frame_id);
    const auto captured_at = frame->metadata.source_qpc ? frame->metadata.source_qpc : frame->metadata.capture_qpc;
    active.SubmitFrame(*nv12, captured_at);
    if (active.observers) {
        active.desktop_frame = nv12;
        active.desktop_refresh_at = GetTickCount64() + 2000 / static_cast<unsigned>(active.requested_frame_rate);
    }
    if (active.observers) {
        active.observers->SetFrame(nv12, captured_at);
        active.observers->Submit();
    }
    if (active.cursor_frame_pending) {
        active.cursor_frame_pending = false;
        if (trace) trace->Record("cursor_clean_frame_submitted", frame->metadata.frame_id, 1);
        impl_->detail = active.SharingStatus();
        PollCursor();
    }

    auto& stats = impl_->stats;
    stats.width = static_cast<unsigned>(width);
    stats.height = static_cast<unsigned>(height);
    ++stats.submitted;
    impl_->capture_to_submit_total += QpcMilliseconds(QpcNow() - frame->metadata.capture_qpc);
    stats.capture_to_submit_ms = impl_->capture_to_submit_total / static_cast<double>(stats.submitted);
}

void StreamSession::Present() {
    auto& active = *impl_->active;
    auto* relay = active.pending_relay ? &*active.pending_relay : nullptr;
    auto frame = relay && impl_->drawable && relay->ViewerReady() ? relay->rtc->TakeFrame() : std::nullopt;
    const bool relay_frame = frame.has_value();
    if (!frame && (!relay || !relay->commit_sent)) frame = active.rtc->TakeFrame();
    const auto begin = QpcNow();
    active.renderer->ResizeToWindow();
    if (frame) {
        if (!ValidDesktopVideoSize(frame->width, frame->height)) {
            throw std::runtime_error("收到超出尺寸上限的视频帧");
        }
        const bool native_uploaded = frame->texture && active.renderer->UploadNv12Texture(frame->texture,
            frame->subresource, static_cast<unsigned>(frame->width), static_cast<unsigned>(frame->height));
        std::shared_ptr<Nv12Frame> readback;
        if (frame->texture && !native_uploaded) {
            readback = Nv12Frame::Create(frame->width, frame->height);
            if (frame->copy_to_nv12(frame->owner.get(), readback->data.data(), readback->data.size()) != 0) return;
            frame->y_plane = readback->DataY();
            frame->uv_plane = readback->DataUV();
            frame->stride_y = readback->stride_y;
            frame->stride_uv = readback->stride_uv;
        }
        const bool nv12_uploaded = native_uploaded || active.renderer->UploadNv12(frame->y_plane,
            static_cast<unsigned>(frame->stride_y), frame->uv_plane, static_cast<unsigned>(frame->stride_uv),
            static_cast<unsigned>(frame->width), static_cast<unsigned>(frame->height));
        if (!nv12_uploaded) {
            ConvertNv12ToBgraCpu(*frame, active.bgra);
            active.renderer->UploadBgra(active.bgra.data(), static_cast<unsigned>(frame->width * 4),
                static_cast<unsigned>(frame->width), static_cast<unsigned>(frame->height));
        }
        impl_->stats.gpu_conversion = nv12_uploaded;
        impl_->stats.gpu_native = native_uploaded;
        impl_->stats.width = static_cast<unsigned>(frame->width);
        impl_->stats.height = static_cast<unsigned>(frame->height);
    }
    active.renderer->Draw(impl_->requested_quality == StreamQuality::p720);
    const auto path = impl_->stats.ice_path;
    const bool direct_udp = impl_->stats.ice_protocol == "udp" && (path == IcePath::host || path == IcePath::nat);
    const auto& trace = active.events->Trace();
    const auto present_call = frame && trace ? QpcNow() : 0;
    if (active.renderer->Present(direct_udp ? 0 : 1) && frame) {
        ++impl_->stats.presented;
        const auto present_return = QpcNow();
        if (trace) {
            const auto id = static_cast<std::uint64_t>(frame->queued_qpc);
            trace->Record("frame_present_begin", id, 0, 0, 0, begin);
            trace->Record("frame_present_called", id, 0, 0, 0, present_call);
            trace->Record("frame_present_submitted", id, 0, 0, 0, present_return);
        }
        impl_->draw_to_present_total += QpcMilliseconds(present_return - begin);
        impl_->stats.draw_to_present_ms = impl_->draw_to_present_total / static_cast<double>(impl_->stats.presented);
        impl_->decoded_frame_wait_ticks += begin - frame->queued_qpc;
        active.native_rate.FramePresented(QpcMilliseconds(begin - frame->queued_qpc), GetTickCount64());
        impl_->stats.decoded_frame_wait_ms = QpcMilliseconds(impl_->decoded_frame_wait_ticks)
            / static_cast<double>(impl_->stats.presented);
        if (relay_frame && !relay->commit_sent) {
            try {
                active.signal->Send("relay_commit", relay->id);
                relay->commit_sent = true;
                active.relay_deadline = GetTickCount64() + 6'000;
            } catch (...) {
                active.CancelRelay();
                ReportRelayFailure();
                return;
            }
        }
    }
    active.redraw = false;
}

void StreamSession::Tick() {
    const auto now_ms = GetTickCount64();
    if (auto& retry = impl_->reconnect) {
        if (retry->window.Expired(now_ms)) {
            Stop(L"自动重连超时 · " + impl_->detail);
            return;
        }
        if (impl_->state == StreamState::reconnecting) {
            if (retry->window.Due(now_ms)) {
                retry->window.BeginAttempt();
                Open(retry->monitor, retry->surface, retry->frame_rate);
            }
            return;
        }
    }
    if (impl_->active && impl_->active->observers && !impl_->active->transport_close_deadline) {
        impl_->active->observers->ProcessEvents(*impl_->active->signal);
        if (!impl_->active->console_capture && impl_->state == StreamState::streaming) {
            impl_->active->observers->Submit();
        }
    }
    if (impl_->state == StreamState::negotiating) {
        if (QpcNow() - impl_->active->negotiation_start > QpcFrequency() * 25) {
            Recover(L"MiniRTC 建连超时");
        }
    } else if (impl_->state == StreamState::streaming) {
        auto& active = *impl_->active;
        if (active.transport_close_deadline) {
            if (now_ms >= active.transport_close_deadline) Recover(impl_->detail);
            return;
        }
        if (active.diagnostics) return;
        const bool switching = !impl_->host && active.relay_deadline != 0;
        if (switching && now_ms >= active.relay_deadline) active.CancelRelay();
        active.PumpRelay(impl_->stats.video_bitrate_limit_bps.value_or(0), impl_->host);
        if (switching && !active.relay_deadline) {
            ReportRelayFailure();
            if (impl_->state != StreamState::streaming) return;
        }
        if (active.rtc->SupportsLiveVideoTarget()) {
            if (active.browser_rate.FeedbackTimedOut(now_ms)) {
                active.browser_rate.CheckFeedbackTimeout(now_ms, active.rtc->BrowserVideoSentBytes());
            }
            const int target = active.browser_rate.Active() ? active.browser_rate.Target()
                : impl_->stats.video_bitrate_limit_bps.value_or(0);
            if (target > 0 && impl_->ApplyBrowserVideoTarget(active, target)) {
                const BrowserVideoTarget status{static_cast<std::uint32_t>(target)};
                if (active.reported_browser_target && status != *active.reported_browser_target &&
                    active.rtc->SendMedia(status)) active.reported_browser_target = status;
            }
        }
        if (active.console_frames) {
            UpdateConsoleOptions();
            Capture();
        }
        const auto now = QpcNow();
        if (impl_->host && !active.console_capture && now_ms - active.last_desktop_check >= 250) {
            active.last_desktop_check = now_ms;
            if (SyncThreadToInputDesktop(impl_->attached_desktop, impl_->desktop_name)) {
                active.dxgi_source_error = active.dxgi_open_error = S_OK;
                if (impl_->StartCapture(active, !active.cursor_separate)) {
                    impl_->detail = active.SharingStatus();
                } else {
                    impl_->detail = L"正在重连桌面采集源…";
                }
            }
        }
        if (impl_->host && !active.capture && active.capture_retry_due && now_ms >= active.capture_retry_due) {
            if (impl_->StartCapture(active, !active.cursor_separate)) {
                impl_->detail = active.SharingStatus();
            }
        }
        if (active.quality_refresh_due && now >= active.quality_refresh_due) {
            active.quality_refresh_due = 0;
            if (active.console_frames) {
                const auto limits = LimitsFor(active.quality);
                if (!active.console_frames->SetCaptureSize(limits.width, limits.height)) {
                    active.quality_refresh_due = now + QpcFrequency() / 4;
                }
            } else if (impl_->StartCapture(active, !active.cursor_separate)) {
                impl_->detail = active.SharingStatus();
            }
        }
        UpdateVideoSettings();
        active.rtc->RequestStats();
    }
}

StreamState StreamSession::State() const noexcept { return impl_->state; }

std::wstring StreamSession::Status() const {
    if (const auto& retry = impl_->reconnect) {
        if (impl_->state == StreamState::reconnecting) {
            const auto now = GetTickCount64();
            const auto seconds = retry->window.SecondsRemaining(now);
            return L"将在 " + std::to_wstring(seconds) + L" 秒后重连 · " + impl_->detail;
        }
        return L"自动重连第 " + std::to_wstring(retry->window.Attempts()) + L" 次 · " + impl_->detail;
    }
    const auto* active = impl_->active.get();
    if (impl_->state == StreamState::streaming && active && !active->diagnostics && !active->transport_close_deadline) {
        if (impl_->host && !impl_->stats.submitted && QpcNow() - impl_->start >= QpcFrequency() * first_frame_timeout_seconds) {
            return impl_->detail + L" · 首帧采集超时";
        }
        if (!impl_->host && !impl_->stats.decoded && !impl_->stats.presented && !active->rtc->HasFrame()) {
            return QpcNow() - impl_->start >= QpcFrequency() * first_frame_timeout_seconds
                ? L"已连接，但暂未收到被控端画面。" : L"已建立媒体通道，等待被控端画面…";
        }
    }
    return impl_->detail;
}

StreamStatistics StreamSession::Statistics() const { return impl_->stats; }

void StreamSession::VideoDimensions(unsigned& width, unsigned& height) const noexcept {
    width = impl_->stats.width;
    height = impl_->stats.height;
}

void StreamSession::ExportCsv(const std::filesystem::path& path) const {
    std::ofstream csv(path, std::ios::binary);
    csv.imbue(std::locale::classic());
    csv << "seconds,width,height,captured,submitted,received,decoded,presented,"
           "capture_to_submit_mean_ms,draw_to_present_mean_ms,target_fps,"
           "packet_send_queue_mean_ms,decoded_frame_wait_mean_ms,decoded_replaced,"
           "ice_path,ice_rtt_ms,ice_protocol,video_packets_received,"
           "upload_bps,download_bps,video_loss_fraction,srtp_active,video_bitrate_limit_bps,gpu_native\r\n";
    csv << std::fixed << std::setprecision(3);
    const auto write_row = [&csv](const StreamStatistics& row) {
        csv << row.seconds << ',' << row.width << ',' << row.height << ',' << row.captured << ',' << row.submitted
            << ',' << row.received << ',' << row.decoded << ',' << row.presented << ','
            << row.capture_to_submit_ms << ',' << row.draw_to_present_ms << ',';
        if (row.target_fps) csv << row.target_fps;
        csv << ',';
        if (row.packet_send_queue_ms) csv << *row.packet_send_queue_ms;
        csv << ',';
        if (row.decoded_frame_wait_ms) csv << *row.decoded_frame_wait_ms;
        csv << ',' << row.decoded_replaced << ',' << IcePathName(row.ice_path) << ',';
        if (row.ice_rtt_ms) csv << *row.ice_rtt_ms;
        csv << ',' << row.ice_protocol << ',' << row.video_packets_received << ',';
        if (row.upload_bps) csv << *row.upload_bps;
        csv << ',';
        if (row.download_bps) csv << *row.download_bps;
        csv << ',';
        if (row.video_loss_fraction) csv << *row.video_loss_fraction;
        csv << ',' << row.srtp_active << ',';
        if (row.video_bitrate_limit_bps) csv << *row.video_bitrate_limit_bps;
        csv << ',' << row.gpu_native << "\r\n";
    };
    for (const auto& row : impl_->samples) write_row(row);
    if (impl_->samples.empty() && impl_->stats.seconds > 0) write_row(impl_->stats);
    if (!csv) throw std::runtime_error("无法写入串流统计 CSV");
}

bool StreamSession::TunnelSupported() const noexcept {
    return impl_->state == StreamState::streaming && impl_->active && !impl_->active->diagnostics &&
        !impl_->active->transport_close_deadline && impl_->active->rtc &&
        impl_->active->rtc->TunnelSupported() && impl_->tunnel && impl_->tunnel->Enabled();
}

std::uint32_t StreamSession::AddTunnelRule(std::uint16_t local_port, std::uint16_t remote_port,
    std::string label, std::string* error, std::uint16_t* assigned_port,
    std::string listen_address, std::string target_address) {
    if (impl_->host) {
        if (error) *error = "仅主控端支持配置端口转发规则";
        return 0;
    }
    if (!impl_->active || impl_->active->diagnostics) {
        if (error) *error = "当前会话模式不支持端口转发";
        return 0;
    }
    if (!TunnelSupported() || !impl_->tunnel) {
        if (error) *error = "当前远端尚未就绪或不支持原生端口转发";
        return 0;
    }
    return impl_->tunnel->AddForwardRule(local_port, remote_port, std::move(label), assigned_port, error,
        std::move(listen_address), std::move(target_address));
}

bool StreamSession::RemoveTunnelRule(std::uint32_t rule_id) {
    return !impl_->host && impl_->tunnel && impl_->tunnel->RemoveForwardRule(rule_id);
}

std::vector<TunnelRuleSnapshot> StreamSession::TunnelRules() const {
    return (!impl_->host && impl_->tunnel) ? impl_->tunnel->Rules() : std::vector<TunnelRuleSnapshot>{};
}

} // namespace p2premote
