#ifndef MINIRTC_BITRATE_LIMITS_H_
#define MINIRTC_BITRATE_LIMITS_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {

inline constexpr int kDefaultMaxNetworkBitrateBps = 32'000'000;
inline constexpr int kDefaultMaxEncoderBitrateBps = 48'000'000;
inline constexpr int kMaxEncoderOvershootPercent = 50;

// Shared desktop H.264 compression and settled-recovery profile across platforms.
struct DesktopVideoProfile {
  static constexpr int kMinQp = 10;
  static constexpr int kMaxQp = 51;
  static constexpr int kPeakBitratePercent = 150;
  static constexpr int kLowBitrateVbvMs = 250;
  static constexpr int kHighBitrateVbvMs = 500;
  static constexpr int kHighBitrateThresholdBps = 4'000'000;
  static constexpr int kQualityVsSpeed = 80;
  static constexpr int kRefreshOpenH264Fps = 4;
  static constexpr int64_t kMaxHardwareSampleDurationUs = 250'000;
  static constexpr float kSettledKeyframeMinNormalizedQp = 0.36f;
  static constexpr float kSettledKeyframeSevereNormalizedQp = 0.65f;
  static constexpr int64_t kSettledKeyframeBudgetMs = 200;
  static constexpr int64_t kSettledKeyframeCooldownMs = 500;
  static constexpr int64_t kSettledKeyframeMaxQueueMs = 40;

  static constexpr int VbvBufferBytes(int bitrate_bps) {
    if (bitrate_bps <= 0) return 1;
    const int64_t vbv_ms = bitrate_bps >= kHighBitrateThresholdBps
                               ? kHighBitrateVbvMs
                               : kLowBitrateVbvMs;
    return static_cast<int>(
        std::max<int64_t>(1, static_cast<int64_t>(bitrate_bps) * vbv_ms / 8000));
  }

  static constexpr int VbvBufferBits(int bitrate_bps) {
    if (bitrate_bps <= 0) return 1;
    const int64_t vbv_ms = bitrate_bps >= kHighBitrateThresholdBps
                               ? kHighBitrateVbvMs
                               : kLowBitrateVbvMs;
    return static_cast<int>(
        std::max<int64_t>(1, static_cast<int64_t>(bitrate_bps) * vbv_ms / 1000));
  }

  static constexpr int PeakBitrateBps(int target_bps, int max_bps) {
    const int64_t peak =
        static_cast<int64_t>(target_bps) * kPeakBitratePercent / 100;
    return static_cast<int>(
        std::min<int64_t>(peak, static_cast<int64_t>(max_bps)));
  }
};

inline int ClampEncoderTargetBitrate(int bitrate, int max_bitrate) {
  return std::min(bitrate, max_bitrate);
}

inline int EncoderPeakBitrate(int target_bitrate, int max_bitrate) {
  const int64_t peak_bitrate =
      static_cast<int64_t>(target_bitrate) *
      (100 + kMaxEncoderOvershootPercent) / 100;
  return static_cast<int>(
      std::min<int64_t>(peak_bitrate, static_cast<int64_t>(max_bitrate)));
}

inline int EncoderOvershootPercent(int target_bitrate, int max_bitrate) {
  if (target_bitrate <= 0 || target_bitrate >= max_bitrate) {
    return 0;
  }
  const int64_t allowed_percent =
      static_cast<int64_t>(max_bitrate - target_bitrate) * 100 /
      target_bitrate;
  return static_cast<int>(std::min<int64_t>(
      allowed_percent, static_cast<int64_t>(kMaxEncoderOvershootPercent)));
}

}  // namespace minirtc

#endif  // MINIRTC_BITRATE_LIMITS_H_
