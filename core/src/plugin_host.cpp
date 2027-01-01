#include "plugin_host.h"
#include "port_forward_policy.h"
#if defined(_WIN32)
#include "agent_audit.h"
#include "winrt_apartment.h"
#include "clipboard_bridge.h"
#include "file_clipboard.h"
#include "plugin_settings.h"
#else
#include "plugin_platform.h"
#include <QDir>
#endif

#include <p2premote/plugin_protocol.h>
#include <p2premote/plugin_registration.h>
#include <p2premote/user_bridge_protocol.h>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>
#include <sstream>
#include <iomanip>
#include <cstring>
#include <ctime>
#include <map>

#if defined(_WIN32)
#include <bcrypt.h>
#include <imm.h>
#include <shlobj.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace p2premote {
namespace {
std::atomic_uint64_t overlay_revision{1};
}

bool PluginOverlays::Set(PluginOverlayItem item) {
    const std::lock_guard lock(mutex_);
    auto& items = snapshot_.items;
    const auto existing = std::ranges::find(items, item.id, &PluginOverlayItem::id);
    if (existing != items.end()) {
        if (*existing == item) return true;
        *existing = std::move(item);
    } else {
        if (items.size() >= 16 || std::ranges::count(items, item.plugin_id, &PluginOverlayItem::plugin_id) >= 4)
            return false;
        items.push_back(std::move(item));
    }
    snapshot_.revision = overlay_revision.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void PluginOverlays::Clear(std::wstring_view plugin_id, std::wstring_view id) {
    const std::lock_guard lock(mutex_);
    if (std::erase_if(snapshot_.items, [&](const auto& item) {
            return item.plugin_id == plugin_id && (id.empty() || item.id == id);
        })) {
        snapshot_.revision = overlay_revision.fetch_add(1, std::memory_order_relaxed);
    }
}

void PluginOverlays::Read(PluginOverlaySnapshot& snapshot) const {
    const std::lock_guard lock(mutex_);
    if (snapshot.revision != snapshot_.revision) snapshot = snapshot_;
}

namespace {

#if defined(_WIN32)
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::JsonValueType;
#endif

using Tick = std::uint64_t;
using WaitTime = unsigned long;
constexpr auto no_timeout = static_cast<WaitTime>(-1);

Tick TickMilliseconds() {
#if defined(_WIN32)
    return GetTickCount64();
#else
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}
constexpr std::size_t max_pending_frames = 512;
constexpr std::size_t max_fs_read_chunk = 60 * 1024;
constexpr std::size_t max_fs_list_entries = 1500;

void Log(std::string_view id, std::string_view level, std::string_view message) noexcept {
    try {
        std::string line("P2PRemote plugin [");
        line.append(id).append("] ").append(level).append(" ").append(message.substr(0, 256));
        std::ranges::replace(line, '\r', ' ');
        std::ranges::replace(line, '\n', ' ');
        line += '\n';
#if defined(_WIN32)
        OutputDebugStringA(line.c_str());
#else
        std::fputs(line.c_str(), stderr);
#endif
    } catch (...) {}
}

#if defined(_WIN32)
bool IsPlainPath(const std::filesystem::path& path, bool directory) noexcept {
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

#endif
constexpr Tick agent_approval_timeout_ms = 15'000;

struct AgentRequest {
    enum class Decision { waiting, approved, denied, revoked, cancelled };
    std::uint32_t id{};
    Tick started{};
    AgentTool tool{};
    Decision decision{Decision::waiting};
    std::string image;
};

constexpr std::uint32_t local_agent_id_bit = 0x80000000u;
constexpr std::size_t agent_header_bytes = 4;
constexpr std::size_t agent_summary_limit = 4096;
constexpr std::size_t agent_image_chunk = 16 * 1024;
constexpr std::string_view png_signature = "\x89PNG\r\n\x1a\n";

bool ValidAgentImage(std::string_view image) {
    if (image.size() < 45 || image.size() > agent_image_limit || !image.starts_with(png_signature) ||
        image.substr(12, 4) != "IHDR" || image.substr(image.size() - 8, 4) != "IEND") return false;
    const auto dimension = [&](std::size_t offset) {
        std::uint32_t value{};
        for (unsigned i = 0; i < 4; ++i) value = (value << 8) | static_cast<unsigned char>(image[offset + i]);
        return value;
    };
    return dimension(16) > 0 && dimension(16) <= 1280 && dimension(20) > 0 && dimension(20) <= 720;
}

struct LocalAgentQuery {
    std::uint32_t id{};
    bool sent{};
    AgentTool tool{};
    std::uint32_t chunk{};
    AgentSummary result;
};

std::string AgentHeader(std::uint32_t id) {
    std::string bytes(agent_header_bytes, '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(id >> (i * 8));
    return bytes;
}

std::uint32_t AgentHeaderId(std::string_view bytes) {
    std::uint32_t id{};
    for (std::size_t i = 0; i < agent_header_bytes; ++i) {
        id |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << (i * 8);
    }
    return id;
}

class Workspace {
public:
    explicit Workspace(PluginHost::Notify signal) : signal_(std::move(signal)) {}

    unsigned AddMenu(PluginMenuItem item) {
        static std::atomic_uint next_id{1};
        item.id = next_id.fetch_add(1);
        const auto id = item.id;
        {
            const std::lock_guard lock(mutex);
            menu.push_back(std::move(item));
        }
        Signal();
        return id;
    }

    bool CheckMenu(unsigned id, bool value) {
        const std::lock_guard lock(mutex);
        const auto item = std::ranges::find(menu, id, &PluginMenuItem::id);
        if (item == menu.end() || !item->checked) return false;
        item->checked = value;
        return true;
    }

    void RemoveMenu(unsigned id) {
        {
            const std::lock_guard lock(mutex);
            std::erase_if(menu, [id](const auto& item) { return item.id == id; });
        }
        Signal();
    }

    bool Request(PluginAction action) {
        {
            const std::lock_guard lock(mutex);
            auto& pending = action.kind == PluginAction::Kind::notice && !action.notice.toast ? diagnostics : actions;
            if (pending.size() >= 32) return false;
            pending.push_back(std::move(action));
        }
        Signal();
        return true;
    }

    std::uint32_t NextDialogId() noexcept {
        static std::atomic_uint32_t next_id{1};
        return next_id.fetch_add(1);
    }

    bool PushUiCommand(PluginUiCommand command) {
        {
            const std::lock_guard lock(mutex);
            if (ui_commands.size() >= 256) return false;
            ui_commands.push_back(std::move(command));
        }
        Signal();
        return true;
    }

    PluginMetrics ReadMetrics() const {
        const std::lock_guard lock(mutex);
        return metrics;
    }

    std::optional<std::pair<bool, bool>> ReadLockState() const {
        const std::lock_guard lock(mutex);
        return lock_state;
    }

    void Signal() const noexcept {
        try { if (signal_) signal_(); } catch (...) {}
    }

    mutable std::mutex mutex;
    std::vector<PluginMenuItem> menu;
    std::deque<unsigned> clicks;
    std::vector<PluginAction> actions;
    std::vector<PluginAction> diagnostics;
    std::deque<PluginUiCommand> ui_commands;
    std::deque<PluginUiEvent> ui_events;
    PluginMetrics metrics;
    std::optional<AgentRequest> agent_request;
    std::optional<LocalAgentQuery> local_agent_query;
    std::uint32_t cancel_agent_query{};
    bool agent_paused{};
    std::optional<std::pair<bool, bool>> lock_state;
    bool lock_state_dirty{};
    std::atomic_uint lock_key_consumers{};

private:
    PluginHost::Notify signal_;
};

#if defined(_WIN32)
std::optional<std::wstring> Utf8ToWide(std::string_view text) {
    if (text.find('\0') != std::string_view::npos) return std::nullopt;
    if (text.empty()) return std::wstring{};
    if (text.size() > 32'768) return std::nullopt;
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return std::nullopt;
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
            static_cast<int>(text.size()), wide.data(), needed) != needed) {
        return std::nullopt;
    }
    return wide;
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
        out.data(), needed, nullptr, nullptr);
    return out;
}

#else
std::optional<std::wstring> Utf8ToWide(std::string_view text) {
    if (text.find('\0') != std::string_view::npos || text.size() > 32768) return std::nullopt;
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString output = decoder(QByteArrayView(text.data(), text.size()));
    if (decoder.hasError()) return std::nullopt;
    return output.toStdWString();
}

#endif
#if defined(_WIN32)
std::string Win32ErrorUtf8(DWORD code) {
    switch (code) {
    case ERROR_FILE_NOT_FOUND: return "文件不存在";
    case ERROR_PATH_NOT_FOUND: return "路径不存在";
    case ERROR_ACCESS_DENIED: return "拒绝访问";
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return "目标已存在";
    case ERROR_SHARING_VIOLATION: return "文件正在被其他程序占用";
    case ERROR_DISK_FULL: return "磁盘空间不足";
    case ERROR_INVALID_NAME: return "文件名包含非法字符";
    default: return "系统错误 (" + std::to_string(code) + ")";
    }
}

std::optional<std::filesystem::path> SafeFsPath(std::string_view utf8) {
    const auto wide = Utf8ToWide(utf8);
    if (!wide || wide->empty()) return std::nullopt;
    if (wide->starts_with(L"\\\\") || wide->starts_with(L"//")) return std::nullopt;
    std::filesystem::path path(*wide);
    path = path.lexically_normal();
    if (path.empty() || !path.is_absolute()) return std::nullopt;
    return path;
}

#else
std::optional<std::filesystem::path> SafeFsPath(std::string_view utf8) {
    std::filesystem::path path(utf8);
    if (!path.is_absolute() || !Utf8ToWide(utf8) || utf8.starts_with("//")) return std::nullopt;
    return path.lexically_normal();
}

#endif
bool ValidLeafName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 240 || name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return name.back() != ' ' && name.back() != '.';
}

#if defined(_WIN32)
std::int64_t FileTimeStamp(const FILETIME& time) noexcept {
    ULARGE_INTEGER stamp{};
    stamp.LowPart = time.dwLowDateTime;
    stamp.HighPart = time.dwHighDateTime;
    return static_cast<std::int64_t>(stamp.QuadPart);
}

bool PlainAncestors(const std::filesystem::path& path) {
    for (auto parent = path.parent_path(); !parent.empty(); parent = parent.parent_path()) {
        if (!IsPlainPath(parent, true)) return false;
        if (!parent.has_relative_path()) break;
    }
    return true;
}

#endif
std::optional<std::wstring> UiText(std::string_view text, std::size_t limit) {
    if (text.empty() || text.size() > 4 * limit || text.find('\0') != std::string_view::npos) return std::nullopt;
#if defined(_WIN32)
    auto converted = winrt::to_hstring(text);
    if (converted.size() > limit) return std::nullopt;
    return std::wstring(converted);
#else
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString utf16 = decoder(QByteArrayView(text.data(), text.size()));
    if (decoder.hasError() || utf16.size() > static_cast<qsizetype>(limit)) return std::nullopt;
    return std::wstring(utf16.utf16(), utf16.utf16() + utf16.size());
#endif

}

#if defined(_WIN32)
// Windows IMM uses these WM_IME_CONTROL commands for the foreground input context.
constexpr WPARAM ime_get_open = 0x0005;
constexpr WPARAM ime_set_open = 0x0006;

std::optional<bool> ForegroundIme(std::optional<bool> set = {}) noexcept {
    const auto foreground = GetForegroundWindow();
    if (!foreground) return std::nullopt;
    const auto thread = GetWindowThreadProcessId(foreground, nullptr);
    GUITHREADINFO state{sizeof(state)};
    if (!GetGUIThreadInfo(thread, &state) || !state.hwndFocus) return std::nullopt;
    const auto ime = ImmGetDefaultIMEWnd(state.hwndFocus);
    if (!ime) return std::nullopt;
    DWORD_PTR result{};
    if (!SendMessageTimeoutW(ime, WM_IME_CONTROL, set ? ime_set_open : ime_get_open,
            set.value_or(false), SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &result)) return std::nullopt;
    if (set) return result == 0 ? set : std::nullopt;
    return result != 0;
}

bool SetLockKey(WORD key, bool target) noexcept {
    if (static_cast<bool>(GetKeyState(key) & 1) == target) return true;
    if (GetAsyncKeyState(key) & 0x8000) return false;
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = key;
    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    const auto count = SendInput(2, inputs, sizeof(INPUT));
    if (count == 1) SendInput(1, &inputs[1], sizeof(INPUT));
    return count == 2;
}

#else
std::optional<bool> ForegroundIme(std::optional<bool> = {}) noexcept { return std::nullopt; }
#endif
class SessionFeature;

class PluginWake {
public:
#if defined(_WIN32)
    PluginWake() { winrt::check_pointer(event_.get()); }
    void Signal() { SetEvent(event_.get()); }
    void WaitUntilConnected() { WaitForSingleObject(event_.get(), INFINITE); }
    bool Wait(WaitTime delay) {
        const HANDLE event = event_.get();
        return MsgWaitForMultipleObjectsEx(1, &event, delay, QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_FAILED;
    }
    HANDLE Native() const { return event_.get(); }

private:
    winrt::handle event_{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
#else
    void Signal() {
        {
            const std::lock_guard lock(mutex_);
            ready_ = true;
        }
        changed_.notify_one();
    }
    void WaitUntilConnected() { Wait(no_timeout); }
    bool Wait(WaitTime delay) {
        std::unique_lock lock(mutex_);
        if (delay == no_timeout) changed_.wait(lock, [this] { return ready_; });
        else changed_.wait_for(lock, std::chrono::milliseconds(delay), [this] { return ready_; });
        ready_ = false;
        return true;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool ready_{};
#endif
};

class PluginRuntime {
public:
    PluginRuntime(bool host, const PluginHost::SendFrame& send, const std::atomic_bool& connected,
        const std::atomic_bool& desktop_unlocked,
        Workspace& workspace, std::filesystem::path config_root, PluginWake& wake, bool local_overlay,
        PluginOverlays& overlays, bool diagnostics_only, bool user_session_only)
        : host(host), local_overlay(local_overlay), diagnostics_only(diagnostics_only), user_session_only(user_session_only),
          workspace(workspace), config_root(std::move(config_root)),
          wake(wake), overlays(overlays), send_(send), connected_(connected), desktop_unlocked_(desktop_unlocked) {}

    bool Connected() const noexcept { return connected_.load(); }
    bool DesktopUnlocked() const noexcept { return !host || desktop_unlocked_.load(); }

    void EnableFileClipboard() {
        if (file_clipboard || !clipboard || !clipboard->Available()) return;
        clipboard->WatchFiles();
#if defined(_WIN32)
        file_clipboard.emplace(wake.Native());
#else
        file_clipboard.emplace([&wake = wake] { wake.Signal(); });
#endif
    }

    bool Send(PluginPacket packet) noexcept {
        if (!Connected()) return false;
        const auto now = TickMilliseconds();
        if (now >= send_period_end_) {
            send_period_end_ = now + 100;
            send_bytes_left_ = 16 * 1024 * 1024;
            send_frames_left_ = 512;
        }
        if (!send_frames_left_ || packet.payload.size() > send_bytes_left_) return false;
        try {
            auto frame = EncodePluginPacket(packet);
            if (!frame || frame->size() > send_bytes_left_) return false;
            --send_frames_left_;
            send_bytes_left_ -= frame->size();
            return send_(*frame);
        } catch (...) { return false; }
    }

    const bool host;
    const bool local_overlay;
    const bool diagnostics_only;
    const bool user_session_only;
    Workspace& workspace;
    const std::filesystem::path config_root;
    PluginWake& wake;
    PluginOverlays& overlays;
    std::optional<ClipboardBridge> clipboard;
    std::optional<FileClipboard> file_clipboard;
    SessionFeature* file_clipboard_owner{};

private:
    const PluginHost::SendFrame& send_;
    const std::atomic_bool& connected_;
    const std::atomic_bool& desktop_unlocked_;
    Tick send_period_end_{};
    std::size_t send_bytes_left_{};
    unsigned send_frames_left_{};
};


using Json = nlohmann::json;
Json ParseJson(std::string_view data) {
    if (data.size()>512*1024) throw std::runtime_error("oversized message");
    return Json::parse(data, [](int depth, Json::parse_event_t, Json&) {
        if (depth>16) throw std::runtime_error("nested message");
        return true;
    });
}
#include "native_file.inc"
#include "session_features.inc"
} // namespace

bool RestrictedHostAccount() noexcept {
#if defined(_WIN32)
    winrt::handle token;
    alignas(TOKEN_USER) BYTE storage[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD size{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, token.put()) ||
        !GetTokenInformation(token.get(), TokenUser, storage, static_cast<DWORD>(sizeof(storage)), &size)) {
        return true;
    }
    return IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(storage)->User.Sid, WinLocalSystemSid) != FALSE;
#else
    return geteuid() == 0;
#endif
}

namespace {


void StartFeatures(PluginRuntime& runtime, std::vector<std::unique_ptr<SessionFeature>>& features,
                   bool restricted, bool clipboard_only, std::string_view only = {}) {
    if (runtime.diagnostics_only || (runtime.user_session_only && runtime.config_root.empty())) return;
    for (const std::string id : {"clipboard-sync","file-clipboard","keyboard-sync","shortcut-macros",
                                 "file-transfer","port-forward","connection-status"}) {
        if (!only.empty() && id != only) continue;
        if ((id == "connection-status") != runtime.local_overlay) continue;
        if ((restricted && IsUserSessionPlugin(id)) || (runtime.user_session_only && !IsUserSessionPlugin(id))) continue;
        if (runtime.host && (id == "shortcut-macros" || id == "connection-status")) continue;
        const bool clipboard = id == "clipboard-sync" || id == "file-clipboard";
        if (clipboard_only && !clipboard) continue;
        if (ReadPluginRegistration(runtime.config_root, id) != PluginRegistration::installed) continue;
        if (clipboard) {
            if (!runtime.clipboard) runtime.clipboard.emplace();
            if (id == "file-clipboard") runtime.EnableFileClipboard();
            if (runtime.DesktopUnlocked()) runtime.clipboard->Poll(TickMilliseconds());
        }
        if (id == "clipboard-sync") features.push_back(std::make_unique<TextClipboard>(id,runtime));
        else if (id == "file-clipboard") features.push_back(std::make_unique<FileSharing>(id,runtime));
        else if (id == "keyboard-sync") features.push_back(std::make_unique<KeyboardSync>(id,runtime));
        else if (id == "connection-status") features.push_back(std::make_unique<ConnectionOverlay>(id,runtime));
        else if (id == "shortcut-macros") features.push_back(std::make_unique<Shortcuts>(id,runtime));
        else if (id == "port-forward") features.push_back(std::make_unique<ForwardMenu>(id,runtime));
        else if (id == "file-transfer") features.push_back(std::make_unique<FileTransfer>(id,runtime));
    }
}

} // namespace

#if defined(_WIN32)
std::function<bool()> PortForwardPolicy(bool host, bool) {
    try {
        if (host && RestrictedHostAccount()) {
            return [] {
                DWORD disabled{}, size = sizeof(disabled);
                const auto status = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\P2PRemote", L"DisablePortForward",
                    RRF_RT_REG_DWORD, nullptr, &disabled, &size);
                return status == ERROR_FILE_NOT_FOUND || (status == ERROR_SUCCESS && !disabled);
            };
        }
        const auto root = DefaultPluginSettingsDirectory();
        return [root] { return !root.empty() && ReadPluginRegistration(root, "port-forward") == PluginRegistration::installed; };
    } catch (...) {
        return [] { return false; };
    }
}
#endif

struct PluginHost::Impl {
    struct PendingFrame {
        std::string bytes;
        std::uint64_t desktop_epoch{};
    };

    Impl(bool host, SendFrame send, Notify notify, std::filesystem::path config_root,
        bool local_overlay, std::shared_ptr<PluginOverlays> overlays, bool diagnostics_only, bool clipboard_only,
        bool user_session_only, Notify plugins_changed)
        : host(host), local_overlay(local_overlay), diagnostics_only(diagnostics_only), clipboard_only(clipboard_only),
          user_session_only(user_session_only), send(std::move(send)), plugins_changed(std::move(plugins_changed)),
          config_root(std::move(config_root)), overlays(overlays ? std::move(overlays) : std::make_shared<PluginOverlays>()),
          workspace(std::move(notify)) {
        worker = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

    void Stop() {
        connected = false;
        worker.request_stop();
        wake.Signal();
        if (worker.joinable()) worker.join();
    }

    void SendAgentQueries() {
        std::uint32_t cancel{}, request{};
        AgentTool tool{};
        {
            const std::lock_guard lock(workspace.mutex);
            cancel = std::exchange(workspace.cancel_agent_query, 0);
            if (auto& query = workspace.local_agent_query; query && !query->sent) {
                query->sent = true;
                request = query->id;
                tool = query->tool;
            }
        }
        if (cancel) {
            if (const auto frame = EncodePluginPacket({"ai-agent", "cancel_info", AgentHeader(cancel)})) send(*frame);
        }
        if (request) {
            const auto frame = EncodePluginPacket({"ai-agent",
                tool == AgentTool::screen_snapshot ? "request_screen" : "request_info", AgentHeader(request)});
            if (!frame || !send(*frame)) {
                const std::lock_guard lock(workspace.mutex);
                if (auto& query = workspace.local_agent_query; query && query->id == request) {
                    query->result.status = "unavailable";
                }
            }
        }
    }

    bool OnAgentSummary(const PluginPacket& packet) {
        if (host || packet.id != "ai-agent" || packet.payload.size() < agent_header_bytes) return false;
        const auto id = AgentHeaderId(packet.payload);
        if (!(id & local_agent_id_bit)) return false;
        const std::lock_guard lock(workspace.mutex);
        auto& query = workspace.local_agent_query;
        if (!query || query->id != id || !query->sent || !query->result.status.empty()) return true;
        const auto size = packet.payload.size() - agent_header_bytes;
        if (query->tool == AgentTool::system_info && packet.type == "snapshot" && size && size <= agent_summary_limit) {
            query->result = {"ok", std::string(packet.payload.substr(agent_header_bytes)), {}};
        } else if (query->tool == AgentTool::screen_snapshot &&
                (packet.type == "image_chunk" || packet.type == "image_last")) {
            auto& image = query->result.image;
            if (size <= agent_header_bytes || size > agent_header_bytes + agent_image_chunk ||
                    AgentHeaderId(packet.payload.substr(agent_header_bytes)) != query->chunk ||
                    image.size() + size - agent_header_bytes > agent_image_limit) {
                query->result.status = "invalid_snapshot";
                image.clear();
                return true;
            }
            ++query->chunk;
            image.append(packet.payload.substr(2 * agent_header_bytes));
            if (packet.type == "image_last") {
                if (ValidAgentImage(image)) query->result.status = "ok";
                else {
                    query->result.status = "invalid_snapshot";
                    image.clear();
                }
            }
        } else if (!size && (packet.type == "denied" || packet.type == "unavailable" ||
            packet.type == "revoked" || packet.type == "expired" || packet.type == "busy" || packet.type == "cancelled")) {
            query->result.status = packet.type;
        }
        return true;
    }

    void PublishLoadedPlugins(const std::vector<std::unique_ptr<SessionFeature>>& plugins) {
        std::vector<std::string> ids;
        for (const auto& plugin : plugins) ids.push_back(plugin->Id());
        std::ranges::sort(ids);
        {
            const std::lock_guard lock(mutex);
            loaded_ids = std::move(ids);
        }
        if (plugins_changed) plugins_changed();
    }

    static void ClearDesktopState(PluginRuntime& runtime) {
        if (runtime.clipboard) runtime.clipboard->CancelWrite();
        runtime.file_clipboard_owner = nullptr;
        runtime.file_clipboard.reset();
    }

    void Run(std::stop_token stop) noexcept {
        try {
            while (!stop.stop_requested() && !connected.load()) wake.WaitUntilConnected();
            if (stop.stop_requested()) return;
#if defined(_WIN32)
            const WinrtApartment apartment;
#endif
            PluginRuntime runtime(host, send, connected, desktop_unlocked, workspace, config_root.empty() ? DefaultPluginSettingsDirectory()
                : config_root, wake, local_overlay, *overlays, diagnostics_only, user_session_only);
            const bool restricted_host = host && RestrictedHostAccount();
            std::vector<std::unique_ptr<SessionFeature>> plugins;
            const bool watch_forward = !host && !diagnostics_only && !local_overlay && !clipboard_only;
            auto forward_state = watch_forward ? ReadPluginRegistration(runtime.config_root, "port-forward")
                                              : PluginRegistration::removed;
            std::array<PluginRegistration, user_session_plugins.size()> registrations{};
            if (user_session_only) {
                for (std::size_t i = 0; i < registrations.size(); ++i) {
                    registrations[i] = ReadPluginRegistration(runtime.config_root, user_session_plugins[i]);
                }
            }
            Tick next_registration_check{};
            StartFeatures(runtime, plugins, restricted_host, clipboard_only);
            PublishLoadedPlugins(plugins);
            if (local_overlay && plugins.empty()) return;
            bool desktop_active = runtime.DesktopUnlocked();
            if (runtime.clipboard && user_session_only) runtime.clipboard->SetMonitoring(desktop_active);
            for (const auto& plugin : plugins) {
                if (connected.load()) plugin->ConnectionChanged(desktop_active || !plugin->RequiresUnlocked());
            }
            while (!stop.stop_requested() && connected.load()) {
                if (desktop_lock_pending.exchange(false)) {
                    if (runtime.clipboard) runtime.clipboard->SetMonitoring(false);
                    for (const auto& plugin : plugins) {
                        if (plugin->RequiresUnlocked()) plugin->ConnectionChanged(false);
                    }
                    ClearDesktopState(runtime);
                    desktop_active = false;
                }
                if (runtime.DesktopUnlocked() && !desktop_active) {
                    desktop_active = true;
                    if (runtime.clipboard) runtime.clipboard->SetMonitoring(true);
                    if (std::ranges::any_of(plugins, [](const auto& plugin) { return plugin->Id() == "file-clipboard"; })) {
                        runtime.EnableFileClipboard();
                    }
                    for (const auto& plugin : plugins) {
                        if (plugin->RequiresUnlocked()) plugin->ConnectionChanged(true);
                    }
                }
#if defined(_WIN32)
                MSG message{};
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
#endif
                auto now = TickMilliseconds();
                if (user_session_only && now >= next_registration_check) {
                    next_registration_check = now + 250;
                    bool changed{};
                    for (std::size_t i = 0; i < registrations.size(); ++i) {
                        const auto id = user_session_plugins[i];
                        const auto state = ReadPluginRegistration(runtime.config_root, id);
                        if (state == registrations[i]) continue;
                        registrations[i] = state;
                        const auto it = std::ranges::find_if(plugins, [&](const auto& plugin) { return plugin->Id() == id; });
                        if (state == PluginRegistration::installed && it == plugins.end()) {
                            const auto before = plugins.size();
                            StartFeatures(runtime, plugins, restricted_host, clipboard_only, id);
                            changed |= plugins.size() != before;
                        } else if (state != PluginRegistration::installed && it != plugins.end()) {
                            (*it)->ConnectionChanged(false);
                            if (runtime.file_clipboard_owner == it->get()) {
                                runtime.file_clipboard_owner = nullptr;
                            }
                            if (id == "file-clipboard") runtime.file_clipboard.reset();
                            if (id == "clipboard-sync" && runtime.clipboard) runtime.clipboard->CancelWrite();
                            plugins.erase(it);
                            changed = true;
                        }
                    }
                    if (changed) {
                        PublishLoadedPlugins(plugins);
                        for (const auto& plugin : plugins) {
                            plugin->ConnectionChanged(runtime.DesktopUnlocked() || !plugin->RequiresUnlocked());
                        }
                    }
                }
                if (watch_forward && now >= next_registration_check) {
                    next_registration_check = now + 500;
                    const auto state = ReadPluginRegistration(runtime.config_root, "port-forward");
                    if (state != forward_state) {
                        forward_state = state;
                        auto it = std::ranges::find_if(plugins, [](const auto& plugin) {
                            return plugin->Id() == "port-forward";
                        });
                        if (state == PluginRegistration::installed && it == plugins.end()) {
                            const auto before = plugins.size();
                            StartFeatures(runtime, plugins, restricted_host,
                                clipboard_only, "port-forward");
                            if (plugins.size() > before) plugins.back()->ConnectionChanged(true);
                        } else if (state != PluginRegistration::installed && it != plugins.end()) {
                            (*it)->ConnectionChanged(false);
                            if (runtime.file_clipboard_owner == it->get()) runtime.file_clipboard_owner = nullptr;
                            plugins.erase(it);
                        }
                    }
                }
                if (desktop_active && runtime.DesktopUnlocked() && runtime.clipboard && connected.load() && runtime.clipboard->Poll(now)) {
                    for (const auto& plugin : plugins) {
                        if (!plugin->Active()) continue;
                        plugin->ClipboardChanged(runtime.clipboard->Text());
                        plugin->ClipboardFilesChanged(runtime.clipboard->Files(), runtime.clipboard->FileIssue());
                    }
                }
                if (desktop_active && runtime.DesktopUnlocked() && runtime.file_clipboard && connected.load()) {
                    if (const auto error = runtime.file_clipboard->TakeError(); !error.empty() && runtime.file_clipboard_owner) {
                        runtime.file_clipboard_owner->ClipboardError(error);
                    }
#if defined(_WIN32)
                    if (const auto published = runtime.file_clipboard->TakePublished(); published && runtime.file_clipboard_owner) {
                        runtime.file_clipboard_owner->ClipboardPublished(published);
                    }
#endif
                    if (auto request = runtime.file_clipboard->TakeRequest()) {
                        if (runtime.file_clipboard_owner) runtime.file_clipboard_owner->ClipboardRead(*request);
                        else runtime.file_clipboard->Reply(request->id, std::nullopt);
                    }
                }

                PendingFrame frame;
                {
                    const std::lock_guard lock(mutex);
                    if (!frames.empty()) {
                        frame = std::move(frames.front());
                        frames.pop_front();
                    }
                }
                if (!host && !local_overlay && connected.load()) SendAgentQueries();
                if (const auto packet = DecodePluginPacket(frame.bytes); packet && connected.load() && !OnAgentSummary(*packet)) {
                    const auto plugin = std::ranges::find_if(plugins, [&](const auto& entry) { return entry->Id() == packet->id; });
                    if (plugin != plugins.end() && (*plugin)->Active() &&
                        (!(*plugin)->RequiresUnlocked() || frame.desktop_epoch == desktop_epoch.load())) {
                        (*plugin)->Receive(*packet);
                    } else if (plugin == plugins.end() && host && !user_session_only && !diagnostics_only && send && packet->id == "file-transfer" &&
                               packet->type == "hello" && packet->payload == "1") {
                        const auto reply = EncodePluginPacket({packet->id, "unavailable",
                            restricted_host ? "restricted_host" : "plugin_not_loaded"});
                        if (reply) send(*reply);
                    }
                }

                unsigned click{};
                std::optional<PluginUiEvent> ui_event;
                bool lock_changed{};
                {
                    const std::lock_guard lock(workspace.mutex);
                    if (!workspace.clicks.empty()) {
                        click = workspace.clicks.front();
                        workspace.clicks.pop_front();
                    }
                    if (!workspace.ui_events.empty()) {
                        ui_event = std::move(workspace.ui_events.front());
                        workspace.ui_events.pop_front();
                    }
                    lock_changed = std::exchange(workspace.lock_state_dirty, false);
                }
                if (click && connected.load()) {
                    for (const auto& plugin : plugins) if (plugin->Active()) plugin->Click(click);
                }
                if (ui_event && connected.load()) {
                    for (const auto& plugin : plugins) {
                        if (plugin->Active() && plugin->HandleUiEvent(*ui_event)) break;
                    }
                }
                if (lock_changed && connected.load()) {
                    for (const auto& plugin : plugins) if (plugin->Active()) plugin->LockStateChanged();
                }

                for (const auto& plugin : plugins) {
                    if (plugin->Active()) plugin->RunTimer(now);
                }
                if (!frame.bytes.empty() || click || ui_event || lock_changed) continue;
                now = TickMilliseconds();
                WaitTime wait = desktop_active && runtime.clipboard ? runtime.clipboard->Wait(now) : no_timeout;
                for (const auto& plugin : plugins) if (plugin->Active()) wait = std::min(wait, plugin->Wait(now));
                if (watch_forward || user_session_only) wait = std::min(wait, static_cast<WaitTime>(
                    next_registration_check > now ? next_registration_check - now : 0));
                if (!wake.Wait(wait)) break;
            }
            connected = false;
            std::optional<AgentRequest> interrupted;
            {
                const std::lock_guard lock(workspace.mutex);
                interrupted = std::exchange(workspace.agent_request, std::nullopt);
            }
#if defined(_WIN32)
            if (interrupted) {
                RecordAgentAudit(runtime.config_root, interrupted->id, AgentAuditResult::disconnected,
                    TickMilliseconds() - interrupted->started, interrupted->tool);
            }
#endif
            ClearDesktopState(runtime);
            for (const auto& plugin : plugins) plugin->ConnectionChanged(false);
        } catch (...) {
            Log("host", "error", "Plugin worker stopped");
        }
        connected = false;
        const std::lock_guard lock(mutex);
        frames.clear();
        loaded_ids.clear();
    }

    const bool host;
    const bool local_overlay;
    const bool diagnostics_only;
    const bool clipboard_only;
    const bool user_session_only;
    const SendFrame send;
    const Notify plugins_changed;
    const std::filesystem::path config_root;
    std::shared_ptr<PluginOverlays> overlays;
    Workspace workspace;
    PluginWake wake;
    std::atomic_bool connected{};
    std::atomic_bool desktop_unlocked{true};
    std::atomic_bool desktop_lock_pending{};
    std::atomic_uint64_t desktop_epoch{};
    std::mutex mutex;
    std::deque<PendingFrame> frames;
    std::vector<std::string> loaded_ids;
    std::jthread worker;
};

PluginHost::PluginHost(bool host, SendFrame send, Notify notify,
    std::filesystem::path config_root, bool local_overlay, std::shared_ptr<PluginOverlays> overlays, bool diagnostics_only,
    bool clipboard_only, bool user_session_only, Notify plugins_changed)
    : impl_(std::make_unique<Impl>(host, std::move(send), std::move(notify),
        std::move(config_root), local_overlay, std::move(overlays), diagnostics_only, clipboard_only, user_session_only,
        std::move(plugins_changed))) {}
PluginHost::~PluginHost() { Stop(); }

void PluginHost::SetConnected(bool connected) noexcept {
    impl_->connected = connected;
    impl_->wake.Signal();
}

void PluginHost::SetDesktopUnlocked(bool unlocked) noexcept {
    if (!impl_->host) return;
    const std::lock_guard lock(impl_->mutex);
    if (impl_->desktop_unlocked.exchange(unlocked) == unlocked) return;
    ++impl_->desktop_epoch;
    if (!unlocked) {
        impl_->desktop_lock_pending = true;
        std::erase_if(impl_->frames, [](const auto& frame) {
            const auto packet = DecodePluginPacket(frame.bytes);
            return packet && UserSessionPluginNeedsUnlock(packet->id);
        });
    }
    impl_->wake.Signal();
}

std::vector<std::string> PluginHost::LoadedPluginIds() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->loaded_ids;
}

void PluginHost::Receive(std::string_view frame) noexcept {
    const auto packet = DecodePluginPacket(frame);
    if (!impl_->connected.load() || !packet) return;
    try {
        const std::lock_guard lock(impl_->mutex);
        if (impl_->host && !impl_->desktop_unlocked.load() && UserSessionPluginNeedsUnlock(packet->id)) return;
        if (!impl_->connected.load() || impl_->frames.size() >= max_pending_frames) return;
        impl_->frames.push_back({std::string(frame), impl_->desktop_epoch.load()});
        impl_->wake.Signal();
    } catch (...) {}
}

void PluginHost::UpdateMetrics(PluginMetrics metrics) {
    const std::lock_guard lock(impl_->workspace.mutex);
    impl_->workspace.metrics = std::move(metrics);
}

void PluginHost::UpdateLockState(bool caps, bool num) {
    bool notify{};
    {
        const std::lock_guard lock(impl_->workspace.mutex);
        const std::pair<bool, bool> next{caps, num};
        if (impl_->workspace.lock_state != next) {
            notify = impl_->workspace.lock_state.has_value();
            impl_->workspace.lock_state = next;
            if (notify) impl_->workspace.lock_state_dirty = true;
        }
    }
    if (notify) impl_->wake.Signal();
}

bool PluginHost::CapturesLockKeys() const noexcept {
    return impl_->connected.load() && impl_->workspace.lock_key_consumers.load() != 0;
}

bool PluginHost::HasMenu() const {
    const std::lock_guard lock(impl_->workspace.mutex);
    return impl_->connected.load() && !impl_->workspace.menu.empty();
}

std::vector<PluginMenuItem> PluginHost::Menu() const {
    const std::lock_guard lock(impl_->workspace.mutex);
    if (!impl_->connected.load()) return {};
    return impl_->workspace.menu;
}

void PluginHost::Invoke(unsigned id) {
    {
        auto& workspace = impl_->workspace;
        const std::lock_guard lock(workspace.mutex);
        if (!impl_->connected.load() || workspace.clicks.size() >= 16 ||
            std::ranges::find(workspace.menu, id, &PluginMenuItem::id) == workspace.menu.end()) return;
        workspace.clicks.push_back(id);
    }
    impl_->wake.Signal();
}

std::uint32_t PluginHost::PendingAgentApproval(AgentTool* tool) const {
    const auto& workspace = impl_->workspace;
    const std::lock_guard lock(workspace.mutex);
    const auto& request = workspace.agent_request;
    if (!impl_->host || !impl_->connected.load() || !request || request->decision != AgentRequest::Decision::waiting ||
        TickMilliseconds() - request->started >= agent_approval_timeout_ms) return 0;
    if (tool) *tool = request->tool;
    return request->id;
}

void PluginHost::DecideAgentApproval(std::uint32_t id, bool approved, std::string_view image) {
    auto& workspace = impl_->workspace;
    const std::lock_guard lock(workspace.mutex);
    auto& request = workspace.agent_request;
    if (impl_->host && impl_->connected.load() && request && request->id == id &&
        request->decision == AgentRequest::Decision::waiting &&
        TickMilliseconds() - request->started < agent_approval_timeout_ms) {
        if (approved && request->tool == AgentTool::screen_snapshot && ValidAgentImage(image)) {
            request->image = image;
        }
        request->decision = approved ? AgentRequest::Decision::approved : AgentRequest::Decision::denied;
    }
}

void PluginHost::RevokeAgentApproval(bool pause) {
    auto& workspace = impl_->workspace;
    const std::lock_guard lock(workspace.mutex);
    workspace.agent_paused = pause;
    if (workspace.agent_request) workspace.agent_request->decision = AgentRequest::Decision::revoked;
}

std::uint32_t PluginHost::RequestAgentSummary(AgentTool tool) {
    if (impl_->host || impl_->local_overlay || !impl_->send ||
        (tool == AgentTool::screen_snapshot && !impl_->diagnostics_only)) return 0;
    auto& workspace = impl_->workspace;
    std::uint32_t id{};
    {
        const std::lock_guard lock(workspace.mutex);
        if (!impl_->connected.load() || workspace.local_agent_query) return 0;
        static std::atomic_uint32_t next_id{1};
        id = next_id.fetch_add(1, std::memory_order_relaxed) | local_agent_id_bit;
        workspace.local_agent_query = LocalAgentQuery{id, false, tool, 0, {}};
    }
    impl_->wake.Signal();
    return id;
}

std::optional<AgentSummary> PluginHost::TakeAgentSummary(std::uint32_t id) {
    auto& workspace = impl_->workspace;
    const std::lock_guard lock(workspace.mutex);
    auto& query = workspace.local_agent_query;
    if (!impl_->connected.load() || !query || query->id != id) return AgentSummary{"disconnected", {}, {}};
    if (query->result.status.empty()) return std::nullopt;
    auto result = std::move(query->result);
    query.reset();
    return result;
}

void PluginHost::CancelAgentSummary(std::uint32_t id) {
    auto& workspace = impl_->workspace;
    {
        const std::lock_guard lock(workspace.mutex);
        auto& query = workspace.local_agent_query;
        if (!query || query->id != id) return;
        if (query->sent && query->result.status.empty()) workspace.cancel_agent_query = id;
        query.reset();
    }
    impl_->wake.Signal();
}

std::vector<PluginAction> PluginHost::TakeActions() {
    const std::lock_guard lock(impl_->workspace.mutex);
    auto actions = std::exchange(impl_->workspace.actions, {});
    auto diagnostics = std::exchange(impl_->workspace.diagnostics, {});
    if (!impl_->connected.load()) return {};
    for (auto& diagnostic : diagnostics) actions.push_back(std::move(diagnostic));
    return actions;
}

std::vector<PluginUiCommand> PluginHost::TakeUiCommands() {
    const std::lock_guard lock(impl_->workspace.mutex);
    std::vector<PluginUiCommand> result;
    result.reserve(impl_->workspace.ui_commands.size());
    while (!impl_->workspace.ui_commands.empty()) {
        result.push_back(std::move(impl_->workspace.ui_commands.front()));
        impl_->workspace.ui_commands.pop_front();
    }
    return result;
}

void PluginHost::SendUiEvent(PluginUiEvent event) {
    if (!event.dialog_id || event.event.empty()) return;
    {
        auto& workspace = impl_->workspace;
        const std::lock_guard lock(workspace.mutex);
        if (!impl_->connected.load()) return;
        if (workspace.ui_events.size() >= 64) {
            if (event.event != "close" || !event.control.empty()) return;
            const auto replaceable = std::ranges::find_if(workspace.ui_events, [](const auto& queued) {
                return queued.event != "close" || !queued.control.empty();
            });
            if (replaceable == workspace.ui_events.end()) return;
            workspace.ui_events.erase(replaceable);
        }
        workspace.ui_events.push_back(std::move(event));
    }
    impl_->wake.Signal();
}

void PluginHost::Stop() { impl_->Stop(); }

} // namespace p2premote
