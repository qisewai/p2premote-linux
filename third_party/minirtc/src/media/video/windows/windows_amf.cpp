#include "windows_hardware_encoder.h"

#include "bitrate_limits.h"
#include "h264_bitstream_parser.h"
#include "log.h"

#include <components/ColorSpace.h>
#include <components/VideoEncoderVCE.h>
#include <core/Buffer.h>
#include <core/Factory.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>

namespace minirtc {
namespace {

using namespace std::chrono_literals;

class AmfEncoder final : public MediaCodec {
public:
    AmfEncoder(std::shared_ptr<SystemClock> clock, ID3D11Device* device) : clock_(std::move(clock)) {
        device_.copy_from(device);
    }

    ~AmfEncoder() override {
        CloseEncoder();
        if (context_) context_->Terminate();
        context_.Release();
        if (runtime_) FreeLibrary(runtime_);
    }

    int Init(const MediaCodecConfig& config) override {
        config_ = config;
        bitrate_ = std::clamp(config.init_bitrate, 1, MaxBitrate());
        runtime_ = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!runtime_) return -1;
        const auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(runtime_, AMF_INIT_FUNCTION_NAME));
        if (!init || init(AMF_FULL_VERSION, &factory_) != AMF_OK || !factory_ ||
            factory_->CreateContext(&context_) != AMF_OK || !context_ ||
            context_->InitDX11(device_.get()) != AMF_OK) return -1;
        staged_reference_ = EnableDesktopReferenceStaging(device_.get(), config);
        return Open(config.init_width, config.init_height) ? 0 : -1;
    }

    std::string GetEncoderName() const override { return "AMD AMF H.264"; }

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
            return CreateWindowsAmfEncoder(clock, device.get(), config);
        };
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
        bitrate = std::min(bitrate, MaxBitrate());
        if (bitrate == bitrate_) return 0;
        const auto peak = DesktopVideoProfile::PeakBitrateBps(bitrate, MaxBitrate());
        const bool configured = bitrate > bitrate_
            ? Set(AMF_VIDEO_ENCODER_PEAK_BITRATE, peak) && Set(AMF_VIDEO_ENCODER_TARGET_BITRATE, bitrate)
            : Set(AMF_VIDEO_ENCODER_TARGET_BITRATE, bitrate) && Set(AMF_VIDEO_ENCODER_PEAK_BITRATE, peak);
        if (!configured) return -1;
        bitrate_ = bitrate;
        return 0;
    }

    int Encode(const RawFrame& frame, std::function<int(const EncodedFrame&)> output) override {
        if ((!encoder_ || frame.Width() != width_ || frame.Height() != height_) &&
            !Open(frame.Width(), frame.Height())) return -1;
        auto surface = MakeSurface(frame);
        if (!surface) return -1;
        surface->SetPts(frame.CapturedTimestamp() * 10);
        if (force_idr_ &&
            (surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                  static_cast<amf_int64>(AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR)) != AMF_OK ||
             surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true) != AMF_OK ||
             surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true) != AMF_OK)) return -1;
        if (encoder_->SubmitInput(surface) != AMF_OK) return -1;
        force_idr_ = false;

        amf::AMFDataPtr data;
        const auto deadline = std::chrono::steady_clock::now() + 100ms;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto result = encoder_->QueryOutput(&data);
            if (result == AMF_OK && data) break;
            if (result != AMF_REPEAT && result != AMF_OK) return -1;
            std::this_thread::sleep_for(1ms);
        }
        if (!data) return -1;
        amf::AMFBufferPtr buffer(data);
        if (!buffer || !buffer->GetNative() || !buffer->GetSize()) return -1;
        amf_int64 type{};
        const bool idr = buffer->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &type) == AMF_OK &&
            type == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR;
        EncodedFrame encoded(static_cast<const uint8_t*>(buffer->GetNative()), buffer->GetSize(), width_, height_);
        encoded.SetEncodedWidth(width_);
        encoded.SetEncodedHeight(height_);
        encoded.SetFrameType(idr ? kVideoFrameKey : kVideoFrameDelta);
        encoded.SetCapturedTimestamp(frame.CapturedTimestamp());
        encoded.SetEncodedTimestamp(clock_->CurrentTimeUs());
        parser_.ParseBitstream(encoded.Buffer(), encoded.Size());
        if (const auto qp = parser_.GetLastSliceQp()) encoded.SetQp(*qp, 0, DesktopVideoProfile::kMaxQp, false);
        if (output) output(encoded);
        return 0;
    }

private:
    template <class T>
    bool Set(const wchar_t* property, T value) {
        return encoder_->SetProperty(property, value) == AMF_OK;
    }

    int MaxBitrate() const { return config_.max_bitrate > 0 ? config_.max_bitrate : kDefaultMaxEncoderBitrateBps; }

    bool Open(uint32_t width, uint32_t height) {
        size_t bytes{};
        if (!GetNv12FrameSize(width, height, &bytes)) return false;
        CloseEncoder();
        if (factory_->CreateComponent(context_, AMFVideoEncoderVCE_AVC, &encoder_) != AMF_OK || !encoder_) return false;
        const auto fps = std::clamp(config_.max_frame_rate, 1, 60);
        if (!Set(AMF_VIDEO_ENCODER_USAGE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY)) ||
            !Set(AMF_VIDEO_ENCODER_PROFILE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_PROFILE_BASELINE)) ||
            !Set(AMF_VIDEO_ENCODER_FRAMESIZE, AMFConstructSize(width, height)) ||
            !Set(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(fps, 1)) ||
            !Set(AMF_VIDEO_ENCODER_B_PIC_PATTERN, amf_int64{0}) ||
            !Set(AMF_VIDEO_ENCODER_IDR_PERIOD, static_cast<amf_int64>(std::max(config_.key_frame_interval, 1))) ||
            !Set(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                 static_cast<amf_int64>(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR)) ||
            !Set(AMF_VIDEO_ENCODER_PEAK_BITRATE, static_cast<amf_int64>(DesktopVideoProfile::PeakBitrateBps(bitrate_, MaxBitrate()))) ||
            !Set(AMF_VIDEO_ENCODER_TARGET_BITRATE, static_cast<amf_int64>(bitrate_))) return false;
        const auto vbv_bits = static_cast<amf_int64>(DesktopVideoProfile::VbvBufferBits(bitrate_));
        Set(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbv_bits);
        if (config_.desktop_reference_buffer_bits > 0) {
            const auto fullness = std::clamp<amf_int64>(
                64LL * config_.desktop_reference_buffer_bits / vbv_bits, 1, 64);
            Set(AMF_VIDEO_ENCODER_INITIAL_VBV_BUFFER_FULLNESS, fullness);
        }
        Set(AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
        Set(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
        Set(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, amf_int64{1});
        Set(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
        if (encoder_->Init(amf::AMF_SURFACE_NV12, width, height) != AMF_OK) return false;
        Set(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, amf_int64{10});
        width_ = width;
        height_ = height;
        resolution_.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_relaxed);
        force_idr_ = true;
        config_.desktop_reference_buffer_bits = 0;
        parser_.Reset();
        LOG_INFO("AMD AMF desktop encoder opened: {}x{} {} fps", width, height, fps);
        return true;
    }

    amf::AMFSurfacePtr MakeSurface(const RawFrame& frame) {
        amf::AMFSurfacePtr surface;
        if (const auto* native = frame.NativeFrame();
            native && native->type == MiniRtcNativeVideoFrameD3d11Nv12 &&
            native->payload.d3d11_nv12.subresource == 0) {
            auto* texture = static_cast<ID3D11Texture2D*>(native->payload.d3d11_nv12.texture);
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            winrt::com_ptr<ID3D11Device> device;
            texture->GetDevice(device.put());
            if (device.get() == device_.get() && desc.Format == DXGI_FORMAT_NV12 && desc.ArraySize == 1 &&
                desc.Width == width_ && desc.Height == height_ &&
                context_->CreateSurfaceFromDX11Native(texture, &surface, nullptr) == AMF_OK && surface) return surface;
        }
        if (!frame.NativeFrame()) return CopyPixels(frame);
        RawFrame readable(frame);
        return readable.MaterializeNativeFrame() ? CopyPixels(readable) : amf::AMFSurfacePtr{};
    }

    amf::AMFSurfacePtr CopyPixels(const RawFrame& frame) {
        size_t bytes{};
        amf::AMFSurfacePtr surface;
        if (!frame.Buffer() || !GetNv12FrameSize(width_, height_, &bytes) || frame.Size() < bytes ||
            context_->AllocSurface(amf::AMF_MEMORY_HOST, amf::AMF_SURFACE_NV12, width_, height_, &surface) != AMF_OK ||
            !surface || surface->GetPlanesCount() != 2) return {};
        const auto width = static_cast<size_t>(width_);
        const auto height = static_cast<size_t>(height_);
        const auto* input = frame.Buffer();
        for (size_t index = 0; index < 2; ++index) {
            const auto plane = surface->GetPlaneAt(index);
            if (!plane || !plane->GetNative() || plane->GetHPitch() < static_cast<int>(width)) return {};
            auto* destination = static_cast<uint8_t*>(plane->GetNative());
            const auto rows = index == 0 ? height : height / 2;
            for (size_t row = 0; row < rows; ++row) {
                std::memcpy(destination + row * plane->GetHPitch(), input, width);
                input += width;
            }
        }
        return surface;
    }

    void CloseEncoder() {
        if (encoder_) encoder_->Terminate();
        encoder_.Release();
    }

    std::shared_ptr<SystemClock> clock_;
    winrt::com_ptr<ID3D11Device> device_;
    MediaCodecConfig config_{};
    HMODULE runtime_{};
    amf::AMFFactory* factory_{};
    amf::AMFContextPtr context_;
    amf::AMFComponentPtr encoder_;
    H264BitstreamParser parser_;
    std::atomic<uint64_t> resolution_{};
    uint32_t width_{}, height_{};
    int bitrate_{};
    bool force_idr_{};
    bool staged_reference_{};
};

} // namespace

std::unique_ptr<MediaCodec> CreateWindowsAmfEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config) {
    auto encoder = std::make_unique<AmfEncoder>(std::move(clock), device);
    return encoder->Init(config) == 0 ? std::move(encoder) : nullptr;
}

} // namespace minirtc
