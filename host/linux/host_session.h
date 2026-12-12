#pragma once

#include "backend_factory.h"
#include "browser_video_rate.h"
#include "desktop_access.h"
#include "desktop_audio.h"
#include "clipboard_relay.h"
#include "lan_signal_server.h"
#include "tcp_tunnel.h"
#include "video_frame_conversion.h"

#include "managed_api.h"
#include <p2premote/input_protocol.h>
#include <p2premote/media_settings.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace p2premote::linux_host {

inline constexpr unsigned kDefaultHostFps = 60;

struct HostConfig {
    bool system_service{};
    bool lan_trust{};
    std::string access_code;
    std::string lan_host_id;
    std::int64_t lan_code_expires_at{};
    HostConnectionCodeSource connection_code;
    std::string display_name;
    std::uint16_t port{kDefaultLanPort};
    std::uint16_t discovery_port{kDefaultDiscoveryPort};
    unsigned fps{kDefaultHostFps};
    int max_height{1080};
    std::string log_dir;
    BackendPreference backend{BackendPreference::automatic};
};

class LinuxHostSession final {
public:
    struct CloudCallbacks {
        std::function<void(std::string, std::uint64_t)> send_signal;
        std::function<void(std::uint64_t)> disconnected;
        std::function<void(std::string_view, std::uint64_t)> status;
    };

    LinuxHostSession(HostConfig config, std::unique_ptr<DesktopSession> desktop,
        std::optional<CloudCallbacks> cloud = std::nullopt);
    ~LinuxHostSession();

    LinuxHostSession(const LinuxHostSession&) = delete;
    LinuxHostSession& operator=(const LinuxHostSession&) = delete;

    bool Valid() const noexcept { return capture_thread_.joinable(); }
    bool DesktopRevoked() const { return desktop_ && desktop_->State() == DesktopSessionState::revoked; }
    bool SupportsControl() const { return desktop_access_.CanInject(); }
    bool PeerActive() const noexcept { return peer_active_.load(std::memory_order_acquire); }
    void SetLanMachineNumber(std::string_view number);
    bool StartCloudPeer(TurnMode turn, bool control, bool browser = false);
    bool ReceiveCloudSignal(const std::string& payload);
    void StopCloudPeer();
    std::uint64_t PeerGeneration() const noexcept { return peer_generation_.load(); }

private:
    void OnClientAuthed(const std::string& peer_ip, bool control, std::shared_ptr<LanFileChannel> lan_files);
    void OnMiniRtcSignal(const std::string& payload);
    void OnClientEnded(const std::string& reason);

    bool StartPeer(TurnMode turn, bool control, bool browser = false, std::shared_ptr<LanFileChannel> lan_files = {});
    std::string_view RemotePeerId() const noexcept;
    void StopPeer();
    void PublishState(std::string_view state);
    void CaptureLoop(std::stop_token stop);
    bool SendMedia(const MediaMessage& message);
    bool SetBrowserVideoTarget(int bitrate);
    std::optional<std::uint64_t> BrowserVideoSentBytes();
    std::optional<DesktopAudioState> AudioState();
    void SendDesktopAudio(DesktopAudioState state, const char* data, std::size_t size);
    void HandleData(const char* data, std::size_t size, const char* remote_peer_id, std::size_t remote_peer_id_size,
        const char* source, std::size_t source_size);

    static void SignalOut(const char* data, std::size_t size, void* ctx) noexcept;
    static void ConnectionStatusCb(ConnectionStatus status, const char*, std::size_t, void* ctx);
    static void DataCb(const char* data, std::size_t size, const char* remote_peer_id, std::size_t remote_peer_id_size,
        const char* source, std::size_t source_size, void* ctx);

    HostConfig config_;
    std::optional<CloudCallbacks> cloud_;
    const p2premote::native_minirtc::Api* api_{};
    std::unique_ptr<DesktopSession> desktop_;
    DesktopAccess desktop_access_;

    std::mutex clipboard_mutex_;
    std::shared_ptr<LanFileChannel> lan_files_;
    std::unique_ptr<ClipboardBridge> clipboard_;
    std::mutex tunnel_mutex_;
    std::unique_ptr<p2premote::TcpTunnelEndpoint> tunnel_;
    bool ClipboardAllowed() const;
    bool DesktopCurrentLocked() const;
    std::mutex peer_mutex_;
    PeerPtr* peer_{};
    MediaSettingsExchange media_;
    MediaCapabilities media_caps_;
    BrowserVideoRate browser_rate_;
    int browser_target_{};
    std::optional<BrowserVideoTarget> reported_browser_target_;
    bool browser_relay_{};
    std::uint64_t next_browser_feedback_{};
    int console_lock_{-1};
    std::atomic_bool peer_active_{false};
    std::atomic_bool browser_peer_{false};
    std::atomic_bool connected_{false};
    std::atomic_bool cursor_ready_{false};
    std::atomic_bool force_cursor_{false};
    std::atomic<int> max_height_{1080};
    std::atomic<unsigned> capture_fps_{kDefaultHostFps};
    std::atomic<std::uint64_t> peer_generation_{};

    std::mutex input_mutex_;
    bool speaker_enabled_{};
    std::uint64_t audio_revision_{};

    std::unique_ptr<LanSignalServer> server_;
    Nv12FrameBuffer nv12_;
    std::jthread capture_thread_;
    std::jthread audio_thread_;
};

} // namespace p2premote::linux_host
