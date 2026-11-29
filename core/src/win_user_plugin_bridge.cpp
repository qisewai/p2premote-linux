#include "win_user_plugin_bridge.h"
#include "user_plugin_bridge.h"
#include "win_user_plugin_pipe.h"

#include <bcrypt.h>
#include <sddl.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <atomic>
#include <filesystem>
#include <thread>
#include <utility>

namespace p2premote {
namespace {

using Error = UserBridgeError;
constexpr DWORD no_console_session = 0xffffffff;
constexpr DWORD wts_check_ms = 125;

struct LoginIdentity {
    DWORD session{};
    LUID authentication{};
    bool operator==(const LoginIdentity& other) const noexcept {
        return session == other.session && authentication.HighPart == other.authentication.HighPart &&
            authentication.LowPart == other.authentication.LowPart;
    }
};

struct ConsoleLogin {
    std::optional<LoginIdentity> identity;
    winrt::handle token;
    Error error{Error::agent_offline};
};

struct TokenUserSid {
    alignas(TOKEN_USER) BYTE storage[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    PSID Get(HANDLE token) noexcept {
        DWORD size{};
        if (!GetTokenInformation(token, TokenUser, storage, sizeof(storage), &size)) return nullptr;
        return reinterpret_cast<const TOKEN_USER*>(storage)->User.Sid;
    }
};

ConsoleLogin QueryConsoleLogin(DWORD session) {
    ConsoleLogin result;
    if (session == no_console_session) {
        result.error = Error::no_user_logged_in;
        return result;
    }
    HANDLE raw{};
    if (!WTSQueryUserToken(session, &raw)) {
        result.error = WinBridgeTokenError(GetLastError());
        return result;
    }
    winrt::handle token{raw};
    TOKEN_STATISTICS statistics{};
    DWORD size{};
    if (!GetTokenInformation(token.get(), TokenStatistics, &statistics, sizeof(statistics), &size)) return result;
    result.identity = LoginIdentity{session, statistics.AuthenticationId};

    TokenUserSid user;
    const auto sid = user.Get(token.get());
    if (!sid || IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid) ||
        IsWellKnownSid(sid, WinNetworkServiceSid)) return result;
    TOKEN_ELEVATION_TYPE type{};
    if (!GetTokenInformation(token.get(), TokenElevationType, &type, sizeof(type), &size)) return result;
    if (type == TokenElevationTypeFull) {
        TOKEN_LINKED_TOKEN linked{};
        if (!GetTokenInformation(token.get(), TokenLinkedToken, &linked, sizeof(linked), &size)) return result;
        winrt::handle limited{linked.LinkedToken};
        TokenUserSid limited_user;
        const auto limited_sid = limited_user.Get(limited.get());
        if (!limited_sid || !EqualSid(sid, limited_sid) ||
            !GetTokenInformation(limited.get(), TokenElevationType, &type, sizeof(type), &size) ||
            type != TokenElevationTypeLimited) return result;
        token = std::move(limited);
    }
    DWORD token_session{};
    if (!GetTokenInformation(token.get(), TokenSessionId, &token_session, sizeof(token_session), &size) ||
        token_session != session || !WinBridgeIsUnelevatedToken(token.get())) return result;

    // CreateProcessAsUserW requires a primary token with assignment rights.
    if (DuplicateTokenEx(token.get(), TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY,
            nullptr, SecurityIdentification, TokenPrimary, &raw)) result.token.attach(raw);
    return result;
}

bool ConsoleUnlocked(DWORD session) {
    LPWSTR buffer{};
    DWORD bytes{};
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &buffer, &bytes)) return false;
    const auto info = reinterpret_cast<const WTSINFOEXW*>(buffer);
    const bool unlocked = bytes >= sizeof(WTSINFOEXW) && info->Level == 1 &&
        info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
    WTSFreeMemory(buffer);
    return unlocked;
}

class ConsoleNotifications {
public:
    explicit ConsoleNotifications(bool all_sessions) {
        WNDCLASSW cls{};
        cls.lpfnWndProc = WindowProc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = L"P2PRemote.UserPluginBridge.Session";
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
        // WTS targets the registered handle directly. Avoid desktop shutdown broadcasts.
        window_ = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, cls.hInstance, this);
        registered_ = window_ && WTSRegisterSessionNotification(window_,
            all_sessions ? NOTIFY_FOR_ALL_SESSIONS : NOTIFY_FOR_THIS_SESSION);
    }
    ~ConsoleNotifications() {
        if (registered_) WTSUnRegisterSessionNotification(window_);
        if (window_) DestroyWindow(window_);
    }

    struct Change {
        std::optional<bool> unlocked;
        bool locked{};
        bool ended{};
        bool login_changed{};
    };

    Change Read() {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        return std::exchange(change_, Change{});
    }

    void SetLogin(std::optional<LoginIdentity> identity) { login_ = identity; }

private:
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        if (message == WM_NCCREATE) {
            const auto* args = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(args->lpCreateParams));
        } else if (message == WM_WTSSESSION_CHANGE) {
            auto* self = reinterpret_cast<ConsoleNotifications*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            if (!self) return 0;
            if (wparam == WTS_CONSOLE_CONNECT || wparam == WTS_SESSION_LOGON) self->change_.login_changed = true;
            if (!self->login_ || static_cast<DWORD>(lparam) != self->login_->session) return 0;
            switch (wparam) {
            case WTS_SESSION_LOCK:
                self->change_.locked = true;
                self->change_.unlocked = false;
                break;
            case WTS_SESSION_UNLOCK:
                self->change_.unlocked = true;
                break;
            case WTS_SESSION_LOGOFF:
            case WTS_CONSOLE_DISCONNECT:
                self->change_.ended = true;
                break;
            }
            return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    HWND window_{};
    bool registered_{};
    std::optional<LoginIdentity> login_;
    Change change_;
};

std::wstring RandomPipeName() {
    std::array<UCHAR, 32> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    std::wstring name(win_bridge_pipe_prefix);
    constexpr wchar_t hex[] = L"0123456789abcdef";
    for (const auto byte : random) {
        name += hex[byte >> 4];
        name += hex[byte & 0xf];
    }
    return name;
}

std::filesystem::path WorkerExecutable() {
    std::wstring image(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, image.data(), static_cast<DWORD>(image.size()));
    if (!size || size >= image.size()) return {};
    image.resize(size);
    std::filesystem::path path(image);
    if (_wcsicmp(path.filename().c_str(), L"p2premote_service.exe")) return {};
    return path;
}

struct UserAgentConnection {
    winrt::handle pipe, process, job;
    std::optional<WinBridgeAccept> accept;
    std::optional<WinUserPluginPipe> transport;

    ~UserAgentConnection() { Close(); }

    void Disconnect() noexcept {
        accept.reset();
        transport.reset();
        if (pipe) {
            DisconnectNamedPipe(pipe.get());
            pipe.close();
        }
    }

    void Close(DWORD grace_ms = 350) noexcept {
        Disconnect();
        // Give PluginHost an EOF to close open file slots before enforcing job teardown.
        if (process && grace_ms) WaitForSingleObject(process.get(), grace_ms);
        job.close();
        process.close();
    }

    bool Open(HANDLE token) {
        const auto executable = WorkerExecutable();
        const auto name = RandomPipeName();
        TokenUserSid user;
        const auto sid = user.Get(token);
        LPWSTR sid_text{};
        if (executable.empty() || name.empty() || !sid || !ConvertSidToStringSidW(sid, &sid_text)) return false;
        const std::unique_ptr<wchar_t, decltype(&LocalFree)> release_sid(sid_text, LocalFree);
        const auto sddl = WinBridgePipeSddl(sid_text);
        PSECURITY_DESCRIPTOR raw_descriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                &raw_descriptor, nullptr)) return false;
        const std::unique_ptr<void, decltype(&LocalFree)> release_descriptor(raw_descriptor, LocalFree);
        SECURITY_ATTRIBUTES security{sizeof(security), raw_descriptor, FALSE};
        const auto opened = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 128 * 1024, 128 * 1024, 0, &security);
        if (opened == INVALID_HANDLE_VALUE) return false;
        pipe.attach(opened);
        job = CreateUserBridgeJob();
        if (!job) return false;
        LPVOID raw_env{};
        if (!CreateEnvironmentBlock(&raw_env, token, FALSE)) return false;
        const std::unique_ptr<void, decltype(&DestroyEnvironmentBlock)> env(raw_env, DestroyEnvironmentBlock);

        std::wstring command = L"\"" + executable.wstring() + L"\" --user-agent --pipe " + name;
        const auto directory = executable.parent_path();
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        wchar_t desktop[] = L"winsta0\\default";
        startup.lpDesktop = desktop;
        PROCESS_INFORMATION child{};
        if (!CreateProcessAsUserW(token, executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.get(), directory.c_str(), &startup, &child)) return false;
        process.attach(child.hProcess);
        const winrt::handle thread{child.hThread};
        accept.emplace(pipe.get(), child.dwProcessId);
        if (accept->Poll() == WinBridgeAccept::Status::rejected) {
            TerminateProcess(process.get(), 1);
            return false;
        }
        if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
            TerminateProcess(process.get(), 1);
            return false;
        }

        return true;
    }

    WinBridgeAccept::Status Poll() {
        if (WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) return WinBridgeAccept::Status::rejected;
        const auto status = accept->Poll();
        if (status == WinBridgeAccept::Status::accepted) {
            accept.reset();
            transport.emplace(pipe.get());
            if (!transport->Good()) return WinBridgeAccept::Status::rejected;
        }
        return status;
    }
};

} // namespace

struct WinUserPluginBridge::Impl {
    explicit Impl(Send callback) : send(std::move(callback)),
        worker([this](std::stop_token stop) {
            try { Run(stop); } catch (...) { OutputDebugStringW(L"P2PRemote: user plugin bridge stopped\n"); }
        }) {}

    void Stop() noexcept {
        connected = false;
        worker.request_stop();
        if (worker.joinable()) worker.join();
    }

    void Run(std::stop_token stop) {
        while (!stop.stop_requested() && !connected.load()) Sleep(10);
        if (stop.stop_requested()) return;

        DWORD worker_session = no_console_session;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &worker_session)) worker_session = no_console_session;
        const bool service_session = worker_session == 0;
        ConsoleNotifications notifications(service_session);
        UserAgentConnection agent;
        std::optional<LoginIdentity> login;
        std::optional<bool> lock_sent;
        std::optional<std::string> ready, request, disconnected_plugins;
        std::string outgoing;
        bool revoked{}, unlocked{}, lock_pending{}, failed{};
        Error login_error = Error::no_user_logged_in;
        ULONGLONG check_at{}, retry_at{}, ready_deadline{};
        UserBridgeReplies replies;
        const auto close = [&](DWORD grace_ms = 350) {
            agent.Close(grace_ms);
            lock_sent.reset();
            ready.reset();
            outgoing.clear();
        };
        const auto fail = [&] {
            // The agent can exit before WTS reports that the login ended.
            if (ready) disconnected_plugins = std::move(ready);
            close();
            failed = true;
        };
        const auto revoke = [&] {
            revoked = true;
            disconnected_plugins.reset();
            agent.Disconnect();
            if (login) {
                for (auto id : user_session_plugins) replies.Add(id, Error::user_logged_out);
            }
            replies.Flush(send);
            close();
            login_error = Error::no_user_logged_in;
        };

        while (!stop.stop_requested() && connected.load()) {
            const auto change = notifications.Read();
            const auto now = GetTickCount64();
            if (change.locked) lock_pending = true;
            if (change.unlocked) unlocked = *change.unlocked;
            const bool refresh_login = change.login_changed || now >= check_at;
            const auto console = refresh_login ? WTSGetActiveConsoleSessionId() : no_console_session;
            const bool console_changed = refresh_login && (service_session
                ? login && console != login->session
                : console != worker_session && (console != no_console_session || login));
            if (!revoked && (change.ended ||
                    worker_session == no_console_session || console_changed)) revoke();
            if (!revoked && refresh_login) {
                check_at = now + wts_check_ms;
                // A console worker stays in its own session. Session 0 can observe
                // the current console, but an established peer never adopts a different login.
                const auto target = service_session ? console : console == worker_session ? worker_session : no_console_session;
                auto current = QueryConsoleLogin(target);
                if (login && ((!current.identity && current.error == Error::no_user_logged_in) ||
                        (current.identity && current.identity != login))) {
                    revoke();
                } else if (!current.identity) {
                    login_error = current.error;
                    if (agent.pipe) fail();
                } else {
                    if (!login) notifications.SetLogin(current.identity);
                    login = current.identity;
                    login_error = Error::agent_offline;
                    const auto observed = ConsoleUnlocked(login->session);
                    if (unlocked && !observed) lock_pending = true;
                    if (!change.unlocked) unlocked = observed;
                    if (!agent.pipe && !failed && current.token && now >= retry_at) {
                        if (!agent.Open(current.token.get())) close(0);
                        const auto attempted_at = GetTickCount64();
                        ready_deadline = attempted_at + 700;
                        retry_at = attempted_at + 400;
                        // Recheck notifications and console identity before forwarding any plugin data.
                        check_at = 0;
                        continue;
                    }
                }
                if (disconnected_plugins) {
                    replies.AddForLoaded(*disconnected_plugins, Error::agent_offline);
                    disconnected_plugins.reset();
                }
            }
            if (overflow.exchange(false)) {
                fail();
            }
            if (agent.accept && (now >= ready_deadline ||
                    agent.Poll() == WinBridgeAccept::Status::rejected)) {
                close(0);
                retry_at = now + 400;
            }
            if (agent.transport && !ready && now >= ready_deadline) {
                // No plugin requests were forwarded before readiness.
                close(0);
                retry_at = now + 400;
            }

            if (lock_pending && !revoked) {
                const auto reject = [&](std::string_view id) { replies.Add(id, Error::desktop_locked); };
                pending.DropDesktopPackets(request, reject);
                const auto queued = DecodePluginPacket(outgoing);
                if (queued && UserSessionPluginNeedsUnlock(queued->id)) outgoing.clear();
            }
            if (auto& pipe = agent.transport) {
                if ((lock_pending || lock_sent != unlocked) && pipe->Write(EncodeUserBridgeLock(lock_pending ? false : unlocked))) {
                    lock_sent = lock_pending ? false : unlocked;
                    lock_pending = false;
                }
                const auto queued = DecodePluginPacket(outgoing);
                if (queued && UserSessionPluginNeedsUnlock(queued->id) && (!unlocked || lock_sent != unlocked)) outgoing.clear();
                if (!outgoing.empty() && send(outgoing)) outgoing.clear();
                for (unsigned i = 0; outgoing.empty() && i < 32; ++i) {
                    const auto bytes = pipe->Read();
                    if (!bytes) break;
                    const auto frame = DecodeUserBridgeFrame(*bytes);
                    if (!frame || frame->tag == UserBridgeTag::lock_state ||
                        (!ready && frame->tag != UserBridgeTag::agent_ready)) {
                        failed = true;
                        break;
                    }
                    if (frame->tag == UserBridgeTag::agent_ready) {
                        replies.UpdateLoaded(ready, frame->body);
                    } else if (const auto packet = DecodePluginPacket(frame->body);
                        !UserBridgePluginError(*packet, unlocked && lock_sent == true && !lock_pending, *ready) &&
                        !send(frame->body)) {
                        outgoing.assign(frame->body);
                    }
                }
                pipe->Writable();
                if (failed || !pipe->Good()) {
                    fail();
                }
            }

            for (unsigned i = 0; i < 32; ++i) {
                if (!request) request = pending.Pop();
                if (!request) break;
                const auto packet = DecodePluginPacket(*request);
                std::optional<Error> reason;
                if (revoked || !login) reason = login_error;
                else if (disconnected_plugins) break;
                else if (!unlocked && UserSessionPluginNeedsUnlock(packet->id)) reason = Error::desktop_locked;
                else if (agent.accept) break;
                else if (!agent.transport) reason = Error::agent_offline;
                else if (!ready || lock_pending || lock_sent != unlocked) break;
                else reason = UserBridgePluginError(*packet, unlocked, *ready);

                if (reason) {
                    if (IsUserBridgeRequest(*packet)) replies.Add(packet->id, *reason);
                } else if (!agent.transport->Write(EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, *request))) {
                    break;
                }
                request.reset();
            }
            replies.Flush(send);
            MsgWaitForMultipleObjectsEx(0, nullptr, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    }

    const Send send;
    UserBridgeQueue pending;
    std::atomic_bool connected{}, overflow{};
    std::jthread worker;
};

WinUserPluginBridge::WinUserPluginBridge(Send send) : impl_(std::make_unique<Impl>(std::move(send))) {}
WinUserPluginBridge::~WinUserPluginBridge() { Stop(); }

void WinUserPluginBridge::SetConnected(bool connected) noexcept { impl_->connected = connected; }

void WinUserPluginBridge::Stop() noexcept { impl_->Stop(); }

void WinUserPluginBridge::Receive(std::string_view frame) noexcept {
    const auto packet = DecodePluginPacket(frame);
    if (!impl_->connected.load() || !packet || !IsUserSessionPlugin(packet->id) || packet->type == "unavailable") return;
    try { if (!impl_->pending.Push(frame)) impl_->overflow = true; }
    catch (...) { impl_->overflow = true; }
}

} // namespace p2premote
