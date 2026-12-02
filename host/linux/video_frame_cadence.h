#pragma once

#include "desktop_frame_difference.h"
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
    explicit VideoFrameCadence(bool static_refresh = desktop_static_refresh_enabled) noexcept
        : refresh_cadence_(static_refresh) {}

    FrameSubmission Next(const VideoFrameView& frame, int width, int height, Clock::time_point now) {
        if (!ValidFrame(frame)) return FrameSubmission::skip;
        const bool planar = frame.format == VideoPixelFormat::nv12;
        const bool ignore_alpha = frame.format == VideoPixelFormat::bgrx32;
        const int row_bytes = frame.width * (planar ? 1 : 4);
        const auto luma_size = static_cast<std::size_t>(row_bytes) * frame.height;
        const auto size = luma_size + (planar ? luma_size / 2 : 0);
        const bool tracks_changes = frame.tracks_changes && frame.sequence;
        const bool same_layout = source_width_ == frame.width && source_height_ == frame.height && format_ == frame.format &&
            output_width_ == width && output_height_ == height && local_cursor_ == frame.local_cursor &&
            tracks_changes == (sequence_ != 0) && epoch_ == frame.desktop_epoch;
        const bool same_content = same_layout && (tracks_changes ? sequence_ == frame.sequence :
            pixels_.size() == size &&
            EqualPlane(frame.plane0, frame.stride0, pixels_.data(), row_bytes, frame.height, ignore_alpha) &&
            (!planar || EqualPlane(frame.plane1, frame.stride1, pixels_.data() + luma_size, row_bytes, frame.height / 2)));
        if (!same_content) {
            bool meaningful = true;
            bool large_change = true;
            if (same_layout) {
                const auto* previous = last_tracked_frame_ ? last_tracked_frame_->plane0 : pixels_.data();
                const int previous_stride = last_tracked_frame_ ? last_tracked_frame_->stride0 : row_bytes;
                auto changes = SampleDesktopFrameChanges(frame.plane0, frame.stride0, previous, previous_stride,
                    frame.width, frame.height, planar ? 1 : 4, ignore_alpha);
                // An exact comparison or capture sequence already found a change.
                changes.changed_tiles = std::max<std::size_t>(changes.changed_tiles, 1);
                meaningful = changes.NeedsRefinement();
                large_change = changes.IsLarge();
            }
            refresh_cadence_.SubmitCapture(now, meaningful, large_change);
            if (tracks_changes && frame.storage) {
                // Keep the immutable KMS buffer for motion comparison without copying it.
                last_tracked_frame_ = frame;
                pixels_.clear();
            } else {
                last_tracked_frame_.reset();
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

    void Submitted() noexcept { pending_ = false; }
    bool HasPendingCapture() const noexcept { return pending_; }

    std::optional<DesktopRefreshRequest> TakeRefinement(Clock::time_point now) noexcept {
        return pending_ ? std::nullopt : refresh_cadence_.TakeRepeat(now);
    }

    void Reset() noexcept {
        pixels_.clear();
        last_tracked_frame_.reset();
        sequence_ = 0;
        pending_ = false;
        refresh_cadence_.Reset();
    }

private:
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
    std::optional<VideoFrameView> last_tracked_frame_;
    std::uint64_t sequence_{}, epoch_{};
    VideoPixelFormat format_{};
    int source_width_{}, source_height_{};
    int output_width_{}, output_height_{};
    bool local_cursor_{};
    DesktopRefreshCadence refresh_cadence_;
    bool pending_{};
};

} // namespace p2premote::linux_host
