#pragma once

#include <chrono>

namespace p2premote {

// After motion stops, spend a bounded number of inter frames refining the
// last source image. Wait longer for the first repeat so ordinary animation
// and input frames take priority.
inline constexpr unsigned video_refinement_frames = 36;
inline constexpr std::chrono::milliseconds video_refinement_tick{33};
// A TURN recovery request can arrive several seconds after motion stops.
// Keep feeding the cached capture for a bounded 6.6 s window.
inline constexpr unsigned relay_refinement_frames = 100;
inline constexpr std::chrono::milliseconds relay_refinement_interval{66};

constexpr unsigned VideoRefinementFrames(bool relay) noexcept {
    return relay ? relay_refinement_frames : video_refinement_frames;
}

constexpr std::chrono::milliseconds VideoRepeatInterval(unsigned remaining, bool relay = false) noexcept {
    if (relay && remaining) return relay_refinement_interval;
    if (remaining == video_refinement_frames) return std::chrono::milliseconds(100);
    if (!remaining) return std::chrono::milliseconds(900);
    // Spend the final repeats farther apart so the encoder has bits for text
    // detail at low rates. Real captures interrupt refinement immediately.
    constexpr unsigned fast_repeats = 8;
    return remaining <= video_refinement_frames - fast_repeats ? std::chrono::milliseconds(100) : video_refinement_tick;
}

class VideoRefinementSchedule {
public:
    void Restart(bool relay) noexcept {
        relay_ = relay;
        remaining_ = VideoRefinementFrames(relay);
    }

    // ICE may select the relay after the last desktop change.
    bool UpdatePath(bool relay) noexcept {
        if (relay == relay_) return false;
        Restart(relay);
        return true;
    }

    auto Interval() const noexcept { return VideoRepeatInterval(remaining_, relay_); }
    bool Active() const noexcept { return remaining_ != 0; }
    void SubmittedRepeat() noexcept { if (remaining_) --remaining_; }
    void Stop() noexcept { remaining_ = 0; }

private:
    bool relay_{};
    unsigned remaining_{};
};

} // namespace p2premote
