#include "clipboard_endpoint.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <utility>

namespace p2premote::linux_host {
namespace {
struct Fd {
    int value;
    ~Fd() {
        const auto error = errno;
        if (value >= 0) close(value);
        errno = error;
    }
};

std::string SocketName(const DesktopTarget& desktop) {
    if (!desktop.logged_in() || !desktop.uid ||
        desktop.session_id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos) return {};
    return "p2premote-agent." + desktop.session_id + ".sock";
}

int OpenRuntimeDirectory(const DesktopTarget& desktop) {
    if (desktop.runtime_dir != "/run/user/" + std::to_string(desktop.uid)) return -1;
    const int fd = open(desktop.runtime_dir.c_str(), O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st{};
    if (!fstat(fd, &st) && st.st_uid == desktop.uid && (st.st_mode & 07777) == 0700) return fd;
    close(fd);
    return -1;
}

bool OwnedSocket(int dir, const std::string& name, uid_t uid) {
    struct stat st{};
    return !fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) && S_ISSOCK(st.st_mode) &&
        st.st_uid == uid && (st.st_mode & 07777) == 0600;
}
}

int OpenClipboardEndpoint(const DesktopTarget& desktop, bool listen) {
    const auto name = SocketName(desktop);
    if (name.empty() || (listen && desktop.uid != geteuid())) return -1;
    const Fd dir{OpenRuntimeDirectory(desktop)};
    if (dir.value < 0) return -1;
    const auto path = "/proc/self/fd/" + std::to_string(dir.value) + "/" + name;
    sockaddr_un addr{};
    if (path.size() >= sizeof(addr.sun_path)) return -1;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    Fd fd{socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
    if (fd.value < 0) return -1;
    const auto* address = reinterpret_cast<const sockaddr*>(&addr);
    if (!listen) {
        if (!OwnedSocket(dir.value, name, desktop.uid) || connect(fd.value, address, size) != 0) return -1;
        return std::exchange(fd.value, -1);
    }

    // Serialize listener creation and stale socket removal for this login.
    if (flock(dir.value, LOCK_EX)) return -1;
    if (OwnedSocket(dir.value, name, desktop.uid)) {
        const Fd probe{socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
        if (probe.value < 0) return -1;
        if (connect(probe.value, address, size) == 0 || errno != ECONNREFUSED) {
            errno = EADDRINUSE;
            return -1;
        }
        if (unlinkat(dir.value, name.c_str(), 0)) return -1;
    }
    // The listener opens the endpoint before starting any Qt threads.
    const auto mask = umask(0177);
    const int bound = bind(fd.value, address, size);
    umask(mask);
    if (bound) return -1;
    if (::listen(fd.value, 16) == 0) return std::exchange(fd.value, -1);
    unlinkat(dir.value, name.c_str(), 0);
    return -1;
}

void RemoveClipboardEndpoint(const DesktopTarget& desktop) {
    const auto name = SocketName(desktop);
    const Fd dir{OpenRuntimeDirectory(desktop)};
    if (dir.value >= 0 && !name.empty() && desktop.uid == geteuid() && OwnedSocket(dir.value, name, desktop.uid)) {
        unlinkat(dir.value, name.c_str(), 0);
    }
}

bool ClipboardPeer(int fd, uid_t expected_user, const std::string& expected_image) {
    ucred credentials{};
    socklen_t size = sizeof(credentials);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) || credentials.uid != expected_user) return false;
    if (expected_image.empty()) return true;
    struct stat actual{}, registered{};
    const auto proc = "/proc/" + std::to_string(credentials.pid) + "/exe";
    return !stat(proc.c_str(), &actual) && !stat(expected_image.c_str(), &registered) &&
        actual.st_dev == registered.st_dev && actual.st_ino == registered.st_ino;
}
} // namespace p2premote::linux_host
