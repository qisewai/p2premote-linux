#include "windows_hardware_encoder.h"

#include "bitrate_limits.h"
#include "h264_bitstream_parser.h"
#include "log.h"

#include <vpl/mfxdispatcher.h>
#include <vpl/mfxvideo.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <thread>
#include <vector>

namespace minirtc {
namespace {

using namespace std::chrono_literals;

class QsvEncoder final : public MediaCodec {
public:
    QsvEncoder(std::shared_ptr<SystemClock> clock, ID3D11Device* device) : clock_(std::move(clock)) {
        device_.copy_from(device);
    }

    ~QsvEncoder() override {
        CloseSession();
        if (loader_) MFXUnload(loader_);
    }

    int Init(const MediaCodecConfig& config) override {
        config_ = config;
        bitrate_ = std::clamp(config.init_bitrate, 1,
            config.max_bitrate > 0 ? config.max_bitrate : kDefaultMaxEncoderBitrateBps);
        loader_ = MFXLoad();
        if (!loader_ || !Filter("mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE) ||
            !Filter("mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_D3D11)) return -1;
        ProtectEncoderDevice(device_.get());

        for (mfxU32 index = 0; index < 16; ++index) {
            const auto status = OpenSession(index, config.init_width, config.init_height);
            if (status == MFX_ERR_NONE) return 0;
            if (status == MFX_ERR_NOT_FOUND) break;
        }
        return -1;
    }

    std::string GetEncoderName() const override { return "Intel Quick Sync H.264 (oneVPL)"; }

    int GetResolution(int* width, int* height) const override {
        const auto dimensions = resolution_.load(std::memory_order_relaxed);
        if (!width || !height || !dimensions) return -1;
        *width = static_cast<int>(dimensions >> 32);
        *height = static_cast<int>(static_cast<uint32_t>(dimensions));
        return 0;
    }

    int ForceIdr() override {
        force_idr_ = true;
        return 0;
    }

    int SetTargetBitrate(int bitrate) override {
        if (bitrate <= 0) return -1;
        bitrate = std::min(bitrate, config_.max_bitrate > 0 ? config_.max_bitrate : kDefaultMaxEncoderBitrateBps);
        if (Kbps(bitrate_) == Kbps(bitrate)) return 0;
        const auto previous = bitrate_;
        bitrate_ = bitrate;

        if (!opened_) return 0;
        if (captures_.empty()) {
            auto parameters = parameters_;
            ApplyRate(parameters);
            if (ResetBitrate(parameters)) return 0;
            // Some drivers allow a live target change with their existing CPB.
            auto live = parameters_;
            live.mfx.TargetKbps = parameters.mfx.TargetKbps;
            if (live.mfx.RateControlMethod != MFX_RATECONTROL_CBR) live.mfx.MaxKbps = parameters.mfx.MaxKbps;
            if (ResetBitrate(live)) return 0;
        }

        const auto width = parameters_.mfx.FrameInfo.CropW;
        const auto height = parameters_.mfx.FrameInfo.CropH;
        // The legacy AVC driver can retain the old BRC state across Close/Init
        // on the same session, even when GetVideoParam reports the new target.
        if (OpenSession(implementation_, width, height) == MFX_ERR_NONE) return 0;
        bitrate_ = previous;
        OpenSession(implementation_, width, height);
        return -1;
    }

    int Encode(const RawFrame& frame, std::function<int(const EncodedFrame&)> output) override {
        if ((!opened_ || frame.Width() != parameters_.mfx.FrameInfo.CropW ||
            frame.Height() != parameters_.mfx.FrameInfo.CropH) &&
            OpenSession(implementation_, frame.Width(), frame.Height()) != MFX_ERR_NONE) return -1;
        size_t bytes{};
        if (!frame.Buffer() || !GetNv12FrameSize(frame.Width(), frame.Height(), &bytes) || frame.Size() < bytes) return -1;
        auto slot = std::find_if(surfaces_.begin(), surfaces_.end(),
            [](const Input& input) { return input.surface.Data.Locked == 0; });
        if (slot == surfaces_.end()) return -1;
        Fill(*slot, frame);
        const auto timestamp = next_timestamp_;
        next_timestamp_ += 90'000 / parameters_.mfx.FrameInfo.FrameRateExtN;
        slot->surface.Data.TimeStamp = timestamp;
        control_ = {};
        if (force_idr_) control_.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_REF;
        bitstream_ = {};
        bitstream_.Data = output_buffer_.data();
        bitstream_.MaxLength = static_cast<mfxU32>(output_buffer_.size());
        mfxSyncPoint sync{};
        const auto deadline = std::chrono::steady_clock::now() + 50ms;
        mfxStatus status{};
        do {
            status = MFXVideoENCODE_EncodeFrameAsync(session_, &control_, &slot->surface, &bitstream_, &sync);
            if (status == MFX_WRN_DEVICE_BUSY) std::this_thread::sleep_for(1ms);
        } while (status == MFX_WRN_DEVICE_BUSY && std::chrono::steady_clock::now() < deadline);
        if (status != MFX_ERR_MORE_DATA && (status < MFX_ERR_NONE || !sync)) return -1;
        captures_.emplace_back(timestamp, frame.CapturedTimestamp());
        force_idr_ = false;
        if (status == MFX_ERR_MORE_DATA) return captures_.size() <= surfaces_.size() ? 0 : -1;
        const auto& bitstream = bitstream_;
        if (MFXVideoCORE_SyncOperation(session_, sync, 100) != MFX_ERR_NONE || !bitstream.DataLength ||
            bitstream.DataOffset > bitstream.MaxLength || bitstream.DataLength > bitstream.MaxLength - bitstream.DataOffset) return -1;

        const auto captured = std::find_if(captures_.begin(), captures_.end(),
            [&](const auto& entry) { return entry.first == bitstream.TimeStamp; });
        if (captured == captures_.end()) return -1;
        EncodedFrame encoded(bitstream.Data + bitstream.DataOffset, bitstream.DataLength, frame.Width(), frame.Height());
        encoded.SetEncodedWidth(frame.Width());
        encoded.SetEncodedHeight(frame.Height());
        encoded.SetFrameType(bitstream.FrameType & MFX_FRAMETYPE_IDR ? kVideoFrameKey : kVideoFrameDelta);
        encoded.SetCapturedTimestamp(captured->second);
        encoded.SetEncodedTimestamp(clock_->CurrentTimeUs());
        captures_.erase(captured);
        parser_.ParseBitstream(encoded.Buffer(), encoded.Size());
        if (const auto qp = parser_.GetLastSliceQp()) encoded.SetQp(*qp, 0, DesktopVideoProfile::kMaxQp, false);
        if (output) output(encoded);
        return 0;
    }

private:
    struct Input {
        mfxFrameSurface1 surface{};
        std::vector<mfxU8> data;
    };

    static mfxU16 Kbps(int bitrate, int multiplier = 1) {
        const int64_t unit = 1000 * multiplier;
        return static_cast<mfxU16>(std::min<int64_t>((bitrate + unit - 1) / unit, 65535));
    }

    bool Filter(const char* property, mfxU32 value) {
        auto config = MFXCreateConfig(loader_);
        mfxVariant filter{};
        filter.Version.Version = MFX_VARIANT_VERSION;
        filter.Type = MFX_VARIANT_TYPE_U32;
        filter.Data.U32 = value;
        return config && MFXSetConfigFilterProperty(config, reinterpret_cast<const mfxU8*>(property), filter) == MFX_ERR_NONE;
    }

    void ApplyRate(mfxVideoParam& parameters) const {
        auto& rate = parameters.mfx;
        const auto max_bitrate = config_.max_bitrate > 0 ? config_.max_bitrate : kDefaultMaxEncoderBitrateBps;
        const int multiplier = std::max<int>(rate.BRCParamMultiplier, 1);
        const bool cbr = rate.RateControlMethod == MFX_RATECONTROL_CBR;
        rate.TargetKbps = Kbps(bitrate_, multiplier);
        rate.MaxKbps = cbr ? rate.TargetKbps :
            Kbps(DesktopVideoProfile::PeakBitrateBps(bitrate_, max_bitrate), multiplier);
        const int buffer_unit_bits = 8000 * multiplier;
        if (cbr) {
            // VPL specifies VBV in decimal KB. Round one frame's budget up.
            const int frame_rate = std::clamp(config_.max_frame_rate, 1, 60);
            const int64_t frame_kb_unit = static_cast<int64_t>(frame_rate) * buffer_unit_bits;
            rate.BufferSizeInKB = static_cast<mfxU16>((bitrate_ + frame_kb_unit - 1) / frame_kb_unit);
        } else {
            rate.BufferSizeInKB = static_cast<mfxU16>(
                std::max(1, DesktopVideoProfile::VbvBufferBits(bitrate_) / buffer_unit_bits));
        }
        rate.InitialDelayInKB = rate.BufferSizeInKB / 2;
    }

    bool ResetBitrate(mfxVideoParam parameters) {
        mfxExtEncoderResetOption reset{};
        reset.Header = {MFX_EXTBUFF_ENCODER_RESET_OPTION, sizeof(reset)};
        reset.StartNewSequence = MFX_CODINGOPTION_OFF;
        std::array<mfxExtBuffer*, 4> extensions{&coding_.Header, &coding2_.Header, &color_.Header, &reset.Header};
        parameters.ExtParam = extensions.data();
        parameters.NumExtParam = static_cast<mfxU16>(extensions.size());
        const auto status = MFXVideoENCODE_Reset(session_, &parameters);
        if (status < MFX_ERR_NONE || status == MFX_WRN_PARTIAL_ACCELERATION) return false;
        parameters_.mfx = parameters.mfx;
        mfxVideoParam active{};
        if (MFXVideoENCODE_GetVideoParam(session_, &active) == MFX_ERR_NONE) parameters_.mfx = active.mfx;
        EnsureOutputBuffer();
        return true;
    }

    mfxStatus OpenSession(mfxU32 implementation, uint32_t width, uint32_t height) {
        size_t bytes{};
        if (!GetNv12FrameSize(width, height, &bytes) || width > 4096 || height > 4096) return MFX_ERR_INVALID_VIDEO_PARAM;
        CloseSession();
        const auto status = MFXCreateSession(loader_, implementation, &session_);
        if (status < MFX_ERR_NONE) {
            CloseSession();
            return status;
        }
        const bool desktop = config_.video_content_type == VideoContentType::ScreenContent;
        if (session_ && MFXVideoCORE_SetHandle(session_, MFX_HANDLE_D3D11_DEVICE, device_.get()) == MFX_ERR_NONE &&
            ((desktop && OpenWithRateControl(width, height, true)) || OpenWithRateControl(width, height, false))) {
            implementation_ = implementation;
            return MFX_ERR_NONE;
        }
        CloseSession();
        return MFX_ERR_UNSUPPORTED;
    }

    bool OpenWithRateControl(uint32_t width, uint32_t height, bool cbr) {
        parameters_ = {};
        parameters_.AsyncDepth = 1;
        parameters_.IOPattern = MFX_IOPATTERN_IN_SYSTEM_MEMORY;
        auto& codec = parameters_.mfx;
        codec.CodecId = MFX_CODEC_AVC;
        const bool high_profile = cbr && !config_.h264_constrained_baseline;
        codec.CodecProfile = config_.h264_constrained_baseline ? MFX_PROFILE_AVC_CONSTRAINED_BASELINE :
            (high_profile ? MFX_PROFILE_AVC_HIGH : MFX_PROFILE_AVC_BASELINE);
        codec.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
        codec.GopPicSize = cbr ? std::numeric_limits<mfxU16>::max() :
            static_cast<mfxU16>(std::clamp(config_.key_frame_interval, 1, 65535));
        codec.GopRefDist = 1;
        codec.IdrInterval = 0;
        codec.NumRefFrame = 1;
        codec.RateControlMethod = cbr ? MFX_RATECONTROL_CBR : MFX_RATECONTROL_VBR;
        ApplyRate(parameters_);
        auto& info = codec.FrameInfo;
        info.FourCC = MFX_FOURCC_NV12;
        info.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
        info.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
        info.FrameRateExtN = std::clamp(config_.max_frame_rate, 1, 60);
        info.FrameRateExtD = 1;
        info.Width = static_cast<mfxU16>((width + 15) & ~15u);
        info.Height = static_cast<mfxU16>((height + 15) & ~15u);
        info.CropW = static_cast<mfxU16>(width);
        info.CropH = static_cast<mfxU16>(height);

        coding_ = {};
        coding_.Header = {MFX_EXTBUFF_CODING_OPTION, sizeof(coding_)};
        coding_.CAVLC = high_profile ? MFX_CODINGOPTION_OFF : MFX_CODINGOPTION_ON;
        coding_.MaxDecFrameBuffering = 1;
        coding2_ = {};
        coding2_.Header = {MFX_EXTBUFF_CODING_OPTION2, sizeof(coding2_)};
        coding2_.RepeatPPS = MFX_CODINGOPTION_ON;
        if (cbr) {
            // Keep bitrate changes out of the H.264 sequence headers.
            coding_.NalHrdConformance = MFX_CODINGOPTION_OFF;
            coding_.VuiNalHrdParameters = MFX_CODINGOPTION_OFF;
            coding2_.AdaptiveI = MFX_CODINGOPTION_OFF;
        }
        color_ = {};
        color_.Header = {MFX_EXTBUFF_VIDEO_SIGNAL_INFO, sizeof(color_)};
        color_.VideoFormat = 5;
        color_.ColourDescriptionPresent = 1;
        color_.ColourPrimaries = color_.TransferCharacteristics = color_.MatrixCoefficients = 1;
        extensions_ = {&coding_.Header, &coding2_.Header, &color_.Header};
        parameters_.ExtParam = extensions_.data();
        parameters_.NumExtParam = static_cast<mfxU16>(extensions_.size());

        mfxFrameAllocRequest request{};
        const auto status = MFXVideoENCODE_QueryIOSurf(session_, &parameters_, &request);
        if (status < MFX_ERR_NONE || status == MFX_WRN_PARTIAL_ACCELERATION || request.NumFrameSuggested > 16) return false;
        const auto requested_buffer_kb = codec.BufferSizeInKB;
        const auto opened = MFXVideoENCODE_Init(session_, &parameters_);
        if (opened < MFX_ERR_NONE) return false;
        opened_ = true;
        mfxVideoParam active{};
        if (opened == MFX_WRN_PARTIAL_ACCELERATION || MFXVideoENCODE_GetVideoParam(session_, &active) != MFX_ERR_NONE ||
            active.mfx.RateControlMethod != codec.RateControlMethod || active.mfx.GopRefDist != 1 ||
            active.mfx.FrameInfo.CropW != width || active.mfx.FrameInfo.CropH != height ||
            active.mfx.FrameInfo.Width < width || active.mfx.FrameInfo.Height < height) {
            CloseEncoder();
            return false;
        }
        parameters_.mfx = active.mfx;
        surfaces_.resize(std::max<mfxU16>(request.NumFrameSuggested, 2));
        const auto luma = static_cast<size_t>(info.Width) * info.Height;
        for (auto& input : surfaces_) {
            input.data.resize(luma * 3 / 2, 128);
            input.surface.Info = info;
            input.surface.Data.Pitch = info.Width;
            input.surface.Data.Y = input.data.data();
            input.surface.Data.UV = input.data.data() + luma;
        }
        EnsureOutputBuffer();
        parser_.Reset();
        force_idr_ = true;
        resolution_.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_relaxed);
        const auto multiplier = std::max<int>(codec.BRCParamMultiplier, 1);
        LOG_INFO("Intel Quick Sync H.264 opened: {}x{} {}/{} fps, profile {}, {} at {} kbps,"
                 " VBV {} KB ({} KB requested)",
            width, height, info.FrameRateExtN, info.FrameRateExtD, codec.CodecProfile, cbr ? "CBR" : "VBR",
            codec.TargetKbps * multiplier, codec.BufferSizeInKB * multiplier, requested_buffer_kb);
        return true;
    }

    void EnsureOutputBuffer() {
        const auto& codec = parameters_.mfx;
        const auto raw_bytes = static_cast<size_t>(codec.FrameInfo.CropW) * codec.FrameInfo.CropH * 3 / 2;
        const auto vbv_bytes = static_cast<size_t>(codec.BufferSizeInKB) * std::max<int>(codec.BRCParamMultiplier, 1) * 1000;
        const auto required = std::max(raw_bytes, vbv_bytes) + 64 * 1024;
        if (output_buffer_.size() < required) output_buffer_.resize(required);
    }

    static void Fill(Input& input, const RawFrame& frame) {
        const auto width = static_cast<size_t>(frame.Width());
        const auto height = static_cast<size_t>(frame.Height());
        const auto pitch = input.surface.Data.Pitch;
        const auto* source = frame.Buffer();
        for (size_t row = 0; row < height; ++row) {
            std::memcpy(input.surface.Data.Y + row * pitch, source + row * width, width);
        }
        source += width * height;
        for (size_t row = 0; row < height / 2; ++row) {
            std::memcpy(input.surface.Data.UV + row * pitch, source + row * width, width);
        }
    }

    void CloseEncoder() {
        if (opened_) MFXVideoENCODE_Close(session_);
        opened_ = false;
        surfaces_.clear();
        captures_.clear();
    }

    void CloseSession() {
        CloseEncoder();
        if (session_) MFXClose(session_);
        session_ = {};
    }

    std::shared_ptr<SystemClock> clock_;
    winrt::com_ptr<ID3D11Device> device_;
    MediaCodecConfig config_{};
    mfxLoader loader_{};
    mfxSession session_{};
    mfxU32 implementation_{};
    mfxVideoParam parameters_{};
    mfxExtCodingOption coding_{};
    mfxExtCodingOption2 coding2_{};
    mfxExtVideoSignalInfo color_{};
    std::array<mfxExtBuffer*, 3> extensions_{};
    std::vector<Input> surfaces_;
    std::deque<std::pair<mfxU64, int64_t>> captures_;
    std::vector<mfxU8> output_buffer_;
    mfxEncodeCtrl control_{};
    mfxBitstream bitstream_{};
    H264BitstreamParser parser_;
    std::atomic<uint64_t> resolution_{};
    mfxU64 next_timestamp_{};
    int bitrate_{};
    bool opened_{}, force_idr_{};
};

} // namespace

std::unique_ptr<MediaCodec> CreateWindowsQsvEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config) {
    auto encoder = std::make_unique<QsvEncoder>(std::move(clock), device);
    return encoder->Init(config) == 0 ? std::move(encoder) : nullptr;
}

} // namespace minirtc
