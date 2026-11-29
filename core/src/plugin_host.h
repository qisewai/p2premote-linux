#pragma once

#include <p2premote/plugin_workspace.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace p2premote {

inline constexpr std::string_view workspace_protocol_id = "_workspace";
bool RestrictedHostAccount() noexcept;

class PluginOverlays {
public:
    bool Set(PluginOverlayItem item);
    void Clear(std::wstring_view plugin_id, std::wstring_view id = {});
    void Read(PluginOverlaySnapshot& snapshot) const;

private:
    mutable std::mutex mutex_;
    PluginOverlaySnapshot snapshot_;
};

class PluginHost {
public:
    using SendFrame = std::function<bool(std::string_view)>;
    using Notify = std::function<void()>;

    PluginHost(bool host, SendFrame send, std::filesystem::path root = {}, Notify notify = {},
        std::filesystem::path config_root = {}, bool local_overlay = false, std::shared_ptr<PluginOverlays> overlays = {},
        bool diagnostics_only = false, bool clipboard_only = false, bool user_session_only = false,
        Notify plugins_changed = {});
    ~PluginHost();
    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    // One-shot session lifecycle: transitions false -> true -> false; create a new instance on reconnect.
    void SetConnected(bool connected) noexcept;
    void SetDesktopUnlocked(bool unlocked) noexcept;
    std::vector<std::string> LoadedPluginIds() const;
    void Receive(std::string_view frame) noexcept;
    void UpdateMetrics(PluginMetrics metrics);
    std::wstring OverlayText() const;
    void UpdateLockState(bool caps, bool num);
    bool CapturesLockKeys() const noexcept;
    bool HasMenu() const;
    std::vector<PluginMenuItem> Menu() const;
    void Invoke(unsigned id);
    std::uint32_t PendingAgentApproval(AgentTool* tool = nullptr) const;
    void DecideAgentApproval(std::uint32_t id, bool approved, std::string_view image = {});
    void RevokeAgentApproval(bool pause);
    std::uint32_t RequestAgentSummary(AgentTool tool = AgentTool::system_info);
    std::optional<AgentSummary> TakeAgentSummary(std::uint32_t id);
    void CancelAgentSummary(std::uint32_t id);
    std::vector<PluginAction> TakeActions();
    std::vector<PluginUiCommand> TakeUiCommands();
    void SendUiEvent(PluginUiEvent event);
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace p2premote
