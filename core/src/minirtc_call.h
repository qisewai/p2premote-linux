#pragma once

#include <p2premote/input_state.h>

#include "managed_api.h"
#include "stream_events.h"
#include "video_frame.h"

#include <p2premote/connection_options.h>
#include <p2premote/input_protocol.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace p2premote {

class PluginHost;
class PluginOverlays;
class WinUserPluginBridge;

class MiniRtcCall final {
public:
    static bool Available(const ConnectionOptions& options);
    MiniRtcCall(bool host, std::shared_ptr<StreamEvents> events, const ConnectionOptions& options,
        bool allow_input, unsigned frame_rate, ID3D11Device* device, std::shared_ptr<PluginOverlays> overlays = {},
        bool diagnostics = false, bool browser = false, std::shared_ptr<LanFileChannel> lan_files = {});
    ~MiniRtcCall();

    void ReceiveSignal(const std::string& payload);
    void ReceiveLanFile(std::string_view frame);
    static bool IsSessionSignal(const std::string& payload);
    void Submit(const Nv12Frame& frame, std::int64_t capture_qpc = 0);
    bool PauseVideo();
    bool SetVideoBitrate(int max_bitrate_bps);
    bool SupportsLiveVideoTarget() const;
    bool SetLiveVideoTarget(int bitrate_bps);
    std::optional<std::uint64_t> BrowserVideoSentBytes() const;
    bool SetVideoFrameRate(unsigned fps);
    bool SupportsVideoFrameRateChange() const;
    void RequestStats();
    bool IsConnected() const noexcept { return connected_.load(); }
    bool InputReady() const noexcept { return allow_input_ && IsConnected(); }
    void Retire() noexcept { retired_.store(true); connected_.store(false); }
    bool SendInput(const InputPacket& input);
    bool SendInputCommand(const InputCommand& command);
    bool WorkspaceInputReady() const noexcept { return workspace_peer_.load(); }
    using AudioReceiver = std::function<void(std::string_view source, const char* data, std::size_t size)>;

    bool SendVideoSettings(const InputPacket& settings);
    bool SendMedia(const MediaMessage& message);
    bool SendAudioSettings(const InputPacket& settings);
    bool SendAudio(const char* data, std::size_t size, const char* stream_id);
    bool SetAudioSendPaused(bool paused);
    void SetAudioReceiver(AudioReceiver receiver);
    bool SendCursor(const std::string& packet);
    void SetPluginsConnected(bool connected) noexcept;
    void ProbeWorkspace() noexcept;
    PluginHost* Plugins() const noexcept { return plugins_.get(); }
    using TunnelReceiver = std::function<void(std::string_view frame)>;
    bool TunnelSupported() const noexcept {
        return tunnel_registered_.load() && tunnel_transport_.load() && !diagnostics_ && allow_input_;
    }
    bool SendTunnelFrame(std::string_view frame) noexcept;
    void SetTunnelReceiver(TunnelReceiver receiver);
    bool HasFrame() const;
    IcePath SelectedIcePath() const;
    AudioReceiver TakeAudioReceiver();
    std::optional<DecodedFrame> TakeFrame();
    std::uint64_t ReplacedFrames() const;

private:
    static void SignalOut(const char*, size_t, void*) noexcept;
    static void Status(ConnectionStatus, const char*, size_t, void*);
    static void Video(const MiniRtcVideoFrame*, const char*, size_t, const char*, size_t, void*);
    static void Audio(const char*, size_t, const char*, size_t, const char*, size_t, void*);
    static void Data(const char*, size_t, const char*, size_t, const char*, size_t, void*);
    static void Network(const char*, size_t, TraversalMode, const MiniRtcNetTrafficStats*, const char*, size_t, void*);
    void SendWorkspaceMessage(std::string_view kind) noexcept;
    void ReceiveBrowserClipboard(std::string_view frame, bool on_control);
    std::string_view RemotePeer() const noexcept;

    const bool host_, allow_input_, diagnostics_, browser_;
    const std::shared_ptr<StreamEvents> events_;
    const std::shared_ptr<LanFileChannel> lan_files_;
    winrt::com_ptr<ID3D11Device> device_;
    const native_minirtc::Api* api_{};
    PeerPtr* peer_{};
    std::vector<IceServerOptions> ice_;
    std::vector<std::uint8_t> nv12_;
    bool video_paused_{};
    std::atomic_bool connected_{};
    std::atomic<std::uint64_t> next_browser_feedback_{};
    std::atomic_bool retired_{};
    InputSendState input_send_;
    mutable std::mutex mutex_;
    std::optional<DecodedFrame> latest_;
    std::uint64_t replaced_{};
    RtcCounters counters_;
    std::mutex audio_mutex_;
    AudioReceiver audio_receiver_;
    std::unique_ptr<PluginHost> plugins_;
    std::unique_ptr<WinUserPluginBridge> user_plugin_bridge_;
    std::atomic_bool plugin_transport_{};
    std::atomic_bool browser_clipboard_on_control_{};
    std::atomic_bool tunnel_registered_{};
    std::atomic_bool tunnel_transport_{};
    std::atomic_bool tunnel_send_closed_{};
    std::mutex tunnel_send_mutex_;
    std::mutex tunnel_recv_mutex_;
    TunnelReceiver tunnel_receiver_;
    std::atomic_bool workspace_peer_{};
    std::atomic_bool workspace_running_{};
    std::atomic_bool workspace_reply_pending_{};
    ULONGLONG workspace_retry_{};
    unsigned workspace_attempts_{};
};

} // namespace p2premote
