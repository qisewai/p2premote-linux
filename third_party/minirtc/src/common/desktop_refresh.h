#pragma once

#include <cstddef>
#include <cstdint>

namespace minirtc {

constexpr bool DesktopCaptureIsQuiet(int64_t capture_us, int64_t now_us) {
  return capture_us > 0 && now_us - capture_us >= 40'000;
}

struct DesktopRefreshSubmission {
  unsigned attempt = 0;
  bool allow_keyframe = false;
  unsigned remaining_ms = 0;
  bool allow_for_high_compression = false;
  // Internal retries carry the identity of the cached source and encoder.
  int64_t repair_source_us = 0;
  uint64_t repair_generation = 0;
  bool ordinary_repeat = false;

  explicit operator bool() const { return ordinary_repeat || attempt != 0; }
};

inline constexpr int64_t kDesktopLossRefreshWindowMs = 750;
inline constexpr int64_t kDesktopLossRefreshMinMediaBps = 750'000;
inline constexpr float kDesktopLossRefreshQp = 0.60f;

constexpr bool CanRecoverDesktopRefreshUnderLoss(
    DesktopRefreshSubmission refresh, std::size_t loss_tier,
    int64_t queue_ms, int64_t media_bps, float qp) {
  // A broad change on a drained link can recover inside its reduced allocation.
  // Do not add traffic under heavier loss or chase isolated small updates.
  return loss_tier == 1 && refresh.attempt == 3 && refresh.allow_keyframe &&
         queue_ms == 0 && media_bps >= kDesktopLossRefreshMinMediaBps &&
         qp >= kDesktopLossRefreshQp;
}

constexpr std::size_t DesktopReferenceBytes(unsigned attempt, int64_t media_bps) {
  const int budget_ms = attempt == 2 ? 200 : attempt == 3 ? 420 : 580;
  const auto bytes = media_bps * budget_ms / 8000;
  return static_cast<std::size_t>(bytes < 384'000 ? bytes : 384'000);
}

inline constexpr float kDesktopRepeatIdrMotionQp = 30.0f / 51.0f;
inline constexpr int64_t kDesktopRepeatIdrMotionQpMaxAgeUs = 250'000;

constexpr std::size_t DesktopRepeatIdrBudget(std::size_t loss_tier, int64_t queue_us,
                                            int64_t media_bps, float motion_peak_qp,
                                            int64_t high_qp_age_us) {
  if (loss_tier != 0 || queue_us != 0 || media_bps < 8'000'000 ||
      !(motion_peak_qp >= kDesktopRepeatIdrMotionQp) ||
      high_qp_age_us > kDesktopRepeatIdrMotionQpMaxAgeUs)
    return 0;
  return DesktopReferenceBytes(2, media_bps);
}

constexpr std::size_t ControlledDesktopReferenceBudget(DesktopRefreshSubmission refresh,
                                                      std::size_t loss_tier, int64_t queue_ms,
                                                      int64_t media_bps, float source_qp) {
  if (refresh.attempt < 2 || refresh.attempt > 6 || loss_tier > 1 ||
      queue_ms != 0 || media_bps < 1'000'000) return 0;
  if (!refresh.allow_keyframe && !(refresh.allow_for_high_compression && source_qp >= 0.70f)) return 0;
  // Broad motion can leave blurred reference pixels even when the final
  // inter frame reported a low QP. Try one bounded IDR when it settles.
  if (loss_tier == 1 && !CanRecoverDesktopRefreshUnderLoss(refresh, loss_tier, queue_ms, media_bps, source_qp))
    return 0;
  return DesktopReferenceBytes(refresh.attempt, media_bps);
}

// Spend at most this much idle media time on one measured reference. The
// second opportunity can use a little more time if the desktop stays still.
constexpr std::size_t SettledReferenceBudget(DesktopRefreshSubmission refresh,
                                            std::size_t loss_tier, int64_t queue_ms,
                                            int64_t media_bps, float source_qp) {
  if (refresh.attempt < 2 || refresh.attempt > 6 || loss_tier > 1 ||
      queue_ms != 0 || media_bps < 1'000'000 || source_qp < 0.60f ||
      !(refresh.allow_keyframe || (refresh.allow_for_high_compression && source_qp >= 0.80f))) return 0;
  if (refresh.attempt == 2 && (media_bps < 4'000'000 || source_qp < 0.67f)) return 0;
  if (refresh.attempt > 4 && !refresh.allow_keyframe) return 0;
  return DesktopReferenceBytes(refresh.attempt, media_bps);
}

constexpr bool SettledReferenceQualityImproved(unsigned attempt, float previous_qp, float qp) {
  // A merely less blurry early IDR must not consume the later recovery slot.
  const float max_qp = attempt == 2 ? 0.56f : attempt == 3 ? 0.60f : 1.0f;
  return qp >= 0 && qp <= max_qp && qp <= previous_qp - 0.08f;
}

constexpr bool DesktopKeyframeLostDetail(float reference_qp, float keyframe_qp) {
  return reference_qp >= 0 && keyframe_qp >= 0.60f && keyframe_qp >= reference_qp + 0.08f;
}

constexpr bool DesktopRefreshRequiresKeyframe(DesktopRefreshSubmission refresh,
                                              std::size_t loss_tier) {
  // After admission in tier 1, the first late attempt can still improve the
  // reference with a delta when a fresh IDR would exceed the send budget.
  return refresh.attempt > 2 && !(loss_tier == 1 && refresh.attempt == 3);
}

}  // namespace minirtc
