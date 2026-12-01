#include "plasma_input.h"
#include "linux_key_map.h"

#include <bit>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

constexpr std::uint16_t buttons[]{0, BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};

} // namespace

void PlasmaInput::Device::Set(ei_device* device) {
    if (handle) ei_device_unref(handle);
    handle = device ? ei_device_ref(device) : nullptr;
    resumed = false;
}

PlasmaInput::~PlasmaInput() {
    ReleaseAll();
    keyboard_.Set(nullptr);
    pointer_.Set(nullptr);
    if (context_) ei_unref(context_);
    if (bus_) sd_bus_unref(bus_);
}

bool PlasmaInput::Start(const char* bus_address) {
    if (sd_bus_new(&bus_) < 0 || sd_bus_set_address(bus_, bus_address) < 0 ||
        sd_bus_set_bus_client(bus_, true) < 0 || sd_bus_start(bus_) < 0 ||
        sd_bus_set_method_call_timeout(bus_, 3'000'000) < 0) return false;

    sd_bus_message* response{};
    constexpr int keyboard_and_pointer = 3;
    const int result = sd_bus_call_method(bus_, "org.kde.KWin", "/org/kde/KWin/EIS/RemoteDesktop",
        "org.kde.KWin.EIS.RemoteDesktop", "connectToEIS", nullptr, &response, "i", keyboard_and_pointer);
    const std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)> reply(response, &sd_bus_message_unref);
    int borrowed_fd{}, cookie{};
    if (result < 0 || sd_bus_message_read(reply.get(), "hi", &borrowed_fd, &cookie) <= 0) return false;
    context_ = ei_new_sender(nullptr);
    if (!context_) return false;
    ei_configure_name(context_, "P2P Remote independent desktop");
    const auto fd = fcntl(borrowed_fd, F_DUPFD_CLOEXEC, 0);
    return fd >= 0 && ei_setup_backend_fd(context_, fd) == 0;
}

bool PlasmaInput::Dispatch() {
    const std::lock_guard lock(mutex_);
    ei_dispatch(context_);
    while (auto* next = ei_get_event(context_)) {
        const std::unique_ptr<ei_event, decltype(&ei_event_unref)> event(next, &ei_event_unref);
        auto* device = ei_event_get_device(next);
        switch (ei_event_get_type(next)) {
        case EI_EVENT_DISCONNECT:
            keyboard_.Set(nullptr);
            pointer_.Set(nullptr);
            pressed_ = {};
            return false;
        case EI_EVENT_SEAT_ADDED:
            ei_seat_bind_capabilities(ei_event_get_seat(next), EI_DEVICE_CAP_KEYBOARD,
                EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, nullptr);
            break;
        case EI_EVENT_DEVICE_ADDED:
            if (ei_device_has_capability(device, EI_DEVICE_CAP_KEYBOARD)) keyboard_.Set(device);
            if (ei_device_has_capability(device, EI_DEVICE_CAP_POINTER_ABSOLUTE) &&
                ei_device_has_capability(device, EI_DEVICE_CAP_BUTTON) &&
                ei_device_has_capability(device, EI_DEVICE_CAP_SCROLL)) pointer_.Set(device);
            break;
        case EI_EVENT_DEVICE_PAUSED:
        case EI_EVENT_DEVICE_REMOVED:
            if (keyboard_.handle == device) {
                if (ei_event_get_type(next) == EI_EVENT_DEVICE_REMOVED) keyboard_.Set(nullptr);
                keyboard_.resumed = false;
                pressed_.keys.reset();
            }
            if (pointer_.handle == device) {
                if (ei_event_get_type(next) == EI_EVENT_DEVICE_REMOVED) pointer_.Set(nullptr);
                pointer_.resumed = false;
                pressed_.buttons.reset();
            }
            break;
        case EI_EVENT_DEVICE_RESUMED:
            if (keyboard_.handle == device || pointer_.handle == device) {
                ei_device_start_emulating(device, ++emulation_sequence_);
                if (keyboard_.handle == device) keyboard_.resumed = true;
                if (pointer_.handle == device) pointer_.resumed = true;
            }
            break;
        default:
            break;
        }
    }
    return true;
}

bool PlasmaInput::IsAvailable() const noexcept {
    const std::lock_guard lock(mutex_);
    return keyboard_.resumed && pointer_.resumed;
}

void PlasmaInput::Move(const InputPacket& packet) {
    auto* region = ei_device_get_region(pointer_.handle, 0);
    if (!region || !ei_region_get_width(region) || !ei_region_get_height(region)) return;
    const auto x = ei_region_get_x(region) + (ei_region_get_width(region) - 1) * (packet.x / 65535.0);
    const auto y = ei_region_get_y(region) + (ei_region_get_height(region) - 1) * (packet.y / 65535.0);
    ei_device_pointer_motion_absolute(pointer_.handle, x, y);
    ei_device_frame(pointer_.handle, ei_now(context_));
}

bool PlasmaInput::Key(std::uint16_t code, bool down) {
    if (!keyboard_.resumed || !code || code >= pressed_.keys.size()) return false;
    ei_device_keyboard_key(keyboard_.handle, code, down);
    ei_device_frame(keyboard_.handle, ei_now(context_));
    return true;
}

bool PlasmaInput::Button(std::uint16_t code, bool down) {
    if (!pointer_.resumed || !code || code >= std::size(buttons)) return false;
    ei_device_button_button(pointer_.handle, buttons[code], down);
    ei_device_frame(pointer_.handle, ei_now(context_));
    return true;
}

void PlasmaInput::Apply(const InputPacket& packet) noexcept {
    const std::lock_guard lock(mutex_);
    if (!keyboard_.resumed || !pointer_.resumed) return;
    switch (packet.kind) {
    case InputKind::move:
        Move(packet);
        break;
    case InputKind::button_down:
    case InputKind::button_up: {
        const auto code = packet.code;
        const bool down = packet.kind == InputKind::button_down;
        if (!code || code >= std::size(buttons) || pressed_.buttons.test(code) == down) break;
        Move(packet);
        if (Button(code, down)) pressed_.buttons.set(code, down);
        break;
    }
    case InputKind::wheel:
        Move(packet);
        ei_device_scroll_discrete(pointer_.handle, 0, -static_cast<int>(std::bit_cast<std::int16_t>(packet.code)));
        ei_device_frame(pointer_.handle, ei_now(context_));
        break;
    case InputKind::key_down:
    case InputKind::key_up: {
        const auto code = Ps2ScancodeToLinuxKey(packet.code);
        const bool down = packet.kind == InputKind::key_down;
        if (code && code < pressed_.keys.size() && pressed_.keys.test(code) != down && Key(code, down)) {
            pressed_.keys.set(code, down);
        }
        break;
    }
    case InputKind::reset:
        Release();
        break;
    default:
        break;
    }
}

void PlasmaInput::ApplyCommand(const InputCommand& command) noexcept {
    const std::lock_guard lock(mutex_);
    if (!keyboard_.resumed) return;
    if (command.kind == InputCommandKind::text) {
        for (const auto unit : command.units) {
            const auto [key, shift] = TextUnitToLinuxKey(unit);
            if (!key || pressed_.keys.test(key)) continue;
            const bool temporary_shift = shift && !pressed_.keys.test(KEY_LEFTSHIFT) &&
                !pressed_.keys.test(KEY_RIGHTSHIFT) && Key(KEY_LEFTSHIFT, true);
            if (Key(key, true)) Key(key, false);
            if (temporary_shift) Key(KEY_LEFTSHIFT, false);
        }
    } else if (command.kind == InputCommandKind::shortcut && command.units.size() <= shortcut_limit) {
        std::array<std::uint16_t, shortcut_limit> keys{};
        for (std::size_t i = 0; i < command.units.size(); ++i) {
            keys[i] = WindowsVkToLinuxKey(command.units[i]);
            if (!keys[i] || keys[i] >= pressed_.keys.size()) return;
        }
        std::size_t count{};
        for (std::size_t i = 0; i < command.units.size(); ++i) {
            const auto key = keys[i];
            if (!pressed_.keys.test(key) && Key(key, true)) {
                pressed_.keys.set(key);
                keys[count++] = key;
            }
        }
        while (count) {
            const auto key = keys[--count];
            if (Key(key, false)) pressed_.keys.reset(key);
        }
    }
}

void PlasmaInput::Release() {
    pressed_.ReleaseKeys([this](std::uint16_t code) { return Key(code, false); });
    pressed_.ReleaseButtons([this](std::uint16_t code) { return Button(code, false); });
}

void PlasmaInput::ReleaseAll() noexcept {
    const std::lock_guard lock(mutex_);
    Release();
}

} // namespace p2premote::linux_host
