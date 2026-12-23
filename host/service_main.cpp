#include "desktop_client.h"
#include "service_protocol.h"
#include "service_storage.h"
#include "plugin_host.h"
#include "service_worker_api.h"
#include "user_plugin_bridge.h"
#include "win_user_plugin_pipe.h"

#include <p2premote/core_api.h>
#include <p2premote/machine_auth.h>
#include <p2premote/session_policy.h>
#include <p2premote/lan_device.h>

#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shellapi.h>
#include <userenv.h>
#include <wtsapi32.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace p2premote;
using namespace p2premote::service;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;

struct ClearPlaintext {
    std::string& value;
    ~ClearPlaintext() { SecureZeroMemory(value.data(), value.size()); }
};

std::string GenerateConnectionCode() {
    unsigned char bytes[8]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    constexpr std::string_view hex = "0123456789abcdef";
    std::string code(sizeof(bytes) * 2, '\0');
    for (std::size_t i = 0; i < sizeof(bytes); ++i) {
        code[i * 2] = hex[bytes[i] >> 4];
        code[i * 2 + 1] = hex[bytes[i] & 0x0f];
    }
    SecureZeroMemory(bytes, sizeof(bytes));
    return code;
}

winrt::handle LockServiceDirectory(const std::filesystem::path& root);

std::optional<HostConnectionCode> RenewHostConnectionCode(const std::filesystem::path& directory) {
    const auto lock = LockServiceDirectory(directory.parent_path());
    if (!lock) return std::nullopt;
    const auto path = directory / L"host.dat";
    auto raw = ReadEncryptedConfig(path);
    if (!raw) return std::nullopt;
    const ClearPlaintext clear_raw{*raw};
    try {
        auto config = JsonObject::Parse(winrt::to_hstring(*raw));
        const auto expiry = config.GetNamedNumber(L"connection_code_expires_at", 0);
        if (expiry < 0 || expiry > 4'102'444'800.0 || !LanCodeExpired(static_cast<std::int64_t>(expiry))) return std::nullopt;
        HostConnectionCode next{GenerateConnectionCode(), NewConnectionCodeExpiry()};
        if (next.code.empty()) return std::nullopt;
        config.SetNamedValue(L"connection_code", JsonValue::CreateStringValue(winrt::to_hstring(next.code)));
        config.SetNamedValue(L"connection_code_expires_at", JsonValue::CreateNumberValue(static_cast<double>(next.expires_at)));
        auto updated = winrt::to_string(config.Stringify());
        const ClearPlaintext clear_updated{updated};
        const auto suffix = UniqueSuffix();
        if (suffix.empty()) return std::nullopt;
        const auto temporary = directory / (L"host-" + suffix + L".tmp");
        if (!WriteEncryptedConfig(temporary, updated, false)) return std::nullopt;
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(temporary.c_str());
            return std::nullopt;
        }
        return next;
    } catch (...) {
        return std::nullopt;
    }
}

struct HostConfig {
    std::wstring server;
    std::wstring user;
    std::wstring password;
    std::wstring installation_id;
    std::wstring device_id;
    bool relay_only{};
    std::wstring machine_server;
    std::string machine_code;
    std::int64_t machine_code_expires_at{};
    bool machine_relay_only{};

    bool lan_enabled{};
    std::string lan_access_code;
    std::int64_t lan_code_expires_at{};
    std::uint16_t lan_port{P2P_LAN_DEFAULT_PORT};
    std::wstring client_path, client_hash;

    int monitor_index{};

    bool HasCloud() const noexcept {
        return !server.empty() && !user.empty() && !password.empty()
            && !installation_id.empty() && !device_id.empty();
    }

    bool HasLan() const noexcept {
        return lan_enabled && ValidLanAccessCode(lan_access_code);
    }

    bool HasMachine() const noexcept {
        return !machine_server.empty() && !machine_code.empty();
    }

    ~HostConfig() {
        if (!machine_code.empty()) SecureZeroMemory(machine_code.data(), machine_code.size());
        if (!lan_access_code.empty()) SecureZeroMemory(lan_access_code.data(), lan_access_code.size());
        if (!password.empty()) {
            SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
        }
    }
};

std::wstring ExecutablePath() {
    std::wstring path(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!len || len >= path.size()) return {};
    path.resize(len);
    return path;
}

bool IsManagedRuntime(const std::filesystem::path& directory, bool user_agent = false) {
    const auto root = ServiceDirectory();
    return !root.empty() && directory.parent_path() == root
        && directory.filename().wstring().starts_with(L"runtime-")
        && (user_agent ? IsProtectedDirectory(directory, true) :
            IsProtectedDirectory(root) && (IsProtectedDirectory(directory, true) || IsProtectedDirectory(directory)));
}

int RunUserPluginAgent(const std::filesystem::path& directory, const std::wstring& pipe_name) {
    if (RestrictedHostAccount() || !std::wstring_view(pipe_name).starts_with(win_bridge_pipe_prefix) ||
        pipe_name.size() != win_bridge_pipe_prefix.size() + 64 ||
        pipe_name.find_first_not_of(L"0123456789abcdef", win_bridge_pipe_prefix.size()) != std::wstring::npos) return 1;
    winrt::handle token;
    DWORD session{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session ||
        session != WTSGetActiveConsoleSessionId() ||
        !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, token.put()) ||
        !WinBridgeIsUnelevatedToken(token.get())) return 1;
    token.close();
    const auto opened = CreateFileW(pipe_name.c_str(), win_bridge_client_access, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (opened == INVALID_HANDLE_VALUE) return 1;
    const winrt::handle handle{opened};
    if (!SystemOwnedObject(handle.get())) return 1;

    WinUserPluginPipe pipe(handle.get());
    UserBridgeQueue outgoing;
    std::atomic_bool failed{}, unlocked{};
    // PluginHost's worker already pumps Win32 messages for native clipboard and OLE.
    PluginHost plugins(true, [&](std::string_view frame) {
        const auto packet = DecodePluginPacket(frame);
        if (!packet || (!unlocked.load() && UserSessionPluginNeedsUnlock(packet->id))) return false;
        return outgoing.Push(EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, frame));
    }, directory / L"plugins", {}, {}, false, {}, false, false, true, [&] {
        if (!outgoing.Push(EncodeUserBridgeReady(plugins.LoadedPluginIds()))) failed = true;
    });
    bool started{};
    std::optional<std::string> pending;
    while (pipe.Good() && !failed.load()) {
        for (unsigned i = 0; i < 32; ++i) {
            const auto bytes = pipe.Read();
            if (!bytes) break;
            const auto frame = DecodeUserBridgeFrame(*bytes);
            if (!frame || frame->tag == UserBridgeTag::agent_ready ||
                (!started && frame->tag != UserBridgeTag::lock_state)) {
                failed = true;
                break;
            }
            if (frame->tag == UserBridgeTag::lock_state) {
                const bool desktop_unlocked = frame->body.front() != 0;
                unlocked = desktop_unlocked;
                if (!desktop_unlocked) {
                    outgoing.DropDesktopFrames();
                    if (pending && UserBridgeFrameNeedsUnlock(*pending)) pending.reset();
                }
                plugins.SetDesktopUnlocked(desktop_unlocked);
                if (!started) {
                    started = true;
                    plugins.SetConnected(true);
                }
            } else {
                plugins.Receive(frame->body);
            }
        }
        while (!failed.load() && pipe.Writable()) {
            if (!pending) pending = outgoing.Pop();
            if (!pending) break;
            if ((unlocked.load() || !UserBridgeFrameNeedsUnlock(*pending)) && !pipe.Write(*pending)) break;
            pending.reset();
        }
        Sleep(5);
    }
    plugins.Stop();
    return failed.load() ? 1 : 0;
}

std::optional<HostConfig> ParseHostConfig(const std::string& json_utf8) {
    try {
        const auto obj = JsonObject::Parse(winrt::to_hstring(json_utf8));
        HostConfig cfg;
        cfg.server = obj.GetNamedString(L"server", L"").c_str();
        cfg.user = obj.GetNamedString(L"user", L"").c_str();
        cfg.password = obj.GetNamedString(L"password", L"").c_str();
        cfg.installation_id = obj.GetNamedString(L"installation_id", L"").c_str();
        cfg.device_id = obj.GetNamedString(L"device_id", L"").c_str();
        cfg.monitor_index = static_cast<int>(obj.GetNamedNumber(L"monitor_index", 0));
        cfg.relay_only = obj.GetNamedBoolean(L"relay_only", false);
        cfg.machine_server = obj.GetNamedString(L"machine_server", L"").c_str();
        const auto unified = winrt::to_string(obj.GetNamedString(L"connection_code", L""));
        if (!unified.empty() && !p2premote::ValidMachineCode(unified)) return std::nullopt;
        cfg.machine_code = cfg.machine_server.empty() ? std::string{} :
            unified.empty() ? winrt::to_string(obj.GetNamedString(L"machine_code", L"")) : unified;
        const auto expiry = unified.empty() ? obj.GetNamedNumber(L"machine_code_expires_at", 0)
            : obj.GetNamedNumber(L"connection_code_expires_at", 0);
        if (expiry < 0 || expiry > 4'102'444'800.0) return std::nullopt;
        cfg.machine_code_expires_at = static_cast<std::int64_t>(expiry);
        cfg.machine_relay_only = obj.GetNamedBoolean(L"machine_relay_only", false);
        if ((!cfg.machine_server.empty() || !cfg.machine_code.empty()) &&
            (!cfg.HasMachine() || !p2premote::ValidMachineCode(cfg.machine_code))) return std::nullopt;
        cfg.lan_enabled = obj.GetNamedBoolean(L"lan_enabled", false);
        cfg.lan_access_code = unified.empty() ? winrt::to_string(obj.GetNamedString(L"lan_access_code", L"")) : unified;
        cfg.lan_code_expires_at = unified.empty() ? 0 : cfg.machine_code_expires_at;
        const double raw_port = obj.GetNamedNumber(L"lan_port", static_cast<double>(P2P_LAN_DEFAULT_PORT));
        cfg.lan_port = (raw_port >= 1.0 && raw_port <= 65535.0)
            ? static_cast<std::uint16_t>(raw_port) : static_cast<std::uint16_t>(P2P_LAN_DEFAULT_PORT);
        cfg.client_path = obj.GetNamedString(L"client_path", L"");
        cfg.client_hash = obj.GetNamedString(L"client_hash", L"");
        return cfg;
    } catch (...) {
        return std::nullopt;
    }
}

// ============================================================================
// Session 0 host configuration, status and stream loops
// ============================================================================

struct WorkerSharedStatus {
    std::mutex mutex;
    bool cloud_enabled{};
    bool machine_enabled{};
    int state{P2P_IDLE};
    bool desktop_control{};
    bool lan_enabled{};
    std::uint16_t lan_port{P2P_LAN_DEFAULT_PORT};
    int lan_state{P2P_IDLE};
    std::uint16_t lan_browser_port{};
    std::string lan_access_code, lan_browser_authority, lan_device_id;
    std::string tailscale_authority;
    std::int64_t lan_code_expires_at{};
    DWORD lan_client_pid{};
    bool lan_desktop_control{};
    int monitor_index{};
    std::wstring user;
    std::wstring device_id;
    std::wstring client_path, client_hash;
    DWORD foreground_pid{};
    std::wstring foreground_lease;
    std::wstring status{L"服务已启动，正在初始化…"};
    std::wstring lan_status;
};

size_t ReadHostConnectionCode(void* context, char* code, size_t capacity, int64_t* expires_at) {
    auto& shared = *static_cast<WorkerSharedStatus*>(context);
    const std::lock_guard lock(shared.mutex);
    const auto size = shared.lan_access_code.size();
    if (size > capacity || size == 0) return 0;
    std::memcpy(code, shared.lan_access_code.data(), size);
    *expires_at = shared.lan_code_expires_at;
    return size;
}

std::string FormatStatusJson(WorkerSharedStatus& shared, DWORD client_pid) {
    const std::lock_guard lock(shared.mutex);
    JsonObject obj;
    obj.SetNamedValue(L"client_path", JsonValue::CreateStringValue(shared.client_path));
    obj.SetNamedValue(L"client_hash", JsonValue::CreateStringValue(shared.client_hash));
    if (shared.foreground_pid == client_pid && client_pid) {
        obj.SetNamedValue(L"foreground_lease", JsonValue::CreateStringValue(shared.foreground_lease));
    }
    obj.SetNamedValue(L"running", JsonValue::CreateBooleanValue(true));
    obj.SetNamedValue(L"cloud_enabled", JsonValue::CreateBooleanValue(shared.cloud_enabled));
    obj.SetNamedValue(L"machine_enabled", JsonValue::CreateBooleanValue(shared.machine_enabled));
    obj.SetNamedValue(L"state", JsonValue::CreateNumberValue(shared.state));
    obj.SetNamedValue(L"desktop_control", JsonValue::CreateBooleanValue(shared.desktop_control));
    obj.SetNamedValue(L"lan_enabled", JsonValue::CreateBooleanValue(shared.lan_enabled));
    obj.SetNamedValue(L"lan_port", JsonValue::CreateNumberValue(shared.lan_port));
    obj.SetNamedValue(L"lan_browser_enabled", JsonValue::CreateBooleanValue(shared.lan_enabled));
    obj.SetNamedValue(L"lan_browser_port", JsonValue::CreateNumberValue(shared.lan_browser_port));
    obj.SetNamedValue(L"tailscale_authority", JsonValue::CreateStringValue(winrt::to_hstring(shared.tailscale_authority)));
    obj.SetNamedValue(L"lan_browser_authority", JsonValue::CreateStringValue(winrt::to_hstring(shared.lan_browser_authority)));
    obj.SetNamedValue(L"lan_device_id", JsonValue::CreateStringValue(winrt::to_hstring(shared.lan_device_id)));
    if (shared.lan_client_pid == client_pid && client_pid) {
        obj.SetNamedValue(L"connection_code_expires_at", JsonValue::CreateNumberValue(static_cast<double>(shared.lan_code_expires_at)));
        obj.SetNamedValue(L"lan_access_code", JsonValue::CreateStringValue(winrt::to_hstring(shared.lan_access_code)));
    }
    obj.SetNamedValue(L"lan_state", JsonValue::CreateNumberValue(shared.lan_state));
    obj.SetNamedValue(L"lan_desktop_control", JsonValue::CreateBooleanValue(shared.lan_desktop_control));
    obj.SetNamedValue(L"monitor_index", JsonValue::CreateNumberValue(shared.monitor_index));
    obj.SetNamedValue(L"user", JsonValue::CreateStringValue(shared.user));
    obj.SetNamedValue(L"device_id", JsonValue::CreateStringValue(shared.machine_enabled ? L"" : shared.device_id));
    obj.SetNamedValue(L"machine_number", JsonValue::CreateStringValue(shared.machine_enabled ? shared.device_id : L""));
    const auto& summary = (!shared.cloud_enabled && !shared.machine_enabled && shared.lan_enabled && !shared.lan_status.empty())
        ? shared.lan_status : shared.status;
    obj.SetNamedValue(L"status", JsonValue::CreateStringValue(summary));
    obj.SetNamedValue(L"lan_status", JsonValue::CreateStringValue(shared.lan_status));
    return winrt::to_string(obj.Stringify());
}

void SetWorkerStatus(WorkerSharedStatus& shared, int state, const std::wstring& status,
    bool desktop_control = false, std::optional<std::wstring> device_id = std::nullopt,
    std::optional<std::wstring> user = std::nullopt, std::optional<int> monitor_index = std::nullopt) {
    const std::lock_guard lock(shared.mutex);
    shared.state = state;
    shared.desktop_control = desktop_control;
    shared.status = status;
    if (device_id) shared.device_id = *device_id;
    if (user) shared.user = *user;
    if (monitor_index) shared.monitor_index = *monitor_index;
}

void SetLanWorkerStatus(WorkerSharedStatus& shared, int state, const std::wstring& status,
    bool desktop_control = false, std::optional<std::uint16_t> port = std::nullopt,
    std::optional<int> monitor_index = std::nullopt, std::uint16_t browser_port = 0, std::string_view authority = {}) {
    const std::lock_guard lock(shared.mutex);
    shared.lan_state = state;
    shared.lan_desktop_control = desktop_control;
    shared.lan_status = status;
    shared.lan_browser_port = browser_port;
    shared.lan_browser_authority = authority;
    if (port) shared.lan_port = *port;
    if (monitor_index) shared.monitor_index = *monitor_index;
}

struct DesktopProcess {
    winrt::handle process, job;

    bool Alive() const noexcept {
        return process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT;
    }

    void Stop() noexcept {
        if (process) WaitForSingleObject(process.get(), 250);
        job.close();
        process.close();
    }
};

bool LaunchDesktopProcess(DWORD session, std::wstring_view arguments, DesktopProcess& child) {
    HANDLE raw{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &raw)) return false;
    const winrt::handle token(raw);
    if (!DuplicateTokenEx(token.get(), MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary, &raw)) return false;
    const winrt::handle interactive(raw);
    if (!SetTokenInformation(interactive.get(), TokenSessionId, &session, sizeof(session))) return false;

    DWORD ui_access = 1;
    SetTokenInformation(interactive.get(), TokenUIAccess, &ui_access, sizeof(ui_access));
    LPVOID raw_environment{};
    CreateEnvironmentBlock(&raw_environment, interactive.get(), FALSE);
    const std::unique_ptr<void, decltype(&DestroyEnvironmentBlock)> environment(raw_environment, DestroyEnvironmentBlock);

    const auto exe = ExecutablePath();
    std::wstring command = L"\"" + exe + L"\" ";
    command.append(arguments);
    const auto workdir = std::filesystem::path(exe).parent_path();
    wchar_t desktop[] = L"winsta0\\default";
    STARTUPINFOW start{};
    start.cb = sizeof(start);
    start.lpDesktop = desktop;
    PROCESS_INFORMATION result{};
    if (!CreateProcessAsUserW(interactive.get(), exe.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, environment.get(),
            workdir.c_str(), &start, &result)) return false;
    const winrt::handle thread(result.hThread);
    winrt::handle process(result.hProcess);
    winrt::handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == DWORD(-1)) {
        TerminateProcess(process.get(), ERROR_PROCESS_ABORTED);
        return false;
    }
    child.process = std::move(process);
    child.job = std::move(job);
    return true;
}

constexpr DWORD no_console = 0xffffffff;
constexpr std::wstring_view watch_prefix = L"Global\\P2PRemoteConsoleClient-";
std::atomic_uint64_t console_revision{};

struct ClientPresence {
    DWORD pid{};
    bool diagnostics{};
};

class ConsoleClientWatch {
public:
    ~ConsoleClientWatch() { Stop(); }

    ClientPresence Refresh() {
        const DWORD console = WTSGetActiveConsoleSessionId();
        const auto now = GetTickCount64();
        if (console != session_) {
            Stop();
            session_ = console;
            retry_at_ = 0;
        }
        if (console == no_console) return {};
        if (!child_.Alive()) {
            Stop();
            if (now < retry_at_) return {};
            retry_at_ = now + 500;
            if (!Start()) return {};
        }

        const auto value = static_cast<ULONGLONG>(InterlockedCompareExchange64(presence_, 0, 0));
        const auto pid = static_cast<DWORD>(value);
        DWORD client_session{};
        if (!pid || !ProcessIdToSessionId(pid, &client_session) || client_session != console ||
            console != WTSGetActiveConsoleSessionId()) return {};
        return {pid, (value >> 32) != 0};
    }

private:
    bool Start() {
        const auto suffix = UniqueSuffix();
        if (suffix.empty()) return false;
        const std::wstring name = std::wstring(watch_prefix) + suffix;
        PSECURITY_DESCRIPTOR descriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:P(A;;GA;;;SY)",
                SDDL_REVISION_1, &descriptor, nullptr)) return false;
        const LocalAllocation release(descriptor, LocalFree);
        SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
        winrt::handle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0,
            sizeof(LONG64), name.c_str())};
        if (!mapping || GetLastError() == ERROR_ALREADY_EXISTS) return false;
        winrt::handle stop{CreateEventW(&security, TRUE, FALSE, (name + L"-stop").c_str())};
        if (!stop || GetLastError() == ERROR_ALREADY_EXISTS) return false;
        auto* presence = static_cast<volatile LONG64*>(MapViewOfFile(mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(LONG64)));
        if (!presence) return false;
        if (!LaunchDesktopProcess(session_, L"--console-client-watch --stop-event " + name, child_)) {
            UnmapViewOfFile(const_cast<LONG64*>(presence));
            return false;
        }
        presence_ = presence;
        mapping_ = std::move(mapping);
        stop_ = std::move(stop);
        return true;
    }

    void Stop() noexcept {
        if (stop_) SetEvent(stop_.get());
        child_.Stop();
        if (presence_) UnmapViewOfFile(const_cast<LONG64*>(std::exchange(presence_, nullptr)));
        stop_.close();
        mapping_.close();
    }

    DesktopProcess child_;
    winrt::handle mapping_, stop_;
    volatile LONG64* presence_{};
    DWORD session_{no_console};
    ULONGLONG retry_at_{};
};

int WatchConsoleClient(const std::filesystem::path& directory, const std::wstring& name) {
    if (!std::wstring_view(name).starts_with(watch_prefix) || name.size() != watch_prefix.size() + 38 ||
        name.find_first_not_of(L"0123456789abcdefABCDEF-{}", watch_prefix.size()) != std::wstring::npos) return 1;
    DWORD session{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session || session != WTSGetActiveConsoleSessionId())
        return 1;
    const winrt::handle stop{OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, (name + L"-stop").c_str())};
    const winrt::handle mapping{OpenFileMappingW(FILE_MAP_WRITE | READ_CONTROL, FALSE, name.c_str())};
    if (!stop || !mapping || !SystemOwnedObject(stop.get()) || !SystemOwnedObject(mapping.get())) return 1;
    const std::unique_ptr<void, decltype(&UnmapViewOfFile)> view(
        MapViewOfFile(mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(LONG64)), UnmapViewOfFile);
    if (!view) return 1;

    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    auto raw = ReadEncryptedConfig(directory / L"host.dat");
    if (!raw) return 1;
    const auto config = ParseHostConfig(*raw);
    SecureZeroMemory(raw->data(), raw->size());
    if (!config || config->client_path.empty() || config->client_hash.empty()) return 1;

    auto* presence = static_cast<volatile LONG64*>(view.get());
    DesktopClient client;
    do {
        if (session != WTSGetActiveConsoleSessionId()) break;
        if (!client.alive()) client = FindDesktopClient(config->client_path, config->client_hash);
        const auto value = client.alive()
            ? (static_cast<ULONGLONG>(client.requestsDiagnostics()) << 32) | client.pid : 0;
        InterlockedExchange64(presence, static_cast<LONG64>(value));
    } while (WaitForSingleObject(stop.get(), 100) == WAIT_TIMEOUT);
    InterlockedExchange64(presence, 0);
    return 0;
}

struct WorkerExit {
    HANDLE stop;

    bool Pending(DWORD timeout = 0) const noexcept {
        return WaitForSingleObject(stop, timeout) != WAIT_TIMEOUT;
    }
};

template <typename OnStatus>
void PumpHostStream(p2p_stream* stream, WorkerExit exit, int monitor_index, OnStatus&& on_status,
    const std::function<void()>& on_tick = {}) {
    int last_state = -1;
    bool last_desktop{};
    std::wstring last_status;
    std::string last_machine_number;
    ULONGLONG next_tick = GetTickCount64() + 500;
    DesktopProcess desktop;
    DWORD desktop_session{no_console};
    std::uint64_t attached_revision{};
    ULONGLONG retry_at{};

    const auto detach = [&] {
        p2p_service_detach_console_capture(stream);
        desktop.Stop();
    };
    const auto refresh_console = [&]() {
        const auto console = WTSGetActiveConsoleSessionId();
        const auto revision = console_revision.load();
        const auto now = GetTickCount64();
        if (desktop_session != console || attached_revision != revision) {
            detach();
            desktop_session = console;
            attached_revision = revision;
            retry_at = 0;
            return false;
        }
        if (desktop.process && (last_state != P2P_STREAMING || !desktop.Alive())) {
            detach();
            return false;
        }
        if (!desktop.process && console != no_console && last_state == P2P_STREAMING && now >= retry_at) {
            retry_at = now + 500;
            const wchar_t* channel{};
            if (p2p_service_attach_console_capture(stream, &channel) == P2P_OK &&
                !LaunchDesktopProcess(console, L"--desktop-worker --desktop-frames " + std::wstring(channel) +
                    L" --monitor-index " + std::to_wstring(std::max(0, monitor_index)), desktop)) detach();
        }
        return desktop.Alive();
    };

    const auto publish = [&] {
        p2p_stream_snapshot_v2 snap{};
        if (p2p_stream_snapshot_v2_read(stream, &snap) != P2P_OK) return false;
        const bool desktop_control = snap.desktop_control != 0 && desktop.Alive();
        const std::wstring status = snap.status ? std::wstring(winrt::to_hstring(snap.status)) : L"";
        const auto* number = p2p_service_machine_number(stream);
        const std::string_view machine_number = number ? number : "";
        if (snap.state != last_state || desktop_control != last_desktop || status != last_status ||
            machine_number != last_machine_number) {
            last_state = snap.state;
            last_desktop = desktop_control;
            last_status = status;
            last_machine_number = machine_number;
            on_status(snap.state, status, desktop_control);
        }
        return snap.state != P2P_STOPPED;
    };

    while (!exit.Pending() && publish()) {
        refresh_console();
        HANDLE waits[3]{exit.stop};
        uint32_t kinds[3]{};
        DWORD count = 1;
        if (const auto event = p2p_stream_wait_handle(stream, P2P_WAIT_SESSION)) {
            waits[count] = event;
            kinds[count++] = P2P_WAIT_SESSION;
        }
        const auto capture = p2p_stream_wait_handle(stream, P2P_WAIT_CAPTURE);
        if (capture) {
            waits[count] = capture;
            kinds[count++] = P2P_WAIT_CAPTURE;
        }
        auto now = GetTickCount64();
        const auto timeout = next_tick > now
            ? static_cast<DWORD>(std::min<ULONGLONG>(next_tick - now, capture ? 25 : 50)) : 0;
        const auto waited = MsgWaitForMultipleObjectsEx(count, waits, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (waited == WAIT_OBJECT_0 || waited == WAIT_FAILED) break;
        if (waited > WAIT_OBJECT_0 && waited < WAIT_OBJECT_0 + count) {
            const auto kind = kinds[waited - WAIT_OBJECT_0];
            if ((kind != P2P_WAIT_CAPTURE || refresh_console()) && p2p_stream_dispatch(stream, kind) != P2P_OK) break;
        } else if (waited == WAIT_TIMEOUT && capture && refresh_console()) {
            // DXGI stops signaling when the desktop settles. Let capture send
            // any scheduled cached-frame refresh before the 500 ms service tick.
            if (p2p_stream_dispatch(stream, P2P_WAIT_CAPTURE) != P2P_OK) break;
        }
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        now = GetTickCount64();
        if (now >= next_tick) {
            next_tick = now + 500;
            refresh_console();
            if (p2p_stream_tick(stream) != P2P_OK) break;
            if (on_tick) on_tick();
        }
    }
    detach();
    if (exit.Pending()) p2p_stream_stop_v2(stream, "系统服务已停止");
}

std::wstring CoreError(const wchar_t* fallback) {
    const auto* error = p2p_last_error_utf8();
    return error && *error ? std::wstring(winrt::to_hstring(error)) : fallback;
}

void RunLanHostLoop(const HostConfig& cfg, WorkerSharedStatus& shared, WorkerExit exit) {
    SetLanWorkerStatus(shared, P2P_WAITING, L"[系统服务] 正在启动局域网直连监听 (SYSTEM)…",
        false, cfg.lan_port, cfg.monitor_index);
    while (!exit.Pending()) {
        const p2p_lan_options_v2 settings{nullptr, cfg.lan_port, cfg.lan_access_code.c_str(), 1, nullptr, nullptr};
        std::unique_ptr<p2p_stream, decltype(&p2p_stream_destroy)> stream(
            p2p_stream_create_lan_v2(1, nullptr, &settings), p2p_stream_destroy);
        if (!stream || p2p_service_configure_lan_identity(stream.get(), cfg.lan_code_expires_at) != P2P_OK ||
            p2p_service_set_code_source(stream.get(), ReadHostConnectionCode, &shared) != P2P_OK ||
            p2p_service_enable_lan_browser(stream.get(), 1) != P2P_OK ||
            p2p_service_start_console_host(stream.get()) != P2P_OK) {
            const std::wstring error = CoreError(L"无法启动局域网接收");
            SetLanWorkerStatus(shared, P2P_STOPPED, L"[系统服务] " + error, false, cfg.lan_port);
            exit.Pending(3000);
            continue;
        }

        {
            const std::lock_guard lock(shared.mutex);
            shared.lan_device_id = p2p_stream_lan_device_id(stream.get());
        }
        const auto sync_lan_status = [&] {
            std::string authority;
            std::wstring number;
            {
                const std::lock_guard lock(shared.mutex);
                shared.lan_browser_port = p2p_service_lan_browser_port(stream.get());
                authority = shared.tailscale_authority;
                if (shared.machine_enabled) number = shared.device_id;
            }
            p2p_service_set_lan_machine_number(stream.get(), winrt::to_string(number).c_str());
            p2p_service_set_tailscale_authority(stream.get(), authority.c_str());
        };
        sync_lan_status();
        PumpHostStream(stream.get(), exit, cfg.monitor_index, [&](int state, const std::wstring& status, bool desktop_control) {
            SetLanWorkerStatus(shared, state, L"[系统服务] " + status, desktop_control, cfg.lan_port,
                std::nullopt, p2p_service_lan_browser_port(stream.get()), p2p_service_lan_browser_authority(stream.get()));
        }, sync_lan_status);
        {
            const std::lock_guard lock(shared.mutex);
            shared.tailscale_authority.clear();
        }
        stream.reset();
        exit.Pending(1500);
    }
}

bool WaitAccountComplete(p2p_account* account, WorkerExit exit, std::wstring& error) {
    HANDLE handles[]{exit.stop, p2p_account_event(account)};
    for (;;) {
        const DWORD w = WaitForMultipleObjects(2, handles, FALSE, 200);
        if (w == WAIT_OBJECT_0 || w == WAIT_FAILED) return false;
        const auto rc = p2p_account_poll_events(account);
        if (rc == P2P_PENDING) continue;
        if (rc == P2P_OK) return true;
        error = CoreError(L"账号登录失败");
        return false;
    }
}

void RunMachineHostLoop(const HostConfig& cfg, WorkerSharedStatus& shared, WorkerExit exit) {
    const auto endpoint = winrt::to_string(cfg.machine_server);
    const p2p_machine_options_v1 machine{endpoint.c_str(), nullptr, cfg.machine_code.c_str(), cfg.machine_relay_only,
        cfg.machine_code_expires_at};
    while (!exit.Pending()) {
        SetWorkerStatus(shared, P2P_WAITING, L"正在向公网服务注册本机…", false, L"");
        std::unique_ptr<p2p_stream, decltype(&p2p_stream_destroy)> stream(
            p2p_stream_create_machine_v1(1, nullptr, &machine, nullptr), p2p_stream_destroy);
        if (!stream || p2p_service_set_code_source(stream.get(), ReadHostConnectionCode, &shared) != P2P_OK ||
            p2p_service_start_console_host(stream.get()) != P2P_OK) {
            SetWorkerStatus(shared, P2P_STOPPED, CoreError(L"无法启动公网接收"));
            exit.Pending(5000);
            continue;
        }
        PumpHostStream(stream.get(), exit, cfg.monitor_index, [&](int state, const std::wstring& status, bool control) {
            const auto* number = p2p_service_machine_number(stream.get());
            SetWorkerStatus(shared, state, status, control,
                number ? std::wstring(winrt::to_hstring(number)) : std::wstring{});
        });
        stream.reset();
        {
            const std::lock_guard lock(shared.mutex);
            shared.device_id.clear();
        }
        exit.Pending(3000);
    }
}

void RunCloudHostLoop(const HostConfig& cfg, WorkerSharedStatus& shared, WorkerExit exit) {
    const auto sleep_interruptible = [&](DWORD ms) {
        exit.Pending(ms);
    };

    while (!exit.Pending()) {
        SetWorkerStatus(shared, P2P_WAITING, L"系统服务正在登录账号…", false, L"", cfg.user, cfg.monitor_index);
        std::unique_ptr<p2p_account, decltype(&p2p_account_destroy)> account(p2p_account_create(), p2p_account_destroy);
        if (!account) {
            SetWorkerStatus(shared, P2P_STOPPED, L"核心账号模块初始化失败");
            sleep_interruptible(3000);
            continue;
        }

        if (p2p_account_service_login_v2(account.get(), cfg.server.c_str(), cfg.user.c_str(), cfg.password.c_str(),
                cfg.installation_id.c_str(), cfg.device_id.c_str(),
                cfg.relay_only ? 1 : 0) != P2P_OK) {
            SetWorkerStatus(shared, P2P_STOPPED, CoreError(L"账号登录请求失败"));
            sleep_interruptible(5000);
            continue;
        }

        std::wstring login_err;
        if (!WaitAccountComplete(account.get(), exit, login_err)) {
            if (!login_err.empty()) {
                SetWorkerStatus(shared, P2P_STOPPED, L"系统服务登录失败：" + login_err);
                sleep_interruptible(5000);
            }
            continue;
        }

        const char* id = p2p_account_device_id_v2(account.get());
        const std::wstring dev_id(winrt::to_hstring(id ? id : ""));
        SetWorkerStatus(shared, P2P_WAITING, L"系统服务已就绪 · 等待远程连接 (SYSTEM)", false, dev_id, cfg.user, cfg.monitor_index);

        while (!exit.Pending()) {
            const p2p_connection_options_v2 settings{nullptr, nullptr, "", 0, 1, 0};
            std::unique_ptr<p2p_stream, decltype(&p2p_stream_destroy)> stream(
                p2p_stream_create_v2(account.get(), 1, nullptr, nullptr, &settings), p2p_stream_destroy);
            if (!stream) {
                SetWorkerStatus(shared, P2P_STOPPED, CoreError(L"无法创建主机接收会话"));
                sleep_interruptible(3000);
                break;
            }
            if (p2p_service_start_console_host(stream.get()) != P2P_OK) {
                SetWorkerStatus(shared, P2P_STOPPED, CoreError(L"无法启动主机接收"));
                sleep_interruptible(3000);
                break;
            }

            {
            const std::lock_guard lock(shared.mutex);
            shared.lan_device_id = p2p_stream_lan_device_id(stream.get());
        }
        PumpHostStream(stream.get(), exit, cfg.monitor_index, [&](int state, const std::wstring& status, bool desktop_control) {
                SetWorkerStatus(shared, state, L"[系统服务] " + status, desktop_control);
            });

            if (exit.Pending()) break;
            stream.reset();
            std::wstring refresh_error;
            if (p2p_account_refresh(account.get()) != P2P_OK
                || !WaitAccountComplete(account.get(), exit, refresh_error)) break;
            const auto* current = p2p_account_device_id_v2(account.get());
            if (!current || cfg.device_id != std::wstring_view(winrt::to_hstring(current))) {
                SetWorkerStatus(shared, P2P_STOPPED, L"服务绑定的设备已移除，请在客户端重新配置", false, L"");
                exit.Pending(INFINITE);
                break;
            }
            // Stream ended (e.g. viewer disconnected or transient drop); re-listen shortly.
            sleep_interruptible(1500);
        }
    }
}

int RunHostService(const std::filesystem::path& directory, HANDLE stop_event) {
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    WorkerSharedStatus shared;
    ConsoleClientWatch watch;
    const WorkerExit worker_exit{stop_event};

    // The status pipe does not accept service-management commands.
    const auto run_status_pipe = [&] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        PSECURITY_DESCRIPTOR pipe_sd{};
        // Interactive clients may read and acknowledge status. They cannot create a server instance.
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"O:SYG:SYD:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x120083;;;IU)", SDDL_REVISION_1, &pipe_sd, nullptr)) return;
        const LocalAllocation free_sd(pipe_sd, LocalFree);
        SECURITY_ATTRIBUTES pipe_sa{sizeof(pipe_sa), pipe_sd, FALSE};
        const winrt::handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (!event) return;
        winrt::handle pipe;
        while (!worker_exit.Pending()) {
            if (!pipe) {
                const HANDLE opened = CreateNamedPipeW(kPipeName,
                    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                    1, 4096, 4096, 1000, &pipe_sa);
                if (opened == INVALID_HANDLE_VALUE) {
                    worker_exit.Pending(200);
                    continue;
                }
                pipe.attach(opened);
            }
            ResetEvent(event.get());
            OVERLAPPED connect{};
            connect.hEvent = event.get();
            bool connected = ConnectNamedPipe(pipe.get(), &connect) != FALSE;
            if (!connected) {
                const DWORD error = GetLastError();
                DWORD ignored{};
                connected = error == ERROR_PIPE_CONNECTED || (error == ERROR_IO_PENDING
                    && CompletePipeIo(pipe.get(), connect, stop_event, INFINITE, ignored));
            }
            if (!connected) {
                pipe.close();
                continue;
            }
            ULONG client_pid{};
            GetNamedPipeClientProcessId(pipe.get(), &client_pid);
            auto reply = FormatStatusJson(shared, client_pid) + "\n";
            const auto deadline = GetTickCount64() + 750;
            DWORD size{};
            if (TransferPipeBytes(pipe.get(), event.get(), true, reply.data(),
                    static_cast<DWORD>(reply.size()), size, deadline, stop_event) && size == reply.size()) {
                // Disconnect discards unread data. Wait for the client to consume the response.
                char ack[261]{};
                if (TransferPipeBytes(pipe.get(), event.get(), false, ack, sizeof(ack), size, deadline,
                        stop_event) && size && ack[0] == 1 && client_pid) {
                    const std::string_view name(ack + 1, size - 1);
                    const std::lock_guard lock(shared.mutex);
                    if (client_pid == shared.lan_client_pid && shared.lan_enabled) {
                        shared.tailscale_authority = ValidServeAuthority(name) ? name : std::string_view{};
                    }
                }
            }
            DisconnectNamedPipe(pipe.get());
        }
    };
    std::jthread pipe_thread([&](std::stop_token token) {
        const std::stop_callback shutdown(token, [stop_event] { SetEvent(stop_event); });
        run_status_pipe();
    });

    const auto sleep_interruptible = [&](DWORD ms) {
        worker_exit.Pending(ms);
    };

    while (!worker_exit.Pending()) {
        auto raw = ReadEncryptedConfig(directory / L"host.dat");
        if (!raw) {
            SetWorkerStatus(shared, P2P_IDLE, L"服务运行中 · 等待配置", false, L"", L"");
            sleep_interruptible(2000);
            continue;
        }
        auto cfg = ParseHostConfig(*raw);
        SecureZeroMemory(raw->data(), raw->size());
        if (!cfg) {
            SetWorkerStatus(shared, P2P_IDLE, L"服务配置无效，请在客户端重新启用服务", false, L"", L"");
            sleep_interruptible(3000);
            continue;
        }
        if (LanCodeExpired(cfg->lan_code_expires_at)) {
            if (auto code = RenewHostConnectionCode(directory)) {
                SecureZeroMemory(cfg->lan_access_code.data(), cfg->lan_access_code.size());
                cfg->lan_access_code = std::move(code->code);
                cfg->lan_code_expires_at = code->expires_at;
            }
        }

        const bool account_cloud = cfg->HasCloud() && !cfg->HasMachine();
        const auto client = watch.Refresh();
        const bool foreground = account_cloud && client.diagnostics;
        const bool run_cloud = cfg->HasMachine() || (account_cloud && !foreground);
        const bool run_lan = cfg->HasLan();
        // The worker owns the mutex until this configuration is revoked. An
        // abandoned mutex also wakes the GUI stream if the worker is killed.
        winrt::handle lease;
        std::wstring lease_name;
        if (foreground) {
            PSECURITY_DESCRIPTOR sd{};
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"O:SYG:SYD:P(A;;GA;;;SY)(A;;0x120000;;;IU)", SDDL_REVISION_1, &sd, nullptr)) return 1;
            const LocalAllocation release(sd, LocalFree);
            SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
            const auto suffix = UniqueSuffix();
            if (suffix.empty()) return 1;
            lease_name = L"Global\\P2PRemote.Foreground." + suffix;
            lease.attach(CreateMutexW(&sa, TRUE, lease_name.c_str()));
            if (!lease || GetLastError() == ERROR_ALREADY_EXISTS) return 1;
        }
        {
            const std::lock_guard lock(shared.mutex);
            shared.client_path = cfg->client_path;
            shared.client_hash = cfg->client_hash;
            shared.cloud_enabled = account_cloud;
            shared.machine_enabled = cfg->HasMachine();
            if (shared.machine_enabled) shared.device_id.clear();
            shared.foreground_pid = foreground ? client.pid : 0;
            shared.foreground_lease = lease_name;
            shared.lan_enabled = run_lan;
            shared.lan_port = cfg->lan_port;
            shared.lan_browser_port = 0;
            shared.lan_browser_authority.clear();
            shared.tailscale_authority.clear();
            shared.lan_client_pid = client.pid;
            SecureZeroMemory(shared.lan_access_code.data(), shared.lan_access_code.size());
            shared.lan_access_code = cfg->lan_access_code;
            shared.lan_code_expires_at = cfg->lan_code_expires_at;
            shared.monitor_index = cfg->monitor_index;
            if (!run_cloud) {
                shared.state = P2P_IDLE;
                shared.desktop_control = false;
                shared.user = cfg->user;
                shared.device_id = cfg->device_id;
                shared.status.clear();
            }
            if (!run_lan) {
                shared.lan_state = P2P_IDLE;
                shared.lan_desktop_control = false;
                shared.lan_status.clear();
            }
        }

        if (!client.pid) {
            SetWorkerStatus(shared, P2P_IDLE, L"[系统服务] 已休眠（前台软件未运行，已禁止远程连接）",
                false, cfg->device_id, cfg->user, cfg->monitor_index);
            if (run_lan) {
                SetLanWorkerStatus(shared, P2P_IDLE, L"[系统服务] 已休眠（前台软件未运行）",
                    false, cfg->lan_port, cfg->monitor_index);
            }
            sleep_interruptible(400);
            continue;
        }

        const winrt::handle session_stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (!session_stop) return 1;
        const auto active_stop = session_stop.get();
        const WorkerExit stream_exit{active_stop};
        std::jthread client_watcher([&](std::stop_token token) {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            auto expiry = cfg->lan_code_expires_at;
            ULONGLONG next_renewal{};
            while (!token.stop_requested() && !worker_exit.Pending(100)) {
                const auto presence = watch.Refresh();
                if (presence.pid != client.pid) break;
                const auto now = GetTickCount64();
                if (now >= next_renewal && LanCodeExpired(expiry)) {
                    next_renewal = now + 1000;
                    if (auto code = RenewHostConnectionCode(directory)) {
                        const std::lock_guard lock(shared.mutex);
                        SecureZeroMemory(shared.lan_access_code.data(), shared.lan_access_code.size());
                        shared.lan_access_code = std::move(code->code);
                        shared.lan_code_expires_at = expiry = code->expires_at;
                    }
                }
                if (account_cloud && presence.diagnostics != foreground) {
                    const std::lock_guard lock(shared.mutex);
                    const auto busy = [](int state) {
                        return state == P2P_APPROVAL || state == P2P_NEGOTIATING || state == P2P_STREAMING;
                    };
                    if (foreground || (!busy(shared.state) && !busy(shared.lan_state))) break;
                }
            }
            SetEvent(active_stop);
        });

        const auto release_foreground = [&] {
            if (!lease) return;
            ReleaseMutex(lease.get());
            lease.close();
            const std::lock_guard lock(shared.mutex);
            shared.foreground_lease.clear();
            shared.foreground_pid = 0;
        };
        const auto run_remote = [&] {
            if (cfg->HasMachine()) RunMachineHostLoop(*cfg, shared, stream_exit);
            else RunCloudHostLoop(*cfg, shared, stream_exit);
        };
        if (run_cloud && run_lan) {
            std::jthread lan_thread([&] {
                winrt::init_apartment(winrt::apartment_type::single_threaded);
                RunLanHostLoop(*cfg, shared, stream_exit);
            });
            run_remote();
            if (lan_thread.joinable()) lan_thread.join();
        } else if (run_lan) {
            RunLanHostLoop(*cfg, shared, stream_exit);
        } else if (run_cloud) {
            run_remote();
        } else if (foreground) {
            stream_exit.Pending(INFINITE);
        } else {
            SetWorkerStatus(shared, P2P_IDLE,
                L"[系统服务] 已开启被控（待机中 · 添加本机到云端或开启局域网直连即可接入）",
                false, L"", L"", cfg->monitor_index);
            stream_exit.Pending(INFINITE);
        }
        if (client_watcher.joinable()) {
            client_watcher.request_stop();
            client_watcher.join();
        }
        release_foreground();
    }

    if (pipe_thread.joinable()) {
        pipe_thread.request_stop();
        pipe_thread.join();
    }
    return 0;
}

// ============================================================================
// --service (Session 0 SCM LocalSystem network host)
// ============================================================================

SERVICE_STATUS_HANDLE g_status_handle{};
SERVICE_STATUS g_service_status{};
std::atomic<HANDLE> g_svc_stop_event{};

void ReportServiceState(DWORD state, DWORD win32_exit = NO_ERROR, DWORD wait_hint = 0) {
    static std::mutex mutex;
    static DWORD checkpoint = 1;
    const std::lock_guard lock(mutex);
    g_service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_service_status.dwCurrentState = state;
    g_service_status.dwWin32ExitCode = win32_exit;
    g_service_status.dwWaitHint = wait_hint;
    g_service_status.dwControlsAccepted = (state == SERVICE_RUNNING)
        ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE)
        : 0;
    g_service_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    SetServiceStatus(g_status_handle, &g_service_status);
}

DWORD WINAPI ServiceCtrlHandler(DWORD control, DWORD event_type, LPVOID event_data, LPVOID) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportServiceState(SERVICE_STOP_PENDING, NO_ERROR, 5000);
        if (const auto stop = g_svc_stop_event.load()) SetEvent(stop);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        if (event_type == WTS_CONSOLE_CONNECT || event_type == WTS_CONSOLE_DISCONNECT ||
            (event_type == WTS_SESSION_LOGOFF && event_data &&
             static_cast<WTSSESSION_NOTIFICATION*>(event_data)->dwSessionId == WTSGetActiveConsoleSessionId())) {
            ++console_revision;
        }
        return NO_ERROR;
    default:
        return NO_ERROR;
    }
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_status_handle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_status_handle) return;
    ReportServiceState(SERVICE_START_PENDING, NO_ERROR, 3000);
    const winrt::handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!stop) {
        ReportServiceState(SERVICE_STOPPED, GetLastError());
        return;
    }

    g_svc_stop_event = stop.get();
    ReportServiceState(SERVICE_RUNNING);
    auto result = ERROR_SERVICE_NOT_ACTIVE;
    try {
        const auto directory = std::filesystem::path(ExecutablePath()).parent_path();
        if (RunHostService(directory, stop.get()) == 0) result = NO_ERROR;
    } catch (...) {
        result = ERROR_EXCEPTION_IN_SERVICE;
    }
    ReportServiceState(SERVICE_STOPPED, result);
    g_svc_stop_event = nullptr;
}

// ============================================================================
// Mode 3 & 4: --install / --uninstall (elevated management)
// ============================================================================

constexpr const wchar_t* runtime_files[]{L"p2premote_service.exe", L"p2premote_core.dll", L"p2premote_minirtc.dll"};
constexpr const wchar_t* service_plugins[]{L"clipboard-sync", L"shortcut-macros", L"keyboard-sync", L"adaptive-quality",
    L"port-forward", L"file-transfer", L"file-clipboard"};

bool RemoveRuntime(const std::filesystem::path& directory) {
    if (!IsManagedRuntime(directory)) return false;
    if (!DeleteFileW((directory / L"host.dat").c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) return false;
    const auto plugins = directory / L"plugins";
    for (const auto* id : service_plugins) {
        const auto plugin = plugins / id;
        DeleteFileW((plugin / L"main.lua").c_str());
        DeleteFileW((plugin / L"plugin.json").c_str());
        RemoveDirectoryW(plugin.c_str());
    }
    RemoveDirectoryW(plugins.c_str());
    for (const auto* name : runtime_files) DeleteFileW((directory / name).c_str());
    return RemoveDirectoryW(directory.c_str()) != FALSE;
}

bool CopyPackageFile(const std::filesystem::path& source, const std::filesystem::path& destination) {
    const HANDLE input = CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (input == INVALID_HANDLE_VALUE) return false;
    const winrt::handle from{input};
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!GetFileInformationByHandleEx(from.get(), FileAttributeTagInfo, &attributes, sizeof(attributes))
            || (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return false;
    // Create the destination ourselves so it inherits the protected directory's ACL.
    const HANDLE output = CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) return false;
    const winrt::handle to{output};
    char buffer[64 * 1024];
    DWORD read{}, written{};
    while (ReadFile(from.get(), buffer, sizeof(buffer), &read, nullptr)) {
        if (!read) return FlushFileBuffers(to.get()) != FALSE;
        if (!WriteFile(to.get(), buffer, read, &written, nullptr) || written != read) break;
    }
    return false;
}

bool DeployRuntime(const std::filesystem::path& directory, const std::string& config) {
    const auto source = std::filesystem::path(ExecutablePath()).parent_path();
    if (source.empty() || !EnsureProtectedDirectory(directory, true)) return false;
    for (const auto* name : runtime_files) {
        if (!CopyPackageFile(source / name, directory / name)) return false;
    }
    const auto plugins = directory / L"plugins";
    if (!CreateDirectoryW(plugins.c_str(), nullptr)) return false;
    for (const auto* id : service_plugins) {
        const auto plugin = plugins / id;
        if (!CreateDirectoryW(plugin.c_str(), nullptr)) return false;
        for (const auto* name : {L"main.lua", L"plugin.json"}) {
            if (!CopyPackageFile(source / L"plugins" / id / name, plugin / name)) return false;
        }
    }
    return WriteEncryptedConfig(directory / L"host.dat", config, false);
}

using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, decltype(&CloseServiceHandle)>;

DWORD ServiceState(SC_HANDLE service) {
    SERVICE_STATUS_PROCESS status{};
    DWORD bytes{};
    return QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&status),
        sizeof(status), &bytes) ? status.dwCurrentState : 0;
}

bool WaitForServiceState(SC_HANDLE service, DWORD desired) {
    const auto deadline = GetTickCount64() + 8'000;
    do {
        const auto state = ServiceState(service);
        if (state == desired) return true;
        if (!state || (desired == SERVICE_RUNNING && state == SERVICE_STOPPED)) return false;
        Sleep(100);
    } while (GetTickCount64() < deadline);
    return false;
}

bool StopRegisteredService(SC_HANDLE service) {
    const auto state = ServiceState(service);
    if (state == SERVICE_STOPPED) return true;
    SERVICE_STATUS status{};
    if (state != SERVICE_STOP_PENDING && !ControlService(service, SERVICE_CONTROL_STOP, &status)
            && GetLastError() != ERROR_SERVICE_NOT_ACTIVE) return false;
    return WaitForServiceState(service, SERVICE_STOPPED);
}

std::filesystem::path RegisteredRuntime(SC_HANDLE service) {
    DWORD needed{};
    QueryServiceConfigW(service, nullptr, 0, &needed);
    if (!needed || needed > 64 * 1024) return {};
    std::vector<BYTE> buffer(needed);
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    if (!QueryServiceConfigW(service, config, needed, &needed)) return {};
    int count{};
    LPWSTR* arguments = CommandLineToArgvW(config->lpBinaryPathName, &count);
    const LocalAllocation free_arguments(arguments, LocalFree);
    if (!arguments || count != 2 || std::wstring_view(arguments[1]) != L"--service") return {};
    return std::filesystem::path(arguments[0]).parent_path();
}

winrt::handle LockServiceDirectory(const std::filesystem::path& root) {
    const HANDLE lock = CreateFileW((root / L"install.lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
        FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    return lock == INVALID_HANDLE_VALUE ? winrt::handle{} : winrt::handle{lock};
}

bool SetServicePortForward(bool enabled) {
    HKEY key{};
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\P2PRemote", 0, nullptr, 0, KEY_SET_VALUE,
            nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const DWORD disabled = enabled ? 0 : 1;
    const auto rc = RegSetValueExW(key, L"DisablePortForward", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&disabled), sizeof(disabled));
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

int InstallAndStartService(const std::wstring& staging_path, std::wstring_view mode) {
    const auto root = ServiceDirectory();
    if (root.empty() || !EnsureProtectedDirectory(root)) return 3;
    auto install_lock = LockServiceDirectory(root);
    if (!install_lock) return 3;
    const ServiceHandle manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE),
        CloseServiceHandle};
    if (!manager) return 4;
    ServiceHandle service{OpenServiceW(manager.get(), kServiceName, SERVICE_ALL_ACCESS), CloseServiceHandle};
    if (!service && GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) return 4;

    const auto previous = service ? RegisteredRuntime(service.get()) : std::filesystem::path{};
    if (service && !IsManagedRuntime(previous)) return 4;
    const bool patch = mode != L"--install";
    if (patch && !service) return mode == L"--disable-cloud" ? 0 : 4;
    auto config = ReadEncryptedConfig(patch ? previous / L"host.dat" : std::filesystem::path(staging_path));
    if (!config || !ParseHostConfig(*config)) return 2;
    const ClearPlaintext clear{*config};
    try {
        auto obj = JsonObject::Parse(winrt::to_hstring(*config));
        if (mode == L"--install" && obj.HasKey(L"update")) {
            if (!service) return 4;
            const auto field = obj.GetNamedString(L"update");
            auto saved = ReadEncryptedConfig(previous / L"host.dat");
            if (!saved) return 2;
            ClearPlaintext clear_saved{*saved};
            auto stored = JsonObject::Parse(winrt::to_hstring(*saved));
            auto merge = [&](std::initializer_list<const wchar_t*> keys) {
                for (auto key : keys) {
                    if (obj.HasKey(key)) stored.SetNamedValue(key, obj.GetNamedValue(key));
                    else if (stored.HasKey(key)) stored.Remove(key);
                }
            };
            if (field == L"lan") merge({L"lan_enabled", L"lan_port", L"lan_access_code"});
            else if (field == L"monitor") merge({L"monitor_index"});
            else if (field == L"cloud") merge({L"server", L"user", L"password", L"installation_id",
                L"device_id", L"relay_only"});
            else if (field == L"machine") {
                merge({L"machine_server", L"machine_relay_only"});
                if (obj.HasKey(L"connection_code") && !stored.HasKey(L"connection_code")) {
                    merge({L"connection_code", L"connection_code_expires_at"});
                }
            } else if (field == L"connection_code") merge({L"connection_code", L"connection_code_expires_at"});
            else return 2;
            obj = std::move(stored);
        } else if (mode == L"--install") {
            if (!SetServicePortForward(obj.GetNamedBoolean(L"port_forward_enabled", true))) return 3;
        } else if (mode == L"--upgrade") {
            obj.SetNamedValue(L"lan_enabled", JsonValue::CreateBooleanValue(true));
        } else if (mode == L"--disable-cloud") {
            for (auto key : {L"server", L"user", L"password", L"installation_id", L"device_id"}) {
                if (obj.HasKey(key)) obj.Remove(key);
            }
        }
        if (obj.HasKey(L"unattended")) obj.Remove(L"unattended");
        auto lan_code = winrt::to_string(obj.GetNamedString(L"connection_code", L""));
        auto code_expiry = obj.GetNamedNumber(L"connection_code_expires_at", 0);
        if (lan_code.empty()) {
            const auto legacy_lan = winrt::to_string(obj.GetNamedString(L"lan_access_code", L""));
            const auto legacy_machine = winrt::to_string(obj.GetNamedString(L"machine_code", L""));
            if (p2premote::ValidMachineCode(legacy_lan)) {
                lan_code = legacy_lan;
                code_expiry = 0;
            } else if (p2premote::ValidMachineCode(legacy_machine)) {
                lan_code = legacy_machine;
                code_expiry = obj.GetNamedNumber(L"machine_code_expires_at", 0);
            }
        }
        ClearPlaintext clear_lan_code{lan_code};
        if (code_expiry < 0 || code_expiry > 4'102'444'800.0) return 2;
        if (lan_code.empty() || LanCodeExpired(static_cast<std::int64_t>(code_expiry))) {
            SecureZeroMemory(lan_code.data(), lan_code.size());
            lan_code = GenerateConnectionCode();
            if (lan_code.empty()) return 3;
            code_expiry = static_cast<double>(NewConnectionCodeExpiry());
        }
        if (!ValidMachineCode(lan_code)) return 2;
        obj.SetNamedValue(L"connection_code", JsonValue::CreateStringValue(winrt::to_hstring(lan_code)));
        obj.SetNamedValue(L"connection_code_expires_at", JsonValue::CreateNumberValue(code_expiry));
        for (const auto key : {L"lan_access_code", L"machine_code", L"machine_code_expires_at"}) {
            if (obj.HasKey(key)) obj.Remove(key);
        }
        const auto image = std::filesystem::path(ExecutablePath()).parent_path() / L"p2premote_qt.exe";
        const auto hash = ImageHash(image.wstring());
        if (hash.empty()) return 2;
        obj.SetNamedValue(L"client_path", JsonValue::CreateStringValue(image.wstring()));
        obj.SetNamedValue(L"client_hash", JsonValue::CreateStringValue(hash));
        SecureZeroMemory(config->data(), config->size());
        *config = winrt::to_string(obj.Stringify());
    } catch (...) { return 2; }

    const auto suffix = UniqueSuffix();
    if (suffix.empty()) return 3;
    const auto directory = root / (L"runtime-" + suffix);
    if (!DeployRuntime(directory, *config)) {
        RemoveRuntime(directory);
        return 3;
    }
    const auto command = L"\"" + (directory / runtime_files[0]).wstring() + L"\" --service";
    const bool previously_running = service && ServiceState(service.get()) == SERVICE_RUNNING;
    if (service) {
        if (!StopRegisteredService(service.get())) {
            RemoveRuntime(directory);
            return 5;
        }
        if (!ChangeServiceConfigW(service.get(), SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START,
                    SERVICE_ERROR_NORMAL, command.c_str(), nullptr, nullptr, nullptr,
                    L"LocalSystem", nullptr, kServiceDisplayName)) {
            if (previously_running) StartServiceW(service.get(), 0, nullptr);
            RemoveRuntime(directory);
            return 5;
        }
    } else {
        service.reset(CreateServiceW(manager.get(), kServiceName, kServiceDisplayName, SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, command.c_str(),
            nullptr, nullptr, nullptr, L"LocalSystem", nullptr));
        if (!service) {
            RemoveRuntime(directory);
            return 5;
        }
    }

    SERVICE_DESCRIPTIONW description{const_cast<LPWSTR>(kServiceDescription)};
    SC_ACTION actions[]{{SC_ACTION_RESTART, 3000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 10000}};
    SERVICE_FAILURE_ACTIONSW recovery{60, nullptr, nullptr, static_cast<DWORD>(std::size(actions)), actions};
    const bool installed = ChangeServiceConfig2W(service.get(), SERVICE_CONFIG_DESCRIPTION, &description)
        && ChangeServiceConfig2W(service.get(), SERVICE_CONFIG_FAILURE_ACTIONS, &recovery)
        && (StartServiceW(service.get(), 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING)
        && WaitForServiceState(service.get(), SERVICE_RUNNING)
        && ChangeServiceConfigW(service.get(), SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!installed) {
        if (!StopRegisteredService(service.get())) return 8;
        if (previous.empty()) {
            if (!DeleteService(service.get())) return 8;
        } else {
            const auto old_command = L"\"" + (previous / runtime_files[0]).wstring() + L"\" --service";
            if (!ChangeServiceConfigW(service.get(), SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
                old_command.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) return 8;
            if (previously_running && !StartServiceW(service.get(), 0, nullptr)) return 8;
        }
        RemoveRuntime(directory);
        return 7;
    }
    if (!previous.empty()) RemoveRuntime(previous);
    return 0;
}

int UninstallService() {
    const auto root = ServiceDirectory();
    if (root.empty() || !EnsureProtectedDirectory(root)) return 3;
    auto install_lock = LockServiceDirectory(root);
    if (!install_lock) return 3;
    const ServiceHandle manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle};
    if (!manager) return 4;
    const ServiceHandle service{OpenServiceW(manager.get(), kServiceName,
        SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | DELETE), CloseServiceHandle};
    if (!service) return GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST ? 0 : 4;
    const auto runtime = RegisteredRuntime(service.get());
    if (!StopRegisteredService(service.get()) || !DeleteService(service.get())) return 9;
    if (IsManagedRuntime(runtime) && !RemoveRuntime(runtime)) return 10;
    return 0;
}
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc{};
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring mode;
    std::wstring config_file;
    std::wstring stop_name;
    std::wstring pipe_name;
    std::wstring desktop_frames;
    int monitor_index{};
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg(argv[i]);
        if (arg == L"--enable-port-forward" || arg == L"--disable-port-forward") {
            if (argc != 2) { LocalFree(argv); return 2; }
            const bool ok = SetServicePortForward(arg == L"--enable-port-forward");
            LocalFree(argv);
            return ok ? 0 : 3;
        }
        if (arg == L"--service" || arg == L"--desktop-worker" || arg == L"--console-client-watch" || arg == L"--user-agent" ||
            arg == L"--install" || arg == L"--uninstall" ||
            arg == L"--upgrade" || arg == L"--disable-cloud") {
            mode = arg;
        } else if (arg == L"--config-file" && i + 1 < argc) {
            config_file = argv[++i];
        } else if (arg == L"--stop-event" && i + 1 < argc) {
            stop_name = argv[++i];
        } else if (arg == L"--pipe" && i + 1 < argc) {
            pipe_name = argv[++i];
        } else if (arg == L"--desktop-frames" && i + 1 < argc) {
            desktop_frames = argv[++i];
        } else if (arg == L"--monitor-index" && i + 1 < argc) {
            const auto* value = argv[++i];
            wchar_t* end{};
            monitor_index = static_cast<int>(std::wcstol(value, &end, 10));
            if (end == value || *end || monitor_index < 0) { LocalFree(argv); return 2; }
        }
    }
    if (argv) LocalFree(argv);

    if (mode == L"--user-agent") {
        try {
            const auto directory = std::filesystem::path(ExecutablePath()).parent_path();
            if (!IsManagedRuntime(directory, true) ||
                !SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) return 1;
            return RunUserPluginAgent(directory, pipe_name);
        } catch (...) { return 1; }
    }
    if (mode == L"--service" || mode == L"--console-client-watch" || mode == L"--desktop-worker") {
        const auto directory = std::filesystem::path(ExecutablePath()).parent_path();
        if (!IsManagedRuntime(directory)
                || !SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) return 1;
        if (mode == L"--console-client-watch") {
            try { return WatchConsoleClient(directory, stop_name); }
            catch (...) { return 1; }
        }
        if (mode == L"--desktop-worker") {
            SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            return p2p_service_capture_console(desktop_frames.c_str(), monitor_index) == P2P_OK ? 0 : 1;
        }
    }
    if (mode == L"--service") {
        SERVICE_TABLE_ENTRYW table[] = {
            {const_cast<LPWSTR>(kServiceName), ServiceMain},
            {nullptr, nullptr}
        };
        return StartServiceCtrlDispatcherW(table) ? 0 : 1;
    }
    if (mode == L"--install" || mode == L"--upgrade" || mode == L"--disable-cloud") {
        winrt::init_apartment();
        return InstallAndStartService(config_file, mode);
    }
    if (mode == L"--uninstall") {
        return UninstallService();
    }
    return 0;
}
