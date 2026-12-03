/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_FRAME_CADENCE_H_
#define _VIDEO_FRAME_CADENCE_H_

#include <algorithm>
#include <cstdint>
#include <limits>

namespace minirtc {

// Per-stream capture admission. Keep phase across small capture jitter, but
// do not accumulate a burst of overdue frames after capture pauses.
class VideoFrameCadence {
 public:
  // A sparse desktop refresh may immediately precede the first scroll frame.
  // Allow exactly one close pair, then anchor the normal cadence to motion.
  bool CanResumeDesktop(int64_t now_us) const {
    return resume_until_us_ != 0 && now_us <= resume_until_us_;
  }

  void SetFrameRateLimit(int limit) { frame_rate_limit_ = limit; }

  bool Accept(int64_t now_us, int frame_rate, bool resume_desktop = false) {
    const int64_t interval_us = 1000000 / std::min(frame_rate, frame_rate_limit_);
    const int64_t jitter_us = std::min<int64_t>(4000, interval_us / 4);
    if (resume_desktop) {
      resume_until_us_ = 0;
      next_frame_us_ = now_us + interval_us;
      return true;
    }
    if (now_us + jitter_us < next_frame_us_) return false;
    const bool sparse = next_frame_us_ && now_us >= next_frame_us_ + 2 * interval_us;
    resume_until_us_ = sparse ? now_us + interval_us + jitter_us : 0;
    next_frame_us_ =
        next_frame_us_ == 0
            ? now_us + interval_us
            : std::max(next_frame_us_ + interval_us, now_us + interval_us / 2);
    return true;
  }

 private:
  int frame_rate_limit_ = std::numeric_limits<int>::max();
  int64_t next_frame_us_ = 0;
  int64_t resume_until_us_ = 0;
};

}  // namespace minirtc

#endif
