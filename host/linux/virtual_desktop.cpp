#include "virtual_desktop.h"

#if P2PREMOTE_LINUX_HOST_VIRTUAL_X11
#include "x11_virtual_desktop.h"
#endif
#if P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND
#include "plasma_virtual_desktop.h"
#endif

#include <QProcess>
#include <csignal>
#include <sys/prctl.h>
#include <unistd.h>

namespace p2premote::linux_host {

BackendPreference SelectVirtualBackend(BackendPreference backend, std::string_view profile) {
    if (backend != BackendPreference::virtual_desktop) return backend;
    if (profile == "plasma") return BackendPreference::wayland_virtual;
    if (profile != "auto") return BackendPreference::x11_virtual;
    const bool plasma_ready = VirtualDesktopAvailability(BackendPreference::wayland_virtual, profile) == "ready";
    const auto desktops = qgetenv("XDG_CURRENT_DESKTOP").toUpper().split(':');
    const bool running_plasma = desktops.contains("KDE") && qgetenv("XDG_SESSION_TYPE") == "wayland";
    if (running_plasma && plasma_ready) {
        return BackendPreference::wayland_virtual;
    }
    if (VirtualDesktopAvailability(BackendPreference::x11_virtual, profile) == "ready") {
        return BackendPreference::x11_virtual;
    }
    return (plasma_ready || running_plasma) ? BackendPreference::wayland_virtual : BackendPreference::x11_virtual;
}

std::string_view VirtualDesktopAvailability(BackendPreference backend, [[maybe_unused]] std::string_view profile) {
    if (backend == BackendPreference::wayland_virtual) {
#if P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND
        return PlasmaVirtualDesktop::Availability(profile);
#else
        return "wayland_virtual_backend_not_built";
#endif
    }
#if P2PREMOTE_LINUX_HOST_VIRTUAL_X11
    return X11VirtualDesktop::Availability(profile);
#else
    return "x11_virtual_backend_not_built";
#endif
}

std::unique_ptr<VirtualDesktop> CreateVirtualDesktop(BackendPreference backend) {
    if (backend == BackendPreference::wayland_virtual) {
#if P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND
        return std::make_unique<PlasmaVirtualDesktop>();
#else
        return {};
#endif
    }
#if P2PREMOTE_LINUX_HOST_VIRTUAL_X11
    if (backend == BackendPreference::x11_virtual) return std::make_unique<X11VirtualDesktop>();
#endif
    return {};
}

void PrepareVirtualProcess(QProcess& process, const QProcessEnvironment& environment) {
    process.setProcessEnvironment(environment);
    process.setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession |
        QProcess::UnixProcessFlag::CloseFileDescriptors);
    const auto parent = getpid();
    process.setChildProcessModifier([parent] {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0 || getppid() != parent) _exit(127);
    });
    process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    process.setStandardInputFile(QProcess::nullDevice());
}

void StopVirtualProcess(QProcess& process) {
    const auto pid = process.processId();
    if (pid <= 0) return;
    kill(-pid, SIGTERM);
    if (!process.waitForFinished(1500)) {
        kill(-pid, SIGKILL);
        process.waitForFinished(1500);
    }
}

} // namespace p2premote::linux_host
