#include "windows_h264.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

using namespace minirtc;

namespace {

constexpr unsigned width = 1280;
constexpr unsigned height = 720;
constexpr size_t luma_size = width * height;

std::vector<uint8_t> TextPage() {
    std::vector<uint8_t> pixels(luma_size * 3 / 2, 128);
    std::fill_n(pixels.data(), luma_size, uint8_t{44});
    for (unsigned y = 40; y < height * 2 / 3; ++y) {
        for (unsigned x = 32; x < width * 2 / 3; ++x) {
            const auto glyph = (x / 9) * 7919 + (y / 18) * 104729;
            const bool text = x % 9 < 7 && y % 18 > 3 && y % 18 < 15 &&
                ((glyph ^ (glyph >> 7)) >> ((x % 9 + y % 18) % 23) & 1);
            pixels[y * width + x] = text ? 35 : 215;
        }
    }
    return pixels;
}

RawFrame Frame(const std::vector<uint8_t>& pixels, const SystemClock& clock) {
    RawFrame frame(pixels.data(), pixels.size(), width, height);
    frame.SetCapturedTimestamp(clock.CurrentTimeUs());
    return frame;
}

double DecodePsnr(MediaCodec& decoder, const EncodedFrame& encoded, const std::vector<uint8_t>& expected) {
    double psnr = -1.0;
    auto received = std::make_unique<ReceivedFrame>(encoded.Buffer(), encoded.Size());
    const int result = decoder.Decode(std::move(received), [&](const DecodedFrame* decoded) {
        if (decoded->DecodedWidth() != width || decoded->DecodedHeight() != height) {
            std::printf("Unexpected decoded picture: %ux%u size=%zu\n",
                decoded->DecodedWidth(), decoded->DecodedHeight(), decoded->Size());
            return;
        }
        RawFrame readback;
        const auto* luma = decoded->Buffer();
        if (const auto* native = decoded->NativeFrame()) {
            readback = RawFrame(*native);
            if (!readback.MaterializeNativeFrame()) return;
            luma = readback.Buffer();
        }
        if (!luma || std::abs(luma[8 * width + 8] - expected[8 * width + 8]) > 16) return;
        double squared_error = 0;
        for (size_t i = 0; i < luma_size; ++i) {
            const int error = luma[i] - expected[i];
            squared_error += error * error;
        }
        psnr = 10.0 * std::log10(255.0 * 255.0 * luma_size / std::max(1.0, squared_error));
    });
    if (result < 0 || psnr < 0) {
        std::printf("Decode status=%d keyframe=%d bytes=%zu\n", result,
            encoded.FrameType() == VideoFrameType::kVideoFrameKey, encoded.Size());
        throw std::runtime_error("The Windows decoder could not decode an NVENC frame");
    }
    return psnr;
}

} // namespace

int main() {
    try {
        winrt::com_ptr<ID3D11Device> device;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr))) return 77;

        auto clock = std::make_shared<SystemClock>();
        MediaCodecConfig config;
        config.init_width = width;
        config.init_height = height;
        config.init_bitrate = 2'000'000;
        // CPU NV12 input still uses the native GPU encoder when capture has no D3D11 device.
        const auto encoder = CreateWindowsH264Encoder(clock, config, nullptr);
        if (!encoder || encoder->GetEncoderName() != "NVIDIA NVENC H.264" ||
            !encoder->SupportsControlledDesktopReference()) {
            std::puts("SKIP: controlled NVENC unavailable");
            return 77;
        }
        auto decoder = CreateWindowsH264Decoder(clock, device.get());
        if (!decoder || decoder->Init() != 0) throw std::runtime_error("Cannot initialize the Windows decoder");

        auto page = TextPage();
        const auto send = [&](VideoFrameType expected) {
            double psnr = -1;
            if (encoder->Encode(Frame(page, *clock), [&](const EncodedFrame& encoded) {
                if (encoded.FrameType() != expected) throw std::runtime_error("Unexpected IDR or delta frame");
                psnr = DecodePsnr(*decoder, encoded, page);
                return 0;
            }) != 0 || psnr < 0) throw std::runtime_error("Cannot send an ordinary picture");
            return psnr;
        };
        send(VideoFrameType::kVideoFrameKey);
        if (encoder->SetTargetBitrate(9'000'000) != 0) throw std::runtime_error("Cannot update the motion bitrate");
        send(VideoFrameType::kVideoFrameDelta);

        const auto still = Frame(page, *clock);
        constexpr size_t budget = 384'000;
        double recovered = -1;
        int recovered_qp = -1;
        size_t recovered_bytes{};
        const auto accept = [&](const EncodedFrame& encoded, const DesktopReferenceCommit& commit) {
            if (encoded.FrameType() != VideoFrameType::kVideoFrameKey || !commit())
                throw std::runtime_error("Cannot adopt the controlled IDR");
            recovered_qp = encoded.QualityStats().qp;
            recovered_bytes = encoded.Size();
            recovered = DecodePsnr(*decoder, encoded, page);
        };
        const auto full_budget = [budget] { return budget; };
        const auto result = encoder->EncodeControlledDesktopReference(still, full_budget, clock->CurrentTimeUs() + 250'000, accept);
        std::printf("Controlled IDR: QP=%d bytes=%zu PSNR=%.2f dB\n", recovered_qp, recovered_bytes, recovered);
        if (result != 0 || recovered_qp < 21 || recovered_qp > 31 || recovered_bytes > budget || recovered < 34.0)
            throw std::runtime_error("The controlled reference missed its quality or byte budget");

        const auto sharper_qp = recovered_qp;
        const auto smaller_budget = recovered_bytes * 9 / 10;
        if (encoder->EncodeControlledDesktopReference(still, [&] { return smaller_budget; },
            clock->CurrentTimeUs() + 250'000, accept) != 0 ||
            recovered_qp <= sharper_qp || recovered_bytes > smaller_budget)
            throw std::runtime_error("The encoder did not choose a higher QP to fit the smaller budget");
        std::printf("Smaller budget: QP=%d bytes=%zu PSNR=%.2f dB\n", recovered_qp, recovered_bytes, recovered);

        // Simulate a newer desktop capture arriving between encoding and send.
        // The candidate has different pixels so using it as an unseen reference
        // would be detectable even if the decoder tries to conceal the error.
        auto stale_pixels = page;
        std::transform(stale_pixels.begin(), stale_pixels.begin() + luma_size,
            stale_pixels.begin(), [](uint8_t value) { return static_cast<uint8_t>(255 - value); });
        const auto stale = Frame(stale_pixels, *clock);
        unsigned rejected{};
        if (encoder->EncodeControlledDesktopReference(stale, full_budget, clock->CurrentTimeUs() + 250'000,
            [&](const EncodedFrame&, const DesktopReferenceCommit&) { ++rejected; }) != 0 || rejected != 1)
            throw std::runtime_error("No stale candidate reached the admission callback");
        if (encoder->EncodeControlledDesktopReference(stale, [] { return size_t{1}; }, clock->CurrentTimeUs() + 250'000,
            [](const EncodedFrame&, const DesktopReferenceCommit&) {
                throw std::runtime_error("An oversized candidate reached the admission callback");
            }) != 0) throw std::runtime_error("Cannot continue after rejecting the oversized IDR");
        unsigned budget_checks{};
        if (encoder->EncodeControlledDesktopReference(stale,
            [&] { return ++budget_checks <= 2 ? budget : size_t{0}; }, clock->CurrentTimeUs() + 250'000,
            [](const EncodedFrame&, const DesktopReferenceCommit&) {
                throw std::runtime_error("A candidate was offered after motion resumed");
            }) != 0 || budget_checks != 3) throw std::runtime_error("Cannot cancel the controlled IDR during encode");

        for (unsigned row = 0; row < 16; ++row) std::fill_n(page.data() + row * width, 16, uint8_t{80});
        const auto resumed = send(VideoFrameType::kVideoFrameDelta);
        if (resumed < recovered - 2.0)
            throw std::runtime_error("Motion lost sharp reference pixels after a discarded candidate");
        std::printf("P frame after rejecting stale and oversized IDRs: %.2f dB\n", resumed);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "NVENC desktop test: %s\n", error.what());
        return 1;
    }
}
