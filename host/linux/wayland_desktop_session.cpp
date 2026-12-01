#include "wayland_desktop_session.h"

#include "linux_key_map.h"
#include "pipewire_capture.h"
#include "wayland_portal.h"

#include <p2premote/input_state.h>

#include <bit>
#include <iostream>
#include <linux/input-event-codes.h>
#include <type_traits>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr std::size_t max_pending = 128;
constexpr int wheel_delta = 120;
constexpr int buttons[]{0, BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};

class PortalInput {
public:
    PortalInput(WaylandPortal& portal, PortalStream stream, LatestFrameSlot& frames)
        : portal_(portal), stream_(stream), frames_(frames) {}

    void Apply(const InputPacket& packet) {
        switch (packet.kind) {
        case InputKind::move:
            Move(packet);
            break;
        case InputKind::button_down:
        case InputKind::button_up: {
            const auto code = packet.code;
            const bool down = packet.kind == InputKind::button_down;
            if (code == 0 || code >= std::size(buttons) || pressed_.buttons.test(code) == down) break;
            const bool positioned = Move(packet);
            if ((positioned || !down) && portal_.Button(buttons[code], down)) pressed_.buttons.set(code, down);
            break;
        }
        case InputKind::wheel:
            if (Move(packet)) {
                wheel_ += std::bit_cast<std::int16_t>(packet.code);
                const int steps = wheel_ / wheel_delta;
                if (steps && portal_.Scroll(-steps)) wheel_ %= wheel_delta;
            }
            break;
        case InputKind::key_down:
        case InputKind::key_up:
            Key(Ps2ScancodeToLinuxKey(packet.code), packet.kind == InputKind::key_down);
            break;
        default:
            break;
        }
    }

    void Apply(const InputCommand& command) {
        if (command.kind == InputCommandKind::text) {
            for (const auto unit : command.units) {
                const auto [key, shift] = TextUnitToLinuxKey(unit);
                if (!key || pressed_.keys.test(key)) continue;
                const bool temporary_shift = shift && !pressed_.keys.test(KEY_LEFTSHIFT) &&
                    !pressed_.keys.test(KEY_RIGHTSHIFT) && Key(KEY_LEFTSHIFT, true);
                if (Key(key, true)) Key(key, false);
                if (temporary_shift) Key(KEY_LEFTSHIFT, false);
            }
            return;
        }
        if (command.kind != InputCommandKind::shortcut || command.units.size() > shortcut_limit) return;
        std::array<std::uint16_t, shortcut_limit> keys{};
        for (std::size_t i = 0; i < command.units.size(); ++i) {
            keys[i] = WindowsVkToLinuxKey(command.units[i]);
            if (!keys[i] || keys[i] >= pressed_.keys.size()) return;
        }
        std::array<std::uint16_t, shortcut_limit> temporary{};
        std::size_t count{};
        for (std::size_t i = 0; i < command.units.size(); ++i) {
            if (!pressed_.keys.test(keys[i]) && Key(keys[i], true)) temporary[count++] = keys[i];
        }
        while (count) Key(temporary[--count], false);
    }

    void Release() {
        pressed_.ReleaseKeys([this](std::uint16_t code) { return portal_.Key(code, false); });
        pressed_.ReleaseButtons([this](std::uint16_t code) { return portal_.Button(buttons[code], false); });
        wheel_ = 0;
    }

private:
    bool Move(const InputPacket& packet) {
        int width = stream_.logical_width;
        int height = stream_.logical_height;
        if (width <= 0 || height <= 0) {
            const auto frame = frames_.Acquire();
            if (!frame) return false;
            width = frame->width;
            height = frame->height;
        }
        return portal_.Move(stream_.node, (width - 1) * (packet.x / 65535.0), (height - 1) * (packet.y / 65535.0));
    }

    bool Key(std::uint16_t code, bool down) {
        if (!code || code >= pressed_.keys.size() || pressed_.keys.test(code) == down || !portal_.Key(code, down)) {
            return false;
        }
        pressed_.keys.set(code, down);
        return true;
    }

    WaylandPortal& portal_;
    PortalStream stream_;
    LatestFrameSlot& frames_;
    PressedInput<KEY_MAX + 1> pressed_;
    int wheel_{};
};

} // namespace

std::optional<DesktopTarget> CurrentWaylandDesktop() {
    const auto uid = geteuid();
    auto active = uid ? ActiveUserDesktop() : std::nullopt;
    if (!active || active->server != DisplayServer::wayland || active->uid != uid) return {};
    return active;
}

bool WaylandDesktopSession::Start() {
    if (worker_.joinable()) return false;
    auto target = CurrentWaylandDesktop();
    if (!target || !target->valid()) {
        std::cerr << "[host] An unlocked Wayland desktop owned by the current user is required\n";
        return false;
    }
    target_ = std::move(*target);
    state_.store(DesktopSessionState::waiting_permission, std::memory_order_release);
    worker_ = std::jthread([this](std::stop_token stop) {
        try { Run(stop); }
        catch (...) {
            state_.store(DesktopSessionState::error, std::memory_order_release);
            frames_.Clear();
        }
    });
    return true;
}

void WaylandDesktopSession::Stop() noexcept {
    if (!worker_.joinable()) return;
    state_.store(DesktopSessionState::idle, std::memory_order_release);
    worker_.request_stop();
    worker_.join();
    control_.store(false, std::memory_order_release);
    state_.store(DesktopSessionState::idle, std::memory_order_release);
}

bool WaylandDesktopSession::WaitForActivity(std::chrono::microseconds timeout, std::stop_token stop) {
    return frames_.Wait(timeout, stop);
}

std::optional<VideoFrameView> WaylandDesktopSession::AcquireLatestFrame() {
    auto frame = frames_.Acquire();
    return frame && IsFrameCurrent(*frame) ? std::move(frame) : std::nullopt;
}

bool WaylandDesktopSession::IsFrameCurrent(const VideoFrameView& frame) const {
    return State() == DesktopSessionState::ready && frame.desktop_epoch == target_.epoch;
}

DesktopTarget WaylandDesktopSession::Target() const {
    return State() == DesktopSessionState::ready ? target_ : DesktopTarget{};
}

bool WaylandDesktopSession::IsAvailable() const noexcept {
    return State() == DesktopSessionState::ready && control_.load(std::memory_order_acquire);
}

void WaylandDesktopSession::Queue(const auto& input) noexcept {
    if (!IsAvailable()) return;
    const std::lock_guard lock(input_mutex_);
    if (!IsAvailable()) return;
    try {
        if constexpr (std::is_same_v<std::decay_t<decltype(input)>, InputPacket>) {
            if (input.kind == InputKind::move && !pending_.empty()) {
                auto* previous = std::get_if<InputPacket>(&pending_.back());
                if (previous && previous->kind == InputKind::move) {
                    *previous = input;
                    return;
                }
            }
        }
        if (pending_.size() < max_pending) {
            pending_.emplace_back(input);
            input_ready_.notify_one();
            return;
        }
    } catch (...) {}
    pending_.clear();
    ++input_generation_;
    release_pending_ = true;
    input_ready_.notify_one();
}

void WaylandDesktopSession::Apply(const InputPacket& packet) noexcept {
    if (packet.kind == InputKind::reset) ReleaseAll();
    else Queue(packet);
}

void WaylandDesktopSession::ApplyCommand(const InputCommand& command) noexcept {
    Queue(command);
}

void WaylandDesktopSession::ReleaseAll() noexcept {
    const std::lock_guard lock(input_mutex_);
    pending_.clear();
    ++input_generation_;
    release_pending_ = true;
    input_ready_.notify_one();
}

void WaylandDesktopSession::Run(std::stop_token stop) {
    WaylandPortal portal;
    PipeWireCapture capture(frames_);
    std::cout << "[host] Waiting for Wayland Portal screen-sharing permission\n" << std::flush;
    const auto stream = portal.Authorize(target_, stop);
    if (!stream || stop.stop_requested() || !capture.Start(portal.OpenPipeWire(), stream->node, target_.epoch)) {
        state_.store(portal.Denied() || portal.Closed() ? DesktopSessionState::revoked : DesktopSessionState::error,
            std::memory_order_release);
        if (!stop.stop_requested()) std::cerr << "[host] Wayland Portal or PipeWire could not start screen sharing\n";
        return;
    }
    PortalInput input(portal, *stream, frames_);
    state_.store(DesktopSessionState::waiting_desktop, std::memory_order_release);
    auto recheck = Clock::now();
    const auto frame_deadline = recheck + 8s;
    bool ready{};
    std::deque<PendingInput> batch;
    while (!stop.stop_requested() && !capture.Failed() && portal.Dispatch()) {
        const auto now = Clock::now();
        if (now >= recheck) {
            const auto current = CurrentWaylandDesktop();
            if (!current || !current->valid() || !current->SameLogin(target_)) break;
            recheck = now + 150ms;
        }
        if (!ready) {
            ready = frames_.Acquire().has_value();
            if (ready) {
                control_.store(stream->keyboard && stream->pointer, std::memory_order_release);
                state_.store(DesktopSessionState::ready, std::memory_order_release);
                std::cout << "[host] Wayland screen sharing ready (input="
                          << (IsAvailable() ? "enabled" : "view only") << ")\n" << std::flush;
            } else if (now >= frame_deadline) {
                std::cerr << "[host] No frames received from the Wayland PipeWire stream\n";
                break;
            }
        }
        bool release{};
        std::uint64_t generation{};
        {
            std::unique_lock lock(input_mutex_);
            input_ready_.wait_for(lock, stop, 10ms, [this] { return !pending_.empty() || release_pending_; });
            pending_.swap(batch);
            release = std::exchange(release_pending_, false);
            generation = input_generation_.load();
        }
        if (stop.stop_requested()) break;
        if (release) input.Release();
        for (const auto& event : batch) {
            if (stop.stop_requested() || generation != input_generation_.load()) break;
            std::visit([&](const auto& value) { input.Apply(value); }, event);
        }
        batch.clear();
    }

    state_.store(ready || portal.Closed() ? DesktopSessionState::revoked : DesktopSessionState::error,
        std::memory_order_release);
    control_.store(false, std::memory_order_release);
    capture.Stop();
    input.Release();
    if (!stop.stop_requested()) std::cerr << "[host] Wayland screen sharing stopped; reopen to authorize again\n";
}

} // namespace p2premote::linux_host
