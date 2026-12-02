#pragma once

#include "desktop_refresh_cadence.h"
#include "video_frame_conversion.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

namespace p2premote::linux_host {

enum class FrameSubmission { skip, convert, repeat };

class VideoFrameCadence {
public:
    using Clock = DesktopRefreshCadence::Clock;

    FrameSubmission Next(const VideoFrameView& frame, int width, int height, Clock::time_point now) {
        if (!ValidFrame(frame)) return FrameSubmission::skip;
        const bool planar = frame.format == VideoPixelFormat::nv12;
        const bool ignore_alpha = frame.format == VideoPixelFormat::bgrx32;
        const int row_bytes = frame.width * (planar ? 1 : 4);
        const auto luma_size = static_cast<std::size_t>(row_bytes) * frame.height;
        const auto size = luma_size + (planar ? luma_size / 2 : 0);
        const bool tracks_changes = frame.tracks_changes && frame.sequence;
        const bool same_layout = source_width_ == frame.width && source_height_ == frame.height && format_ == frame.format &&
            output_width_ == width && output_height_ == height && local_cursor_ == frame.local_cursor;
        const bool same_content = same_layout && (tracks_changes ? sequence_ == frame.sequence && epoch_ == frame.desktop_epoch :
            pixels_.size() == size &&
            EqualPlane(frame.plane0, frame.stride0, pixels_.data(), row_bytes, frame.height, ignore_alpha) &&
            (!planar || EqualPlane(frame.plane1, frame.stride1, pixels_.data() + luma_size, row_bytes, frame.height / 2)));
        if (!same_content) {
            const bool recent_capture = last_capture_time_ &&
                now - *last_capture_time_ < std::chrono::milliseconds(167);
            if (!same_layout) {
                pending_refine_ = true;
                pending_large_change_ = true;
            } else if (tracks_changes) {
                pending_refine_ = true;
                pending_large_change_ = false;
            } else {
                const auto [changed_tiles, total_tiles] = ChangedTileCount(frame, pixels_.data(), row_bytes, planar, ignore_alpha);
                pending_refine_ = recent_capture || changed_tiles * 100 >= total_tiles;
                pending_large_change_ = changed_tiles * 10 >= total_tiles;
            }
            if (tracks_changes) {
                // KMS publishes only changed content; the same sequence reuses the last conversion.
                pixels_.clear();
            } else {
                pixels_.resize(size);
                CopyPlane(frame.plane0, frame.stride0, pixels_.data(), row_bytes, frame.height);
                if (planar) CopyPlane(frame.plane1, frame.stride1, pixels_.data() + luma_size, row_bytes, frame.height / 2);
            }
            sequence_ = tracks_changes ? frame.sequence : 0;
            epoch_ = frame.desktop_epoch;
            source_width_ = frame.width;
            source_height_ = frame.height;
            format_ = frame.format;
            output_width_ = width;
            output_height_ = height;
            local_cursor_ = frame.local_cursor;
            pending_ = true;
            return FrameSubmission::convert;
        }

        return pending_ || refresh_cadence_.RepeatDue(now) ? FrameSubmission::repeat : FrameSubmission::skip;
    }

    void Submitted(Clock::time_point now) noexcept {
        if (pending_) {
            refresh_cadence_.SubmitCapture(now, pending_refine_, pending_large_change_);
            last_capture_time_ = now;
        } else {
            refresh_cadence_.SubmitRepeat(now);
        }
        pending_ = false;
        pending_refine_ = false;
        pending_large_change_ = false;
    }

    bool KeyframeDue(Clock::time_point now) const noexcept {
        return !pending_ && refresh_cadence_.KeyframeDue(now);
    }

    void Reset() noexcept {
        pixels_.clear();
        sequence_ = 0;
        pending_ = false;
        pending_refine_ = false;
        pending_large_change_ = false;
        last_capture_time_.reset();
        refresh_cadence_.Reset();
    }

private:
    static std::pair<std::size_t, std::size_t> ChangedTileCount(const VideoFrameView& frame, const std::uint8_t* prev,
        int row_bytes, bool planar, bool ignore_alpha) {
        const std::size_t tiles_x = static_cast<std::size_t>((frame.width + 31) / 32);
        const std::size_t tiles_y = static_cast<std::size_t>((frame.height + 31) / 32);
        const std::size_t total_tiles = std::max<std::size_t>(1, tiles_x * tiles_y);
        const int bpp = planar ? 1 : 4;
        const int row_step = frame.height >= 64 ? 4 : 1;
        std::size_t changed = 0;
        for (std::size_t ty = 0; ty < tiles_y; ++ty) {
            const int y_begin = static_cast<int>(ty * 32);
            const int y_end = std::min(frame.height, y_begin + 32);
            for (std::size_t tx = 0; tx < tiles_x; ++tx) {
                const int x_begin = static_cast<int>(tx * 32) * bpp;
                const int x_end = std::min(row_bytes, x_begin + 32 * bpp);
                bool tile_dirty = false;
                for (int y = y_begin; y < y_end && !tile_dirty; y += row_step) {
                    const auto* src_row = frame.plane0 + static_cast<std::size_t>(y) * frame.stride0;
                    const auto* prev_row = prev + static_cast<std::size_t>(y) * row_bytes;
                    if (!ignore_alpha) {
                        if (std::memcmp(src_row + x_begin, prev_row + x_begin, static_cast<std::size_t>(x_end - x_begin)) != 0) {
                            tile_dirty = true;
                        }
                    } else {
                        for (int x = x_begin; x < x_end; x += 4) {
                            if (std::memcmp(src_row + x, prev_row + x, 3) != 0) {
                                tile_dirty = true;
                                break;
                            }
                        }
                    }
                }
                if (tile_dirty) ++changed;
            }
        }
        return {std::max<std::size_t>(changed, 1), total_tiles};
    }

    static bool EqualPlane(const std::uint8_t* src, int stride, const std::uint8_t* dst, int row_bytes, int rows,
        bool ignore_alpha = false) {
        if (stride == row_bytes && !ignore_alpha) {
            return std::memcmp(src, dst, static_cast<std::size_t>(row_bytes) * rows) == 0;
        }
        for (int row = 0; row < rows; ++row) {
            const auto* src_row = src + static_cast<std::size_t>(row) * stride;
            const auto* dst_row = dst + static_cast<std::size_t>(row) * row_bytes;
            if (!ignore_alpha) {
                if (std::memcmp(src_row, dst_row, row_bytes) != 0) return false;
                continue;
            }
            for (int x = 0; x < row_bytes; x += 4) {
                if (std::memcmp(src_row + x, dst_row + x, 3) != 0) return false;
            }
        }
        return true;
    }
    static void CopyPlane(const std::uint8_t* src, int stride, std::uint8_t* dst, int row_bytes, int rows) {
        if (stride == row_bytes) {
            std::memcpy(dst, src, static_cast<std::size_t>(row_bytes) * rows);
            return;
        }
        for (int row = 0; row < rows; ++row) {
            std::memcpy(dst + static_cast<std::size_t>(row) * row_bytes,
                src + static_cast<std::size_t>(row) * stride, row_bytes);
        }
    }
    std::vector<std::uint8_t> pixels_;
    std::uint64_t sequence_{}, epoch_{};
    VideoPixelFormat format_{};
    int source_width_{}, source_height_{};
    int output_width_{}, output_height_{};
    bool local_cursor_{};
    DesktopRefreshCadence refresh_cadence_;
    std::optional<Clock::time_point> last_capture_time_;
    bool pending_{};
    bool pending_refine_{};
    bool pending_large_change_{};
};

} // namespace p2premote::linux_host
