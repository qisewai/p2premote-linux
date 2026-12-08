#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>
#include <utility>

namespace p2premote {

enum class VideoColor : std::uint8_t { standard = 1, true_color, hdr };

// Each format identifies the negotiated codec, profile, chroma and bit depth.
enum class VideoFormat : std::uint8_t { h264_sdr420 = 1, hevc_sdr444, hevc_hdr10 };

inline constexpr std::uint32_t min_quality_bitrate = 2'000'000;
inline constexpr std::uint32_t max_quality_bitrate = 30'000'000;
inline constexpr std::uint32_t desktop_video_max_dimension = 4096;
inline constexpr std::uint32_t desktop_video_max_pixels = 4096 * 2160;
inline constexpr std::size_t max_media_capabilities = 8;

constexpr bool ValidDesktopVideoSize(std::uint32_t width, std::uint32_t height) noexcept {
    return width > 0 && height > 0 && width <= desktop_video_max_dimension &&
        height <= desktop_video_max_dimension && width * height <= desktop_video_max_pixels;
}

struct VideoCapability {
    VideoFormat format{};
    std::uint16_t max_width{};
    std::uint16_t max_height{};
    std::uint32_t max_pixels{};
    std::uint8_t max_fps{};
    bool operator==(const VideoCapability&) const = default;
};

struct MediaCapabilities {
    std::vector<VideoCapability> video;
    // The sender reports its current source size. A receiver uses zeroes.
    std::uint16_t source_width{};
    std::uint16_t source_height{};
    bool operator==(const MediaCapabilities&) const = default;
};

struct MediaSettings {
    std::uint32_t bitrate{max_quality_bitrate};
    std::uint8_t fps{60};
    VideoColor color{VideoColor::standard};
    bool automatic{};
    bool operator==(const MediaSettings&) const = default;
};

struct MediaState {
    std::uint32_t colors_at_30_fps{};
    std::uint32_t colors_at_60_fps{};
    std::optional<MediaSettings> applied;
};

struct MediaSettingsRequest {
    std::uint32_t sequence{};
    MediaSettings settings;
};

struct MediaSettingsReply {
    std::uint32_t sequence{};
    // Zero bitrate denotes a rejected request.
    MediaSettings settings;
};

struct BrowserVideoRateSupport {};

struct BrowserVideoTarget {
    std::uint32_t bitrate{};
    bool operator==(const BrowserVideoTarget&) const = default;
};

enum class BrowserVideoPath : std::uint8_t { unknown, direct, relay };

struct BrowserVideoFeedback {
    static constexpr std::uint16_t unavailable = 0xffff;
    std::uint32_t sequence{};
    std::uint32_t receive_bps{};
    std::uint16_t rtt_ms{unavailable};
    std::uint16_t jitter_ms{unavailable};
    std::uint16_t loss_permille{unavailable};
    std::uint8_t path_generation{};
    BrowserVideoPath path{BrowserVideoPath::unknown};
};

using MediaMessage = std::variant<MediaCapabilities, MediaSettingsRequest, MediaSettingsReply,
    BrowserVideoRateSupport, BrowserVideoFeedback, BrowserVideoTarget>;

constexpr bool ValidMediaSettings(const MediaSettings& settings) noexcept {
    return settings.bitrate >= min_quality_bitrate && settings.bitrate <= max_quality_bitrate &&
        (settings.fps == 30 || settings.fps == 60) &&
        settings.color >= VideoColor::standard && settings.color <= VideoColor::hdr;
}

constexpr VideoColor ColorFor(VideoFormat format) noexcept {
    switch (format) {
    case VideoFormat::h264_sdr420: return VideoColor::standard;
    case VideoFormat::hevc_sdr444: return VideoColor::true_color;
    case VideoFormat::hevc_hdr10: return VideoColor::hdr;
    }
    return {};
}

constexpr std::uint32_t ColorMask(VideoColor color) noexcept {
    return color >= VideoColor::standard && color <= VideoColor::hdr ? 1u << (static_cast<unsigned>(color) - 1) : 0;
}

inline std::uint32_t CommonVideoColors(const MediaCapabilities& sender, const MediaCapabilities& receiver,
    std::uint32_t width, std::uint32_t height, unsigned fps) noexcept {
    if (!ValidDesktopVideoSize(width, height) || !fps) return 0;
    const auto fits = [&](const VideoCapability& c) {
        return width <= c.max_width && height <= c.max_height && width * height <= c.max_pixels && fps <= c.max_fps;
    };
    std::uint32_t supported{};
    for (const auto& send : sender.video) {
        if (!fits(send)) continue;
        for (const auto& receive : receiver.video) {
            if (send.format == receive.format && fits(receive)) supported |= ColorMask(ColorFor(send.format));
        }
    }
    return supported;
}

inline MediaCapabilities StandardVideoCapabilities(std::uint16_t max_width,
    std::uint16_t max_height, std::uint32_t max_pixels, std::uint8_t max_fps) {
    return {{{VideoFormat::h264_sdr420, max_width, max_height, max_pixels, max_fps}}};
}

inline MediaState ViewerMediaState(const MediaCapabilities& sender, const MediaCapabilities& receiver,
    std::optional<MediaSettings> applied) {
    return {CommonVideoColors(sender, receiver, sender.source_width, sender.source_height, 30),
        CommonVideoColors(sender, receiver, sender.source_width, sender.source_height, 60), applied};
}

inline std::optional<MediaSettings> SelectMediaSettings(MediaSettings desired, const MediaState& state) noexcept {
    const auto color = ColorMask(desired.color);
    if (desired.fps == 60 && (state.colors_at_60_fps & color)) return desired;
    if (state.colors_at_30_fps & color) {
        desired.fps = 30;
        return desired;
    }
    desired.color = VideoColor::standard;
    if (desired.fps == 60 && (state.colors_at_60_fps & ColorMask(desired.color))) return desired;
    if (!(state.colors_at_30_fps & ColorMask(desired.color))) return std::nullopt;
    desired.fps = 30;
    return desired;
}

[[nodiscard]] std::vector<std::uint8_t> EncodeMediaMessage(const MediaMessage& message);
[[nodiscard]] std::optional<MediaMessage> DecodeMediaMessage(std::span<const std::uint8_t> bytes);

// Per connection, on the application session thread. The host sends one
// reply per sequence, while the viewer accepts replies to the latest request.
class MediaSettingsExchange {
public:
    void Reset() { *this = {}; }
    void Receive(MediaCapabilities caps) {
        if (caps == remote_) return;
        remote_ = std::move(caps);
        if (settled_ != applied_) settled_.reset();
    }
    const MediaCapabilities& Remote() const noexcept { return remote_; }
    const std::optional<MediaSettings>& Applied() const noexcept { return applied_; }

    template<class Send>
    void Publish(const MediaCapabilities& local, std::uint64_t now, Send send) {
        if (now < next_publish_ && local == published_) return;
        published_ = local;
        next_publish_ = now + (send(local) ? 1'500 : 250);
    }

    template<class Send>
    void Request(MediaSettings desired, std::uint64_t now, Send send) {
        if (remote_.video.empty() || (!pending_ && settled_ == desired)) return;
        if (!pending_ || pending_->settings != desired) {
            pending_ = MediaSettingsRequest{++sequence_, desired};
            next_request_ = now;
            sends_ = 0;
        }
        if (now < next_request_) return;
        if (sends_ == 3) {
            settled_ = pending_->settings;
            pending_.reset();
            return;
        }
        send(*pending_);
        ++sends_;
        next_request_ = now + 1'000;
    }

    bool Acknowledge(const MediaSettingsReply& reply) noexcept {
        if (!pending_ || pending_->sequence != reply.sequence) return false;
        if (reply.settings.bitrate && reply.settings != pending_->settings) return false;
        settled_ = pending_->settings;
        pending_.reset();
        if (reply.settings.bitrate) applied_ = reply.settings;
        return reply.settings.bitrate != 0;
    }

    void RequestAgain() noexcept { settled_.reset(); }

    template<class Apply, class Send>
    void ApplyRequest(const MediaSettingsRequest& request, Apply apply, Send send) {
        if (reply_ && request.sequence < reply_->sequence) return;
        if (!reply_ || request.sequence != reply_->sequence) {
            auto actual = apply(request.settings);
            if (actual.bitrate) applied_ = actual;
            reply_ = MediaSettingsReply{request.sequence, actual};
        }
        send(*reply_);
    }

private:
    MediaCapabilities remote_;
    std::optional<MediaCapabilities> published_;
    std::optional<MediaSettings> applied_, settled_;
    std::optional<MediaSettingsRequest> pending_;
    std::optional<MediaSettingsReply> reply_;
    std::uint32_t sequence_{};
    std::uint64_t next_publish_{}, next_request_{};
    unsigned sends_{};
};

} // namespace p2premote
