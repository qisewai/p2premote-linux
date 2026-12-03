#include "video/encode/video_encoder.h"

#include "bitrate_limits.h"
#include "log.h"
#include "video/encode/h264_bitstream_parser.h"
#include "video/encode/openh264/openh264_encoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <deque>
#include <string>
#include <utility>
#include <unistd.h>

namespace minirtc {
namespace {

// The controller updates bitrate and requests keyframes independently of the
// encode worker. Only the encode worker accesses FFmpeg after initialization.
class LinuxH264Encoder final : public VideoEncoder {
public:
    explicit LinuxH264Encoder(std::shared_ptr<SystemClock> clock) : clock_(std::move(clock)) {}

    ~LinuxH264Encoder() override {
        avcodec_free_context(&encoder_);
        av_buffer_unref(&device_);
        av_frame_free(&surface_);
        av_packet_free(&packet_);
    }

    int Init(const MediaCodecConfig& config) override {
        if (!InitBuffers(config)) return -1;
        const auto bitrate = wanted_bitrate_.load();
        if ((codec_ = avcodec_find_encoder_by_name("h264_vaapi"))) {
            for (int index = 128; index < 144; ++index) {
                const auto path = "/dev/dri/renderD" + std::to_string(index);
                if (access(path.c_str(), R_OK | W_OK) != 0 ||
                    av_hwdevice_ctx_create(&device_, AV_HWDEVICE_TYPE_VAAPI, path.c_str(), nullptr, 0) < 0) continue;
                if (Open(config.init_width, config.init_height, bitrate)) return 0;
                av_buffer_unref(&device_);
            }
        }
        codec_ = avcodec_find_encoder_by_name("h264_nvenc");
        if (!codec_ || !Open(config.init_width, config.init_height, bitrate)) return -1;
        using_nvenc_ = true;
        return 0;
    }

    int Encode(const RawFrame& raw, std::function<int(const EncodedFrame&)> output) override {
        const auto width = static_cast<int>(raw.Width());
        const auto height = static_cast<int>(raw.Height());
        size_t size{};
        if (!raw.Buffer() || !GetNv12FrameSize(raw.Width(), raw.Height(), &size) || raw.Size() < size) return -1;
        const auto bitrate = wanted_bitrate_.load();
        const bool wants_refresh = refresh_idr_.load();
        if (!software_) {
            const auto now = std::chrono::steady_clock::now();
            const auto threshold = active_bitrate_ / 5;
            const bool rate_changed = (bitrate < active_bitrate_ - threshold || bitrate > active_bitrate_ + threshold) &&
                ((wants_refresh && bitrate > active_bitrate_) || now - last_open_ >= std::chrono::seconds(2));
            if (!encoder_ || width != width_.load() || height != height_.load() || rate_changed) {
                // Reopen for substantial changes so the driver uses the current VBV budget.
                if (!Open(width, height, bitrate) && !Fallback(width, height, bitrate)) return -1;
            }
        }
        if (!software_ && EncodeHardware(raw, output)) return 0;
        if (!software_ && !Fallback(width, height, bitrate)) return -1;
        if (bitrate != active_bitrate_) {
            software_->SetTargetBitrate(bitrate);
            active_bitrate_ = bitrate;
        }
        if (refresh_idr_.exchange(false)) {
            request_idr_.store(false);
            software_->ForceIdrForDesktopRefresh();
        } else if (request_idr_.exchange(false)) {
            software_->ForceIdr();
        }
        width_.store(width);
        height_.store(height);
        return software_->Encode(raw, std::move(output));
    }

    int ForceIdr() override {
        request_idr_.store(true);
        return 0;
    }

    int ForceIdrForDesktopRefresh() override {
        refresh_idr_.store(true);
        request_idr_.store(true);
        return 0;
    }

    int SetTargetBitrate(int bitrate) override {
        if (bitrate > 0) wanted_bitrate_.store(std::min(bitrate, max_bitrate_));
        return 0;
    }

    int GetResolution(int* width, int* height) const override {
        if (!width || !height) return -1;
        *width = width_.load();
        *height = height_.load();
        return *width > 0 && *height > 0 ? 0 : -1;
    }

    std::string GetEncoderName() const override {
        if (using_software_.load()) return "OpenH264";
        return using_nvenc_ ? "FFmpeg H.264 NVENC" : "FFmpeg H.264 VAAPI";
    }

    bool SupportsStagedDesktopReference() const override {
        return config_.allow_controlled_desktop_reference &&
            config_.video_content_type == VideoContentType::ScreenContent &&
            config_.video_degradation_preference == VideoDegradationPreference::MaintainResolution &&
            !using_software_.load();
    }

    DesktopReferenceEncoderFactory GetDesktopReferenceEncoderFactory() const override {
        if (!SupportsStagedDesktopReference() || !encoder_) return {};
        std::shared_ptr<AVBufferRef> device;
        if (device_) {
            auto* ref = av_buffer_ref(device_);
            if (!ref) return {};
            device.reset(ref, [](AVBufferRef* buffer) { av_buffer_unref(&buffer); });
        }
        return [clock = clock_, codec = codec_, device = std::move(device)](
                   const MediaCodecConfig& config) -> std::shared_ptr<MediaCodec> {
            auto candidate = std::make_shared<LinuxH264Encoder>(clock);
            if (!candidate->InitBuffers(config)) return {};
            candidate->codec_ = codec;
            if (device && !(candidate->device_ = av_buffer_ref(device.get()))) return {};
            candidate->using_nvenc_ = !device;
            if (!candidate->Open(config.init_width, config.init_height,
                                 candidate->wanted_bitrate_.load())) return {};
            return candidate;
        };
    }

private:
    bool InitBuffers(const MediaCodecConfig& config) {
        config_ = config;
        max_bitrate_ = std::max(config.max_bitrate, 1);
        wanted_bitrate_.store(std::clamp(config.init_bitrate, 1, max_bitrate_));
        packet_ = av_packet_alloc();
        surface_ = av_frame_alloc();
        return packet_ && surface_;
    }

    bool Open(int width, int height, int bitrate) {
#ifdef AV_PROFILE_H264_HIGH
        constexpr int baseline = AV_PROFILE_H264_BASELINE;
        constexpr std::array<int, 3> profiles{AV_PROFILE_H264_HIGH, AV_PROFILE_H264_MAIN, AV_PROFILE_UNKNOWN};
#else
        constexpr int baseline = FF_PROFILE_H264_BASELINE;
        constexpr std::array<int, 3> profiles{FF_PROFILE_H264_HIGH, FF_PROFILE_H264_MAIN, FF_PROFILE_UNKNOWN};
#endif
        if (!device_) return OpenWithProfile(width, height, bitrate, baseline);
        for (const int profile : profiles) {
            if (OpenWithProfile(width, height, bitrate, profile)) return true;
        }
        return false;
    }

    bool OpenWithProfile(int width, int height, int bitrate, int profile) {
        if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) return false;
        av_frame_unref(surface_);
        avcodec_free_context(&encoder_);
        h264_parser_.Reset();
        capture_times_.clear();
        encoder_ = avcodec_alloc_context3(codec_);
        if (!encoder_) return false;
        encoder_->width = width;
        encoder_->height = height;
        encoder_->profile = profile;
        const auto fps = std::max(config_.max_frame_rate, 1);
        encoder_->time_base = {1, fps};
        encoder_->framerate = {fps, 1};
        encoder_->pix_fmt = device_ ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_NV12;
        encoder_->max_b_frames = 0;
        encoder_->gop_size = std::max(config_.key_frame_interval, 1);
        encoder_->bit_rate = bitrate;
        encoder_->rc_max_rate = DesktopVideoProfile::PeakBitrateBps(bitrate, max_bitrate_);
        encoder_->rc_buffer_size = DesktopVideoProfile::VbvBufferBits(bitrate);
        if (config_.desktop_reference_buffer_bits > 0) {
            encoder_->rc_initial_buffer_occupancy =
                std::min(config_.desktop_reference_buffer_bits, encoder_->rc_buffer_size);
        }
        encoder_->qmin = DesktopVideoProfile::kMinQp;
        encoder_->qmax = DesktopVideoProfile::kMaxQp;
        encoder_->color_range = AVCOL_RANGE_MPEG;
        encoder_->color_primaries = AVCOL_PRI_BT709;
        encoder_->color_trc = AVCOL_TRC_BT709;
        encoder_->colorspace = AVCOL_SPC_BT709;
        if (device_) {
            encoder_->hw_frames_ctx = av_hwframe_ctx_alloc(device_);
            if (!encoder_->hw_frames_ctx) return false;
            auto* hardware = reinterpret_cast<AVHWFramesContext*>(encoder_->hw_frames_ctx->data);
            hardware->format = AV_PIX_FMT_VAAPI;
            hardware->sw_format = AV_PIX_FMT_NV12;
            hardware->width = width;
            hardware->height = height;
            hardware->initial_pool_size = 12;
            if (av_hwframe_ctx_init(encoder_->hw_frames_ctx) < 0) return false;
            av_opt_set(encoder_->priv_data, "rc_mode", "VBR", 0);
            av_opt_set_int(encoder_->priv_data, "async_depth", 1, 0);
        } else {
            auto* options = encoder_->priv_data;
            if (av_opt_set(options, "preset", "p3", 0) < 0 ||
                av_opt_set(options, "tune", "ull", 0) < 0 ||
                av_opt_set(options, "rc", "vbr", 0) < 0 ||
                av_opt_set_int(options, "zerolatency", 1, 0) < 0 ||
                av_opt_set_int(options, "forced-idr", 1, 0) < 0 ||
                av_opt_set_int(options, "delay", 0, 0) < 0) return false;
            if (config_.desktop_reference_initial_qp >= 0) {
                // Seed the first IDR without changing the motion VBR QP bounds.
                av_opt_set_int(options, "init_qpI", config_.desktop_reference_initial_qp, 0);
            }
        }
        if (avcodec_open2(encoder_, codec_, nullptr) < 0) {
            avcodec_free_context(&encoder_);
            return false;
        }
        width_.store(width);
        height_.store(height);
        active_bitrate_ = bitrate;
        config_.desktop_reference_buffer_bits = 0;
        config_.desktop_reference_initial_qp = -1;
        last_open_ = std::chrono::steady_clock::now();
        request_idr_.store(true);
        return true;
    }

    bool EncodeHardware(const RawFrame& raw, const std::function<int(const EncodedFrame&)>& output) {
        AVFrame input{};
        input.format = AV_PIX_FMT_NV12;
        input.width = encoder_->width;
        input.height = encoder_->height;
        input.linesize[0] = input.linesize[1] = input.width;
        input.data[0] = const_cast<std::uint8_t*>(raw.Buffer());
        input.data[1] = input.data[0] + static_cast<size_t>(input.width) * input.height;
        AVFrame* frame = &input;
        if (device_) {
            av_frame_unref(surface_);
            if (av_hwframe_get_buffer(encoder_->hw_frames_ctx, surface_, 0) < 0 ||
                av_hwframe_transfer_data(surface_, &input, 0) < 0) return false;
            frame = surface_;
        }
        frame->pts = next_pts_++;
        const bool refresh = refresh_idr_.exchange(false);
        const bool idr = request_idr_.exchange(false) || refresh;
        frame->pict_type = idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        if (avcodec_send_frame(encoder_, frame) < 0) return false;
        capture_times_.emplace_back(frame->pts, raw.CapturedTimestamp());
        if (capture_times_.size() > 32) capture_times_.pop_front();
        int error{};
        while ((error = avcodec_receive_packet(encoder_, packet_)) == 0) {
            const auto captured = std::find_if(capture_times_.begin(), capture_times_.end(),
                [this](const auto& entry) { return entry.first == packet_->pts; });
            EncodedFrame encoded(packet_->data, packet_->size, input.width, input.height);
            encoded.SetFrameType(packet_->flags & AV_PKT_FLAG_KEY ? kVideoFrameKey : kVideoFrameDelta);
            encoded.SetEncodedWidth(input.width);
            encoded.SetEncodedHeight(input.height);
            encoded.SetCapturedTimestamp(captured == capture_times_.end() ? raw.CapturedTimestamp() : captured->second);
            if (captured != capture_times_.end()) capture_times_.erase(captured);
            encoded.SetEncodedTimestamp(clock_->CurrentTime());
            h264_parser_.ParseBitstream(encoded.Buffer(), encoded.Size());
            if (const auto qp = h264_parser_.GetLastSliceQp()) {
                encoded.SetQp(*qp, 0, DesktopVideoProfile::kMaxQp, false);
            }
            if (output) output(encoded);
            av_packet_unref(packet_);
        }
        return error == AVERROR(EAGAIN);
    }

    bool Fallback(int width, int height, int bitrate) {
        LOG_WARN("{} encoding failed; switching to OpenH264", GetEncoderName());
        av_frame_unref(surface_);
        avcodec_free_context(&encoder_);
        av_buffer_unref(&device_);
        h264_parser_.Reset();
        capture_times_.clear();
        auto software = std::make_unique<OpenH264Encoder>(clock_);
        auto config = config_;
        config.init_width = width;
        config.init_height = height;
        config.init_bitrate = bitrate;
        if (software->Init(config) != 0) return false;
        software_ = std::move(software);
        using_software_.store(true);
        active_bitrate_ = bitrate;
        request_idr_.store(true);
        return true;
    }

    std::shared_ptr<SystemClock> clock_;
    std::unique_ptr<OpenH264Encoder> software_;
    H264BitstreamParser h264_parser_;
    MediaCodecConfig config_;
    const AVCodec* codec_{};
    AVBufferRef* device_{};
    AVCodecContext* encoder_{};
    AVFrame* surface_{};
    AVPacket* packet_{};
    std::atomic<int> width_{}, height_{}, wanted_bitrate_{};
    std::atomic<bool> request_idr_{}, refresh_idr_{}, using_software_{};
    bool using_nvenc_{};
    int active_bitrate_{}, max_bitrate_{};
    std::int64_t next_pts_{};
    std::chrono::steady_clock::time_point last_open_{};
    std::deque<std::pair<std::int64_t, std::int64_t>> capture_times_;
};

} // namespace

std::unique_ptr<MediaCodec> CreateLinuxH264Encoder(std::shared_ptr<SystemClock> clock) {
    return std::make_unique<LinuxH264Encoder>(std::move(clock));
}

} // namespace minirtc
