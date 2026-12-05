#include "win_desktop_capture.h"

#include "capture_pixels.h"
#include "cursor_shape.h"
#include "d3d11_preview.h"
#include "d3d11_video.h"
#include "desktop_switch.h"
#include "dxgi_capturer.h"
#include "qpc.h"
#include "video_frame.h"
#include "win_desktop_channel.h"

#include <cstring>
#include <thread>
#include <vector>

namespace p2premote {
namespace {


class ConsoleDisplayRequest {
public:
    ConsoleDisplayRequest() noexcept {
        SetThreadExecutionState(ES_DISPLAY_REQUIRED);
        previous_ = SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
    }

    ~ConsoleDisplayRequest() {
        if (previous_) SetThreadExecutionState(ES_CONTINUOUS | previous_);
    }

    ConsoleDisplayRequest(const ConsoleDisplayRequest&) = delete;
    ConsoleDisplayRequest& operator=(const ConsoleDisplayRequest&) = delete;

private:
    EXECUTION_STATE previous_{};
};

class ConsoleDesktop {
public:
    ~ConsoleDesktop() {
        if (attached_ && SetThreadDesktop(original_)) CloseDesktop(attached_);
    }

    bool Sync() noexcept { return SyncThreadToInputDesktop(attached_, name_); }

    bool OnDefaultInputDesktop() const noexcept {
        if (_wcsicmp(name_.c_str(), L"Default") != 0) return false;
        const auto input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!input) return false;
        wchar_t name[32]{};
        const bool is_default = GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), nullptr) &&
            _wcsicmp(name, L"Default") == 0;
        CloseDesktop(input);
        return is_default;
    }

private:
    HDESK original_{GetThreadDesktop(GetCurrentThreadId())};
    HDESK attached_{};
    std::wstring name_;
};

class GdiDesktopCapture {
public:
    ~GdiDesktopCapture() { Reset(); }

    std::shared_ptr<Nv12Frame> Capture(HMONITOR monitor, const std::pair<int, int>& limit, bool capture_cursor) {
        MONITORINFO info{sizeof(info)};
        if (!GetMonitorInfoW(monitor, &info)) return {};
        const auto& bounds = info.rcMonitor;
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        if (width < 2 || height < 2) return {};
        const auto screen = GetDC(nullptr);
        if (!screen) return {};
        const bool copied = Prepare(screen, width, height) &&
            BitBlt(surface_, 0, 0, width, height, screen, bounds.left, bounds.top, SRCCOPY | CAPTUREBLT);
        ReleaseDC(nullptr, screen);
        if (!copied) return {};
        if (capture_cursor) DrawCursor(bounds);
        if (!GdiFlush()) return {};
        const auto [output_width, output_height] = ScaledCaptureSize(width, height, limit.first, limit.second);
        // GDI has no frame-ready signal. Poll at the console capture rate and
        // reuse the converted frame whenever the desktop pixels stayed still.
        const auto byte_count = static_cast<std::size_t>(width) * height * 4;
        if (last_frame_ && last_frame_->width == output_width && last_frame_->height == output_height &&
            last_bgra_.size() == byte_count && std::memcmp(last_bgra_.data(), pixels_, byte_count) == 0) {
            return last_frame_;
        }
        auto frame = ConvertBgraToNv12(static_cast<const std::uint8_t*>(pixels_), width * 4, width, height,
            output_width, output_height);
        last_bgra_.resize(byte_count);
        std::memcpy(last_bgra_.data(), pixels_, byte_count);
        last_frame_ = frame;
        return frame;
    }

private:
    bool Prepare(HDC screen, int width, int height) noexcept {
        if (width_ == width && height_ == height) return true;
        Reset();
        surface_ = CreateCompatibleDC(screen);
        if (!surface_) return false;
        BITMAPINFO bitmap_info{};
        auto& header = bitmap_info.bmiHeader;
        header.biSize = sizeof(header);
        header.biWidth = width;
        header.biHeight = -height;
        header.biPlanes = 1;
        header.biBitCount = 32;
        header.biCompression = BI_RGB;
        bitmap_ = CreateDIBSection(surface_, &bitmap_info, DIB_RGB_COLORS, &pixels_, nullptr, 0);
        if (!bitmap_) return false;
        previous_ = SelectObject(surface_, bitmap_);
        if (!previous_ || previous_ == HGDI_ERROR) return false;
        width_ = width;
        height_ = height;
        return true;
    }

    void Reset() noexcept {
        if (previous_ && previous_ != HGDI_ERROR) SelectObject(surface_, previous_);
        if (bitmap_) DeleteObject(bitmap_);
        if (surface_) DeleteDC(surface_);
        previous_ = nullptr;
        bitmap_ = nullptr;
        surface_ = nullptr;
        width_ = height_ = 0;
        last_frame_.reset();
    }

    void DrawCursor(const RECT& bounds) const noexcept {
        CURSORINFO cursor{sizeof(cursor)};
        if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING) || !cursor.hCursor) return;
        ICONINFO icon{};
        if (!GetIconInfo(cursor.hCursor, &icon)) return;
        DrawIconEx(surface_, cursor.ptScreenPos.x - bounds.left - static_cast<int>(icon.xHotspot),
            cursor.ptScreenPos.y - bounds.top - static_cast<int>(icon.yHotspot), cursor.hCursor,
            0, 0, 0, nullptr, DI_NORMAL);
        if (icon.hbmMask) DeleteObject(icon.hbmMask);
        if (icon.hbmColor) DeleteObject(icon.hbmColor);
    }

    HDC surface_{};
    HBITMAP bitmap_{};
    HGDIOBJ previous_{};
    void* pixels_{};
    int width_{};
    int height_{};
    std::vector<std::uint8_t> last_bgra_;
    std::shared_ptr<Nv12Frame> last_frame_;
};

void RunConsoleCommands(WinDesktopChannel& channel, int monitor_index, DWORD session,
    const std::stop_token& token, std::atomic_bool& separate_cursor) {
    const HANDLE waits[]{channel.StopEvent(), channel.CommandsReady()};
    std::unique_ptr<DesktopInput> input;
    HMONITOR input_monitor{};
    ULONGLONG next_monitor_check{};
    std::unique_ptr<AudioCapture> speaker;
    std::unique_ptr<AudioPlayer> microphone;
    bool mic_fallback{};
    ULONGLONG audio_retry{};
    while (!token.stop_requested() && session == WTSGetActiveConsoleSessionId()) {
        const auto result = WaitForMultipleObjects(2, waits, FALSE, 100);
        if (result == WAIT_OBJECT_0 || result == WAIT_FAILED || session != WTSGetActiveConsoleSessionId()) break;
        auto commands = channel.TakeCommands();
        if (!commands) continue;
        const auto options = commands->options;
        separate_cursor = options.separate_cursor;
        const auto now = GetTickCount64();
        if (options.input) {
            if (!input || now >= next_monitor_check) {
                next_monitor_check = now + 250;
                const auto monitor = SelectDesktopMonitor(monitor_index);
                if (!input || monitor != input_monitor) {
                    input.reset();
                    input = std::make_unique<DesktopInput>(monitor);
                    input_monitor = monitor;
                }
            }
            if (commands->reset_input) input->Submit(InputPacket{InputKind::reset});
            for (auto& action : commands->input) {
                std::visit([&](auto&& packet) { input->Submit(std::move(packet)); }, action);
            }
        } else {
            input.reset();
        }

        if (!options.speaker) speaker.reset();
        if (!options.microphone || mic_fallback != options.mic_fallback) microphone.reset();
        if (now >= audio_retry) {
            try {
                if (options.speaker && !speaker) {
                    speaker = std::make_unique<AudioCapture>(AudioCapture::Mode::desktop_loopback,
                        [&channel](const char* data, std::size_t bytes) { channel.WriteAudio({data, bytes}); });
                    speaker->SetPaused(false);
                }
                if (options.microphone && !microphone) {
                    microphone = std::make_unique<AudioPlayer>(
                        AudioPlayer::Target::virtual_mic_or_speaker, options.mic_fallback);
                    mic_fallback = options.mic_fallback;
                }
            } catch (const std::exception&) {
                audio_retry = now + 500;
            } catch (const winrt::hresult_error&) {
                audio_retry = now + 500;
            }
        }
        if (microphone) {
            for (const auto& pcm : commands->microphone) microphone->PushPcm(pcm.data(), pcm.size());
        }
    }
}

void UpdateConsoleCursor(WinDesktopChannel& channel, HCURSOR& last_cursor, bool& sent, bool& last_visible) {
    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (!GetCursorInfo(&cursor)) return;
    const bool visible = (cursor.flags & CURSOR_SHOWING) && cursor.hCursor;
    if (sent && visible == last_visible && (!visible || cursor.hCursor == last_cursor)) return;
    auto packet = visible ? EncodeCursor(cursor.hCursor) : std::string(1, cursor_marker);
    if (packet.empty()) packet = {cursor_marker, 'A'};
    if (channel.PublishCursor(packet)) {
        last_visible = visible;
        last_cursor = cursor.hCursor;
        sent = true;
    }
}

} // namespace

bool RunConsoleCapture(std::wstring_view channel, int monitor_index) {
    DWORD session{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session || session != WTSGetActiveConsoleSessionId())
        return false;
    const auto frames = WinDesktopChannel::Open(channel);
    if (!frames) return false;

    // Keep this request on the console capture thread across DXGI restarts.
    const ConsoleDisplayRequest display_request;
    std::atomic_bool separate_cursor{};
    std::jthread commands([&](const std::stop_token& token) {
        try {
            RunConsoleCommands(*frames, monitor_index, session, token, separate_cursor);
        } catch (...) {
            OutputDebugStringW(L"P2PRemote: console input or audio worker stopped\n");
        }
    });
    ConsoleDesktop desktop;
    std::pair<int, int> size{1920, 1080};
    const auto stop = frames->StopEvent();
    const auto connected = [&] {
        return WaitForSingleObject(stop, 0) == WAIT_TIMEOUT && session == WTSGetActiveConsoleSessionId();
    };

    while (connected()) {
        try {
            desktop.Sync();
            const auto monitor = SelectDesktopMonitor(monitor_index);
            if (const auto requested = frames->CaptureSize()) size = *requested;
            const auto device = CreateD3d11Device(true);
            CapturePixels pixels(device.get());
            std::optional<D3d11VideoConverter> converter;
            try {
                converter.emplace(device.get());
            } catch (const winrt::hresult_error&) {
                // DXGI capture can still use CPU conversion on this adapter.
            }
            auto capture = StartDesktopDuplication(monitor, device.get());
            auto fps = frames->CaptureFrameRate();
            auto capture_pacing = DesktopCapturePacing::ForDisplay(monitor, fps);
            const auto frequency = QpcFrequency();
            const auto fallback_start = QpcNow() + frequency;
            DesktopCapturePacing fallback_pacing(frequency / fps);
            std::optional<GdiDesktopCapture> fallback;
            std::shared_ptr<Nv12Frame> last_fallback;
            bool published_dxgi{};
            ULONGLONG next_desktop_check{};
            bool separate{};
            bool cursor_frame{};
            bool cursor_sent{};
            bool cursor_visible{};
            HCURSOR last_cursor{};
            const HANDLE waits[]{stop, capture->ReadyEvent()};
            while (connected() && !capture->IsSourceClosed()) {
                const auto result = WaitForMultipleObjects(2, waits, FALSE, 125);
                if (result != WAIT_OBJECT_0 + 1 && result != WAIT_TIMEOUT) break;
                const auto now = GetTickCount64();
                if (now >= next_desktop_check) {
                    next_desktop_check = now + 125;
                    MONITORINFO info{sizeof(info)};
                    const auto requested = frames->CaptureSize();
                    if (desktop.Sync() || !GetMonitorInfoW(monitor, &info) || (requested && *requested != size)) break;
                    const auto requested_fps = frames->CaptureFrameRate();
                    if (requested_fps != fps) {
                        fps = requested_fps;
                        capture_pacing = DesktopCapturePacing::ForDisplay(monitor, fps);
                        fallback_pacing = DesktopCapturePacing(frequency / fps);
                    }
                }
                if (const bool requested = separate_cursor.load(); requested != separate) {
                    if (capture->SetCursorCapture(!requested)) separate = requested;
                    cursor_frame = cursor_sent = false;
                }
                if (cursor_frame) UpdateConsoleCursor(*frames, last_cursor, cursor_sent, cursor_visible);
                const auto capture_qpc = QpcNow();
                if (result == WAIT_TIMEOUT || !capture_pacing.PollDue(capture_qpc)) continue;
                capture->Poll();
                const auto frame = capture->TakeFrame();
                if (!frame || !frame->metadata.width || !frame->metadata.height) {
                    // Some outputs start DXGI duplication successfully but never deliver a first frame.
                    if (published_dxgi || capture_qpc < fallback_start || capture->IsSourceClosed() ||
                        !fallback_pacing.PollDue(capture_qpc)) continue;
                    fallback_pacing.Captured({.capture_qpc = capture_qpc});
                    if (!desktop.OnDefaultInputDesktop()) continue;
                    if (!fallback) fallback.emplace();
                    auto output = fallback->Capture(monitor, size, !separate);
                    if (!output || !connected() || !desktop.OnDefaultInputDesktop()) continue;
                    if (last_fallback &&
                        (last_fallback == output || (last_fallback->width == output->width &&
                            last_fallback->height == output->height && last_fallback->data == output->data))) continue;
                    if (frames->Publish(*output, capture_qpc)) {
                        cursor_frame |= separate;
                        last_fallback = std::move(output);
                    }
                    continue;
                }
                capture_pacing.Captured(frame->metadata);
                const auto [width, height] = ScaledCaptureSize(frame->metadata.width, frame->metadata.height,
                    size.first, size.second);
                std::shared_ptr<Nv12Frame> output;
                if (converter) {
                    try {
                        output = pixels.ConvertNv12OnGpu(*frame, *converter, width, height);
                    } catch (const winrt::hresult_error&) {
                        pixels.ResetGpuNv12();
                        converter.reset();
                    }
                }
                if (!output) output = pixels.ConvertNv12Cpu(*frame, width, height);
                if (connected() && frames->Publish(*output, frame->metadata.capture_qpc)) {
                    cursor_frame |= separate;
                    published_dxgi = true;
                    fallback.reset();
                    last_fallback.reset();
                }
            }
        } catch (const winrt::hresult_error&) {
            // The desktop or display may be unavailable during a WTS transition.
        }
        frames->ClearFrame();
        if (WaitForSingleObject(stop, 200) != WAIT_TIMEOUT) break;
    }
    return true;
}

} // namespace p2premote
