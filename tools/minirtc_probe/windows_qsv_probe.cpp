#include "windows_hardware_encoder.h"

#include <algorithm>
#include <cstdio>

namespace {

using namespace minirtc;

winrt::com_ptr<ID3D11Device> CreateIntelDevice() {
    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()))) return {};
    for (UINT index = 0;; ++index) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(index, adapter.put()))) return {};
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(adapter->GetDesc1(&description)) || description.VendorId != kIntelAdapterVendor ||
            (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        winrt::com_ptr<ID3D11Device> device;
        if (SUCCEEDED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr))) {
            std::printf("Intel adapter device=0x%04x\n", description.DeviceId);
            return device;
        }
    }
}

bool CheckEncoder(MediaCodec& encoder, const MediaCodecConfig& config) {
    const auto width = static_cast<unsigned>(config.init_width);
    const auto height = static_cast<unsigned>(config.init_height);
    const auto luma_size = static_cast<std::size_t>(width) * height;
    RawFrame frame(luma_size * 3 / 2, width, height);
    std::fill_n(frame.MutableBuffer(), frame.Size(), std::uint8_t{128});
    constexpr int frames_per_rate = 48;
    int64_t timestamp = 1'000'000;
    bool initial = true;
    for (const int bitrate : {config.init_bitrate, 14'000'000, 8'000'000, 30'000'000, 2'000'000}) {
        if (encoder.SetTargetBitrate(bitrate) != 0) return false;
        int frames{};
        int keys{};
        std::size_t peak_delta{};
        std::size_t total_bytes{};
        for (int index = 0; index < frames_per_rate; ++index) {
            auto* pixels = frame.MutableBuffer();
            for (unsigned row = 0; row < height; ++row) {
                auto* line = pixels + static_cast<std::size_t>(row) * width;
                const auto scroll_row = row + static_cast<unsigned>(index) * 8;
                std::fill_n(line, width, static_cast<std::uint8_t>((scroll_row / 12) % 2 == 0 ? 220 : 70));
                const auto left = (scroll_row / 18 * 47) % (width - 192);
                std::fill_n(line + left, 192, std::uint8_t{150});
            }
            frame.SetCapturedTimestamp(timestamp);
            timestamp += 1'000'000 / config.max_frame_rate;
            bool invalid = false;
            const auto result = encoder.Encode(frame, [&](const EncodedFrame& encoded) {
                invalid = invalid || encoded.EncodedWidth() != width || encoded.EncodedHeight() != height ||
                    encoded.Size() == 0;
                ++frames;
                total_bytes += encoded.Size();
                if (encoded.FrameType() == kVideoFrameKey) {
                    ++keys;
                } else {
                    peak_delta = std::max(peak_delta, encoded.Size());
                }
                return 0;
            });
            if (result != 0 || invalid) return false;
        }
        const auto measured_bps = total_bytes * 8 * config.max_frame_rate / frames_per_rate;
        std::printf("%u x %u, %d fps, target %d bps, output %zu bps, frames %d, IDRs %d, peak delta %zu B\n",
            width, height, config.max_frame_rate, bitrate, measured_bps, frames, keys, peak_delta);
        if (frames < frames_per_rate - 1 || (initial && keys < 1)) return false;
        initial = false;
    }
    return true;
}

} // namespace

int main() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    const auto device = CreateIntelDevice();
    if (!device) {
        std::puts("SKIP: No usable Intel D3D11 adapter");
        return 77;
    }
    const auto clock = std::make_shared<SystemClock>();
    for (const int fps : {60, 30}) {
        MediaCodecConfig config;
        config.max_frame_rate = fps;
        config.init_bitrate = 2'000'000;
        auto encoder = CreateWindowsQsvEncoder(clock, device.get(), config);
        if (!encoder) {
            std::fputs("Encoder initialization failed\n", stderr);
            return 1;
        }
        const auto name = encoder->GetEncoderName();
        std::printf("Encoder: %s\n", name.c_str());
        if (!CheckEncoder(*encoder, config)) return 1;
    }
    return 0;
}
