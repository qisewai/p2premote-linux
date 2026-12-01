#pragma once

#include "backend_factory.h"

class QProcess;
class QProcessEnvironment;

namespace p2premote::linux_host {

class VirtualDesktop {
public:
    virtual ~VirtualDesktop() = default;
    virtual bool Start(std::string_view profile) = 0;
    virtual std::unique_ptr<DesktopSession> CreateSession() const = 0;
    virtual bool Running() = 0;
    virtual std::string_view Profile() const noexcept = 0;
};

constexpr bool IsVirtualBackend(BackendPreference backend) noexcept {
    return backend == BackendPreference::virtual_desktop || backend == BackendPreference::x11_virtual ||
        backend == BackendPreference::wayland_virtual;
}

BackendPreference SelectVirtualBackend(BackendPreference backend, std::string_view profile);
std::string_view VirtualDesktopAvailability(BackendPreference backend, std::string_view profile);
std::unique_ptr<VirtualDesktop> CreateVirtualDesktop(BackendPreference backend);
void PrepareVirtualProcess(QProcess& process, const QProcessEnvironment& environment);
void StopVirtualProcess(QProcess& process);

} // namespace p2premote::linux_host
