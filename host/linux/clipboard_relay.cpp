#include "clipboard_relay.h"
#include "clipboard_endpoint.h"
#include "user_plugin_bridge.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <poll.h>
#include <thread>
#include <utility>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

class ClipboardRelay final : public ClipboardBridge {
public:
    ClipboardRelay(Allowed allowed, CaptureTarget capture, Send send, FindLogin find_login, ConnectAgent connect,
        SetKeyboardLocks set_keyboard_locks);
    void Receive(std::string_view bytes) override;

private:
    void Run(std::stop_token stop, const Allowed& allowed, const CaptureTarget& capture, const Send& send,
        const FindLogin& find_login, const ConnectAgent& connect, const SetKeyboardLocks& set_keyboard_locks);
    UserBridgeQueue pending_;
    std::atomic_bool overflow_{};
    std::jthread worker_;
};

ClipboardRelay::ClipboardRelay(Allowed allowed, CaptureTarget capture, Send send, FindLogin find_login, ConnectAgent connect,
    SetKeyboardLocks set_keyboard_locks)
    : worker_([this, allowed = std::move(allowed), capture = std::move(capture), send = std::move(send),
        find_login = std::move(find_login), connect = std::move(connect),
        set_keyboard_locks = std::move(set_keyboard_locks)](std::stop_token stop) {
        try { Run(stop, allowed, capture, send, find_login, connect, set_keyboard_locks); } catch (...) {}
    }) {}

void ClipboardRelay::Receive(std::string_view bytes) {
    const auto msg = DecodePluginPacket(bytes);
    if (!msg || !IsUserSessionPlugin(msg->id) || msg->type == "unavailable") return;
    try { if (!pending_.Push(bytes)) overflow_ = true; }
    catch (...) { overflow_ = true; }
}

void ClipboardRelay::Run(std::stop_token stop, const Allowed& allowed, const CaptureTarget& capture, const Send& send,
    const FindLogin& find_login, const ConnectAgent& connect, const SetKeyboardLocks& set_keyboard_locks) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Error = UserBridgeError;
    struct Connection {
        int fd{-1};
        void Close() { if (fd >= 0) close(std::exchange(fd, -1)); }
        ~Connection() { Close(); }
    } connection;
    std::optional<DesktopTarget> login;
    std::optional<bool> sent_unlock;
    std::optional<std::string> ready, request, disconnected_plugins;
    std::string outgoing;
    bool revoked{}, failed{};
    bool was_unlocked{};
    auto check_at = Clock::time_point{};
    auto ready_deadline = Clock::time_point{};
    std::array<char, user_bridge_frame_limit> buffer;
    UserBridgeReplies replies;
    const auto reset = [&] {
        connection.Close();
        ready.reset();
        sent_unlock.reset();
        outgoing.clear();
    };
    const auto fail = [&] {
        // Logind can remove the login just after the agent's socket closes.
        // Close the transport now and classify the loss at the next login check.
        if (ready) disconnected_plugins = std::move(ready);
        reset();
        failed = true;
    };

    while (!stop.stop_requested()) {
        if (!allowed()) {
            reset();
            pending_.Clear();
            request.reset();
            check_at = {};
            std::this_thread::sleep_for(20ms);
            continue;
        }
        const auto now = Clock::now();
        if (!revoked && now >= check_at) {
            check_at = now + 100ms;
            const auto active = find_login();
            if (login && (!active || !active->logged_in() || !login->SameLogin(*active))) {
                reset();
                disconnected_plugins.reset();
                revoked = true;
                for (auto id : user_session_plugins) replies.Add(id, Error::user_logged_out);
            } else if (active && active->logged_in()) {
                login = active;
                if (disconnected_plugins) {
                    replies.AddForLoaded(*disconnected_plugins, Error::agent_offline);
                    disconnected_plugins.reset();
                }
                if (connection.fd < 0 && !failed) {
                    connection.fd = connect(*login);
                    if (connection.fd >= 0) ready_deadline = now + 600ms;
                }
            }
        }
        if (overflow_.exchange(false)) {
            fail();
        }
        if (connection.fd >= 0 && !ready && now >= ready_deadline) reset();

        const auto write = [&](std::string_view bytes) {
            const auto n = ::send(connection.fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n == static_cast<ssize_t>(bytes.size())) return true;
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
            fail();
            return false;
        };
        const bool unlocked = login && login->unlocked && capture().SameLogin(*login);
        if (was_unlocked && !unlocked) {
            const auto reject = [&](std::string_view id) { replies.Add(id, Error::desktop_locked); };
            pending_.DropDesktopPackets(request, reject);
        }
        was_unlocked = unlocked;
        if (connection.fd >= 0 && sent_unlock != unlocked && write(EncodeUserBridgeLock(unlocked))) {
            sent_unlock = unlocked;
        }
        if (!unlocked) {
            const auto packet = DecodePluginPacket(outgoing);
            if (packet && UserSessionPluginNeedsUnlock(packet->id)) outgoing.clear();
        }

        if (!outgoing.empty() && send(outgoing)) outgoing.clear();
        for (unsigned i = 0; connection.fd >= 0 && outgoing.empty() && i < 32; ++i) {
            const auto n = recv(connection.fd, buffer.data(), buffer.size(), MSG_TRUNC | MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            const auto frame = n > 0 && static_cast<std::size_t>(n) <= buffer.size()
                ? DecodeUserBridgeFrame({buffer.data(), static_cast<std::size_t>(n)}) : std::nullopt;
            if (!frame || frame->tag == UserBridgeTag::lock_state ||
                (!ready && frame->tag != UserBridgeTag::agent_ready)) {
                fail();
                break;
            }
            if (frame->tag == UserBridgeTag::agent_ready) {
                replies.UpdateLoaded(ready, frame->body);
            } else if (const auto packet = DecodePluginPacket(frame->body);
                !UserBridgePluginError(*packet, unlocked && sent_unlock == true, *ready) && !send(frame->body)) {
                outgoing.assign(frame->body);
            }
        }

        for (unsigned i = 0; i < 32; ++i) {
            if (!request) request = pending_.Pop();
            if (!request) break;
            const auto packet = DecodePluginPacket(*request);
            std::optional<Error> unavailable;
            if (revoked || !login) unavailable = Error::no_user_logged_in;
            else if (disconnected_plugins) break;
            else if (!unlocked && UserSessionPluginNeedsUnlock(packet->id)) unavailable = Error::desktop_locked;
            else if (connection.fd < 0) unavailable = Error::agent_offline;
            else if (!ready || sent_unlock != unlocked) break;
            else unavailable = UserBridgePluginError(*packet, unlocked, *ready);

            if (unavailable) {
                if (IsUserBridgeRequest(*packet)) replies.Add(packet->id, *unavailable);
            } else if (set_keyboard_locks && packet->id == "keyboard-sync" && packet->type == "state") {
                // A Wayland compositor owns the seat's lock state. The
                // XWayland clipboard agent still handles plugin negotiation.
                const auto state = packet->payload;
                if (state.size() == 3 && (state[0] == '0' || state[0] == '1') &&
                    (state[1] == '0' || state[1] == '1') &&
                    (state[2] == '0' || state[2] == '1' || state[2] == '-')) {
                    set_keyboard_locks(state[0] == '1', state[1] == '1');
                }
            } else if (!write(EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, *request))) {
                break;
            }
            request.reset();
        }
        replies.Flush(send);

        pollfd wait{connection.fd, outgoing.empty() ? short(POLLIN) : short(0), 0};
        if (poll(&wait, 1, 5) > 0 && (wait.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            fail();
        }
    }
}

} // namespace

std::unique_ptr<ClipboardBridge> CreateClipboardBridge(ClipboardBridge::Allowed allowed,
    ClipboardBridge::CaptureTarget capture, ClipboardBridge::Send send,
    ClipboardBridge::FindLogin find_login, ClipboardBridge::ConnectAgent connect, ClipboardBridge::SetKeyboardLocks set_keyboard_locks) {
    if (!connect) {
        std::error_code error;
        const auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
        const auto helper_image = error ? std::string{} : (exe.parent_path() / "p2premote_clipboard").string();
        connect = [helper_image](const DesktopTarget& login) {
            if (helper_image.empty()) return -1;
            const auto fd = OpenClipboardEndpoint(login, false);
            if (fd < 0 || ClipboardPeer(fd, login.uid, helper_image)) return fd;
            close(fd);
            return -1;
        };
    }
    return std::make_unique<ClipboardRelay>(std::move(allowed), std::move(capture), std::move(send),
        std::move(find_login), std::move(connect), std::move(set_keyboard_locks));
}

} // namespace p2premote::linux_host
