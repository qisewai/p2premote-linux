#include "windows_h264.h"
#include "windows_hardware_encoder.h"
#include "windows_nvenc.h"

namespace minirtc {
namespace {

using EncoderFactory = std::unique_ptr<MediaCodec>(*)(std::shared_ptr<SystemClock>,
    ID3D11Device*, const MediaCodecConfig&);

EncoderFactory EncoderForVendor(UINT vendor) {
    switch (vendor) {
    case kNvidiaAdapterVendor: return CreateWindowsNvencEncoder;
    case kIntelAdapterVendor: return CreateWindowsQsvEncoder;
    case kAmdAdapterVendor: return CreateWindowsAmfEncoder;
    default: return nullptr;
    }
}

} // namespace

std::unique_ptr<MediaCodec> CreateWindowsH264Encoder(std::shared_ptr<SystemClock> clock,
    const MediaCodecConfig& config, void* capture_device) {
    auto* device = static_cast<ID3D11Device*>(capture_device);
    DXGI_ADAPTER_DESC capture_adapter{};
    const bool has_capture_adapter = GetEncoderAdapter(device, capture_adapter);
    if (has_capture_adapter) {
        if (const auto factory = EncoderForVendor(capture_adapter.VendorId)) {
            if (auto encoder = factory(clock, device, config)) return encoder;
        }
    }

    // Keep capture on its existing device. A separate encoder adapter can
    // accept a readback of the NV12 frame when the capture adapter cannot encode.
    winrt::com_ptr<IDXGIFactory1> dxgi;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), dxgi.put_void()))) {
        for (UINT index = 0;; ++index) {
            winrt::com_ptr<IDXGIAdapter1> adapter;
            if (FAILED(dxgi->EnumAdapters1(index, adapter.put()))) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                (has_capture_adapter &&
                 desc.AdapterLuid.HighPart == capture_adapter.AdapterLuid.HighPart &&
                 desc.AdapterLuid.LowPart == capture_adapter.AdapterLuid.LowPart)) continue;
            const auto factory = EncoderForVendor(desc.VendorId);
            if (!factory) continue;
            winrt::com_ptr<ID3D11Device> encode_device;
            if (FAILED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                encode_device.put(), nullptr, nullptr))) continue;
            if (auto encoder = factory(clock, encode_device.get(), config)) return encoder;
        }
    }
    LOG_ERROR("No native GPU could initialize a Windows H.264 encoder");
    return nullptr;
}

} // namespace minirtc
