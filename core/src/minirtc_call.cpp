#include "minirtc_call.h"

#include "cursor_shape.h"
#include "dxgi_nv12_frame.h"
#include "minirtc_desktop_video.h"
#include "plugin_host.h"
#include "win_user_plugin_bridge.h"
#include "qpc.h"

#include <p2premote/plugin_protocol.h>
#include <p2premote/lan_file_channel.h>
#include <p2premote/user_bridge_protocol.h>
#include <p2premote/tunnel_protocol.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace p2premote {
namespace {

using namespace winrt::Windows::Data::Json;
constexpr char video_name[] = "desktop";
constexpr char desktop_audio_name[] = "desktop_audio";
constexpr char mic_audio_name[] = "mic_audio";
constexpr char controls_name[] = "control-v3";
constexpr char motion_name[] = "pointer";
constexpr char cursor_name[] = "cursor";
constexpr char plugin_name[] = "plugin";

struct SdpChannels {
    bool control{}, data_srtp{}, fingerprint{}, plugin{}, tunnel{}, other_sender{}, sctp{};
};

SdpChannels ReadSdpChannels(std::wstring_view sdp) noexcept {
    SdpChannels channels;
    while (!sdp.empty()) {
        const auto end = sdp.find(L'\n');
        auto line = sdp.substr(0, end);
        if (line.ends_with(L'\r')) line.remove_suffix(1);
        channels.data_srtp |= line == L"a=x-minirtc-audio-data-srtp:1";
        channels.fingerprint |= line.starts_with(L"a=fingerprint:sha-256 ");
        channels.sctp |= line.starts_with(L"m=application ") && !line.starts_with(L"m=application 0 ") &&
            line.ends_with(L" UDP/DTLS/SCTP webrtc-datachannel");
        if (line.starts_with(L"a=ssrc:")) {
            channels.control |= line.ends_with(L" name:control-v3");
            channels.plugin |= line.ends_with(L" name:plugin");
            channels.tunnel |= line.ends_with(L" name:tunnel");
            channels.other_sender |= !line.ends_with(L" name:plugin");
        }
        if (end == std::wstring_view::npos) break;
        sdp.remove_prefix(end + 1);
    }
    return channels;
}

std::optional<DecodedFrame> RetainNv12(const MiniRtcVideoFrame& frame, std::int64_t queued_qpc) {
    if (const auto* native = frame.native_frame; native && native->struct_size >= sizeof(*native)
            && native->width == frame.width
            && native->height == frame.height && native->owner && native->retain && native->release) {
        const auto retain = [&] {
            native->retain(native->owner);
            return std::shared_ptr<void>(native->owner, [release = native->release](void* ptr) noexcept {
                release(ptr);
            });
        };
        const auto width = static_cast<int>(frame.width);
        const auto height = static_cast<int>(frame.height);
        if (native->type == MiniRtcNativeVideoFrameD3d11Nv12 && native->payload.d3d11_nv12.texture && native->copy_to_nv12) {
            const auto& surface = native->payload.d3d11_nv12;
            return DecodedFrame{width, height, 0, 0, nullptr, nullptr, retain(), queued_qpc,
                static_cast<ID3D11Texture2D*>(surface.texture), surface.subresource, native->copy_to_nv12};
        }
        if (native->type == MiniRtcNativeVideoFrameCpuNv12) {
            const auto& planes = native->payload.cpu_nv12;
            constexpr auto max_stride = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
            if (planes.y_plane && planes.uv_plane && planes.y_stride >= frame.width && planes.y_stride <= max_stride
                    && planes.uv_stride >= frame.width && planes.uv_stride <= max_stride) {
                return DecodedFrame{width, height, static_cast<int>(planes.y_stride), static_cast<int>(planes.uv_stride),
                    planes.y_plane, planes.uv_plane, retain(), queued_qpc};
            }
        }
    }

    const auto luma = static_cast<std::size_t>(frame.width) * frame.height;
    const auto total = luma + luma / 2;
    if (!frame.data || frame.size < total) return std::nullopt;
    auto storage = std::make_shared<std::vector<std::uint8_t>>(total);
    std::memcpy(storage->data(), frame.data, total);
    const auto* y_plane = storage->data();
    const auto* uv_plane = y_plane + luma;
    const auto width = static_cast<int>(frame.width);
    return DecodedFrame{
        width,
        static_cast<int>(frame.height),
        width,
        width,
        y_plane,
        uv_plane,
        std::move(storage),
        queued_qpc
    };
}

struct AudioApi {
    decltype(&AddAudioStream) add_audio{};
    decltype(&SendAudioFrame) send_audio{};
    decltype(&SetAudioSendPaused) set_audio_paused{};
};

struct LoadedMiniRtc {
    const native_minirtc::Api* api{};
    decltype(&SetVideoSendPaused) set_video_paused{};
    decltype(&UpdateVideoSettings) update_video_settings{};
    decltype(&SetLiveVideoTargetBitrate) set_live_video_target{};
    decltype(&GetBrowserVideoSentBytes) get_browser_video_sent_bytes{};
    AudioApi audio;
};

const LoadedMiniRtc& LoadMiniRtc() {
    static const LoadedMiniRtc loaded = []() -> LoadedMiniRtc {
        wchar_t executable[32768]{};
        const auto length = GetModuleFileNameW(nullptr, executable, std::size(executable));
        if (!length || length >= std::size(executable)) return {};
        const auto dll = std::filesystem::path(executable).parent_path() / L"p2premote_minirtc.dll";
        const auto module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return {};
        const auto exported = GetProcAddress(module, "P2PRemoteMiniRtcApi");
        const auto get_api = reinterpret_cast<native_minirtc::GetApi>(exported);
        if (get_api) {
            if (const auto* result = get_api(native_minirtc::abi_version)) {
                LoadedMiniRtc out;
                out.api = result;
                out.set_video_paused = reinterpret_cast<decltype(&SetVideoSendPaused)>(
                    GetProcAddress(module, "SetVideoSendPaused"));
                out.update_video_settings = reinterpret_cast<decltype(&UpdateVideoSettings)>(
                    GetProcAddress(module, "UpdateVideoSettings"));
                out.set_live_video_target = reinterpret_cast<decltype(&SetLiveVideoTargetBitrate)>(
                    GetProcAddress(module, "SetLiveVideoTargetBitrate"));
                out.get_browser_video_sent_bytes = reinterpret_cast<decltype(&GetBrowserVideoSentBytes)>(
                    GetProcAddress(module, "GetBrowserVideoSentBytes"));
                out.audio.add_audio = reinterpret_cast<decltype(&AddAudioStream)>(GetProcAddress(module, "AddAudioStream"));
                out.audio.send_audio = reinterpret_cast<decltype(&SendAudioFrame)>(GetProcAddress(module, "SendAudioFrame"));
                out.audio.set_audio_paused = reinterpret_cast<decltype(&SetAudioSendPaused)>(GetProcAddress(module, "SetAudioSendPaused"));
                return out;
            }
        }
        FreeLibrary(module);
        return {};
    }();
    return loaded;
}

const native_minirtc::Api* NativeApi() { return LoadMiniRtc().api; }
const AudioApi& NativeAudioApi() { return LoadMiniRtc().audio; }

JsonObject IceConfiguration(const std::vector<IceServerOptions>& options) {
    using namespace std::chrono;
    const auto expires = duration_cast<seconds>(system_clock::now().time_since_epoch()).count() + 600;
    const auto expiry = JsonValue::CreateNumberValue(static_cast<double>(expires));
    const JsonArray servers;
    for (const auto& option : options) {
        const JsonArray urls;
        for (const auto& url : option.urls) urls.Append(JsonValue::CreateStringValue(winrt::to_hstring(url)));
        const JsonObject entry;
        entry.SetNamedValue(L"urls", urls);
        if (!option.username.empty()) {
            entry.SetNamedValue(L"username", JsonValue::CreateStringValue(winrt::to_hstring(option.username)));
            entry.SetNamedValue(L"credential", JsonValue::CreateStringValue(winrt::to_hstring(option.credential)));
            entry.SetNamedValue(L"expires_at", expiry);
        }
        servers.Append(entry);
    }
    const JsonObject config;
    config.SetNamedValue(L"version", JsonValue::CreateNumberValue(1));
    config.SetNamedValue(L"id", JsonValue::CreateStringValue(winrt::to_hstring(expires)));
    config.SetNamedValue(L"expires_at", expiry);
    config.SetNamedValue(L"servers", servers);
    return config;
}

TurnMode TurnPolicy(const ConnectionOptions& options) {
    bool udp{}, tcp{};
    for (const auto& server : options.ice_servers) {
        for (const auto& url : server.urls) {
            if (url.starts_with("turn:") || url.starts_with("turns:")) {
                if (url.ends_with("transport=tcp") || url.starts_with("turns:")) tcp = true;
                else udp = true;
            }
        }
    }
    if (options.relay_only) return udp ? TurnForceUdp : TurnForceTcp;
    return udp || tcp ? TurnAutoUdpTcp : TurnDisabled;
}

} // namespace

bool MiniRtcCall::Available(const ConnectionOptions& options) {
    return NativeApi() && std::all_of(options.ice_servers.begin(), options.ice_servers.end(), [](const auto& server) {
        return std::none_of(server.urls.begin(), server.urls.end(), [](const auto& url) {
            return url.starts_with("turns:");
        });
    });
}

MiniRtcCall::MiniRtcCall(bool host, std::shared_ptr<StreamEvents> events, const ConnectionOptions& options,
    bool allow_input, unsigned frame_rate, ID3D11Device* device, std::shared_ptr<PluginOverlays> overlays,
    bool diagnostics, bool browser, std::shared_ptr<LanFileChannel> lan_files)
    : host_(host), allow_input_(allow_input && !diagnostics), diagnostics_(diagnostics), browser_(browser),
      events_(std::move(events)), lan_files_(std::move(lan_files)),
      api_(NativeApi()), ice_(options.ice_servers) {
    device_.copy_from(device);
    if (!api_) throw std::runtime_error("MiniRTC 模块缺失或版本不匹配，请更新程序目录中的 p2premote_minirtc.dll");
    if (!Available(options)) throw std::runtime_error("当前 MiniRTC 模块不支持 turns: 协议");
    Params params{};
    const auto dir = options.ice_trace_dir.empty() ?
        std::filesystem::temp_directory_path() / L"P2PRemote" / L"MiniRTC" : options.ice_trace_dir;
    std::filesystem::create_directories(dir);
    const auto log = dir.string();
    if (log.size() >= sizeof(params.log_path)) throw std::runtime_error("MiniRTC 日志目录过长");
    std::copy(log.begin(), log.end(), params.log_path);
    params.user_id = host_ ? "host" : "viewer";
    params.user_data = this;
    params.turn_mode = TurnPolicy(options);
    params.enable_srtp = true;
    ConfigureMiniRtcDesktopVideo(params, frame_rate);
    params.hardware_acceleration = host_ || device_ != nullptr;
    params.windows_d3d11_device = device_.get();
    params.native_video_output = !host_ && !diagnostics_;
    params.on_signal_status = [](SignalStatus, const char*, size_t, void*) {};
    params.on_connection_status = Status;
    if (!diagnostics_) {
        params.on_receive_video_frame = Video;
        params.on_receive_audio_buffer = Audio;
    }
    params.on_receive_data_buffer = Data;
    params.on_net_status_report = Network;
    if (allow_input_ || diagnostics_) {
        try {
            const auto send_plugin = [this](std::string_view frame) {
                if (!connected_.load()) return false;
                if (lan_files_ && IsFileTransferFrame(frame)) return lan_files_->Send(frame);
                if (browser_) {
                    const auto packet = DecodePluginPacket(frame);
                    // The user bridge retries failed sends before reading the next packet.
                    if (!packet || !BrowserClipboardPacket(*packet, false)) return true;
                }
                const auto* label = browser_clipboard_on_control_.load() ? controls_name : plugin_name;
                return api_->send_reliable(peer_, frame.data(), frame.size(), label) == 0;
            };
            plugins_ = std::make_unique<PluginHost>(host_, send_plugin,
                std::filesystem::path{}, [events = events_] { events->Notify(); }, std::filesystem::path{}, false,
                std::move(overlays), diagnostics_, browser_);
            if (host_ && allow_input_ && !diagnostics_ && RestrictedHostAccount()) {
                user_plugin_bridge_ = std::make_unique<WinUserPluginBridge>(send_plugin);
            }
        } catch (...) {
            OutputDebugStringW(L"P2PRemote: could not start plugin worker\n");
        }
    }
    const auto release = [api = api_](PeerPtr* peer) { api->destroy(&peer); };
    std::unique_ptr<PeerPtr, decltype(release)> peer(api_->create(&params), release);
    if (peer && plugins_ && api_->add_data(peer.get(), plugin_name, true) != 0) {
        plugins_.reset();
        user_plugin_bridge_.reset();
        OutputDebugStringW(L"P2PRemote: could not register plugin channel\n");
    }
    if (peer && !browser_ && !diagnostics_ && allow_input_) {
        if (api_->add_data(peer.get(), tunnel_channel_name, true) == 0) {
            tunnel_registered_.store(true);
        } else {
            OutputDebugStringW(L"P2PRemote: could not register tunnel channel\n");
        }
    }
    if (peer && !diagnostics_ && (!browser_ || (host_ && allow_input_)) && NativeAudioApi().add_audio) {
        const char* outgoing_audio = host_ ? desktop_audio_name : mic_audio_name;
        if (NativeAudioApi().add_audio(peer.get(), outgoing_audio) != 0) {
            OutputDebugStringW(L"P2PRemote: could not register audio stream\n");
        }
    }
    if (!peer || (diagnostics_ ? !plugins_ :
        (host_ && api_->add_video(peer.get(), video_name) != 0) || api_->add_data(peer.get(), controls_name, true) != 0 ||
        (!browser_ && (api_->add_data(peer.get(), motion_name, false) != 0 ||
            api_->add_data(peer.get(), cursor_name, true) != 0))) ||
        api_->init(peer.get(), SignalOut, this) != 0 || (!host_ && api_->join(peer.get(), "host") != 0)) {
        throw std::runtime_error("MiniRTC 初始化失败");
    }
    peer_ = peer.release();
}

std::string_view MiniRtcCall::RemotePeer() const noexcept {
    return host_ ? (browser_ ? "viewer-web" : "viewer") : "host";
}

MiniRtcCall::~MiniRtcCall() {
    SetTunnelReceiver({});
    {
        const std::lock_guard lock(tunnel_send_mutex_);
        tunnel_send_closed_.store(true);
    }
    if (user_plugin_bridge_) user_plugin_bridge_->Stop();
    if (plugins_) plugins_->Stop();
    if (peer_) api_->destroy(&peer_);
}

void MiniRtcCall::SetPluginsConnected(bool connected) noexcept {
    if (!plugins_) return;
    const auto ready = connected && plugin_transport_.load() && connected_.load();
    workspace_running_ = ready;
    if (!ready) {
        workspace_peer_ = false;
        workspace_reply_pending_ = false;
    }
    plugins_->SetConnected(ready);
    if (user_plugin_bridge_) user_plugin_bridge_->SetConnected(ready);
    if (ready) ProbeWorkspace();
}

void MiniRtcCall::SendWorkspaceMessage(std::string_view kind) noexcept {
    try {
        if (const auto frame = EncodePluginPacket({workspace_protocol_id, kind, "1"})) {
            api_->send_reliable(peer_, frame->data(), frame->size(), plugin_name);
        }
    } catch (...) {}
}

void MiniRtcCall::ProbeWorkspace() noexcept {
    if (diagnostics_ || !workspace_running_.load()) return;
    if (host_) {
        if (workspace_reply_pending_.exchange(false)) SendWorkspaceMessage("ready");
        return;
    }
    if (WorkspaceInputReady() || workspace_attempts_ == 12) return;
    const auto now = GetTickCount64();
    if (now < workspace_retry_) return;
    workspace_retry_ = now + 1'000;
    ++workspace_attempts_;
    SendWorkspaceMessage("hello");
}

void MiniRtcCall::SignalOut(const char* data, size_t size, void* context) noexcept {
    auto& self = *static_cast<MiniRtcCall*>(context);
    if (self.retired_.load()) return;
    try {
        if (size <= 64 * 1024) self.events_->Push({StreamEventType::minirtc_signal, {}, std::string(data, size)});
    } catch (...) {}
}

bool MiniRtcCall::IsSessionSignal(const std::string& payload) {
    const auto json = JsonObject::Parse(winrt::to_hstring(payload));
    const auto type = json.GetNamedString(L"type");
    return type == L"join_transmission" || type == L"offer" || type == L"answer" ||
        type == L"new_candidate" || type == L"new_candidate_mid";
}

void MiniRtcCall::ReceiveSignal(const std::string& payload) {
    auto message = JsonObject::Parse(winrt::to_hstring(payload));
    const auto kind = message.GetNamedString(L"type");
    if (kind == L"offer" || kind == L"answer") {
        const auto sdp = message.GetNamedString(L"sdp", L"");
        const auto channels = ReadSdpChannels(sdp);
        const bool expected_data = browser_ ? channels.sctp :
            channels.data_srtp && (diagnostics_ ? channels.plugin && !channels.other_sender : channels.control);
        if (!channels.fingerprint || !expected_data) {
            throw std::runtime_error("对端会话协议不匹配，请将主控端和被控端更新为同一版本");
        }
        const bool plugin_transport = browser_ ? channels.sctp && plugins_ != nullptr : channels.plugin;
        plugin_transport_.store(plugin_transport);
        if (!plugin_transport) SetPluginsConnected(false);
        tunnel_transport_.store(channels.tunnel && tunnel_registered_.load() && !diagnostics_ && allow_input_);
    }
    if (kind == L"offer" || kind == L"user_join_transmission") {
        message.SetNamedValue(L"ice", IceConfiguration(ice_));
    }
    const auto wire = winrt::to_string(message.Stringify());
    if (api_->receive_signal(peer_, wire.data(), wire.size()) != 0) {
        throw std::runtime_error("收到无效的 MiniRTC 信令");
    }
}

void MiniRtcCall::Status(ConnectionStatus status, const char*, size_t, void* context) {
    auto& self = *static_cast<MiniRtcCall*>(context);
    if (self.retired_.load()) return;
    if (status == Connected) {
        if (!self.connected_.exchange(true)) {
            self.events_->Push({StreamEventType::connected, {}, {}});
            self.events_->Push({StreamEventType::input_ready, {}, {}});
        }
    } else if (status == Closed || status == Failed || status == Disconnected ||
               status == IncorrectPassword || status == NoSuchTransmissionId || status == RemoteUnavailable) {
        self.connected_ = false;
        self.SetPluginsConnected(false);
        self.events_->Push({StreamEventType::input_ready, {}, {}});
        self.events_->Push({StreamEventType::media_lost, {}, "MiniRTC 连接已断开"});
    }
}

void MiniRtcCall::Network(const char*, size_t, TraversalMode route, const MiniRtcNetTrafficStats* stats,
    const char*, size_t, void* context) {
    if (!stats || route == UnknownMode || stats->selected_path == MiniRtcNetTrafficStats::Path::Unknown) return;
    auto& self = *static_cast<MiniRtcCall*>(context);
    const std::lock_guard lock(self.mutex_);
    using Path = MiniRtcNetTrafficStats::Path;
    const auto path = stats->selected_path;
    ++self.counters_.network_sample;
    if (path == Path::Relay) {
        self.counters_.ice_path = IcePath::relay;
        self.counters_.ice_protocol.clear();
    } else {
        self.counters_.ice_path = path == Path::HostUdp || path == Path::HostTcp ? IcePath::host : IcePath::nat;
        self.counters_.ice_protocol = path == Path::HostUdp || path == Path::DirectUdp ? "udp" : "tcp";
    }
    if (self.counters_.video_codec.empty()) self.counters_.video_codec = "H264 (MiniRTC)";
    if (stats->rtt_ms >= 0) self.counters_.ice_rtt_ms = stats->rtt_ms;
    else self.counters_.ice_rtt_ms.reset();
    self.counters_.srtp_active = stats->srtp_active;
    self.counters_.upload_bps = stats->total_outbound_stats.bitrate;
    self.counters_.download_bps = stats->total_inbound_stats.bitrate;
    if (const auto& timing = stats->video_send_queue; timing.packets) {
        self.counters_.sent_packets += timing.packets;
        self.counters_.packet_send_queue_seconds += static_cast<double>(timing.total_wait_us) / 1'000'000;
        if (const auto& trace = self.events_->Trace()) {
            trace->Record("minirtc_send_queue_interval", timing.packets, timing.total_wait_us, 0, timing.p95_bucket_ms);
        }
    }
    self.counters_.video_packets_received = stats->video_inbound_stats.rtp_packet_count;
    const auto loss = stats->video_inbound_stats.loss_rate;
    self.counters_.video_loss_fraction = self.counters_.video_packets_received && loss >= 0
        ? std::optional<double>{loss} : std::nullopt;
}

void MiniRtcCall::Data(const char* data, size_t size, const char*, size_t, const char* source, size_t source_size,
    void* context) {
    auto& self = *static_cast<MiniRtcCall*>(context);
    if (!data || !source || !self.connected_.load()) return;
    const std::string_view label(source, source_size);
    if (self.diagnostics_ && label != plugin_name) return;
    if (self.browser_ && (label == plugin_name || (label == controls_name && size && data[0] == 1))) {
        self.ReceiveBrowserClipboard({data, size}, label == controls_name);
        return;
    }
    if (label == controls_name || (self.host_ && label == motion_name)) {
        const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(data), size);
        if (label == controls_name) {
            if (auto message = DecodeMediaMessage(bytes)) {
                if (std::holds_alternative<BrowserVideoFeedback>(*message)) {
                    if (!self.host_ || !self.browser_ || !self.allow_input_ || self.retired_.load()) return;
                    const auto now = GetTickCount64();
                    auto next = self.next_browser_feedback_.load();
                    if (now < next || !self.next_browser_feedback_.compare_exchange_strong(next, now + 150)) return;
                    self.events_->Push({.type = StreamEventType::media_settings, .media = std::move(message)});
                    return;
                }
                if (std::holds_alternative<MediaCapabilities>(*message) ||
                    (self.host_ && std::holds_alternative<MediaSettingsRequest>(*message)) ||
                    (!self.host_ && std::holds_alternative<MediaSettingsReply>(*message))) {
                    self.events_->Push({.type = StreamEventType::media_settings, .media = std::move(message)});
                }
                return;
            }
        }
        const auto input = DecodeInput(bytes);
        if (!input) {
            if (label == controls_name && self.host_ && self.allow_input_ && self.WorkspaceInputReady()
                    && self.workspace_running_.load()) {
                try {
                    if (auto command = DecodeInputCommand(bytes)) {
                        if (const auto& trace = self.events_->Trace()) {
                            trace->Record("input_command_received", command->sent_ms,
                                static_cast<std::uint64_t>(command->kind), command->units.size());
                        }
                        self.events_->PushInputCommand(std::move(*command));
                    }
                } catch (...) {}
            }
            return;
        }
        if (IsVideoSettingsMessage(input->kind)) {
            if (label == controls_name && input->kind == (self.host_ ? InputKind::set_video_settings : InputKind::video_settings_reply)) {
                self.events_->Push({StreamEventType::video_settings, {}, {}, {}, *input});
            }
        } else if (IsAudioSettingsMessage(input->kind)) {
            if (label == controls_name && self.host_ &&
                (!self.browser_ || (self.allow_input_ && (input->code & ~audio_flag_speaker) == 0))) {
                self.events_->Push({StreamEventType::audio_settings, {}, {}, {}, *input});
            }
        } else if (self.host_ && self.allow_input_ && (label == controls_name || input->kind == InputKind::move)) {
            if (const auto& trace = self.events_->Trace()) trace->Pointer("input_received", *input);
            self.events_->PushInput(*input);
        }
    } else if (!self.host_ && self.allow_input_ && label == cursor_name && size <= cursor_max_packet) {
        self.events_->Push({StreamEventType::cursor, {}, std::string(data, size)});
    } else if (self.plugins_ && label == plugin_name && self.workspace_running_.load()) {
        const std::string_view frame(data, size);
        const auto packet = DecodePluginPacket(frame);
        if (!packet || (self.diagnostics_ && packet->id != "ai-agent") ||
            (self.lan_files_ && IsFileTransferPacket(*packet))) return;
        if (packet->id != workspace_protocol_id) {
            if (self.user_plugin_bridge_ && IsUserSessionPlugin(packet->id)) self.user_plugin_bridge_->Receive(frame);
            else self.plugins_->Receive(frame);
        } else if (packet->payload == "1") {
            if (self.host_ && packet->type == "hello") {
                self.workspace_peer_ = true;
                self.workspace_reply_pending_ = true;
                self.events_->Notify();
            } else if (!self.host_ && packet->type == "ready") {
                self.workspace_peer_ = true;
            }
        }
    } else if (label == tunnel_channel_name && self.tunnel_transport_.load() && !self.diagnostics_ && self.allow_input_) {
        TunnelReceiver receiver;
        {
            const std::lock_guard lock(self.tunnel_recv_mutex_);
            receiver = self.tunnel_receiver_;
        }
        if (receiver) {
            try {
                receiver(std::string_view(data, size));
            } catch (...) {}
        }
    }
}

void MiniRtcCall::ReceiveLanFile(std::string_view frame) {
    if (!lan_files_ || !plugins_ || !workspace_running_.load() || !IsFileTransferFrame(frame)) return;
    if (user_plugin_bridge_) user_plugin_bridge_->Receive(frame);
    else plugins_->Receive(frame);
}

void MiniRtcCall::ReceiveBrowserClipboard(std::string_view frame, bool on_control) {
    if (!host_ || !allow_input_ || !plugins_ || !workspace_running_.load()) return;
    const auto packet = DecodePluginPacket(frame);
    if (!packet || !BrowserClipboardPacket(*packet, true)) return;
    // The browser changes lanes only during negotiation, before any text requests.
    if (on_control && ((packet->id == "clipboard-sync" && packet->type == "manual_hello" && packet->payload == "1") ||
            (packet->id == "file-clipboard" && packet->type == "hello" && packet->payload == "2"))) {
        browser_clipboard_on_control_.store(true);
    }
    if (browser_clipboard_on_control_.load() != on_control) return;
    if (user_plugin_bridge_) user_plugin_bridge_->Receive(frame);
    else plugins_->Receive(frame);
}

void MiniRtcCall::Audio(const char* data, size_t size, const char*, size_t, const char* source, size_t source_size,
    void* context) {
    auto& self = *static_cast<MiniRtcCall*>(context);
    if (!data || !size || !self.connected_.load()) return;
    AudioReceiver receiver;
    {
        const std::lock_guard lock(self.audio_mutex_);
        receiver = self.audio_receiver_;
    }
    if (receiver) {
        try {
            receiver(source ? std::string_view(source, source_size) : std::string_view{}, data, size);
        } catch (...) {}
    }
}

void MiniRtcCall::Video(const MiniRtcVideoFrame* frame, const char*, size_t, const char* source, size_t source_size,
    void* context) {
    auto& self = *static_cast<MiniRtcCall*>(context);
    if (self.host_ || !source || std::string_view(source, source_size) != video_name || !frame ||
        ((frame->width | frame->height) & 1u) ||
        !ValidDesktopVideoSize(frame->width, frame->height)) return;
    const auto queued = QpcNow();
    auto decoded = RetainNv12(*frame, queued);
    if (!decoded) return;
    if (const auto& trace = self.events_->Trace()) {
        // MiniRTC's Windows clock and the application both use QPC.
        constexpr auto max_timestamp_us = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 10);
        const auto id = static_cast<std::uint64_t>(queued);
        if (frame->received_timestamp && frame->received_timestamp <= frame->decoded_timestamp
                && frame->decoded_timestamp <= max_timestamp_us) {
            const auto decoder_complete = ToQpc(static_cast<std::int64_t>(frame->decoded_timestamp) * 10);
            if (decoder_complete <= queued) {
                const auto assembled = ToQpc(static_cast<std::int64_t>(frame->received_timestamp) * 10);
                trace->Record("minirtc_frame_assembled", id, 0, 0, 0, assembled);
                trace->Record("minirtc_decoder_complete", id, 0, 0, 0, decoder_complete);
            }
        }
        trace->Record("minirtc_frame_queued", id, 0, frame->size, 0, queued);
    }
    {
        const std::lock_guard lock(self.mutex_);
        self.counters_.video_codec = decoded->texture ? "H264 (DXVA)" : "H264 (MiniRTC)";
        self.replaced_ += self.latest_.has_value();
        self.latest_.emplace(std::move(*decoded));
        ++self.counters_.received;
        ++self.counters_.decoded;
    }
    self.events_->Notify();
}

void MiniRtcCall::Submit(const Nv12Frame& frame, std::int64_t capture_qpc) {
    if (!host_ || !connected_) return;
    const int width = frame.width, height = frame.height;
    if (width <= 0 || height <= 0 || ((width | height) & 1)) return;
    if (video_paused_) {
        const auto remote = RemotePeer();
        if (LoadMiniRtc().set_video_paused(peer_, remote.data(), remote.size(), false) != 0) return;
        video_paused_ = false;
    }
    const auto luma = static_cast<std::size_t>(width) * height;
    MiniRtcVideoFrame input{};
    input.size = luma * 3 / 2;
    input.width = width;
    input.height = height;
    if (capture_qpc > 0) {
        input.captured_timestamp = static_cast<std::uint64_t>(QpcMilliseconds(capture_qpc) * 1000);
    }
    if (frame.texture) {
        using native_minirtc::DxgiNv12Frame;
        const auto native = std::unique_ptr<DxgiNv12Frame, decltype(&DxgiNv12Frame::Release)>(
            new DxgiNv12Frame(frame.texture.get(), 0, width, height), &DxgiNv12Frame::Release);
        input.native_frame = &native->descriptor;
        api_->send_video(peer_, &input, video_name);
        return;
    }
    const char* payload = nullptr;
    if (frame.IsTightlyPacked()) {
        payload = reinterpret_cast<const char*>(frame.DataY());
    } else {
        nv12_.resize(luma * 3 / 2);
        auto* dst_y = nv12_.data();
        auto* dst_uv = dst_y + luma;
        for (int row = 0; row < height; ++row) {
            std::memcpy(dst_y + static_cast<std::size_t>(row) * width,
                frame.DataY() + static_cast<std::size_t>(row) * frame.stride_y, width);
        }
        for (int row = 0; row < height / 2; ++row) {
            std::memcpy(dst_uv + static_cast<std::size_t>(row) * width,
                frame.DataUV() + static_cast<std::size_t>(row) * frame.stride_uv, width);
        }
        payload = reinterpret_cast<const char*>(nv12_.data());
    }
    input.data = payload;
    api_->send_video(peer_, &input, video_name);
}

bool MiniRtcCall::PauseVideo() {
    const auto pause = LoadMiniRtc().set_video_paused;
    if (!host_ || !connected_ || !pause) return false;
    const auto remote = RemotePeer();
    if (!video_paused_) video_paused_ = pause(peer_, remote.data(), remote.size(), true) == 0;
    return video_paused_;
}

bool MiniRtcCall::SetVideoBitrate(int bitrate) {
    const auto remote = RemotePeer();
    return host_ && connected_ && api_->set_bitrate(peer_, remote.data(), remote.size(), bitrate) == 0;
}

bool MiniRtcCall::SupportsLiveVideoTarget() const {
    return host_ && browser_ && LoadMiniRtc().set_live_video_target;
}

bool MiniRtcCall::SetLiveVideoTarget(int bitrate) {
    if (!connected_ || !SupportsLiveVideoTarget()) return false;
    const auto remote = RemotePeer();
    return LoadMiniRtc().set_live_video_target(peer_, remote.data(), remote.size(), bitrate) == 0;
}

std::optional<std::uint64_t> MiniRtcCall::BrowserVideoSentBytes() const {
    const auto get_bytes = LoadMiniRtc().get_browser_video_sent_bytes;
    if (!connected_ || !SupportsLiveVideoTarget() || !get_bytes) return std::nullopt;
    const auto remote = RemotePeer();
    std::uint64_t bytes{};
    if (get_bytes(peer_, remote.data(), remote.size(), &bytes) != 0) return std::nullopt;
    return bytes;
}

bool MiniRtcCall::SetVideoFrameRate(unsigned fps) {
    const auto update = LoadMiniRtc().update_video_settings;
    const auto remote = RemotePeer();
    return host_ && connected_ && update && update(peer_, remote.data(), remote.size(), QualityHigh,
        static_cast<int>(fps), VideoDegradationPreference::MaintainResolution) == 0;
}

bool MiniRtcCall::SupportsVideoFrameRateChange() const {
    return LoadMiniRtc().update_video_settings != nullptr;
}

void MiniRtcCall::RequestStats() {
    ProbeWorkspace();
    if (!connected_) return;
    const std::lock_guard lock(mutex_);
    events_->Push({StreamEventType::stats, {}, {}, counters_});
}

IcePath MiniRtcCall::SelectedIcePath() const {
    const std::lock_guard lock(mutex_);
    return counters_.ice_path;
}

MiniRtcCall::AudioReceiver MiniRtcCall::TakeAudioReceiver() {
    const std::lock_guard lock(audio_mutex_);
    return std::exchange(audio_receiver_, {});
}

bool MiniRtcCall::SendInput(const InputPacket& packet) {
    if (host_ || !InputReady()) return false;
    return input_send_.Send(packet,
        [this](const InputBytes& bytes) {
            return api_->send_data(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), motion_name) == 0;
        },
        [this](const InputBytes& bytes) {
            return api_->send_reliable(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), controls_name) == 0;
        });
}

bool MiniRtcCall::SendInputCommand(const InputCommand& command) {
    if (host_ || !InputReady() || !WorkspaceInputReady() || !workspace_running_.load()) return false;
    const auto bytes = EncodeInputCommand(command);
    return !bytes.empty() && api_->send_reliable(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), controls_name) == 0;
}

bool MiniRtcCall::SendVideoSettings(const InputPacket& settings) {
    if (!connected_.load() || settings.kind != (host_ ? InputKind::video_settings_reply : InputKind::set_video_settings)) return false;
    const auto bytes = EncodeInput(settings);
    return api_->send_reliable(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), controls_name) == 0;
}

bool MiniRtcCall::SendMedia(const MediaMessage& message) {
    if (!connected_ || diagnostics_) return false;
    const auto bytes = EncodeMediaMessage(message);
    return !bytes.empty() &&
        api_->send_reliable(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), controls_name) == 0;
}

bool MiniRtcCall::SendAudioSettings(const InputPacket& settings) {
    if (host_ || !connected_.load() || settings.kind != InputKind::set_audio_settings) return false;
    const auto bytes = EncodeInput(settings);
    return api_->send_reliable(peer_, reinterpret_cast<const char*>(bytes.data()), bytes.size(), controls_name) == 0;
}

bool MiniRtcCall::SendAudio(const char* data, std::size_t size, const char* stream_id) {
    const auto& audio = NativeAudioApi();
    if (!connected_.load() || !peer_ || !audio.send_audio || !data || !size || !stream_id) return false;
    MiniRtcAudioFrame frame{data, size, 0};
    return audio.send_audio(peer_, &frame, stream_id) == 0;
}

bool MiniRtcCall::SetAudioSendPaused(bool paused) {
    const auto& audio = NativeAudioApi();
    if (!connected_.load() || !peer_ || !audio.set_audio_paused) return false;
    const auto remote = RemotePeer();
    return audio.set_audio_paused(peer_, remote.data(), remote.size(), paused) == 0;
}

void MiniRtcCall::SetAudioReceiver(AudioReceiver receiver) {
    const std::lock_guard lock(audio_mutex_);
    audio_receiver_ = std::move(receiver);
}

bool MiniRtcCall::SendCursor(const std::string& packet) {
    return host_ && InputReady() &&
        api_->send_reliable(peer_, packet.data(), packet.size(), browser_ ? controls_name : cursor_name) == 0;
}

bool MiniRtcCall::SendTunnelFrame(std::string_view frame) noexcept {
    if (frame.empty()) return false;
    const std::lock_guard lock(tunnel_send_mutex_);
    if (tunnel_send_closed_.load() || !peer_ || !TunnelSupported() || !connected_.load()) return false;
    return api_->send_reliable(peer_, frame.data(), frame.size(), tunnel_channel_name) == 0;
}

void MiniRtcCall::SetTunnelReceiver(TunnelReceiver receiver) {
    const std::lock_guard lock(tunnel_recv_mutex_);
    tunnel_receiver_ = std::move(receiver);
}

bool MiniRtcCall::HasFrame() const {
    const std::lock_guard lock(mutex_);
    return latest_.has_value();
}

std::optional<DecodedFrame> MiniRtcCall::TakeFrame() {
    const std::lock_guard lock(mutex_);
    return std::exchange(latest_, std::nullopt);
}

std::uint64_t MiniRtcCall::ReplacedFrames() const {
    const std::lock_guard lock(mutex_);
    return replaced_;
}

} // namespace p2premote
