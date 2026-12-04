#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace minirtc {

inline constexpr float kDesktopRepeatIdrMotionQp = 30.0f / 51.0f;
inline constexpr int64_t kDesktopRepeatIdrMotionQpMaxAgeUs = 250'000;

constexpr std::size_t DesktopRepeatIdrBudget(std::size_t loss_tier, int64_t queue_us,
                                            int64_t media_bps, float motion_peak_qp,
                                            int64_t high_qp_age_us) {
  if (loss_tier != 0 || queue_us != 0 || media_bps < 8'000'000 ||
      !(motion_peak_qp >= kDesktopRepeatIdrMotionQp) ||
      high_qp_age_us > kDesktopRepeatIdrMotionQpMaxAgeUs)
    return 0;
  // Cap one reference at 200 ms of media allocation and 384 KB.
  return static_cast<std::size_t>(std::min<int64_t>(media_bps / 40, 384'000));
}

}  // namespace minirtc
