#pragma once

#include "media_codec.h"

#include <d3d11.h>
#include <dxgi.h>
#include <winrt/base.h>

namespace minirtc {

inline constexpr UINT kAmdAdapterVendor = 0x1002;
inline constexpr UINT kIntelAdapterVendor = 0x8086;

inline bool GetEncoderAdapter(ID3D11Device* device, DXGI_ADAPTER_DESC& desc) {
    winrt::com_ptr<IDXGIDevice> dxgi;
    winrt::com_ptr<IDXGIAdapter> adapter;
    return device && SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), dxgi.put_void())) &&
        SUCCEEDED(dxgi->GetAdapter(adapter.put())) && SUCCEEDED(adapter->GetDesc(&desc));
}

std::unique_ptr<MediaCodec> CreateWindowsAmfEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config);
std::unique_ptr<MediaCodec> CreateWindowsQsvEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config);

} // namespace minirtc
