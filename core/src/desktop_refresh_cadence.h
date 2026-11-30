#pragma once

#include <chrono>
#include <optional>

namespace p2premote {

class DesktopRefreshCadence {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto refinement_interval = std::chrono::microseconds(1'000'000 / 15);

    void SubmitCapture(Clock::time_point now, bool refine) noexcept {
        // Finish motion with a short run of repeats before the idle heartbeat.
        if (!last_capture_ || now - *last_capture_ > std::chrono::milliseconds(150)) {
            motion_frames_ = 1;
            motion_started_ = now;
        } else if (motion_frames_ < 3) {
            ++motion_frames_;
        }
        if (motion_frames_ == 3 && now - motion_started_ >= std::chrono::milliseconds(100)) {
            keyframe_pending_ = true;
        }
        last_capture_ = now;
        if (refine) refinements_ = 6;
        last_submission_ = now;
    }

    bool Refining() const noexcept { return refinements_ != 0; }

    bool RepeatDue(Clock::time_point now) const noexcept {
        const auto interval = Refining() ? refinement_interval
                                         : std::chrono::milliseconds(900);
        return now - last_submission_ >= interval;
    }

    bool KeyframeDue(Clock::time_point now) const noexcept {
        return keyframe_pending_ && last_capture_ && now - *last_capture_ >= std::chrono::milliseconds(200);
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
