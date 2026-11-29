#include "win_desktop_capture.h"

#include "capture_pixels.h"
#include "cursor_shape.h"
#include "d3d11_preview.h"
#include "d3d11_video.h"
#include "desktop_switch.h"
#include "dxgi_capturer.h"
#include "qpc.h"
#include "win_desktop_channel.h"

#include <thread>

namespace p2premote {
namespace {

class ConsoleDesktop {
public:
    ~ConsoleDesktop() {
        if (attached_ && SetThreadDesktop(original_)) CloseDesktop(attached_);
    }

    bool Sync() noexcept { return SyncThreadToInputDesktop(attached_, name_); }

private:
    HDESK original_{GetThreadDesktop(GetCurrentThreadId())};
    HDESK attached_{};
    std::wstring name_;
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
    const auto interval = QpcFrequency() / 60;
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
            std::int64_t next_frame{};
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
                }
                if (const bool requested = separate_cursor.load(); requested != separate) {
                    if (capture->SetCursorCapture(!requested)) separate = requested;
                    cursor_frame = cursor_sent = false;
                }
                if (cursor_frame) UpdateConsoleCursor(*frames, last_cursor, cursor_sent, cursor_visible);
                if (result == WAIT_TIMEOUT || QpcNow() < next_frame) continue;
                capture->Poll();
                const auto frame = capture->TakeFrame();
                if (!frame || !frame->metadata.width || !frame->metadata.height) continue;
                next_frame = frame->metadata.capture_qpc + interval;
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
                if (connected() && frames->Publish(*output, frame->metadata.capture_qpc)) cursor_frame |= separate;
            }
        } catch (const winrt::hresult_error&) {
            // The desktop or display may be unavailable during a WTS transition.
        }
        if (WaitForSingleObject(stop, 200) != WAIT_TIMEOUT) break;
    }
    return true;
}

} // namespace p2premote
