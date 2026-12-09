#include "d3d11_preview.h"
#include "direct_signal.h"
#include "dxgi_capturer.h"
#include "minirtc_call.h"
#include "qpc.h"

#include <winrt/Windows.Data.Json.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>

using namespace p2premote;
using namespace std::chrono_literals;
using namespace winrt::Windows::Data::Json;

namespace {
using Clock = std::chrono::steady_clock;

int CheckDesktopCapturePacing() {
    DesktopCapturePacing at_display_rate;
    at_display_rate.Captured({.capture_qpc = 1020, .source_qpc = 1000});
    if (!at_display_rate.PollDue(1021)) throw std::runtime_error("Native refresh acquired a pacing delay");

    DesktopCapturePacing limited(1000);
    limited.Captured({.capture_qpc = 1020, .source_qpc = 1000});
    if (limited.PollDue(1799) || !limited.PollDue(1800))
        throw std::runtime_error("Capture pacing did not allow an early display update");
    limited.Captured({.capture_qpc = 2090, .source_qpc = 2000});
    if (limited.PollDue(2799) || !limited.PollDue(2800))
        throw std::runtime_error("Capture polling delay moved the next deadline");
    limited.Captured({.capture_qpc = 8050, .source_qpc = 8000});
    if (limited.PollDue(8799) || !limited.PollDue(8800))
        throw std::runtime_error("Capture pacing did not re-anchor after a pause");
    return 0;
}

struct PeerState {
    bool connected{};
    RtcCounters stats;
};

void Relay(StreamEvents& events, MiniRtcCall& target, const wchar_t* sender, PeerState& peer) {
    for (const auto& event : events.Drain()) {
        if (event.type == StreamEventType::connected) peer.connected = true;
        if (event.type == StreamEventType::stats) peer.stats = event.counters;
        if (event.type == StreamEventType::media_lost || event.type == StreamEventType::error)
            throw std::runtime_error("MiniRTC loopback connection failed");
        if (event.type != StreamEventType::minirtc_signal || !MiniRtcCall::IsSessionSignal(event.payload)) continue;
        auto message = JsonObject::Parse(winrt::to_hstring(event.payload));
        if (message.GetNamedString(L"type") == L"join_transmission") {
            target.ReceiveSignal(R"({"type":"user_join_transmission","status":"success","user_id":"viewer","transmission_id":"host"})");
        } else {
            message.SetNamedValue(L"remote_user_id", JsonValue::CreateStringValue(sender));
            target.ReceiveSignal(winrt::to_string(message.Stringify()));
        }
    }
}

constexpr unsigned width = 1920, height = 1080;

Nv12Frame Upload(ID3D11Device* device, const std::vector<std::uint8_t>& pixels) {
    D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT};
    D3D11_SUBRESOURCE_DATA data{pixels.data(), width, static_cast<UINT>(pixels.size())};
    Nv12Frame frame{};
    frame.width = width;
    frame.height = height;
    winrt::check_hresult(device->CreateTexture2D(&desc, &data, frame.texture.put()));
    return frame;
}

Nv12Frame MakeFrame(ID3D11Device* device, int marker) {
    std::vector<std::uint8_t> pixels(width * height * 3 / 2, 128);
    for (unsigned y = 0; y < height; ++y) {
        auto row = pixels.begin() + y * width;
        std::fill_n(row, width, static_cast<std::uint8_t>(((y + marker) / 12) % 2 ? 150 : 190));
        if (y < height / 4) std::fill_n(row, width / 4, static_cast<std::uint8_t>(marker));
    }
    if (device) return Upload(device, pixels);
    auto frame = Nv12Frame::Create(width, height);
    frame->data = std::move(pixels);
    return std::move(*frame);
}

std::vector<Nv12Frame> ScrollingPage(ID3D11Device* device, bool high_motion = false) {
    // A seamless 512-row document with fine text and a shaded image. Prepare
    // textures before timing so generating the workload cannot stall the sender.
    std::vector<std::uint8_t> document(512 * width, 235);
    for (unsigned y = 0; y < 512; ++y) {
        for (unsigned x = 100; x < 1830; ++x) {
            auto& pixel = document[y * width + x];
            const unsigned glyph = (x / 9) * 7919 + (y / 18) * 104729;
            if (x < 1370 && x % 9 < 7 && y % 18 > 3 && y % 18 < 15 &&
                    ((glyph ^ (glyph >> 7)) >> ((x % 9 + y % 18) % 23) & 1)) pixel = 36;
            if (x >= 1400 && y > 40 && y < 345)
                pixel = static_cast<std::uint8_t>(125 + 48 * std::sin(x * .031 + y * .039) + 58 * std::cos(x * .017 - y * .025));
        }
    }
    std::vector<Nv12Frame> frames;
    std::vector<std::uint8_t> pixels(width * height * 3 / 2, 128);
    std::uint32_t noise = 0x4f92ef52;
    for (unsigned phase = 0; phase < 32; ++phase) {
        if (high_motion) {
            // Change the entire raster independently so encoder demand stays high.
            for (auto& value : pixels) {
                noise ^= noise << 13;
                noise ^= noise >> 17;
                noise ^= noise << 5;
                value = static_cast<std::uint8_t>(32 + (noise & 127));
            }
        } else {
            for (unsigned y = 0; y < height; ++y) {
                std::copy_n(document.data() + ((y + phase * 16) % 512) * width, width, pixels.data() + y * width);
            }
        }
        frames.push_back(Upload(device, pixels));
    }
    return frames;
}

const std::uint8_t* ReadLuma(const DecodedFrame& frame, std::vector<std::uint8_t>& readback, int& stride) {
    const auto* y = frame.y_plane;
    stride = frame.stride_y;
    if (!y && frame.copy_to_nv12) {
        readback.resize(static_cast<size_t>(frame.width) * frame.height * 3 / 2);
        if (frame.copy_to_nv12(frame.owner.get(), readback.data(), readback.size()) != 0)
            throw std::runtime_error("Cannot read decoded GPU frame");
        y = readback.data();
        stride = frame.width;
    }
    return y;
}

bool Matches(const DecodedFrame& frame, int expected) {
    std::vector<std::uint8_t> readback;
    int stride{};
    const auto* y = ReadLuma(frame, readback, stride);
    return y && std::abs(y[(frame.height / 8) * stride + frame.width / 8] - expected) < 20;
}

int CheckContinuous(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer, const std::function<void()>& pump,
    const PeerState& host_state, const PeerState& viewer_state, bool measure_headroom = false) {
    const auto frames = ScrollingPage(device, measure_headroom);
    if (!host.SetVideoBitrate(measure_headroom ? 30'000'000 : 8'000'000))
        throw std::runtime_error("Cannot set test bitrate");
    winrt::handle timer{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};
    winrt::check_pointer(timer.get());
    LARGE_INTEGER tick{};
    tick.QuadPart = -10'000;
    const auto start = QpcNow(), hz = QpcFrequency();
    const auto begin = start + (measure_headroom ? 12 : 1) * hz, end = begin + 8 * hz;
    auto next = start, last_send = start, last_decode = begin;
    auto next_stats = begin;
    std::vector<std::uint32_t> sent_bps, received_bps;
    size_t sent = 0, decoded = 0, phase = 0;
    double worst_send = 0, worst_decode = 0;
    while (QpcNow() < end) {
        winrt::check_bool(SetWaitableTimer(timer.get(), &tick, 0, nullptr, nullptr, FALSE));
        winrt::check_bool(WaitForSingleObject(timer.get(), 100) == WAIT_OBJECT_0);
        pump();
        const auto now = QpcNow();
        if (now >= next_stats) {
            if (host_state.stats.upload_bps.value_or(0) && viewer_state.stats.download_bps.value_or(0)) {
                sent_bps.push_back(*host_state.stats.upload_bps);
                received_bps.push_back(*viewer_state.stats.download_bps);
            }
            host.RequestStats();
            viewer.RequestStats();
            next_stats += hz;
        }
        if (now >= next) {
            host.Submit(frames[phase++ % frames.size()]);
            if (now >= begin) {
                ++sent;
                worst_send = std::max(worst_send, QpcMilliseconds(now - last_send));
            }
            last_send = now;
            next = std::max(next + hz / 60, now + hz / 120);
        }
        if (const auto frame = viewer.TakeFrame(); frame && frame->queued_qpc >= begin && frame->queued_qpc <= end) {
            const auto gap = QpcMilliseconds(frame->queued_qpc - last_decode);
            if (gap >= 100) {
                std::printf("slow_update gap_ms=%.2f queued_qpc=%lld\n", gap, static_cast<long long>(frame->queued_qpc));
            }
            worst_decode = std::max(worst_decode, gap);
            last_decode = frame->queued_qpc;
            ++decoded;
        }
    }
    worst_decode = std::max(worst_decode, QpcMilliseconds(end - last_decode));
    std::printf("scroll sent=%zu decoded=%zu max_submit_gap_ms=%.2f max_update_gap_ms=%.2f\n",
        sent, decoded, worst_send, worst_decode);
    if (worst_send >= 50 || sent < 450) throw std::runtime_error("Timing inconclusive: sender missed its cadence");
    if (sent_bps.size() < 4) throw std::runtime_error("Not enough paired RTP bitrate samples");
    std::ranges::sort(sent_bps);
    std::ranges::sort(received_bps);
    const auto tx = sent_bps[sent_bps.size() / 2];
    const auto rx = received_bps[received_bps.size() / 2];
    std::printf("RTP bitrate: host_tx_bps=%u viewer_rx_bps=%u\n", tx, rx);
    // Statistics windows start independently on the two peers.
    if (rx < tx * 0.75 || rx > tx * 1.25) throw std::runtime_error("Loopback RTP byte counts do not agree");
    if (measure_headroom) {
        return tx > 20'000'000 && tx <= 30'300'000 && decoded >= 120 && worst_decode < 200 ? 0 : 1;
    }
    return decoded >= 440 && worst_decode < 100 ? 0 : 1;
}

int CheckStaticRepeat(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer,
    const std::function<void()>& pump) {
    const auto wait_for_marker = [&](int marker) {
        const auto deadline = Clock::now() + 1s;
        do {
            pump();
            if (const auto frame = viewer.TakeFrame(); frame && Matches(*frame, marker)) return;
            std::this_thread::sleep_for(1ms);
        } while (Clock::now() < deadline);
        throw std::runtime_error("The desktop marker was not decoded");
    };
    const auto still = MakeFrame(device, 48);
    host.Submit(still);
    wait_for_marker(48);
    const auto end = Clock::now() + 900ms;
    int repeats = 0;
    while (Clock::now() < end) {
        pump();
        if (const auto frame = viewer.TakeFrame(); frame && Matches(*frame, 48)) ++repeats;
        std::this_thread::sleep_for(1ms);
    }
    // At 60 fps the viewer should keep receiving a roughly 30 fps idle picture.
    std::printf("static repeats=%d in 900 ms\n", repeats);
    if (repeats < 20 || repeats > 32) throw std::runtime_error("Unexpected static repeat cadence");

    if (!host.PauseVideo()) throw std::runtime_error("Could not pause desktop video");
    const auto drain = Clock::now() + 100ms;
    const auto quiet = drain + 180ms;
    while (Clock::now() < quiet) {
        pump();
        const auto frame = viewer.TakeFrame();
        if (frame && Clock::now() >= drain) throw std::runtime_error("Received a frame after the pause");
        std::this_thread::sleep_for(1ms);
    }
    host.Submit(MakeFrame(device, 214));
    wait_for_marker(214);
    std::puts("Static repeat stopped on pause and resumed on the new capture");
    return 0;
}

int Run(std::string_view mode) {
    winrt::com_ptr<ID3D11Device> device;
    try {
        device = CreateD3d11Device(true);
    } catch (const winrt::hresult_error& error) {
        if (error.code() != DXGI_ERROR_UNSUPPORTED) throw;
        std::puts("SKIP: no hardware D3D11 device");
        return 77;
    }
    const auto host_events = std::make_shared<StreamEvents>();
    const auto viewer_events = std::make_shared<StreamEvents>();
    ConnectionOptions options;
    options.ice_trace_dir = std::filesystem::temp_directory_path() / L"P2PRemote" / L"idle-scroll-test";
    MiniRtcCall host(true, host_events, options, false, 60, device.get());
    MiniRtcCall viewer(false, viewer_events, options, false, 60, device.get());
    PeerState host_state, viewer_state;
    const auto pump = [&] {
        Relay(*host_events, viewer, L"host", host_state);
        Relay(*viewer_events, host, L"viewer", viewer_state);
    };
    const auto deadline = Clock::now() + 12s;
    while (!host_state.connected || !viewer_state.connected) {
        pump();
        if (Clock::now() >= deadline) throw std::runtime_error("Timed out connecting local peers");
        std::this_thread::sleep_for(1ms);
    }

    if (mode == "--continuous" || mode == "--bitrate-headroom")
        return CheckContinuous(device.get(), host, viewer, pump, host_state, viewer_state, mode == "--bitrate-headroom");
    if (mode == "--static-repeat") return CheckStaticRepeat(device.get(), host, viewer, pump);
    const auto still = MakeFrame(device.get(), 32);
    const auto scroll = MakeFrame(device.get(), 220);
    int misses = 0;
    std::puts("trial,submit_to_decode_ms,result");
    for (int trial = 1; trial <= 10; ++trial) {
        // Confirm the neutral marker on the receiver before arming each measurement.
        viewer.TakeFrame();
        const auto reset_deadline = Clock::now() + 2s;
        do {
            host.Submit(still);
            std::this_thread::sleep_for(25ms);
            pump();
            const auto decoded = viewer.TakeFrame();
            if (decoded && Matches(*decoded, 32)) break;
            if (Clock::now() >= reset_deadline) throw std::runtime_error("Neutral marker did not arrive");
        } while (true);
        std::this_thread::sleep_for(1s);
        const auto changed = QpcNow();
        host.Submit(scroll); // One changed capture, which the encoder can repeat while the source is idle.
        const auto timeout = changed + QpcFrequency() / 2;
        double latency = -1;
        while (QpcNow() <= timeout) {
            pump();
            if (const auto decoded = viewer.TakeFrame(); decoded && Matches(*decoded, 220)) {
                latency = QpcMilliseconds(decoded->queued_qpc - changed);
                break;
            }
            std::this_thread::sleep_for(1ms);
        }
        if (latency < 0) ++misses;
        std::printf("%d,%.2f,%s\n", trial, latency, latency < 0 ? "MISS" : "PASS");
    }
    return misses ? 1 : 0;
}

int CheckDiagnosticsConnection() {
    const auto host_events = std::make_shared<StreamEvents>();
    const auto viewer_events = std::make_shared<StreamEvents>();
    ConnectionOptions options;
    options.ice_trace_dir = std::filesystem::temp_directory_path() / L"P2PRemote" / L"diagnostics-rtc-test";
    MiniRtcCall host(true, host_events, options, false, 30, nullptr, nullptr, true);
    MiniRtcCall viewer(false, viewer_events, options, false, 30, nullptr, nullptr, true);
    PeerState a, b;
    const auto deadline = Clock::now() + 8s;
    while (!a.connected || !b.connected) {
        Relay(*host_events, viewer, L"host", a);
        Relay(*viewer_events, host, L"viewer", b);
        if (Clock::now() >= deadline) throw std::runtime_error("Diagnostics-only DTLS connection did not establish");
        std::this_thread::sleep_for(2ms);
    }
    host.SetPluginsConnected(true);
    viewer.SetPluginsConnected(true);
    if (!host.Plugins() || !viewer.Plugins() || host.InputReady() || viewer.InputReady() ||
        host.HasFrame() || viewer.HasFrame()) throw std::runtime_error("Diagnostics unexpectedly enabled media or input");
    return 0;
}

int CheckLanVideo(bool check_native_raster = false) {
    const auto host_events = std::make_shared<StreamEvents>();
    const auto viewer_events = std::make_shared<StreamEvents>();
    ConnectionOptions options;
    options.lan_direct = true;
    options.ice_trace_dir = std::filesystem::temp_directory_path() / L"P2PRemote" / L"lan-video-test";
    const auto device = CreateD3d11Device(true);
    constexpr std::uint16_t port = 39889;
    constexpr wchar_t code[] = L"VideoLoopback2026";
    DirectSignalServer server(host_events, L"127.0.0.1", port, code, 0);
    std::unique_ptr<DirectSignalClient> client;
    std::unique_ptr<MiniRtcCall> host, viewer;
    bool host_connected{}, viewer_connected{};
    auto frame_to_send = check_native_raster ? Nv12Frame::Create(3840, 2160)
                                            : std::make_shared<Nv12Frame>(MakeFrame(device.get(), 118));
    if (check_native_raster) {
        std::fill_n(frame_to_send->MutableDataY(), 3840 * 2160, std::uint8_t{118});
        std::fill_n(frame_to_send->MutableDataUV(), 3840 * 2160 / 2, std::uint8_t{128});
    }
    auto next_frame = Clock::now();
    const auto deadline = next_frame + 12s;
    const auto relay = [](StreamEvent& event, MiniRtcCall& rtc, ISignalTransport& signal, bool& connected) {
        if (event.type == StreamEventType::minirtc_signal && MiniRtcCall::IsSessionSignal(event.payload)) {
            signal.Send("minirtc", std::move(event.payload));
        } else if (event.type == StreamEventType::signal && event.name == "minirtc") {
            rtc.ReceiveSignal(event.payload);
        } else if (event.type == StreamEventType::connected) {
            connected = true;
        }
    };
    const auto check = [](const StreamEvent& event) {
        if (event.type == StreamEventType::error || event.type == StreamEventType::signal_lost ||
            event.type == StreamEventType::media_lost || event.name == "ended") {
            throw std::runtime_error("LAN video test: " + event.payload);
        }
    };
    while (Clock::now() < deadline) {
        for (auto& event : host_events->Drain()) {
            check(event);
            if (event.name == "ready") {
                client = std::make_unique<DirectSignalClient>(viewer_events, L"127.0.0.1", port, code);
            } else if (event.name == "request") {
                host = std::make_unique<MiniRtcCall>(true, host_events, options, true, 60, device.get());
                server.Send("accept", "control");
            } else if (host) {
                relay(event, *host, server, host_connected);
            }
        }
        for (auto& event : viewer_events->Drain()) {
            check(event);
            if (event.name == "accepted") {
                viewer = std::make_unique<MiniRtcCall>(false, viewer_events, options, true, 60, device.get());
            } else if (viewer) {
                relay(event, *viewer, *client, viewer_connected);
            }
        }
        if (host_connected && viewer_connected) {
            const auto now = Clock::now();
            if (now >= next_frame) {
                host->Submit(*frame_to_send);
                next_frame = now + 40ms;
            }
            if (const auto frame = viewer->TakeFrame(); frame && frame->width == frame_to_send->width &&
                    frame->height == frame_to_send->height && Matches(*frame, 118)) {
                if (check_native_raster) {
                    std::printf("Decoded native %dx%d\n", frame->width, frame->height);
                    if (frame->width == 3840) {
                        std::swap(frame_to_send->width, frame_to_send->height);
                        frame_to_send->stride_uv = frame_to_send->stride_y = frame_to_send->width;
                        continue;
                    }
                }
                std::puts("LAN viewer decoded the synthetic video frame after direct TCP signaling");
                return 0;
            }
        }
        std::this_thread::sleep_for(2ms);
    }
    throw std::runtime_error(host_connected && viewer_connected
        ? "LAN media connected but no video frame was decoded" : "LAN signaling did not establish the media connection");
}

enum class RelayTest { none, switch_paths, fallback };

int CheckMediaSettings(std::wstring_view machine_server = {}, bool relay_only = false, bool browser_host = false,
    RelayTest relay_test = RelayTest::none) {
    constexpr auto machine_code = "MachineLoopback2026";
    const bool live_relay = relay_test != RelayTest::none;
    ConnectionOptions options;
    struct TestIdentity {
        std::filesystem::path path;
        ~TestIdentity() {
            if (path.empty()) return;
            std::error_code error;
            std::filesystem::remove(path / "identity.dat", error);
            std::filesystem::remove(path, error);
        }
    } identity;
    if (machine_server.empty()) {
        options.lan_direct = true;
        options.lan_host = L"127.0.0.1";
        options.lan_port = 39890;
        options.lan_access_code = L"MediaLoopback2026";
    } else {
        identity.path = std::filesystem::temp_directory_path() /
            (L"p2premote-test-machine-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        options.signal_url = MachineSignalUrl(machine_server);
        options.machine_identity = identity.path;
        options.machine_code = machine_code;
        options.relay_only = relay_only;
        options.auto_control = browser_host || live_relay;
    }
    const auto monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO monitor_info{sizeof(monitor_info)};
    winrt::check_bool(GetMonitorInfoW(monitor, &monitor_info));
    const auto source_width = static_cast<unsigned>(monitor_info.rcMonitor.right - monitor_info.rcMonitor.left);
    const auto source_height = static_cast<unsigned>(monitor_info.rcMonitor.bottom - monitor_info.rcMonitor.top);
    if (!ValidDesktopVideoSize(source_width, source_height) || ((source_width | source_height) & 1u)) return 77;
    const auto surface = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"",
        WS_POPUP, 0, 0, 320, 180, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    winrt::check_pointer(surface);
    const std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)> window(surface, DestroyWindow);

    StreamSession host(true, options);
    const std::array settings{
        MediaSettings{30'000'000, 60, VideoColor::standard, live_relay},
        MediaSettings{19'000'000, 30, VideoColor::standard},
        MediaSettings{8'000'000, 60, VideoColor::standard}
    };
    host.Start(monitor, nullptr, StreamFrameRate::fps60);
    if (!machine_server.empty()) {
        const auto registration_deadline = Clock::now() + 8s;
        while (!host.MachineNumber() && host.State() != StreamState::stopped && Clock::now() < registration_deadline) {
            if (host.Event() && WaitForSingleObject(host.Event(), 50) == WAIT_OBJECT_0) host.ProcessEvents();
        }
        if (!host.MachineNumber()) throw std::runtime_error("Machine registration failed: " + winrt::to_string(host.Status()));
        if (browser_host) {
            std::printf("MACHINE_NUMBER=%s\n", host.MachineNumber());
            std::fflush(stdout);
            const auto limit = Clock::now() + 60s;
            while (Clock::now() < limit && host.State() != StreamState::stopped) {
                if (host.Event() && WaitForSingleObject(host.Event(), 0) == WAIT_OBJECT_0) host.ProcessEvents();
                if (host.State() == StreamState::approval) host.Approve();
                if (host.CaptureEvent() && WaitForSingleObject(host.CaptureEvent(), 0) == WAIT_OBJECT_0) host.Capture();
                host.Tick();
                std::this_thread::sleep_for(5ms);
            }
            return 0;
        }
        wchar_t token[256]{};
        const auto length = GetEnvironmentVariableW(L"P2PREMOTE_TEST_ACCESS_TOKEN", token, static_cast<DWORD>(std::size(token)));
        if (!length || length >= std::size(token)) {
            throw std::runtime_error("Set P2PREMOTE_TEST_ACCESS_TOKEN to the test account's access token");
        }
        options.access_token.assign(token, length);
        SecureZeroMemory(token, sizeof(token));
        options.auto_control = false;
        options.remote_device = winrt::to_hstring(host.MachineNumber()).c_str();
        options.machine_code = "WrongMachineCode";
    }
    StreamSession viewer(false, options);
    if (!machine_server.empty()) {
        viewer.Start(nullptr, surface);
        const auto deny_deadline = Clock::now() + 8s;
        while (viewer.State() != StreamState::stopped && Clock::now() < deny_deadline) {
            if (host.Event() && WaitForSingleObject(host.Event(), 0) == WAIT_OBJECT_0) host.ProcessEvents();
            if (viewer.Event() && WaitForSingleObject(viewer.Event(), 25) == WAIT_OBJECT_0) viewer.ProcessEvents();
        }
        if (viewer.State() != StreamState::stopped || host.State() != StreamState::waiting ||
            viewer.Status().find(L"验证码不正确") == std::wstring::npos) {
            throw std::runtime_error("Machine host did not reject the wrong connection code");
        }
        viewer.SetMachineCode(machine_code);
        std::puts("Machine registration and wrong-code rejection verified, retrying with the updated code");
    }
    viewer.SetMediaSettings(settings.front());
    viewer.Start(nullptr, surface);
    viewer.SetAudioOptions({.speaker_enabled = false});
    auto deadline = Clock::now() + 15s;
    auto next_status = Clock::now();
    std::size_t current{};
    std::uint64_t presented_before{};
    constexpr std::array relay_targets{RelayState::relay, RelayState::direct, RelayState::relay};
    std::size_t switched{};
    bool switch_pending{};
    while (Clock::now() < deadline) {
        if (host.Event() && WaitForSingleObject(host.Event(), 0) == WAIT_OBJECT_0) host.ProcessEvents();
        if (viewer.Event() && WaitForSingleObject(viewer.Event(), 0) == WAIT_OBJECT_0) viewer.ProcessEvents();
        if (host.State() == StreamState::approval) host.Approve();
        if (host.CaptureEvent() && WaitForSingleObject(host.CaptureEvent(), 0) == WAIT_OBJECT_0) host.Capture();
        if (viewer.PresentEvent() && WaitForSingleObject(viewer.PresentEvent(), 0) == WAIT_OBJECT_0) viewer.Present();
        if (Clock::now() >= next_status) {
            host.Tick();
            viewer.Tick();
            next_status = Clock::now() + 100ms;
        }
        const auto media = viewer.CurrentMediaState();
        const auto stats = viewer.Statistics();
        if (current == settings.size()) {
            const auto path = viewer.CurrentRelayState();
            if (!switch_pending && (path == RelayState::direct || path == RelayState::relay) && path != relay_targets[switched]) {
                presented_before = stats.presented;
                viewer.ToggleRelay();
                switch_pending = true;
            } else if (switch_pending && relay_test == RelayTest::fallback && path == RelayState::direct) {
                if (!viewer.InputReady() || media.applied != settings.back()) {
                    throw std::runtime_error("A rejected TURN path disturbed the primary connection");
                }
                std::puts("Unable to establish TURN, kept the original direct connection and media settings");
                return 0;
            } else if (switch_pending && path == relay_targets[switched] && stats.presented > presented_before) {
                if (relay_test == RelayTest::fallback) throw std::runtime_error("Expected TURN allocations to fail");
                if (!viewer.InputReady() || media.applied != settings.back()) {
                    throw std::runtime_error("Native path switch did not preserve controls or video settings");
                }
                std::printf("Native switch %zu confirmed %s with a presented frame\n", switched + 1,
                    path == RelayState::relay ? "TURN" : "direct");
                if (++switched == relay_targets.size()) return 0;
                switch_pending = false;
                deadline = Clock::now() + 23s;
            }
        } else if (media.applied && stats.presented > presented_before) {
            auto expected = settings[current];
            expected.automatic = false;
            if (media.applied != expected) {
                std::this_thread::sleep_for(2ms);
                continue;
            }
            if (relay_only && stats.ice_path != IcePath::relay) {
                std::this_thread::sleep_for(2ms);
                continue;
            }
            if (stats.width != source_width || stats.height != source_height ||
                host.Statistics().target_fps != settings[current].fps ||
                media.colors_at_30_fps != ColorMask(VideoColor::standard) ||
                media.colors_at_60_fps != ColorMask(VideoColor::standard))
                throw std::runtime_error("Applied media settings or source dimensions do not match");
            std::printf("Negotiated %ux%u at %u fps with %.1f Mbps cap\n",
                stats.width, stats.height, static_cast<unsigned>(settings[current].fps),
                settings[current].bitrate / 1'000'000.0);
            if (++current == settings.size()) {
                if (!live_relay) return 0;
                deadline = Clock::now() + 23s;
            } else {
                presented_before = stats.presented;
                viewer.SetMediaSettings(settings[current]);
            }
        }
        std::this_thread::sleep_for(2ms);
    }
    std::fprintf(stderr, "Host status: %ls\nViewer status: %ls\n", host.Status().c_str(), viewer.Status().c_str());
    throw std::runtime_error("Video settings were not confirmed and presented");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && (std::string_view(argv[1]) == "--machine-live-relay" ||
            std::string_view(argv[1]) == "--machine-live-relay-fallback")) {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            const auto test = std::string_view(argv[1]) == "--machine-live-relay" ? RelayTest::switch_paths : RelayTest::fallback;
            return CheckMediaSettings(winrt::to_hstring(argv[2]), false, false, test);
        }
        if (argc == 3 && std::string_view(argv[1]) == "--machine-browser-host") {
            winrt::init_apartment(winrt::apartment_type::single_threaded);
            return CheckMediaSettings(winrt::to_hstring(argv[2]), false, true);
        }
        if (argc == 3 && (std::string_view(argv[1]) == "--machine-video" || std::string_view(argv[1]) == "--machine-relay")) {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            return CheckMediaSettings(winrt::to_hstring(argv[2]), std::string_view(argv[1]) == "--machine-relay");
        }
        const std::string_view mode = argc == 2 ? argv[1] : "";
        if (mode == "--capture-pacing") return CheckDesktopCapturePacing();
        if (argc != 1 && mode != "--continuous" && mode != "--static-repeat" &&
            mode != "--diagnostics-only" && mode != "--lan-video" && mode != "--media-settings" &&
            mode != "--native-raster" && mode != "--bitrate-headroom") {
            throw std::runtime_error(
                "Usage: idle_scroll_test [--capture-pacing | --continuous | --static-repeat | --diagnostics-only | "
                "--lan-video | --media-settings | --native-raster | --bitrate-headroom]");
        }
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        if (mode == "--lan-video") return CheckLanVideo();
        if (mode == "--native-raster") return CheckLanVideo(true);
        if (mode == "--media-settings") return CheckMediaSettings();
        return mode == "--diagnostics-only" ? CheckDiagnosticsConnection() : Run(mode);
    } catch (const winrt::hresult_error& error) {
        std::fprintf(stderr, "Idle scroll test failed (0x%08x): %ls\n",
            static_cast<unsigned>(error.code()), error.message().c_str());
        return 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Idle scroll test failed: %s\n", error.what());
        return 1;
    }
}
