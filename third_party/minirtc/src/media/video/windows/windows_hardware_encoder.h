#pragma once

#include "media_codec.h"

#include <d3d11_4.h>
#include <dxgi.h>
#include <winrt/base.h>

namespace minirtc {

inline constexpr UINT kAmdAdapterVendor = 0x1002;
inline constexpr UINT kIntelAdapterVendor = 0x8086;
inline constexpr UINT kNvidiaAdapterVendor = 0x10de;

inline bool GetEncoderAdapter(ID3D11Device* device, DXGI_ADAPTER_DESC& desc) {
    winrt::com_ptr<IDXGIDevice> dxgi;
    winrt::com_ptr<IDXGIAdapter> adapter;
    return device && SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), dxgi.put_void())) &&
        SUCCEEDED(dxgi->GetAdapter(adapter.put())) && SUCCEEDED(adapter->GetDesc(&desc));
}

inline bool EnableDesktopReferenceStaging(ID3D11Device* device, const MediaCodecConfig& config) {
    if (config.video_content_type != VideoContentType::ScreenContent ||
        config.video_degradation_preference != VideoDegradationPreference::MaintainResolution ||
        (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) return false;

    winrt::com_ptr<ID3D11DeviceContext> context;
    device->GetImmediateContext(context.put());
    const auto protection = context.try_as<ID3D11Multithread>();
    if (!protection) return false;
    if (!protection->GetMultithreadProtected()) protection->SetMultithreadProtected(TRUE);
    return protection->GetMultithreadProtected() != FALSE;
}

std::unique_ptr<MediaCodec> CreateWindowsAmfEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config);
std::unique_ptr<MediaCodec> CreateWindowsQsvEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config);

} // namespace minirtc
