#pragma once

#include "desktop_session.h"

namespace p2premote::linux_host {

enum class BackendPreference { automatic, x11, wayland, kms, x11_virtual, wayland_virtual, virtual_desktop };

constexpr BackendPreference AutomaticBackend(DisplayServer server, bool privileged) noexcept {
    if (server == DisplayServer::wayland) {
        return privileged ? BackendPreference::kms : BackendPreference::wayland;
    }
    return BackendPreference::x11;
}

struct DesktopSelection {
    BackendPreference backend{BackendPreference::x11};
    std::optional<DesktopTarget> console;

    bool operator==(const DesktopSelection& other) const noexcept {
        if (backend != other.backend || console.has_value() != other.console.has_value()) return false;
        // Lock and unlock belong to the same KMS session.
        return !console || console->SameLogin(*other.console);
    }
};

struct BackendProbe {
    BackendPreference backend{BackendPreference::x11};
    bool built{};
    bool xorg_active{};
    bool uinput_writable{};
    bool wayland_active{};
    bool unlocked{};
    bool portal_available{};
    bool kms_available{};
    std::string_view reason;
};

std::optional<BackendPreference> ParseBackend(std::string_view name);
BackendPreference ResolveBackend(BackendPreference preference);
DesktopSelection SelectDesktop(BackendPreference preference);
std::string_view BackendName(BackendPreference backend) noexcept;
BackendProbe ProbeDesktop(BackendPreference preference, std::string_view virtual_profile = "auto");
std::unique_ptr<DesktopSession> CreateDesktopSession(BackendPreference preference, unsigned fps, bool system_service = false);

} // namespace p2premote::linux_host
