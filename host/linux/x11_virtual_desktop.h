#pragma once

#include "desktop_session.h"
#include "x11_shm_capturer.h"

#include <QProcess>
#include <QTemporaryDir>

namespace p2premote::linux_host {

// Owned by the foreground host process, outside its capture and input threads.
class X11VirtualDesktop final {
public:
    ~X11VirtualDesktop();

    static std::string_view Availability(std::string_view profile);
    bool Start(std::string_view profile);
    std::unique_ptr<DesktopSession> CreateSession() const;
    bool Running();
    bool UsesUbuntu() const noexcept { return ubuntu_; }

private:
    QTemporaryDir directory_;
    QProcess server_;
    QProcess desktop_;
    std::optional<ActiveXorgTarget> target_;
    bool ubuntu_{};
};

} // namespace p2premote::linux_host
