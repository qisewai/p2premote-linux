// Exchange this deterministic H.264 fixture between the platform builds.
#include <still_picture.h>
#if defined(_WIN32)
#include "windows_h264.h"
#include "dxgi_nv12_frame.h"
#include <d3d11.h>
#include <winrt/base.h>
#else
#include "linux_h264.h"
#include "openh264_encoder.h"
#endif

#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

using namespace minirtc;
namespace {
using Bytes = std::vector<uint8_t>;
constexpr int width = 1920, height = 1080, count = 138;
constexpr int partial = 18, complete = 72, change = 133;

Bytes Page(bool changed) {
    Bytes image(width * height * 3 / 2, 128);
    std::fill_n(image.begin(), width * height, changed ? 32 : 235);
    if (!changed) {
        for (int y = 42; y < height; ++y)
            for (int x = 40; x < width - 50; ++x)
                if (y % 39 < 13 && x % 11 < 8 && ((x / 11 + x % 11 + y % 39) % 7 < 3))
                    image[y * width + x] = 32;
    }
    return image;
}

struct Platform {
    std::shared_ptr<SystemClock> clock = std::make_shared<SystemClock>();
#if defined(_WIN32)
    winrt::com_ptr<ID3D11Device> device;
    Platform() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
            D3D11_SDK_VERSION, device.put(), nullptr, nullptr));
    }
    auto Encoder() { return CreateWindowsH264Encoder(clock, device.get()); }
    auto Decoder() { return CreateWindowsH264Decoder(clock, device.get()); }
    RawFrame Upload(const Bytes& pixels) {
        D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT};
        D3D11_SUBRESOURCE_DATA data{pixels.data(), width, 0};
        winrt::com_ptr<ID3D11Texture2D> texture;
        winrt::check_hresult(device->CreateTexture2D(&desc, &data, texture.put()));
        using p2premote::native_minirtc::DxgiNv12Frame;
        auto* owner = new DxgiNv12Frame(texture.get(), 0, width, height);
        RawFrame raw(owner->descriptor);
        DxgiNv12Frame::Release(owner);
        return raw;
    }
#else
    auto Encoder() { return std::make_unique<OpenH264Encoder>(clock); }
    auto Decoder() { return CreateLinuxH264Decoder(clock, false); }
    RawFrame Upload(const Bytes& p) { return RawFrame(p.data(), p.size(), width, height); }
#endif
};

void Encode(Platform& platform, const char* path) {
    std::ofstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    MediaCodecConfig config;
    config.init_bitrate = 1600000;
    auto encoder = platform.Encoder();
    if (encoder->Init(config) != 0) throw std::runtime_error("Encoder initialization failed");
    auto raw = platform.Upload(Page(false));
    for (int i = 0; i < count; ++i) {
        bool request = i == partial || i == complete;
        if (request && encoder->ForceIdr() != 0) throw std::runtime_error("IDR request failed");
        if (i == change) raw = platform.Upload(Page(true));
        raw.SetCapturedTimestamp(1000000 + i * 66000);
        Bytes packet;
        if (encoder->Encode(raw, [&](const EncodedFrame& frame) {
            if (request && frame.FrameType() != kVideoFrameKey) throw std::runtime_error("Missing forced IDR");
            packet.assign(frame.Buffer(), frame.Buffer() + frame.Size());
            return 0;
        }) < 0 || (request && packet.empty())) throw std::runtime_error("Encode failed");
        if (request && !ReadStillPicture(packet.data(), packet.size()).capture)
            throw std::runtime_error("Recovery IDR missing still metadata");
        uint32_t length = static_cast<uint32_t>(packet.size());
        file.write(reinterpret_cast<const char*>(&length), sizeof(length));
        if (length) file.write(reinterpret_cast<const char*>(packet.data()), length);
    }
}

void Decode(Platform& platform, const char* path, int start) {
    std::ifstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    auto decoder = platform.Decoder();
    if (decoder->Init() != 0) throw std::runtime_error("Decoder initialization failed");
    const auto reference = Page(false);
    Bytes pixels(width * height * 3 / 2), previous;
    bool clear = false, changed = false, joined = false;
    for (int i = 0; i < count; ++i) {
        uint32_t length{};
        file.read(reinterpret_cast<char*>(&length), sizeof(length));
        if (length > pixels.size() * 2) throw std::runtime_error("Invalid fixture");
        Bytes packet(length);
        if (!length) continue;
        file.read(reinterpret_cast<char*>(packet.data()), length);
        if (i < start) continue;
        auto received = std::make_unique<ReceivedFrame>(packet.data(), packet.size());
        received->SetCapturedTimestamp(i + 1);
        bool displayed = false;
        if (decoder->Decode(std::move(received), [&](const DecodedFrame* frame) {
            if (frame->Width() != width || frame->Height() != height) throw std::runtime_error("Wrong decoded dimensions");
            const auto* native = frame->NativeFrame();
            if (native) {
                if (native->copy_to_nv12(native->owner, pixels.data(), pixels.size())) throw std::runtime_error("GPU readback failed");
            } else {
                if (!frame->Buffer() || frame->Size() < pixels.size()) throw std::runtime_error("Missing NV12 pixels");
                std::copy_n(frame->Buffer(), pixels.size(), pixels.begin());
            }
            displayed = true;
            if (!start && (i == partial || i == complete) && pixels != previous)
                throw std::runtime_error("Displayed pixels changed on repeated IDR");
            if ((!start && i == complete) || (start && i == change - 1)) {
                double error = 0;
                for (int n = 0; n < width * height; ++n) {
                    const int diff = int(reference[n]) - pixels[n];
                    error += diff * diff;
                }
                const double psnr = 10 * std::log10(255.0 * 255 * width * height / std::max(1.0, error));
                std::printf("start=%d frame=%d quality=%.2f dB\n", start, i, psnr);
                clear = psnr >= 30;
            }
            if (i == change) changed = pixels[0] < 64;
            previous = pixels;
        }) < 0) throw std::runtime_error("Decode failed");
        if (i == start) joined = displayed;
        if ((i == partial || i == complete) && !displayed) throw std::runtime_error("No recovery picture");
    }
    if (!joined || !clear || !changed) throw std::runtime_error("Join, detail, or motion check failed");
}
}

int main(int argc, char** argv) try {
    if (argc != 3) throw std::runtime_error("Expected encode|decode and fixture path");
    InitLogger(".");
    Platform platform;
    if (std::string(argv[1]) == "encode") Encode(platform, argv[2]);
    else if (std::string(argv[1]) == "decode") {
        Decode(platform, argv[2], 0);
        Decode(platform, argv[2], complete);
    } else throw std::runtime_error("Unknown mode");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
