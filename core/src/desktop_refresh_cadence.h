#pragma once

#include <algorithm>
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
    // Leave room for the transport's 40 ms guard after a fresh submission.
    static constexpr auto capture_quiet_interval = std::chrono::milliseconds(45);
    static constexpr auto window = std::chrono::milliseconds(250);
    static constexpr auto first_keyframe_retry = std::chrono::milliseconds(320);
    static constexpr auto keyframe_retry_interval = std::chrono::milliseconds(240);
    static constexpr auto recovery_window = std::chrono::milliseconds(750);
    static constexpr auto late_retry = std::chrono::milliseconds(1050);
    static constexpr auto final_retry = std::chrono::milliseconds(1650);
    static constexpr auto late_recovery_window = std::chrono::milliseconds(1900);

    void SubmitCapture(Clock::time_point now, bool meaningful, bool large_change = false) noexcept {
        if (!enabled_) return;
        if (!meaningful) {
            // A small or unsampled update can be the start of new motion.
            // Defer an outstanding attempt without consuming it or starting a
            // new recovery window for every small change.
            if (due_) {
                if (now >= Deadline()) due_.reset();
                else *due_ = std::max(*due_, now + capture_quiet_interval);
            }
            return;
        }
        // Keep a broad change eligible through the smaller updates at the end of an animation.
        large_change_ = large_change || (large_change_ && now < motion_ + window);
        motion_ = now;
        due_ = now + interval;
        attempt_ = 1;
    }

    std::optional<Clock::time_point> NextWake() const noexcept { return due_; }

    bool RepeatDue(Clock::time_point now) const noexcept {
        return due_ && now >= *due_ && now < Deadline();
    }

    std::optional<DesktopRefreshRequest> TakeRepeat(Clock::time_point now) noexcept {
        if (!RepeatDue(now)) {
            if (due_ && now >= Deadline()) due_.reset();
            return std::nullopt;
        }
        const auto ordinary_deadline = motion_ + window;
        if (attempt_ <= 2 && now >= ordinary_deadline) {
            // Don't catch up missed ordinary refinements after their window.
            attempt_ = 3;
            due_ = motion_ + first_keyframe_retry;
            if (now < *due_) return std::nullopt;
        }
        if (attempt_ == 5 && now >= motion_ + final_retry) attempt_ = 6;
        const auto deadline = attempt_ <= 2 ? ordinary_deadline : Deadline();
        const DesktopRefreshRequest request{
            attempt_, attempt_ >= 2 && large_change_,
            static_cast<unsigned>(std::min(window, std::chrono::ceil<std::chrono::milliseconds>(deadline - now)).count()),
            attempt_ >= 2 && !large_change_};
        if (attempt_ == 1 && now + interval < ordinary_deadline) {
            due_ = now + interval;
            ++attempt_;
        } else if (attempt_ <= 2) {
            due_ = motion_ + first_keyframe_retry;
            attempt_ = 3;
        } else if (attempt_ == 3 && now + keyframe_retry_interval < deadline) {
            due_ = now + keyframe_retry_interval;
            ++attempt_;
        } else if (large_change_ && attempt_ <= 4) {
            due_ = motion_ + late_retry;
            attempt_ = 5;
        } else if (attempt_ == 5) {
            due_ = motion_ + final_retry;
            attempt_ = 6;
        } else {
            due_.reset();
        }
        return request;
    }

    void Reset() noexcept { *this = DesktopRefreshCadence(enabled_); }

private:
    Clock::time_point Deadline() const noexcept {
        return motion_ + (attempt_ > 4 ? late_recovery_window : recovery_window);
    }

    std::optional<Clock::time_point> due_;
    Clock::time_point motion_{};
    unsigned attempt_{};
    bool large_change_{};
    bool enabled_{};
};

} // namespace p2premote
