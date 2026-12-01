#include "clipboard_endpoint.h"
#include "clipboard_session.h"
#include "plugin_platform.h"
#include "plugin_staging.h"

#include <QApplication>

#include <systemd/sd-login.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <list>
#include <memory>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <vector>

using namespace p2premote;
using namespace p2premote::linux_host;

namespace {
volatile sig_atomic_t stopping = 0;

void StopListener(int) { stopping = 1; }

struct AgentSession {
    AgentSession(pid_t pid, int socket) : pid(pid), lifetime(static_cast<int>(syscall(SYS_pidfd_open, pid, 0))),
        staging(std::in_place, socket) {}
    ~AgentSession() { if (lifetime >= 0) close(lifetime); }

    pid_t pid;
    int lifetime;
    std::optional<PluginStagingSupervisor> staging;
};

std::optional<DesktopTarget> OwnDesktop() {
    const auto uid = geteuid();
    const char* display = getenv("DISPLAY");
    if (!uid || !display || !*display) return {};
    char* id{};
    if (sd_pid_get_session(0, &id) < 0) {
        if (const char* env = getenv("XDG_SESSION_ID"); env && *env) id = strdup(env);
        else if (sd_seat_get_active("seat0", &id, nullptr) < 0) return {};
    }
    const std::unique_ptr<char, decltype(&free)> session(id, free);
    uid_t owner{};
    unsigned vt{};
    if (!id || sd_session_get_uid(id, &owner) < 0 || owner != uid) return {};
    char* type{};
    if (sd_session_get_type(id, &type) < 0) return {};
    const std::unique_ptr<char, decltype(&free)> session_type(type, free);
    if (std::string_view(type) == "wayland") {
        const auto active = ActiveUserDesktop();
        const char* runtime = getenv("XDG_RUNTIME_DIR");
        const char* wayland = getenv("WAYLAND_DISPLAY");
        if (!active || active->server != DisplayServer::wayland || active->uid != uid ||
            active->session_id != id || !runtime || active->runtime_dir != runtime ||
            !wayland || !*wayland || display[0] != ':') return {};
        return active;
    }
    if (std::string_view(type) != "x11" || sd_session_get_vt(id, &vt) < 0 || !vt) return {};
    char* value{};
    if (sd_session_get_display(id, &value) < 0) {
        const char* local_vt = getenv("XDG_VTNR");
        if (!local_vt || std::to_string(vt) != local_vt) return {};
    } else {
        const std::unique_ptr<char, decltype(&free)> seat_display(value, free);
        const std::string name(display);
        if (name != value && name != std::string(value) + ".0") return {};
    }
    return DesktopTarget{DisplayServer::x11, uid, id, vt, "/run/user/" + std::to_string(uid), 1, true};
}
}

int main(int argc, char** argv) {
    const auto desktop = OwnDesktop();
    if (!desktop) return 0;
    const int listener = OpenClipboardEndpoint(*desktop, true);
    if (listener < 0) return errno == EADDRINUSE ? 0 : 1;
    std::error_code error;
    const auto directory = std::filesystem::read_symlink("/proc/self/exe", error).parent_path();
    if (error) {
        RemoveClipboardEndpoint(*desktop);
        close(listener);
        return 1;
    }
    const auto host = (directory / "p2premote_linux_host").string();
    // The idle listener owns no clipboard contents or mounts. Each accepted
    // connection gets its own Qt selection owner and FUSE lifetime.
    struct sigaction stop{};
    stop.sa_handler = StopListener;
    sigemptyset(&stop.sa_mask);
    sigaction(SIGTERM, &stop, nullptr);
    sigaction(SIGHUP, &stop, nullptr);
    struct sigaction children{};
    children.sa_handler = SIG_DFL;
    sigemptyset(&children.sa_mask);
    sigaction(SIGCHLD, &children, nullptr);
    std::list<AgentSession> agents;
    const auto login_exists = [&] {
        const auto* id = desktop->session_id.c_str();
        if (!desktop->vt) return sd_session_is_active(id) >= 0;
        unsigned vt{};
        return sd_session_get_vt(id, &vt) >= 0 && vt == desktop->vt;
    };
    while (!stopping && login_exists()) {
        std::erase_if(agents, [](const AgentSession& agent) {
            if (waitpid(agent.pid, nullptr, WNOHANG) != agent.pid) return false;
            cleanupExitedPluginClipboard(agent.pid);
            return true;
        });
        std::vector<pollfd> waiting{{listener, POLLIN, 0}};
        for (const auto& agent : agents) {
            waiting.push_back({agent.staging ? agent.staging->Socket() : -1, POLLIN, 0});
            waiting.push_back({agent.lifetime, POLLIN, 0});
        }
        if (poll(waiting.data(), waiting.size(), 2000) <= 0) continue;
        std::size_t index = 1;
        for (auto& agent : agents) {
            const auto io = waiting[index++].revents;
            const auto exited = waiting[index++].revents;
            if (agent.staging && (exited || (io && (!(io & POLLIN) || !agent.staging->Receive())))) {
                agent.staging.reset();
            }
        }
        if (stopping || !(waiting.front().revents & POLLIN)) continue;
        const int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) continue;
        const auto active = ActiveUserDesktop();
        if ((!ClipboardPeer(fd, 0, {}) && !ClipboardPeer(fd, desktop->uid, host)) ||
            !active || !active->logged_in() || !active->SameLogin(*desktop)) {
            close(fd);
            continue;
        }
        int handles[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handles)) {
            close(fd);
            continue;
        }
        const auto child = fork();
        if (child == 0) {
            close(listener);
            close(handles[0]);
            for (const auto& agent : agents) {
                if (agent.lifetime >= 0) close(agent.lifetime);
                if (agent.staging) agent.staging->CloseInheritedHandles();
            }
            SetPluginStagingSocket(handles[1]);
            const int rc = [&] {
                // The compositor bridges its clipboard to XWayland, including
                // selection changes while this windowless agent has no focus.
                if (desktop->server == DisplayServer::wayland) qputenv("QT_QPA_PLATFORM", "xcb");
                QApplication app(argc, argv);
                return RunHostClipboardSession(app, fd);
            }();
            close(handles[1]);
            close(fd);
            _exit(rc);
        }
        close(handles[1]);
        if (child > 0) agents.emplace_back(child, handles[0]);
        else close(handles[0]);
        close(fd);
    }
    RemoveClipboardEndpoint(*desktop);
    close(listener);
    return 0;
}
