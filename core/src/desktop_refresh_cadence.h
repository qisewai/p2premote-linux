#pragma once

#include <chrono>
#include <optional>

namespace p2premote {

#ifndef P2PREMOTE_DESKTOP_STATIC_REFRESH
#define P2PREMOTE_DESKTOP_STATIC_REFRESH 1
#endif
inline constexpr bool desktop_static_refresh_enabled = P2PREMOTE_DESKTOP_STATIC_REFRESH != 0;

struct DesktopRefreshRequest {
    unsigned attempt;
    bool allow_keyframe;
    unsigned remaining_ms;
    bool allow_for_high_compression{};
};

class DesktopRefreshCadence {
public:
    using Clock = std::chrono::steady_clock;
    explicit DesktopRefreshCadence(bool enabled = desktop_static_refresh_enabled) noexcept : enabled_(enabled) {}

    static constexpr auto interval = std::chrono::milliseconds(60);
    static constexpr auto window = std::chrono::milliseconds(250);

    void SubmitCapture(Clock::time_point now, bool meaningful, bool large_change = false) noexcept {
        if (!enabled_ || !meaningful) return;
        // Keep a broad change eligible through the smaller updates at the end of an animation.
        large_change_ = large_change || (large_change_ && deadline_ && now < *deadline_);
        due_ = now + interval;
        deadline_ = now + window;
        attempt_ = 1;
    }

    std::optional<Clock::time_point> NextWake() const noexcept { return due_; }

    bool RepeatDue(Clock::time_point now) const noexcept {
        return due_ && now >= *due_ && now < *deadline_;
    }

    std::optional<DesktopRefreshRequest> TakeRepeat(Clock::time_point now) noexcept {
        if (!RepeatDue(now)) {
            if (due_ && now >= *deadline_) due_.reset();
            return std::nullopt;
        }
        const DesktopRefreshRequest request{
            attempt_, attempt_ == 2 && large_change_,
            static_cast<unsigned>(std::chrono::ceil<std::chrono::milliseconds>(*deadline_ - now).count()),
            attempt_ == 2 && !large_change_};
        if (attempt_ == 1 && now + interval < *deadline_) {
            due_ = now + interval;
            ++attempt_;
        } else {
            due_.reset();
        }
        return request;
    }

    void Reset() noexcept { *this = DesktopRefreshCadence(enabled_); }

private:
    std::optional<Clock::time_point> due_;
    std::optional<Clock::time_point> deadline_;
    unsigned attempt_{};
    bool large_change_{};
    bool enabled_{};
};

} // namespace p2premote
