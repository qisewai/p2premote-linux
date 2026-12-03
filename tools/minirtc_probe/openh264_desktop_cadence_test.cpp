#include "openh264_encoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

namespace {

constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kDocumentHeight = 512;
constexpr int kFps = 60;
// Media budgets observed during TURN startup and early bandwidth probing.
constexpr int kStartupBitrate = 490'000;
constexpr int kRunningBitrate = 950'000;

std::vector<uint8_t> MakeDocument() {
    std::vector<uint8_t> document(kWidth * kDocumentHeight, 235);
    for (int y = 0; y < kDocumentHeight; ++y) {
        for (int x = 100; x < 1370; ++x) {
            const unsigned glyph = (x / 9) * 7919u + (y / 18) * 104729u;
            const bool ink = (((glyph ^ (glyph >> 7)) >> ((x % 9 + y % 18) % 23)) & 1) != 0;
            if (ink && x % 9 < 7 && y % 18 > 3 && y % 18 < 15) {
                document[y * kWidth + x] = 36;
            }
        }
    }
    return document;
}

}  // namespace

int main() {
    using namespace minirtc;
    OpenH264Encoder encoder(std::make_shared<SystemClock>());
    MediaCodecConfig config;
    config.init_width = kWidth;
    config.init_height = kHeight;
    config.init_bitrate = kStartupBitrate;
    config.max_frame_rate = kFps;
    config.video_content_type = VideoContentType::ScreenContent;
    config.video_degradation_preference = VideoDegradationPreference::MaintainResolution;
    if (encoder.Init(config) != 0) return 1;

    const auto document = MakeDocument();
    RawFrame frame(kWidth * kHeight * 3 / 2, kWidth, kHeight);
    std::fill_n(frame.MutableBuffer() + kWidth * kHeight, kWidth * kHeight / 2, 128);
    int last_output = -1;
    int longest_gap = 0;
    int output = 0;
    bool correct_size = true;
    bool first_frame_is_keyframe = false;
    for (int i = 0; i < 3 * kFps; ++i) {
        if (i == kFps && encoder.SetTargetBitrate(kRunningBitrate) != 0) return 1;
        for (int y = 0; y < kHeight; ++y) {
            const int document_row = (y + i * 16) % kDocumentHeight;
            std::copy_n(document.data() + document_row * kWidth, kWidth,
                        frame.MutableBuffer() + y * kWidth);
        }
        frame.SetCapturedTimestamp(1'000'000 + i * 1'000'000LL / kFps);
        if (encoder.Encode(frame, [&](const EncodedFrame& encoded) {
                if (output == 0) {
                    first_frame_is_keyframe = encoded.FrameType() == VideoFrameType::kVideoFrameKey;
                }
                correct_size &= encoded.EncodedWidth() == kWidth && encoded.EncodedHeight() == kHeight;
                longest_gap = std::max(longest_gap, i - last_output - 1);
                last_output = i;
                ++output;
                return 0;
            }) != 0) {
            return 1;
        }
    }
    longest_gap = std::max(longest_gap, 3 * kFps - last_output - 1);
    std::printf("OpenH264 desktop encoded %d frames, longest run of skips %d\n", output, longest_gap);
    if (!correct_size || !first_frame_is_keyframe || longest_gap >= kFps / 3) return 1;

    // Verify high-bandwidth desktop encoding: scroll then settle (matching DesktopRefreshCadence).
    OpenH264Encoder hq_encoder(std::make_shared<SystemClock>());
    MediaCodecConfig hq_config = config;
    hq_config.init_bitrate = 12'000'000;
    if (hq_encoder.Init(hq_config) != 0) return 1;
    int motion_idr_qp = 99;
    int min_static_qp = 99;
    int refresh_qp = 99;
    size_t refresh_bytes = 0;
    bool refresh_is_key = false;
    for (int i = 0; i < 15; ++i) {
        for (int y = 0; y < kHeight; ++y) {
            const int document_row = (y + i * 16) % kDocumentHeight;
            std::copy_n(document.data() + document_row * kWidth, kWidth,
                        frame.MutableBuffer() + y * kWidth);
        }
        frame.SetCapturedTimestamp(2'000'000 + i * 1'000'000LL / kFps);
        if (hq_encoder.Encode(frame, [&](const EncodedFrame& encoded) {
                if (i == 0 && encoded.QualityStats().HasQp()) {
                    motion_idr_qp = encoded.QualityStats().qp;
                }
                return 0;
            }) != 0) {
            return 1;
        }
    }
    for (int y = 0; y < kHeight; ++y) {
        std::copy_n(document.data() + (y % kDocumentHeight) * kWidth, kWidth,
                    frame.MutableBuffer() + y * kWidth);
    }
    const int64_t settled_base_us = 2'000'000 + 15 * 1'000'000LL / kFps;
    for (int i = 0; i < 8; ++i) {
        frame.SetCapturedTimestamp(settled_base_us + (i + 1) * 40'000LL);
        if (i == 2 && hq_encoder.ForceIdrForDesktopRefresh() != 0) return 1;
        if (hq_encoder.Encode(frame, [&](const EncodedFrame& encoded) {
                if (encoded.QualityStats().HasQp()) {
                    min_static_qp = std::min(min_static_qp, encoded.QualityStats().qp);
                }
                if (i == 2) {
                    refresh_is_key = encoded.FrameType() == VideoFrameType::kVideoFrameKey;
                    refresh_bytes = encoded.Size();
                    if (encoded.QualityStats().HasQp()) {
                        refresh_qp = encoded.QualityStats().qp;
                    }
                }
                return 0;
            }) != 0) {
            return 1;
        }
    }
    std::printf("OpenH264 12 Mbps settled check: motion_idr_qp=%d min_static_qp=%d refresh_key=%d refresh_qp=%d refresh_bytes=%zu\n",
                motion_idr_qp, min_static_qp, refresh_is_key ? 1 : 0, refresh_qp, refresh_bytes);
    return refresh_is_key && min_static_qp <= 14 && refresh_qp <= 24 ? 0 : 1;
}
