#pragma once

#include <chrono>
#include <optional>

namespace p2premote {

class DesktopRefreshCadence {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto refinement_interval = std::chrono::milliseconds(40);
    static constexpr unsigned refinement_burst_frames = 8;
    static constexpr auto settled_keyframe_delay = std::chrono::milliseconds(100);
    static constexpr auto motion_gap = std::chrono::milliseconds(200);

    void SubmitCapture(Clock::time_point now, bool refine, bool large_change = false) noexcept {
        // Finish motion with a rapid burst of repeats before settling into idle heartbeats.
        if (!last_capture_ || now - *last_capture_ > motion_gap) {
            motion_frames_ = 1;
        } else if (motion_frames_ < 2) {
            ++motion_frames_;
        }
        if (refine && (motion_frames_ >= 2 || large_change)) {
            keyframe_pending_ = true;
        }
        last_capture_ = now;
        if (refine) refinements_ = refinement_burst_frames;
        last_submission_ = now;
    }

    bool Refining() const noexcept { return refinements_ != 0; }

    bool RepeatDue(Clock::time_point now) const noexcept {
        const auto interval = Refining() ? refinement_interval
                                         : std::chrono::milliseconds(900);
        return now - last_submission_ >= interval;
    }

    bool KeyframeDue(Clock::time_point now) const noexcept {
        return keyframe_pending_ && last_capture_ && now - *last_capture_ >= settled_keyframe_delay;
    }

    void SubmitRepeat(Clock::time_point now) noexcept {
        if (KeyframeDue(now)) {
            keyframe_pending_ = false;
            motion_frames_ = 0;
            last_capture_.reset();
        }
        if (refinements_) --refinements_;
        last_submission_ = now;
    }

    void Reset() noexcept { *this = {}; }

private:
    Clock::time_point last_submission_{};
    Clock::time_point motion_started_{};
    std::optional<Clock::time_point> last_capture_;
    unsigned refinements_{};
    unsigned motion_frames_{};
    bool keyframe_pending_{};
};

} // namespace p2premote
