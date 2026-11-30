#pragma once

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <systemd/sd-bus.h>

namespace p2premote::linux_host {

struct DesktopTarget;

struct PortalStream {
    std::uint32_t node{};
    int logical_width{};
    int logical_height{};
    bool keyboard{};
    bool pointer{};
};

// All calls, signal delivery and input notifications use the backend worker thread.
class WaylandPortal {
public:
    WaylandPortal() = default;
    ~WaylandPortal();
    WaylandPortal(const WaylandPortal&) = delete;
    WaylandPortal& operator=(const WaylandPortal&) = delete;

    bool Open();
    std::optional<PortalStream> Authorize(const DesktopTarget& target, std::stop_token stop);
    int OpenPipeWire();
    bool Dispatch();
    bool Closed() const noexcept { return closed_; }
    bool Denied() const noexcept { return denied_; }

    bool Move(std::uint32_t node, double x, double y);
    bool Button(int code, bool down);
    bool Scroll(int steps);
    bool Key(int code, bool down);

private:
    bool Notify(const char* method, const char* signature, ...);

    sd_bus* bus_{};
    sd_bus_slot* closed_listener_{};
    sd_bus_slot* owner_listener_{};
    std::string session_;
    bool closed_{};
    bool denied_{};
};

} // namespace p2premote::linux_host
