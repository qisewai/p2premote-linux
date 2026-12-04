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
        staged_reference_ = EnableDesktopReferenceStaging(device_.get(), config);

        for (mfxU32 index = 0; index < 16; ++index) {
            const auto status = MFXCreateSession(loader_, index, &session_);
            if (status == MFX_ERR_NOT_FOUND) break;
            if (status >= MFX_ERR_NONE && session_ &&
                MFXVideoCORE_SetHandle(session_, MFX_HANDLE_D3D11_DEVICE, device_.get()) == MFX_ERR_NONE &&
                Open(config.init_width, config.init_height)) return 0;
            CloseSession();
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

    bool SupportsStagedDesktopReference() const override { return staged_reference_; }

    DesktopReferenceEncoderFactory GetDesktopReferenceEncoderFactory() const override {
        if (!staged_reference_) return {};
        return [clock = clock_, device = device_](const MediaCodecConfig& config) -> std::shared_ptr<MediaCodec> {
            return CreateWindowsQsvEncoder(clock, device.get(), config);
        };
    }

    int ForceIdr() override {
        force_idr_ = true;
        return 0;
    }

    int SetTargetBitrate(int bitrate) override {
        if (bitrate <= 0) return -1;
        bitrate = std::min(bitrate, config_.max_bitrate > 0 ? config_.max_bitrate : kDefaultMaxEncoderBitrateBps);
        if (Kbps(bitrate_) == Kbps(bitrate)) return 0;
        bitrate_ = bitrate;

        if (captures_.empty()) {
            auto parameters = parameters_;
            ApplyRate(parameters);
            mfxExtEncoderResetOption reset{};
            reset.Header = {MFX_EXTBUFF_ENCODER_RESET_OPTION, sizeof(reset)};
            reset.StartNewSequence = MFX_CODINGOPTION_OFF;
            std::array<mfxExtBuffer*, 4> extensions{&coding_.Header, &coding2_.Header, &color_.Header, &reset.Header};
            parameters.ExtParam = extensions.data();
            parameters.NumExtParam = static_cast<mfxU16>(extensions.size());
            const auto status = MFXVideoENCODE_Reset(session_, &parameters);
            if (status >= MFX_ERR_NONE && status != MFX_WRN_PARTIAL_ACCELERATION) {
                ApplyRate(parameters_);
                return 0;
            }
        }
        return Open(parameters_.mfx.FrameInfo.CropW, parameters_.mfx.FrameInfo.CropH) ? 0 : -1;
    }

    int Encode(const RawFrame& frame, std::function<int(const EncodedFrame&)> output) override {
        if ((!opened_ || frame.Width() != parameters_.mfx.FrameInfo.CropW ||
            frame.Height() != parameters_.mfx.FrameInfo.CropH) &&
            !Open(frame.Width(), frame.Height())) return -1;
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

    static mfxU16 Kbps(int bitrate) {
        return static_cast<mfxU16>(std::min<int64_t>((static_cast<int64_t>(bitrate) + 999) / 1000, 65535));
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
        rate.TargetKbps = Kbps(bitrate_);
        rate.MaxKbps = Kbps(DesktopVideoProfile::PeakBitrateBps(bitrate_, max_bitrate));
        rate.BufferSizeInKB = static_cast<mfxU16>(std::max(1, DesktopVideoProfile::VbvBufferBits(bitrate_) / 8000));
        rate.InitialDelayInKB = config_.desktop_reference_buffer_bits > 0
            ? static_cast<mfxU16>(std::clamp(config_.desktop_reference_buffer_bits / 8000,
                                           1, static_cast<int>(rate.BufferSizeInKB)))
            : rate.BufferSizeInKB / 2;
    }

    bool Open(uint32_t width, uint32_t height) {
        size_t bytes{};
        if (!GetNv12FrameSize(width, height, &bytes) || width > 4096 || height > 4096) return false;
        CloseEncoder();
        parameters_ = {};
        parameters_.AsyncDepth = 1;
        parameters_.IOPattern = MFX_IOPATTERN_IN_SYSTEM_MEMORY;
        auto& codec = parameters_.mfx;
        codec.CodecId = MFX_CODEC_AVC;
        codec.CodecProfile = MFX_PROFILE_AVC_BASELINE;
        codec.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
        codec.GopPicSize = static_cast<mfxU16>(std::clamp(config_.key_frame_interval, 1, 65535));
        codec.GopRefDist = 1;
        codec.IdrInterval = 0;
        codec.NumRefFrame = 1;
        codec.RateControlMethod = MFX_RATECONTROL_VBR;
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

        coding_.Header = {MFX_EXTBUFF_CODING_OPTION, sizeof(coding_)};
        coding_.CAVLC = MFX_CODINGOPTION_ON;
        coding_.MaxDecFrameBuffering = 1;
        coding2_.Header = {MFX_EXTBUFF_CODING_OPTION2, sizeof(coding2_)};
        coding2_.RepeatPPS = MFX_CODINGOPTION_ON;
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
        const auto opened = MFXVideoENCODE_Init(session_, &parameters_);
        if (opened < MFX_ERR_NONE) return false;
        opened_ = true;
        if (opened == MFX_WRN_PARTIAL_ACCELERATION) {
            CloseEncoder();
            return false;
        }
        surfaces_.resize(std::max<mfxU16>(request.NumFrameSuggested, 2));
        const auto luma = static_cast<size_t>(info.Width) * info.Height;
        for (auto& input : surfaces_) {
            input.data.resize(luma * 3 / 2, 128);
            input.surface.Info = info;
            input.surface.Data.Pitch = info.Width;
            input.surface.Data.Y = input.data.data();
            input.surface.Data.UV = input.data.data() + luma;
        }
        output_buffer_.resize(std::max(bytes, static_cast<size_t>(codec.BufferSizeInKB) * 1000) + 64 * 1024);
        parser_.Reset();
        force_idr_ = true;
        resolution_.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_relaxed);
        config_.desktop_reference_buffer_bits = 0;
        LOG_INFO("Intel Quick Sync desktop encoder opened: {}x{} {} fps", width, height, info.FrameRateExtN);
        return true;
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
    bool staged_reference_{};
};

} // namespace

std::unique_ptr<MediaCodec> CreateWindowsQsvEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config) {
    auto encoder = std::make_unique<QsvEncoder>(std::move(clock), device);
    return encoder->Init(config) == 0 ? std::move(encoder) : nullptr;
}

} // namespace minirtc
