#pragma once

#include <p2premote/connection_options.h>
#include <p2premote/input_protocol.h>
#include <p2premote/lan_device.h>
#include <p2premote/media_settings.h>
#include <p2premote/plugin_workspace.h>

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace p2premote {

class DirectSignalServer;
struct TunnelRuleSnapshot;

enum class StreamState { idle, waiting, approval, negotiating, streaming, reconnecting, stopped };
enum class StreamFrameRate { fps30 = 30, fps60 = 60 };
enum class StreamInputMode { view_only, desktop };
enum class RelayState { unavailable, direct, relay, switching };

struct StreamAudioOptions {
    bool speaker_enabled{true};
    bool mic_enabled{false};
    float speaker_volume{1.0f};
    bool mic_speaker_fallback{true};
};

struct StreamStatistics {
    std::uint64_t captured{};
    std::uint64_t submitted{};
    std::uint64_t received{};
    std::uint64_t decoded{};
    std::uint64_t presented{};
    std::uint64_t decoded_replaced{};
    std::uint64_t video_packets_received{};
    std::wstring video_codec;
    bool gpu_conversion{};
    bool gpu_native{};
    unsigned width{};
    unsigned height{};
    unsigned target_fps{};
    double seconds{};
    double capture_to_submit_ms{};
    double draw_to_present_ms{};
    std::optional<double> packet_send_queue_ms;
    std::optional<double> decoded_frame_wait_ms;
    IcePath ice_path{};
    std::string ice_protocol;
    std::optional<double> ice_rtt_ms;
    std::optional<std::uint32_t> upload_bps;
    std::optional<std::uint32_t> download_bps;
    std::optional<double> video_loss_fraction;
    bool srtp_active{};
    std::optional<int> video_bitrate_limit_bps;
};

// The caller owns the window and pumps the three wait handles on that thread.
class StreamSession {
public:
    explicit StreamSession(bool host, ConnectionOptions connection = {});
    ~StreamSession();

    void Start(HMONITOR monitor, HWND surface, StreamFrameRate frame_rate = StreamFrameRate::fps30);
    void Approve(StreamInputMode input = StreamInputMode::view_only);
    void SetQuality(StreamQuality quality);
    void SetVideoBitratePreset(VideoBitratePreset preset);
    void SetMediaSettings(MediaSettings settings);
    MediaState CurrentMediaState() const;
    RelayState CurrentRelayState() const noexcept;
    void ToggleRelay();
    void SetAudioOptions(StreamAudioOptions options);
    StreamAudioOptions AudioOptions() const noexcept;
    void Stop(std::wstring status);
    void UseConsoleCapture();
    const wchar_t* AttachConsoleCapture();
    void DetachConsoleCapture();
    void Resize(bool drawable) noexcept;
    void DisplayChanged() noexcept;
    void Tick();
    void PollCursor();
    bool LocalCursor(HCURSOR& cursor) const noexcept;

    HANDLE Event() const noexcept;
    HANDLE CaptureEvent() const noexcept;
    HANDLE PresentEvent() const;
    bool CanPresent() const noexcept;
    void ProcessEvents();
    void Capture();
    void Present();

    bool InputReady() const noexcept;
    bool DesktopControl() const noexcept;
    void EnableLanBrowser(bool enabled, std::filesystem::path certificate_dir = {});
    std::uint16_t LanBrowserPort() const noexcept;
    const char* LanBrowserAuthority() const noexcept;
    void SetTailscaleAuthority(std::string_view authority);
    const char* MachineNumber() const noexcept;
    const char* LanDeviceId() const noexcept;
    const char* LanDeviceName() const noexcept;
    void SetLanHostIdentity(std::filesystem::path directory, std::int64_t expires_at);
    void SetHostConnectionCodeSource(HostConnectionCodeSource source);
    void SetLanMachineNumber(std::string_view number);
    void SetLanCode(std::wstring_view code);
    void SetExpectedLanId(std::string_view id);
    void SetMachineCode(std::string_view code);
    const char* LanPairingCode() const noexcept;
    bool ConfirmLanHost(bool verified) noexcept;
    bool SubmitInput(InputPacket input);
    bool HasPluginMenu() const;
    std::vector<PluginMenuItem> PluginMenu() const;
    void InvokePluginMenu(unsigned id);
    std::uint32_t PendingAgentApproval(AgentTool* tool = nullptr) const;
    void DecideAgentApproval(std::uint32_t id, bool approved, std::string_view image = {});
    void RevokeAgentApproval(bool pause);
    void SetAgentPromptInputBlocked(bool blocked);
    std::uint32_t RequestAgentSummary(AgentTool tool = AgentTool::system_info);
    std::optional<AgentSummary> TakeAgentSummary(std::uint32_t id);
    void CancelAgentSummary(std::uint32_t id);
    std::vector<PluginUiCommand> TakePluginUiCommands();
    void SendPluginUiEvent(PluginUiEvent event);
    void UpdatePluginLockState(bool caps, bool num);
    bool PluginCapturesLockKeys() const noexcept;
    std::wstring_view PluginNotice() const noexcept;
    std::optional<p2premote::PluginNotice> TakePluginNotice();
    void ReadOverlays(PluginOverlaySnapshot& snapshot) const;

    StreamState State() const noexcept;
    std::wstring Status() const;
    StreamStatistics Statistics() const;
    void VideoDimensions(unsigned& width, unsigned& height) const noexcept;
    void ExportCsv(const std::filesystem::path& path) const;
    bool TunnelSupported() const noexcept;
    std::uint32_t AddTunnelRule(std::uint16_t local_port, std::uint16_t remote_port,
        std::string label, std::string* error = nullptr, std::uint16_t* assigned_port = nullptr,
        std::string listen_address = "127.0.0.1", std::string target_address = "127.0.0.1");
    bool RemoveTunnelRule(std::uint32_t rule_id);
    std::vector<TunnelRuleSnapshot> TunnelRules() const;

private:
    void Open(HMONITOR monitor, HWND surface, StreamFrameRate frame_rate,
        std::unique_ptr<DirectSignalServer> listener = {});
    void Close(std::wstring status, bool intentional);
    void Recover(std::wstring status);
    void UpdateVideoSettings();
    void UpdateConsoleOptions();
    void ApplyAudioOptions();
    void BindTunnel();
    void CommitRelay();
    void ReportRelayFailure();
    void ProcessPluginActions();

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace p2premote
