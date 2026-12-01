#pragma once

#include "virtual_desktop.h"

#include <QProcess>
#include <QTemporaryDir>

namespace p2premote::linux_host {

class PlasmaDesktop;

class PlasmaVirtualDesktop final : public VirtualDesktop {
public:
    PlasmaVirtualDesktop();
    ~PlasmaVirtualDesktop() override;

    static std::string_view Availability(std::string_view profile);
    bool Start(std::string_view profile) override;
    std::unique_ptr<DesktopSession> CreateSession() const override;
    bool Running() override;
    std::string_view Profile() const noexcept override { return "plasma"; }

private:
    QTemporaryDir directory_;
    QProcess bus_;
    QProcess pipewire_;
    QProcess wireplumber_;
    QProcess compositor_;
    std::shared_ptr<PlasmaDesktop> desktop_;
};

} // namespace p2premote::linux_host
