#include "capture_pixels.h"

#include "bt709_nv12.h"
#include "d3d11_video.h"
#include "dxgi_capturer.h"
#include "video_frame.h"

#include <p2premote/media_settings.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace p2premote {
namespace {

void ConvertBgraToNv12Cpu(const std::uint8_t* src, int src_pitch, int src_w, int src_h,
    std::uint8_t* dst_y, std::uint8_t* dst_uv, int dst_w, int dst_h) {
    ConvertBgraToNv12Bt709Scaled(src, src_pitch, src_w, src_h, dst_y, dst_w, dst_uv, dst_w, dst_w, dst_h);
}

} // namespace

std::pair<int, int> ScaledCaptureSize(int width, int height, int max_width, int max_height) noexcept {
    const auto scale = std::min({1.0, static_cast<double>(max_width) / width, static_cast<double>(max_height) / height,
        std::sqrt(desktop_video_max_pixels / (static_cast<double>(width) * height))});
    return {std::max(2, static_cast<int>(width * scale) & ~1), std::max(2, static_cast<int>(height * scale) & ~1)};
}

std::shared_ptr<Nv12Frame> ConvertBgraToNv12(const std::uint8_t* source, int pitch, int width, int height,
    int output_width, int output_height) {
    auto output = Nv12Frame::Create(output_width, output_height);
    ConvertBgraToNv12Cpu(source, pitch, width, height, output->MutableDataY(), output->MutableDataUV(),
        output_width, output_height);
    return output;
}

CapturePixels::CapturePixels(ID3D11Device* device) : device_(device) { device->GetImmediateContext(context_.put()); }
CapturePixels::~CapturePixels() {
    staging_ = nullptr;
    ResetGpuNv12();
    context_->ClearState();
    context_->Flush();
}

void CapturePixels::ResetGpuNv12() noexcept {
    gpu_nv12_ = nullptr;
    staging_nv12_ = nullptr;
    nv12_width_ = nv12_height_ = 0;
}

std::shared_ptr<Nv12Frame> CapturePixels::ConvertNv12OnGpu(const CapturedFrame& frame,
    D3d11VideoConverter& converter, int output_width, int output_height) {
    if (nv12_width_ != output_width || nv12_height_ != output_height || !gpu_nv12_ || !staging_nv12_) {
        ResetGpuNv12();
        const D3D11_TEXTURE2D_DESC gpu_desc{static_cast<UINT>(output_width), static_cast<UINT>(output_height),
            1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
        winrt::check_hresult(device_->CreateTexture2D(&gpu_desc, nullptr, gpu_nv12_.put()));
        const D3D11_TEXTURE2D_DESC staging_desc{static_cast<UINT>(output_width), static_cast<UINT>(output_height),
            1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        winrt::check_hresult(device_->CreateTexture2D(&staging_desc, nullptr, staging_nv12_.put()));
        nv12_width_ = output_width;
        nv12_height_ = output_height;
    }
    const RECT destination{0, 0, output_width, output_height};
    converter.Blit(frame.texture.get(), 0, frame.metadata.width, frame.metadata.height, gpu_nv12_.get(), destination);
    context_->CopyResource(staging_nv12_.get(), gpu_nv12_.get());
    auto output = Nv12Frame::Create(output_width, output_height);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(context_->Map(staging_nv12_.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const auto row_pitch = static_cast<std::size_t>(mapped.RowPitch);
    const auto width = static_cast<std::size_t>(output_width);
    const auto height = static_cast<std::size_t>(output_height);
    const bool valid_pitch = row_pitch >= width;
    if (valid_pitch) {
        const auto* src_y = static_cast<const std::uint8_t*>(mapped.pData);
        const auto* src_uv = src_y + row_pitch * height;
        if (row_pitch == width) {
            std::memcpy(output->MutableDataY(), src_y, width * height * 3 / 2);
        } else {
            auto* dst_y = output->MutableDataY();
            for (std::size_t row = 0; row < height; ++row) {
                std::memcpy(dst_y + row * width, src_y + row * row_pitch, width);
            }
            auto* dst_uv = output->MutableDataUV();
            for (std::size_t row = 0; row < height / 2; ++row) {
                std::memcpy(dst_uv + row * width, src_uv + row * row_pitch, width);
            }
        }
    }
    context_->Unmap(staging_nv12_.get(), 0);
    return valid_pitch ? output : nullptr;
}

std::shared_ptr<Nv12Frame> CapturePixels::ConvertNv12Cpu(const CapturedFrame& frame, int output_width, int output_height) {
    EnsureStaging(frame.metadata.width, frame.metadata.height);
    const D3D11_BOX content{0, 0, 0, frame.metadata.width, frame.metadata.height, 1};
    context_->CopySubresourceRegion(staging_.get(), 0, 0, 0, 0, frame.texture.get(), 0, &content);
    auto output = Nv12Frame::Create(output_width, output_height);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped));
    ConvertBgraToNv12Cpu(static_cast<const std::uint8_t*>(mapped.pData), static_cast<int>(mapped.RowPitch),
        static_cast<int>(frame.metadata.width), static_cast<int>(frame.metadata.height),
        output->MutableDataY(), output->MutableDataUV(), output_width, output_height);
    context_->Unmap(staging_.get(), 0);
    return output;
}

void CapturePixels::EnsureStaging(UINT width, UINT height) {
    if (staging_ && staging_width_ == width && staging_height_ == height) return;
    D3D11_TEXTURE2D_DESC spec{};
    spec.Width = width;
    spec.Height = height;
    spec.MipLevels = spec.ArraySize = spec.SampleDesc.Count = 1;
    spec.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    spec.Usage = D3D11_USAGE_STAGING;
    spec.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_ = nullptr;
    winrt::check_hresult(device_->CreateTexture2D(&spec, nullptr, staging_.put()));
    staging_width_ = width;
    staging_height_ = height;
}

} // namespace p2premote
