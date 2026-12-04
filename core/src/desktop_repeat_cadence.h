#pragma once

#include "desktop_refresh_cadence.h"

namespace p2premote {

class DesktopRepeatCadence {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr unsigned burst_frames = 3;
    // Give short pauses two ordinary repeats before the IDR can be attempted.
    static constexpr auto burst_interval = std::chrono::microseconds(55'000);
    static constexpr auto idle_interval = std::chrono::seconds(1);

    explicit DesktopRepeatCadence(bool enabled = desktop_static_refresh_enabled,
        std::chrono::microseconds minimum_interval = burst_interval) noexcept
        : repeat_interval_(std::max(minimum_interval, burst_interval)), enabled_(enabled) {}

    void Captured(Clock::time_point now) noexcept {
        if (!enabled_) return;
        repeated_ = 0;
        next_ = now + repeat_interval_;
    }

    std::optional<Clock::time_point> NextWake() const noexcept { return next_; }
    bool Due(Clock::time_point now) const noexcept { return next_ && now >= *next_; }
    bool InBurst() const noexcept { return repeated_ < burst_frames; }

    void Complete(Clock::time_point now, bool queued) noexcept {
        if (!Due(now)) return;
        if (!queued) repeated_ = burst_frames;
        else if (InBurst()) ++repeated_;
        next_ = now + (InBurst() ? repeat_interval_ : idle_interval);
    }

    void Reset() noexcept { next_.reset(); }

private:
    std::optional<Clock::time_point> next_;
    std::chrono::microseconds repeat_interval_;
    unsigned repeated_{};
    bool enabled_{};
};

} // namespace p2premote
