#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>
#include <utility>

namespace p2premote {

struct CapturedFrame;
class D3d11VideoConverter;
struct Nv12Frame;

std::pair<int, int> ScaledCaptureSize(int width, int height, int max_width, int max_height) noexcept;
std::shared_ptr<Nv12Frame> ConvertBgraToNv12(const std::uint8_t* source, int pitch, int width, int height,
    int output_width, int output_height);

class CapturePixels {
public:
    explicit CapturePixels(ID3D11Device* device);
    ~CapturePixels();

    void ResetGpuNv12() noexcept;
    std::shared_ptr<Nv12Frame> ConvertNv12OnGpu(const CapturedFrame& frame,
        D3d11VideoConverter& converter, int output_width, int output_height);
    std::shared_ptr<Nv12Frame> ConvertNv12Cpu(const CapturedFrame& frame, int output_width, int output_height);

private:
    void EnsureStaging(UINT width, UINT height);

    ID3D11Device* device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<ID3D11Texture2D> staging_;
    UINT staging_width_{};
    UINT staging_height_{};
    winrt::com_ptr<ID3D11Texture2D> gpu_nv12_;
    winrt::com_ptr<ID3D11Texture2D> staging_nv12_;
    int nv12_width_{};
    int nv12_height_{};
};

} // namespace p2premote
