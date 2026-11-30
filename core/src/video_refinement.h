#pragma once

#include <chrono>

namespace p2premote {

// After motion stops, spend a bounded number of inter frames refining the
// last source image. Wait longer for the first repeat so ordinary animation
// and input frames take priority.
inline constexpr unsigned video_refinement_frames = 36;

constexpr std::chrono::milliseconds VideoRepeatInterval(unsigned remaining) noexcept {
    if (remaining == video_refinement_frames) return std::chrono::milliseconds(100);
    return std::chrono::milliseconds(remaining ? 33 : 900);
}

} // namespace p2premote
