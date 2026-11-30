#include <d3d11.h>
#include <windows.h>
#include <winrt/base.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <vector>
#include "windows_h264.h"
#include "dxgi_nv12_frame.h"

using namespace minirtc;

namespace {
constexpr int width = 1920, height = 1080, lost = 24;
constexpr int header = 64;
using Bytes = std::vector<uint8_t>;

Bytes Page(const wchar_t* number) {
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
    void* pixels{};
    auto bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    auto dc = CreateCompatibleDC(nullptr);
    auto font = CreateFontW(-30, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY, FIXED_PITCH, L"Consolas");
    if (!bitmap || !dc || !font) throw std::runtime_error("Cannot render test document");
    const auto old_bitmap = SelectObject(dc, bitmap);
    const auto old_font = SelectObject(dc, font);
    PatBlt(dc, 0, 0, width, height, WHITENESS);
    TextOutW(dc, 32, 12, number, lstrlenW(number));
    for (int y = header; y < height; y += 38) {
        wchar_t line[120]{};
        swprintf_s(line, L"%04d     Screen capture     Reference frame     1920 x 1080", y);
        TextOutW(dc, 30 + y % 47, y, line, lstrlenW(line));
    }
    GdiFlush();
    Bytes luma(width * height);
    for (size_t i = 0; i < luma.size(); ++i)
        luma[i] = 16 + static_cast<uint8_t*>(pixels)[4 * i] * 219 / 255;
    SelectObject(dc, old_font);
    SelectObject(dc, old_bitmap);
    DeleteObject(font);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return luma;
}

std::vector<Bytes> Encode(MediaCodec& encoder, int refresh) {
    auto before = Page(L"Order 111111"), after = Page(L"Order 888888");
    RawFrame raw(width * height * 3 / 2, width, height);
    auto* y = raw.MutableBuffer();
    std::fill_n(y + width * height, width * height / 2, 128);
    std::vector<Bytes> stream(refresh + 16);
    for (int i = 0; i < static_cast<int>(stream.size()); ++i) {
        const auto& page = i < lost ? before : after;
        std::copy_n(page.data(), width * header, y);
        for (int row = header; row < height; ++row) {
            const int source = header + (row - header + i * 3) % (height - header);
            std::copy_n(page.data() + source * width, width, y + row * width);
        }
        if (i == refresh && encoder.ForceIdr() != 0) throw std::runtime_error("Cannot force IDR");
        raw.SetCapturedTimestamp(1'000'000 + i * 16'667);
        encoder.Encode(raw, [&](const EncodedFrame& frame) {
            const bool key = frame.FrameType() == kVideoFrameKey;
            if (key != (i == 0 || i == refresh)) throw std::runtime_error("Unexpected GOP");
            stream[i].assign(frame.Buffer(), frame.Buffer() + frame.Size());
            return 0;
        });
        if (stream[i].empty()) throw std::runtime_error("Encoder skipped input");
    }
    return stream;
}

// Keep the header and a sample grid of the scroll area for every timestamp.
std::vector<Bytes> Decode(ID3D11Device* device, std::shared_ptr<SystemClock> clock,
                          const std::vector<Bytes>& stream, int skip) {
    auto decoder = CreateWindowsH264Decoder(clock, device);
    if (decoder->Init() != 0) throw std::runtime_error("Cannot initialize decoder");
    std::vector<Bytes> images(stream.size());
    Bytes pixels(width * height * 3 / 2);
    int errors = 0;
    for (int i = 0; i < static_cast<int>(stream.size()); ++i) {
        if (i >= lost && i < lost + skip) continue;
        auto packet = std::make_unique<ReceivedFrame>(stream[i].data(), stream[i].size());
        packet->SetCapturedTimestamp(i + 1);
        const int result = decoder->Decode(std::move(packet), [&](const DecodedFrame* frame) {
            const auto* native = frame->NativeFrame();
            if (!native || native->type != MiniRtcNativeVideoFrameD3d11Nv12 ||
                native->width != width || native->height != height ||
                native->copy_to_nv12(native->owner, pixels.data(), pixels.size()) != 0)
                throw std::runtime_error("Expected readable 1080p DXVA output");
            auto& sample = images.at(frame->CapturedTimestamp() - 1);
            for (int y = 0; y < header; ++y)
                sample.insert(sample.end(), pixels.begin() + y * width, pixels.begin() + y * width + 320);
            for (int y = header; y < height; y += 8)
                for (int x = 0; x < width; x += 8) sample.push_back(pixels[y * width + x]);
        });
        if (result < 0) ++errors;
    }
    std::printf("skip=%d decoder_errors=%d decoder=%s\n", skip, errors, decoder->GetDecoderName().c_str());
    return images;
}

void Measure(const std::vector<Bytes>& clean, const std::vector<Bytes>& sample, int skip, int refresh) {
    int outputs = 0, wrong_text = 0, old_text = 0, changed = 0, last_wrong = -1, first_match = -1;
    const Bytes* previous = &sample.at(lost - 1);
    if (*previous != clean[lost - 1]) throw std::runtime_error("Control mismatch before loss");
    for (int i = lost + skip; i < static_cast<int>(sample.size()); ++i) {
        if (clean[i].empty()) throw std::runtime_error("Missing control frame");
        if (sample[i].empty()) continue;
        if (i >= refresh) {
            if (first_match < 0 && sample[i] == clean[i]) first_match = i;
            continue;
        }
        ++outputs;
        if (!std::equal(sample[i].begin() + 320 * header, sample[i].end(), previous->begin() + 320 * header))
            ++changed;
        previous = &sample[i];
        int glyph_pixels = 0, wrong = 0, closer_to_old = 0;
        for (int j = 0; j < 320 * header; ++j) {
            if (std::abs(int(clean[i][j]) - clean[lost - 1][j]) < 80) continue;
            ++glyph_pixels;
            const int error = std::abs(int(sample[i][j]) - clean[i][j]);
            if (error >= 48) ++wrong;
            if (std::abs(int(sample[i][j]) - clean[lost - 1][j]) < error) ++closer_to_old;
        }
        if (glyph_pixels < 100) throw std::runtime_error("Counter change missing from control");
        if (wrong * 10 >= glyph_pixels) { ++wrong_text; last_wrong = i; }
        if (closer_to_old * 2 > glyph_pixels) ++old_text;
    }
    std::printf("refresh=%d skip=%d eligible=%d outputs=%d scroll_changes=%d bad_text_frames=%d old_text_frames=%d last_bad=%d first_exact_after_IDR=%d\n",
        refresh, skip, refresh - lost - skip, outputs, changed, wrong_text, old_text, last_wrong, first_match);
}

RawFrame UploadStill(ID3D11Device* device, const Bytes& pixels) {
    D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT};
    D3D11_SUBRESOURCE_DATA image{pixels.data(), width, 0};
    winrt::com_ptr<ID3D11Texture2D> texture;
    winrt::check_hresult(device->CreateTexture2D(&desc, &image, texture.put()));
    using p2premote::native_minirtc::DxgiNv12Frame;
    auto* owner = new DxgiNv12Frame(texture.get(), 0, width, height);
    RawFrame raw(owner->descriptor);
    DxgiNv12Frame::Release(owner);
    return raw;
}

void CheckStillRefresh(ID3D11Device* device, const std::shared_ptr<SystemClock>& clock) {
    auto pixels = Page(L"Order 888888");
    pixels.resize(width * height * 3 / 2, 128);
    auto raw = UploadStill(device, pixels);
    MediaCodecConfig config;
    config.init_width = width;
    config.init_height = height;
    config.init_bitrate = 1'600'000;
    config.video_content_type = VideoContentType::ScreenContent;
    auto encoder = CreateWindowsH264Encoder(clock, device);
    if (encoder->Init(config) != 0) throw std::runtime_error("Cannot initialize still encoder");
    constexpr int partial = 18, complete = 65, last_refresh = complete + 56;
    std::vector<Bytes> stream(last_refresh + 6);
    for (int i = 0; i < static_cast<int>(stream.size()); ++i) {
        const bool request = i == partial || i == complete || i == last_refresh;
        if (request) encoder->ForceIdr();
        if (i == last_refresh + 2) {
            auto changed = pixels;
            std::fill_n(changed.begin(), width * height, 32);
            raw = UploadStill(device, changed);
        }
        raw.SetCapturedTimestamp(1'000'000 + i * 66'000);
        encoder->Encode(raw, [&](const EncodedFrame& frame) {
            if (request && frame.FrameType() != kVideoFrameKey)
                throw std::runtime_error("Still encoder did not honor keyframe request");
            stream[i].assign(frame.Buffer(), frame.Buffer() + frame.Size());
            return 0;
        });
        if (stream[i].empty()) throw std::runtime_error("Missing encoded still frame");
    }
    const auto decoded = Decode(device, clock, stream, 0);
    const auto psnr = [&](const Bytes& sample) {
        double error = 0;
        size_t offset = header * 320;
        for (int y = header; y < height; y += 8) {
            for (int x = 0; x < width; x += 8) {
                const int diff = int(sample.at(offset++)) - pixels[y * width + x];
                error += diff * diff;
            }
        }
        return 10 * std::log10(255.0 * 255 * (offset - header * 320) / std::max(1.0, error));
    };
    for (const int i : {partial, complete}) {
        const double before = psnr(decoded.at(i - 1)), after = psnr(decoded.at(i)), refined = psnr(decoded.at(i + 7));
        std::printf("still frame=%d IDR_bytes=%zu before=%.2f IDR=%.2f after_7=%.2f dB\n",
            i, stream[i].size(), before, after, refined);
        if (decoded.at(i) != decoded.at(i - 1) || refined < std::min(35.0, before - 3) ||
            (i == complete && std::min({before, after, refined}) < 30))
            throw std::runtime_error("Still detail lost across IDR");
    }
    const std::vector<Bytes> tail(stream.begin() + complete, stream.begin() + last_refresh);
    const auto joined = Decode(device, clock, tail, 0);
    if (joined.front().empty() || psnr(joined.back()) < 30)
        throw std::runtime_error("Fresh decoder did not recover from the still IDR");
    if (decoded.at(last_refresh + 2).at(0) > 64)
        throw std::runtime_error("Previous still was shown over a changed desktop");
}
}

int main(int argc, char** argv) try {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    InitLogger((std::filesystem::temp_directory_path() / "p2premote-decoder-loss").string());
    winrt::com_ptr<ID3D11Device> device;
    winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
        D3D11_SDK_VERSION, device.put(), nullptr, nullptr));
    auto clock = std::make_shared<SystemClock>();
    if (argc == 2 && std::string(argv[1]) == "--still-refresh") {
        CheckStillRefresh(device.get(), clock);
        return 0;
    }
    MediaCodecConfig config;
    config.init_bitrate = 4'000'000;
    for (int refresh : {lost + 60, lost + 300}) {
        auto encoder = CreateWindowsH264Encoder(clock, device.get());
        if (encoder->Init(config) != 0) throw std::runtime_error("Cannot initialize encoder");
        const auto stream = Encode(*encoder, refresh);
        std::printf("encoder=%s\n", encoder->GetEncoderName().c_str());
        const auto clean = Decode(device.get(), clock, stream, 0);
        if (std::any_of(clean.begin(), clean.end(), [](const Bytes& b) { return b.empty(); }))
            throw std::runtime_error("Incomplete control decode");
        for (int skip : {1, 3}) Measure(clean, Decode(device.get(), clock, stream, skip), skip, refresh);
    }
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
