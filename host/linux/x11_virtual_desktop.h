#pragma once

#include "virtual_desktop.h"
#include "x11_shm_capturer.h"

#include <QProcess>
#include <QTemporaryDir>

namespace p2premote::linux_host {

// Owned by the foreground host process, outside its capture and input threads.
class X11VirtualDesktop final : public VirtualDesktop {
public:
    ~X11VirtualDesktop() override;

    static std::string_view Availability(std::string_view profile);
    bool Start(std::string_view profile) override;
    std::unique_ptr<DesktopSession> CreateSession() const override;
    bool Running() override;
    std::string_view Profile() const noexcept override { return profile_; }

private:
    QTemporaryDir directory_;
    QProcess server_;
    QProcess desktop_;
    std::optional<ActiveXorgTarget> target_;
    std::string_view profile_;
};

} // namespace p2premote::linux_host
