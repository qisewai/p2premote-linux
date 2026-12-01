#pragma once

#include <p2premote/input_state.h>
#include <libei.h>
#include <linux/input-event-codes.h>
#include <mutex>
#include <systemd/sd-bus.h>

namespace p2premote::linux_host {

// Its D-Bus connection is to the compositor started for this virtual desktop.
class PlasmaInput final {
public:
    ~PlasmaInput();
    bool Start(const char* bus_address);
    bool Dispatch();
    bool IsAvailable() const noexcept;
    void Apply(const InputPacket& packet) noexcept;
    void ApplyCommand(const InputCommand& command) noexcept;
    void ReleaseAll() noexcept;

private:
    struct Device {
        ei_device* handle{};
        bool resumed{};
        void Set(ei_device* device);
        ~Device() { Set(nullptr); }
    };

    void Move(const InputPacket& packet);
    bool Key(std::uint16_t code, bool down);
    bool Button(std::uint16_t code, bool down);
    void Release();

    mutable std::mutex mutex_;
    sd_bus* bus_{};
    ei* context_{};
    Device pointer_, keyboard_;
    std::uint32_t emulation_sequence_{};
    PressedInput<KEY_MAX + 1> pressed_;
};

} // namespace p2premote::linux_host
