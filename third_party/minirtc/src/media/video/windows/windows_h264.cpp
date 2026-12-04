#include "windows_h264.h"
#include "dxgi_nv12_frame.h"

#include "openh264_decoder.h"

#include <codecapi.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

#include <cstring>
#include <deque>

namespace minirtc {
namespace {

using winrt::check_hresult;
using winrt::com_ptr;
using p2premote::native_minirtc::DxgiNv12Frame;

struct Apartment {
    Apartment() : initialized(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~Apartment() { if (initialized) CoUninitialize(); }
    bool initialized;
};

bool StartMediaFoundation() {
    struct Runtime {
        bool started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        ~Runtime() { if (started) MFShutdown(); }
    };
    static const Runtime runtime;
    return runtime.started;
}

com_ptr<IMFMediaType> VideoType(const GUID& subtype) {
    com_ptr<IMFMediaType> type;
    check_hresult(MFCreateMediaType(type.put()));
    check_hresult(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    check_hresult(type->SetGUID(MF_MT_SUBTYPE, subtype));
    check_hresult(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    return type;
}

void Enable(ICodecAPI* api, const GUID& key) {
    VARIANT value{};
    value.vt = VT_BOOL;
    value.boolVal = VARIANT_TRUE;
    if (api) api->SetValue(&key, &value);
}

struct Transform {
    Transform(com_ptr<IMFTransform> codec, ID3D11Device* device) : mft(std::move(codec)) {
        UINT token{};
        check_hresult(MFCreateDXGIDeviceManager(&token, manager.put()));
        check_hresult(manager->ResetDevice(device, token));
        check_hresult(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager.get())));
        if (const auto result = mft->GetStreamIDs(1, &input, 1, &output); result != E_NOTIMPL) check_hresult(result);
    }

    ~Transform() {
        if (auto shutdown = mft.try_as<IMFShutdown>()) shutdown->Shutdown();
        else mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }

    void Start() {
        check_hresult(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        check_hresult(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    }

    HRESULT Pull(com_ptr<IMFSample>& sample) {
        MFT_OUTPUT_STREAM_INFO info{};
        check_hresult(mft->GetOutputStreamInfo(output, &info));
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            com_ptr<IMFMediaBuffer> buffer;
            check_hresult(MFCreateSample(sample.put()));
            check_hresult(MFCreateAlignedMemoryBuffer(info.cbSize, info.cbAlignment ? info.cbAlignment - 1 : 0, buffer.put()));
            check_hresult(sample->AddBuffer(buffer.get()));
        }
        MFT_OUTPUT_DATA_BUFFER entry{output, sample.get(), 0, nullptr};
        DWORD status{};
        const HRESULT result = mft->ProcessOutput(0, 1, &entry, &status);
        if (entry.pEvents) entry.pEvents->Release();
        if (entry.pSample != sample.get()) sample.attach(entry.pSample);
        return result;
    }

    com_ptr<IMFTransform> mft;
    com_ptr<IMFDXGIDeviceManager> manager;
    DWORD input{}, output{};
};

struct BufferLock {
    explicit BufferLock(IMFMediaBuffer* buffer) : buffer(buffer) {
        check_hresult(buffer->Lock(&data, nullptr, &size));
    }
    ~BufferLock() { buffer->Unlock(); }
    IMFMediaBuffer* buffer;
    BYTE* data{};
    DWORD size{};
};

unsigned AnnexBUnits(const uint8_t* data, size_t size) {
    unsigned mask{};
    for (size_t i = 2; i + 1 < size; ++i) {
        if (data[i - 2] == 0 && data[i - 1] == 0 && data[i] == 1) mask |= 1u << (data[i + 1] & 31);
    }
    return mask;
}

class WindowsDecoder final : public MediaCodec {
public:
    WindowsDecoder(std::shared_ptr<SystemClock> clock, ID3D11Device* device) : clock_(std::move(clock)) { device_.copy_from(device); }
    ~WindowsDecoder() override { Apartment apartment; transform_.reset(); }

    int Init() override {
        Apartment apartment;
        try {
            if (!StartMediaFoundation()) winrt::throw_hresult(E_FAIL);
            com_ptr<ID3D11VideoDevice> video = device_.as<ID3D11VideoDevice>();
            BOOL supported{};
            check_hresult(video->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_H264_VLD_NOFGT, DXGI_FORMAT_NV12, &supported));
            if (!supported) winrt::throw_hresult(MF_E_UNSUPPORTED_D3D_TYPE);
            com_ptr<IMFTransform> mft;
            check_hresult(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                __uuidof(IMFTransform), mft.put_void()));
            com_ptr<IMFAttributes> attributes;
            check_hresult(mft->GetAttributes(attributes.put()));
            attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
            attributes->SetUINT32(CODECAPI_AVDecVideoAcceleration_H264, TRUE);
            const auto api = mft.try_as<ICodecAPI>();
            Enable(api.get(), CODECAPI_AVLowLatencyMode);
            Enable(api.get(), CODECAPI_AVDecVideoAcceleration_H264);
            transform_ = std::make_unique<Transform>(std::move(mft), device_.get());
            const auto input = VideoType(MFVideoFormat_H264);
            check_hresult(transform_->mft->SetInputType(transform_->input, input.get(), 0));
            ChooseOutput();
            transform_->Start();
            return 0;
        } catch (const winrt::hresult_error& error) {
            LOG_WARN("DXVA H.264 decoder initialization failed (0x{:08x})", static_cast<uint32_t>(error.code().value));
            return StartSoftware();
        }
    }

    std::string GetDecoderName() const override { return software_ ? software_->GetDecoderName() : "Media Foundation H.264 (DXVA requested)"; }

    int Decode(std::unique_ptr<ReceivedFrame> received, std::function<void(const DecodedFrame*)> output) override {
        if (software_) return software_->Decode(std::move(received), std::move(output));
        if (!received || !received->Size() || received->Size() > 8 * 1024 * 1024) return -1;
        Apartment apartment;
        try {
            const int frames = DecodeHardware(*received, output);
            if (frames) failures_ = 0;
            return frames;
        } catch (const winrt::hresult_error& error) {
            LOG_WARN("DXVA H.264 decode failed (0x{:08x})", static_cast<uint32_t>(error.code().value));
            if (++failures_ >= 3 || error.code() == MF_E_UNSUPPORTED_D3D_TYPE) {
                if (StartSoftware() != 0) return -1;
                return software_->Decode(std::move(received), std::move(output));
            }
            timestamps_.clear();
            transform_->mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            transform_->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            return -1;
        }
    }

private:
    int StartSoftware() {
        timestamps_.clear();
        transform_.reset();
        software_ = std::make_unique<OpenH264Decoder>(clock_, true);
        LOG_INFO("Using OpenH264 software decoder fallback");
        return software_->Init();
    }

    void ChooseOutput() {
        for (DWORD i = 0;; ++i) {
            com_ptr<IMFMediaType> type;
            check_hresult(transform_->mft->GetOutputAvailableType(transform_->output, i, type.put()));
            GUID subtype{};
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_NV12) continue;
            if (FAILED(transform_->mft->SetOutputType(transform_->output, type.get(), 0))) continue;
            check_hresult(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &width_, &height_));
            MFVideoArea aperture{};
            if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<BYTE*>(&aperture), sizeof(aperture), nullptr)) &&
                !aperture.OffsetX.value && !aperture.OffsetY.value && aperture.Area.cx > 0 && aperture.Area.cy > 0 &&
                static_cast<UINT>(aperture.Area.cx) <= width_ && static_cast<UINT>(aperture.Area.cy) <= height_) {
                width_ = static_cast<UINT>(aperture.Area.cx);
                height_ = static_cast<UINT>(aperture.Area.cy);
            }
            return;
        }
    }

    int DecodeHardware(const ReceivedFrame& frame, const std::function<void(const DecodedFrame*)>& output) {
        const bool prefix = AnnexBUnits(frame.Buffer(), frame.Size()) == 0;
        const DWORD size = static_cast<DWORD>(frame.Size() + (prefix ? 4 : 0));
        com_ptr<IMFSample> input;
        com_ptr<IMFMediaBuffer> bytes;
        check_hresult(MFCreateSample(input.put()));
        check_hresult(MFCreateMemoryBuffer(size, bytes.put()));
        {
            const BufferLock payload(bytes.get());
            if (prefix) std::memcpy(payload.data, "\0\0\0\1", 4);
            std::memcpy(payload.data + (prefix ? 4 : 0), frame.Buffer(), frame.Size());
        }
        check_hresult(bytes->SetCurrentLength(size));
        check_hresult(input->AddBuffer(bytes.get()));
        check_hresult(input->SetSampleTime(next_time_));
        check_hresult(input->SetSampleDuration(166'667));
        if (timestamps_.size() >= 16) winrt::throw_hresult(MF_E_INVALID_STREAM_DATA);
        check_hresult(transform_->mft->ProcessInput(transform_->input, input.get(), 0));
        timestamps_.push_back({next_time_, frame.CapturedTimestamp(), frame.ReceivedTimestamp()});
        next_time_ += 166'667;
        int frames = 0;
        for (;;) {
            com_ptr<IMFSample> sample;
            const auto result = transform_->Pull(sample);
            if (result == MF_E_TRANSFORM_NEED_MORE_INPUT) return frames;
            if (result == MF_E_TRANSFORM_STREAM_CHANGE) { ChooseOutput(); continue; }
            check_hresult(result);
            winrt::check_pointer(sample.get());
            Emit(std::move(sample), output);
            ++frames;
        }
    }

    void Emit(com_ptr<IMFSample> sample, const std::function<void(const DecodedFrame*)>& output) {
        if (timestamps_.empty()) return;
        LONGLONG time{};
        if (SUCCEEDED(sample->GetSampleTime(&time))) {
            while (timestamps_.size() > 1 && timestamps_.front().time < time) timestamps_.pop_front();
        }
        const auto timestamps = timestamps_.front();
        timestamps_.pop_front();
        com_ptr<IMFMediaBuffer> buffer;
        check_hresult(sample->GetBufferByIndex(0, buffer.put()));
        auto surface = buffer.try_as<IMFDXGIBuffer>();
        if (!surface) winrt::throw_hresult(MF_E_UNSUPPORTED_D3D_TYPE);
        com_ptr<ID3D11Texture2D> texture;
        UINT subresource{};
        check_hresult(surface->GetResource(__uuidof(ID3D11Texture2D), texture.put_void()));
        check_hresult(surface->GetSubresourceIndex(&subresource));
        const auto native = std::unique_ptr<DxgiNv12Frame, decltype(&DxgiNv12Frame::Release)>(
            new DxgiNv12Frame(texture.get(), subresource, width_, height_, sample.as<IUnknown>()), &DxgiNv12Frame::Release);
        DecodedFrame decoded;
        decoded.SetSize(static_cast<size_t>(width_) * height_ * 3 / 2);
        decoded.SetWidth(width_);
        decoded.SetHeight(height_);
        decoded.SetDecodedWidth(width_);
        decoded.SetDecodedHeight(height_);
        decoded.SetCapturedTimestamp(timestamps.captured);
        decoded.SetReceivedTimestamp(timestamps.received);
        decoded.SetDecodedTimestamp(clock_->CurrentTimeUs());
        decoded.SetNativeFrame(&native->descriptor);
        if (!reported_) {
            LOG_INFO("Hardware H.264 decoder produced a D3D11 NV12 frame (DXVA)");
            reported_ = true;
        }
        output(&decoded);
    }

    struct Timestamps { LONGLONG time; int64_t captured; int64_t received; };
    std::shared_ptr<SystemClock> clock_;
    com_ptr<ID3D11Device> device_;
    std::unique_ptr<Transform> transform_;
    std::unique_ptr<OpenH264Decoder> software_;
    std::deque<Timestamps> timestamps_;
    LONGLONG next_time_{};
    UINT width_{}, height_{}, failures_{};
    bool reported_{};
};

} // namespace

std::unique_ptr<MediaCodec> CreateWindowsH264Decoder(std::shared_ptr<SystemClock> clock, void* device) {
    return std::make_unique<WindowsDecoder>(std::move(clock), static_cast<ID3D11Device*>(device));
}

} // namespace minirtc
