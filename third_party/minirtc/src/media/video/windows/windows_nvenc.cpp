#include "windows_nvenc.h"
#include "windows_hardware_encoder.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "nvEncodeAPI.h"

namespace minirtc {
namespace {

// Reserve these slots in the live encoder for the bounded, per-picture QP search.
constexpr std::array<int, 3> kDesktopReferenceQps{22, 26, 30};
constexpr char kEncoderName[] = "NVIDIA NVENC H.264";

class NvencEncoder final : public MediaCodec {
public:
    NvencEncoder(std::shared_ptr<SystemClock> clock, ID3D11Device* device)
        : clock_(std::move(clock)) {
        device_.copy_from(device);
        device_->GetImmediateContext(context_.put());
    }

    ~NvencEncoder() override {
        Close();
        if (module_) FreeLibrary(module_);
    }

    int Init(const MediaCodecConfig& config) override {
        config_ = config;
        bitrate_ = ClampEncoderTargetBitrate(std::max(1, config_.init_bitrate), MaxBitrate());
        return LoadDriver() && Open(config_.init_width, config_.init_height) ? 0 : -1;
    }

    std::string GetEncoderName() const override { return kEncoderName; }

    int GetResolution(int* width, int* height) const override {
        const auto dimensions = resolution_.load(std::memory_order_relaxed);
        if (!width || !height || !dimensions) return -1;
        *width = static_cast<int>(dimensions >> 32);
        *height = static_cast<int>(static_cast<uint32_t>(dimensions));
        return 0;
    }

    bool SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const override {
        return type == MiniRtcNativeVideoFrameD3d11Nv12;
    }

    int ForceIdr() override {
        force_idr_ = true;
        return 0;
    }

    int SetTargetBitrate(int bitrate) override {
        if (bitrate <= 0) return -1;
        bitrate = ClampEncoderTargetBitrate(bitrate, MaxBitrate());
        if (!output_) {
            bitrate_ = bitrate;
            return 0;
        }
        if (bitrate == bitrate_) return 0;
        auto candidate = encoder_config_;
        SetMotionRate(candidate.rcParams, bitrate);
        if (!Reconfigure(candidate)) return -1;
        bitrate_ = bitrate;
        encoder_config_ = candidate;
        return 0;
    }

    int Encode(const RawFrame& raw, std::function<int(const EncodedFrame&)> output) override {
        if ((!output_ || raw.Width() != width_ || raw.Height() != height_) &&
            !Open(raw.Width(), raw.Height())) return -1;
        if (!Upload(raw)) return -1;
        const auto captured_us = raw.CapturedTimestamp();
        const int64_t frame_us = 1'000'000 / init_.frameRateNum;
        const auto duration_us = previous_capture_us_ > 0
            ? std::clamp(captured_us - previous_capture_us_, frame_us, DesktopVideoProfile::kMaxHardwareSampleDurationUs)
            : frame_us;
        const auto encoded = EncodePicture(raw, picture_index_++, std::exchange(force_idr_, false), duration_us);
        if (!encoded) return -1;
        previous_capture_us_ = captured_us;
        output(*encoded);
        return 0;
    }

    bool SupportsControlledDesktopReference() const override { return controlled_reference_; }

    int EncodeControlledDesktopReference(const RawFrame& raw, const DesktopReferenceBudget& budget, int64_t deadline_us,
        const DesktopReferenceOutput& output) override {
        // A resolution change belongs to a real capture and its first IDR.
        if (!controlled_reference_ || !output_ || !picture_index_ ||
            raw.Width() != width_ || raw.Height() != height_ ||
            clock_->CurrentTimeUs() >= deadline_us || !budget()) return 0;
        if (!Upload(raw)) return -1;

        auto fixed_quality = encoder_config_;
        auto& rc = fixed_quality.rcParams;
        rc.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        rc.constQP = {kDesktopReferenceQps.front(), kDesktopReferenceQps.front(), kDesktopReferenceQps.front()};
        rc.enableMinQP = rc.enableMaxQP = rc.enableAQ = rc.enableTemporalAQ = 0;
        rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        if (!Reconfigure(fixed_quality)) {
            Close();
            return -1;
        }

        // An uncommitted candidate cannot change the decoder's reference chain.
        // Re-use the same index for each quality, then move on even if none fit.
        const auto index = picture_index_++;
        bool valid = true;
        for (unsigned slot = 0; slot < kDesktopReferenceQps.size(); ++slot) {
            if (clock_->CurrentTimeUs() >= deadline_us || !budget()) break;
            const auto qp = kDesktopReferenceQps[slot];
            std::fill(qp_deltas_.begin(), qp_deltas_.end(), static_cast<int8_t>(qp - kDesktopReferenceQps.front()));
            const auto encoded = EncodePicture(raw, index, true, 1'000'000 / init_.frameRateNum, slot);
            if (!encoded || encoded->FrameType() != VideoFrameType::kVideoFrameKey ||
                !encoded->QualityStats().HasQp() || std::abs(encoded->QualityStats().qp - qp) > 1) {
                LOG_WARN("NVENC did not honor the controlled IDR request (target QP {})", qp);
                valid = false;
                break;
            }
            const auto available = budget();
            if (!available) break;
            if (encoded->Size() > available) {
                LOG_DEBUG("NVENC desktop IDR exceeds budget: qp={} bytes={} budget={}",
                    qp, encoded->Size(), available);
                continue;
            }
            // The transport checks freshness and the current byte budget under
            // its send lock, then advances the encoder state before enqueueing.
            output(*encoded, [&] {
                NV_ENC_RESTORE_ENCODER_STATE_PARAMS state{};
                state.version = NV_ENC_RESTORE_ENCODER_STATE_PARAMS_VER;
                state.bufferIdx = slot;
                state.state = NV_ENC_STATE_RESTORE_FULL;
                valid = Check(api_.nvEncRestoreEncoderState(session_, &state), "adopt IDR");
                return valid;
            });
            break;
        }
        const bool restored = Reconfigure(encoder_config_);
        if (valid && restored) return 0;
        // Reopen on the next input so recovery stays in NVENC and starts with an IDR.
        Close();
        return -1;
    }

private:
    bool LoadDriver() {
        module_ = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module_) return false;
        using GetVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
        using CreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
        const auto get_version = reinterpret_cast<GetVersion>(GetProcAddress(module_, "NvEncodeAPIGetMaxSupportedVersion"));
        const auto create = reinterpret_cast<CreateInstance>(GetProcAddress(module_, "NvEncodeAPICreateInstance"));
        uint32_t version{};
        if (!get_version || !create || get_version(&version) != NV_ENC_SUCCESS ||
            version < (NVENCAPI_MAJOR_VERSION << 4 | NVENCAPI_MINOR_VERSION)) return false;
        api_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        return Check(create(&api_), "load API");
    }

    bool Check(NVENCSTATUS status, const char* operation) const {
        if (status == NV_ENC_SUCCESS) return true;
        LOG_WARN("NVENC {} failed (status {})", operation, static_cast<int>(status));
        return false;
    }

    bool HasCapability(NV_ENC_CAPS capability) const {
        NV_ENC_CAPS_PARAM query{};
        query.version = NV_ENC_CAPS_PARAM_VER;
        query.capsToQuery = capability;
        int supported{};
        return api_.nvEncGetEncodeCaps(session_, NV_ENC_CODEC_H264_GUID, &query, &supported) == NV_ENC_SUCCESS && supported != 0;
    }

    int MaxBitrate() const {
        return config_.max_bitrate > 0 ? config_.max_bitrate : kDefaultMaxEncoderBitrateBps;
    }

    void SetMotionRate(NV_ENC_RC_PARAMS& rc, int bitrate) const {
        rc.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        rc.averageBitRate = bitrate;
        rc.maxBitRate = DesktopVideoProfile::PeakBitrateBps(bitrate, MaxBitrate());
        const auto initial_buffer_bits = DesktopVideoProfile::VbvBufferBits(bitrate);
        // NVENC's rate control advances at the configured frame rate. A sparse
        // desktop can carry keyframe pressure into the next scrolling burst.
        // Allow one second of VBV capacity at higher rates while keeping the
        // startup fullness appropriate for a low-latency first picture.
        rc.vbvBufferSize = bitrate >= DesktopVideoProfile::kHighBitrateThresholdBps
            ? bitrate : initial_buffer_bits;
        rc.vbvInitialDelay = initial_buffer_bits;
        rc.enableMinQP = 1;
        rc.minQP = {12, 14, 12};
        if (bitrate >= 16'000'000) {
            rc.enableMaxQP = 1;
            rc.maxQP = {30, 32, 30};
        } else if (bitrate >= 8'000'000) {
            rc.enableMaxQP = 1;
            rc.maxQP = {34, 36, 34};
        } else if (bitrate >= 4'000'000) {
            rc.enableMaxQP = 1;
            rc.maxQP = {38, 40, 38};
        } else {
            rc.enableMaxQP = 0;
        }
    }

    bool Open(uint32_t width, uint32_t height) {
        Close();
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
        open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open.device = device_.get();
        open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        open.apiVersion = NVENCAPI_VERSION;
        if (!Check(api_.nvEncOpenEncodeSessionEx(&open, &session_), "open session")) return false;
        controlled_reference_ =
            config_.video_content_type == VideoContentType::ScreenContent &&
            config_.video_degradation_preference == VideoDegradationPreference::MaintainResolution &&
            api_.nvEncRestoreEncoderState &&
            HasCapability(NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE) &&
            HasCapability(NV_ENC_CAPS_SUPPORT_DYN_FORCE_CONSTQP);

        NV_ENC_PRESET_CONFIG preset{};
        preset.version = NV_ENC_PRESET_CONFIG_VER;
        preset.presetCfg.version = NV_ENC_CONFIG_VER;
        const auto tuning = NV_ENC_TUNING_INFO_LOW_LATENCY;
        if (!Check(api_.nvEncGetEncodePresetConfigEx(session_, NV_ENC_CODEC_H264_GUID,
            NV_ENC_PRESET_P5_GUID, tuning, &preset), "get H.264 preset")) return false;

        encoder_config_ = preset.presetCfg;
        encoder_config_.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        encoder_config_.gopLength = config_.key_frame_interval > 0
            ? static_cast<uint32_t>(config_.key_frame_interval) : NVENC_INFINITE_GOPLENGTH;
        encoder_config_.frameIntervalP = 1;
        auto& h264 = encoder_config_.encodeCodecConfig.h264Config;
        h264.idrPeriod = encoder_config_.gopLength;
        h264.repeatSPSPPS = 1;
        h264.enableIntraRefresh = 0;
        h264.enableVFR = 1;
        h264.entropyCodingMode = NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
        h264.adaptiveTransformMode = NV_ENC_H264_ADAPTIVE_TRANSFORM_ENABLE;
        h264.maxNumRefFrames = 1;
        h264.enableFillerDataInsertion = 0;
        auto& vui = h264.h264VUIParameters;
        vui.videoSignalTypePresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = 0;
        vui.colourDescriptionPresentFlag = 1;
        vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        vui.bitstreamRestrictionFlag = 1;

        auto& rc = encoder_config_.rcParams;
        SetMotionRate(rc, bitrate_);
        rc.targetQuality = 0;
        rc.enableLookahead = rc.enableTemporalAQ = rc.enableNonRefP = 0;
        rc.enableInitialRCQP = 0;
        rc.zeroReorderDelay = 1;
        rc.enableAQ = 1;
        rc.aqStrength = 8;
        rc.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
        rc.qpMapMode = controlled_reference_ ? NV_ENC_QP_MAP_DELTA : NV_ENC_QP_MAP_DISABLED;

        init_ = {};
        init_.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init_.encodeGUID = NV_ENC_CODEC_H264_GUID;
        init_.presetGUID = NV_ENC_PRESET_P5_GUID;
        init_.tuningInfo = tuning;
        init_.encodeWidth = init_.darWidth = width;
        init_.encodeHeight = init_.darHeight = height;
        init_.frameRateNum = std::clamp(config_.max_frame_rate, 1, 60);
        init_.frameRateDen = 1;
        init_.enablePTD = 1;
        if (controlled_reference_) init_.numStateBuffers = static_cast<uint32_t>(kDesktopReferenceQps.size());
        init_.encodeConfig = &encoder_config_;
        if (!Check(api_.nvEncInitializeEncoder(session_, &init_), "initialize H.264")) return false;

        const D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_NV12,
            {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, input_.put()))) return false;
        NV_ENC_REGISTER_RESOURCE input{};
        input.version = NV_ENC_REGISTER_RESOURCE_VER;
        input.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        input.resourceToRegister = input_.get();
        input.width = width;
        input.height = height;
        input.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        if (!Check(api_.nvEncRegisterResource(session_, &input), "register D3D11 input")) return false;
        registered_ = input.registeredResource;
        NV_ENC_CREATE_BITSTREAM_BUFFER output{};
        output.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        if (!Check(api_.nvEncCreateBitstreamBuffer(session_, &output), "create bitstream buffer")) return false;
        output_ = output.bitstreamBuffer;

        width_ = width;
        height_ = height;
        picture_index_ = 0;
        previous_capture_us_ = 0;
        force_idr_ = true;
        if (controlled_reference_)
            qp_deltas_.resize(static_cast<size_t>((width + 15) / 16) * ((height + 15) / 16));
        resolution_.store(static_cast<uint64_t>(width) << 32 | height, std::memory_order_relaxed);
        LOG_INFO("NVENC desktop encoder opened: {}x{} {} fps", width, height, init_.frameRateNum);
        return true;
    }

    void Close() {
        if (!session_) return;
        if (output_) api_.nvEncDestroyBitstreamBuffer(session_, std::exchange(output_, nullptr));
        if (registered_) api_.nvEncUnregisterResource(session_, std::exchange(registered_, nullptr));
        input_ = nullptr;
        api_.nvEncDestroyEncoder(std::exchange(session_, nullptr));
    }

    bool Reconfigure(NV_ENC_CONFIG& config) {
        NV_ENC_RECONFIGURE_PARAMS params{};
        params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        params.reInitEncodeParams = init_;
        params.reInitEncodeParams.encodeConfig = &config;
        return Check(api_.nvEncReconfigureEncoder(session_, &params), "reconfigure rate control");
    }

    bool Upload(const RawFrame& raw) {
        if (const auto* native = raw.NativeFrame()) {
            if (native->type == MiniRtcNativeVideoFrameD3d11Nv12) {
                auto* source = static_cast<ID3D11Texture2D*>(native->payload.d3d11_nv12.texture);
                D3D11_TEXTURE2D_DESC desc{};
                source->GetDesc(&desc);
                winrt::com_ptr<ID3D11Device> source_device;
                source->GetDevice(source_device.put());
                const auto subresource = native->payload.d3d11_nv12.subresource;
                if (source_device.get() == device_.get() && desc.Format == DXGI_FORMAT_NV12 &&
                    desc.Width >= width_ && desc.Height >= height_ && desc.MipLevels == 1 && subresource < desc.ArraySize) {
                    const D3D11_BOX box{0, 0, 0, width_, height_, 1};
                    context_->CopySubresourceRegion(input_.get(), 0, 0, 0, 0, source, subresource, &box);
                    return true;
                }
            }
            RawFrame readable(raw);
            return readable.MaterializeNativeFrame() && UploadPixels(readable);
        }
        return UploadPixels(raw);
    }

    bool UploadPixels(const RawFrame& raw) {
        size_t bytes{};
        if (!raw.Buffer() || !GetNv12FrameSize(width_, height_, &bytes) || raw.Size() < bytes) return false;
        context_->UpdateSubresource(input_.get(), 0, nullptr, raw.Buffer(), width_, 0);
        return true;
    }

    std::optional<EncodedFrame> EncodePicture(const RawFrame& raw, uint32_t index, bool idr, int64_t duration_us,
        std::optional<unsigned> state_slot = std::nullopt) {
        NV_ENC_MAP_INPUT_RESOURCE map{};
        map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        map.registeredResource = registered_;
        if (!Check(api_.nvEncMapInputResource(session_, &map), "map D3D11 input")) return {};

        NV_ENC_PIC_PARAMS picture{};
        picture.version = NV_ENC_PIC_PARAMS_VER;
        picture.inputWidth = width_;
        picture.inputHeight = height_;
        picture.inputBuffer = map.mappedResource;
        picture.bufferFmt = map.mappedBufferFmt;
        picture.outputBitstream = output_;
        picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        picture.inputTimeStamp = raw.CapturedTimestamp();
        picture.inputDuration = duration_us;
        picture.frameIdx = index;
        if (idr) picture.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        if (state_slot) {
            picture.encodePicFlags |= NV_ENC_PIC_FLAG_DISABLE_ENC_STATE_ADVANCE;
            picture.stateBufferIdx = *state_slot;
            picture.qpDeltaMap = qp_deltas_.data();
            picture.qpDeltaMapSize = static_cast<uint32_t>(qp_deltas_.size());
        }

        std::optional<EncodedFrame> encoded;
        if (Check(api_.nvEncEncodePicture(session_, &picture), "encode picture")) {
            NV_ENC_LOCK_BITSTREAM bits{};
            bits.version = NV_ENC_LOCK_BITSTREAM_VER;
            bits.outputBitstream = output_;
            if (Check(api_.nvEncLockBitstream(session_, &bits), "read bitstream")) {
                if (bits.bitstreamBufferPtr && bits.bitstreamSizeInBytes) {
                    encoded.emplace(static_cast<const uint8_t*>(bits.bitstreamBufferPtr), bits.bitstreamSizeInBytes, width_, height_);
                    encoded->SetEncodedWidth(width_);
                    encoded->SetEncodedHeight(height_);
                    encoded->SetCapturedTimestamp(raw.CapturedTimestamp());
                    encoded->SetEncodedTimestamp(clock_->CurrentTimeUs());
                    encoded->SetFrameType(bits.pictureType == NV_ENC_PIC_TYPE_IDR
                        ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta);
                    if (bits.frameAvgQP <= 51) encoded->SetQp(static_cast<int>(bits.frameAvgQP), 0, 51, true);
                }
                if (!Check(api_.nvEncUnlockBitstream(session_, output_), "unlock bitstream")) encoded.reset();
            }
        }
        if (!Check(api_.nvEncUnmapInputResource(session_, map.mappedResource), "unmap D3D11 input")) encoded.reset();
        return encoded;
    }

    std::shared_ptr<SystemClock> clock_;
    winrt::com_ptr<ID3D11Device> device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<ID3D11Texture2D> input_;
    HMODULE module_{};
    NV_ENCODE_API_FUNCTION_LIST api_{};
    void* session_{};
    NV_ENC_REGISTERED_PTR registered_{};
    NV_ENC_OUTPUT_PTR output_{};
    MediaCodecConfig config_;
    NV_ENC_CONFIG encoder_config_{};
    NV_ENC_INITIALIZE_PARAMS init_{};
    std::vector<int8_t> qp_deltas_;
    std::atomic<uint64_t> resolution_{};
    uint32_t width_{}, height_{}, picture_index_{};
    int64_t previous_capture_us_{};
    int bitrate_{};
    bool force_idr_{};
    bool controlled_reference_{};
};

} // namespace

std::unique_ptr<MediaCodec> CreateWindowsNvencEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config) {
    DXGI_ADAPTER_DESC adapter{};
    if (!GetEncoderAdapter(device, adapter) || adapter.VendorId != kNvidiaAdapterVendor) return nullptr;
    auto encoder = std::make_unique<NvencEncoder>(std::move(clock), device);
    if (encoder->Init(config) == 0) return encoder;
    LOG_WARN("NVENC H.264 could not initialize on the selected NVIDIA adapter");
    return nullptr;
}

} // namespace minirtc
