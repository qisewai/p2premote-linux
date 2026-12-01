#include "backend_factory.h"
#include "virtual_desktop.h"

#if P2PREMOTE_LINUX_HOST_X11
#include "x11_desktop_session.h"
#endif
#if P2PREMOTE_LINUX_HOST_WAYLAND
#include "wayland_desktop_session.h"
#include "wayland_portal.h"
#endif
#if P2PREMOTE_LINUX_HOST_KMS
#include "kms_desktop_session.h"
#endif
#include <unistd.h>

namespace p2premote::linux_host {

std::optional<BackendPreference> ParseBackend(std::string_view name) {
    if (name == "auto") return BackendPreference::automatic;
    if (name == "x11") return BackendPreference::x11;
    if (name == "x11-virtual") return BackendPreference::x11_virtual;
    if (name == "wayland-virtual") return BackendPreference::wayland_virtual;
    if (name == "virtual") return BackendPreference::virtual_desktop;
    if (name == "wayland") return BackendPreference::wayland;
    if (name == "kms") return BackendPreference::kms;
    return {};
}

BackendPreference ResolveBackend(BackendPreference preference) {
    return SelectDesktop(preference).backend;
}

DesktopSelection SelectDesktop(BackendPreference preference) {
    if (preference == BackendPreference::x11 || preference == BackendPreference::wayland ||
        IsVirtualBackend(preference)) return {preference, {}};
    auto target = ActiveUserDesktop();
    const auto server = target ? target->server : DisplayServer::unknown;
    const auto backend = preference == BackendPreference::automatic ? AutomaticBackend(server, geteuid() == 0) : preference;
    if (backend != BackendPreference::kms || server != DisplayServer::wayland) target.reset();
    return {backend, std::move(target)};
}

std::string_view BackendName(BackendPreference backend) noexcept {
    switch (backend) {
    case BackendPreference::automatic: return "auto";
    case BackendPreference::wayland: return "wayland";
    case BackendPreference::kms: return "kms";
    case BackendPreference::x11_virtual: return "x11-virtual";
    case BackendPreference::wayland_virtual: return "wayland-virtual";
    case BackendPreference::virtual_desktop: return "virtual";
    default: return "x11";
    }
}

BackendProbe ProbeDesktop(BackendPreference preference, [[maybe_unused]] std::string_view virtual_profile) {
    BackendProbe probe;
    probe.backend = SelectVirtualBackend(ResolveBackend(preference), virtual_profile);
    if (IsVirtualBackend(probe.backend)) {
        probe.reason = VirtualDesktopAvailability(probe.backend, virtual_profile);
        probe.built = probe.reason != "x11_virtual_backend_not_built" &&
            probe.reason != "wayland_virtual_backend_not_built";
        return probe;
    }
    if (probe.backend == BackendPreference::kms) {
#if P2PREMOTE_LINUX_HOST_KMS
        probe.built = true;
        const auto target = ActiveUserDesktop();
        probe.wayland_active = target && target->server == DisplayServer::wayland;
        probe.unlocked = probe.wayland_active && target->unlocked;
        probe.uinput_writable = access("/dev/uinput", W_OK) == 0;
        probe.reason = ProbeKmsDesktop(probe.wayland_active && probe.uinput_writable);
        probe.kms_available = probe.reason == "ready";
#else
        probe.reason = "kms_backend_not_built";
#endif
        return probe;
    }
    if (probe.backend == BackendPreference::wayland) {
#if P2PREMOTE_LINUX_HOST_WAYLAND
        probe.built = true;
        const auto target = CurrentWaylandDesktop();
        probe.wayland_active = target.has_value();
        probe.unlocked = target && target->unlocked;
        probe.portal_available = target && WaylandPortal{}.Open();
        probe.reason = !probe.wayland_active ? "waiting_wayland" : !probe.unlocked ? "wayland_locked" :
            !probe.portal_available ? "portal_unavailable" : "portal_available";
#else
        probe.reason = "wayland_backend_not_built";
#endif
        return probe;
    }
#if P2PREMOTE_LINUX_HOST_X11
    probe.built = true;
    probe.xorg_active = DiscoverActiveXorg().has_value();
    probe.uinput_writable = access("/dev/uinput", W_OK) == 0;
    probe.reason = !probe.xorg_active ? "waiting_xorg" : !probe.uinput_writable ? "input_unavailable" : "ready";
#else
    probe.reason = "x11_backend_not_built";
#endif
    return probe;
}

std::unique_ptr<DesktopSession> CreateDesktopSession(BackendPreference preference, [[maybe_unused]] unsigned fps,
    [[maybe_unused]] bool system_service) {
    const auto backend = ResolveBackend(preference);
    if (IsVirtualBackend(backend)) return {};
    if (backend == BackendPreference::kms) {
#if P2PREMOTE_LINUX_HOST_KMS
        return OpenKmsDesktop(fps, system_service);
#else
        return {};
#endif
    }
    if (backend == BackendPreference::wayland) {
#if P2PREMOTE_LINUX_HOST_WAYLAND
        return std::make_unique<WaylandDesktopSession>();
#else
        return {};
#endif
    }
#if P2PREMOTE_LINUX_HOST_X11
    return std::make_unique<X11DesktopSession>();
#else
    return {};
#endif
}

} // namespace p2premote::linux_host
