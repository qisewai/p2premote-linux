#include "d3d11_preview.h"
#include "desktop_refresh_cadence.h"
#include "desktop_repeat_cadence.h"
#include "direct_signal.h"
#include "dxgi_capturer.h"
#include "minirtc_call.h"
#include "qpc.h"
#include "video_refinement.h"

#include <winrt/Windows.Data.Json.h>
#include <d3d11_4.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <thread>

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

std::vector<Nv12Frame> ScrollingPage(ID3D11Device* device, std::vector<std::uint8_t>* final_pixels = nullptr,
    unsigned visible_rows = height) {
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
    for (unsigned phase = 0; phase < 32; ++phase) {
        for (unsigned y = 0; y < height; ++y) {
            auto* row = pixels.data() + y * width;
            if (y < visible_rows) {
                std::copy_n(document.data() + ((y + phase * 16) % 512) * width, width, row);
            } else {
                // Restore a dark desktop around the small window after full-screen motion.
                std::fill_n(row, width, std::uint8_t{24});
            }
        }
        // Mark the final page so quality measurements exclude queued motion frames.
        if (final_pixels) {
            const std::uint8_t marker = phase == 31 ? 220 : 32;
            for (unsigned y = 0; y < 32; ++y) std::fill_n(pixels.data() + y * width, 32, marker);
            if (phase == 31) *final_pixels = pixels;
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
    const PeerState& host_state, const PeerState& viewer_state) {
    const auto frames = ScrollingPage(device);
    if (!host.SetVideoBitrate(8'000'000)) throw std::runtime_error("Cannot set test bitrate");
    winrt::handle timer{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};
    LARGE_INTEGER first{};
    first.QuadPart = -10'000;
    winrt::check_bool(SetWaitableTimer(timer.get(), &first, 1, nullptr, nullptr, FALSE));
    const auto start = QpcNow(), hz = QpcFrequency();
    const auto begin = start + hz, end = begin + 8 * hz;
    auto next = start, last_send = start, last_decode = begin;
    auto next_stats = begin;
    std::vector<std::uint32_t> sent_bps, received_bps;
    size_t sent = 0, decoded = 0, phase = 0;
    double worst_send = 0, worst_decode = 0;
    while (QpcNow() < end) {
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
    return decoded >= 440 && worst_decode < 100 ? 0 : 1;
}

int CheckEncoderBacklog(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer,
    const std::function<void()>& pump) {
    const auto still = MakeFrame(device, 32);
    const std::array updates{MakeFrame(device, 72), MakeFrame(device, 110), MakeFrame(device, 150), MakeFrame(device, 220)};
    const auto warmup = Clock::now() + 2s;
    while (true) {
        host.Submit(still);
        std::this_thread::sleep_for(25ms);
        pump();
        if (const auto frame = viewer.TakeFrame(); frame && Matches(*frame, 32)) break;
        if (Clock::now() >= warmup) throw std::runtime_error("Encoder backlog warmup failed");
    }

    // Stall GPU access briefly while the capture path submits more recent textures.
    winrt::com_ptr<ID3D11Multithread> multithread;
    winrt::check_hresult(device->QueryInterface(__uuidof(ID3D11Multithread), multithread.put_void()));
    {
        struct GpuHold {
            ID3D11Multithread& context;
            explicit GpuHold(ID3D11Multithread& context) : context(context) { context.Enter(); }
            ~GpuHold() { context.Leave(); }
        } hold{*multithread.get()};
        for (const auto& frame : updates) {
            std::this_thread::sleep_for(21ms);
            host.Submit(frame);
        }
    }

    const auto released = Clock::now();
    do {
        pump();
        if (const auto frame = viewer.TakeFrame(); frame && Matches(*frame, 220)) {
            std::printf("Newest drag frame after GPU stall: %.2f ms\n",
                std::chrono::duration<double, std::milli>(Clock::now() - released).count());
            return 0;
        }
        std::this_thread::sleep_for(1ms);
    } while (Clock::now() - released < 500ms);
    throw std::runtime_error("Timed out waiting for the newest frame after GPU stall");
}

int CheckStaticDetail(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer, const std::function<void()>& pump) {
    std::vector<std::uint8_t> reference;
    const auto pages = ScrollingPage(device, &reference);
    if (!host.SetVideoBitrate(2'000'000)) throw std::runtime_error("Cannot set test bitrate");
    for (unsigned i = 0; i < 90; ++i) {
        host.Submit(pages[i % 31]);
        std::this_thread::sleep_for(16ms);
        pump();
        viewer.TakeFrame();
    }
    const auto measure = [&]() {
        const auto deadline = Clock::now() + 1s;
        while (Clock::now() < deadline) {
            pump();
            if (const auto frame = viewer.TakeFrame(); frame && frame->width == width && frame->height == height) {
                std::vector<std::uint8_t> readback;
                int stride{};
                const auto* y = ReadLuma(*frame, readback, stride);
                if (y && y[16 * stride + 16] > 180) {
                    double squared_error{};
                    for (unsigned row = 0; row < height; ++row) {
                        for (unsigned x = 100; x < 1370; ++x) {
                            const int delta = y[row * stride + x] - reference[row * width + x];
                            squared_error += delta * delta;
                        }
                    }
                    return 10 * std::log10(255.0 * 255 * 1270 * height / std::max(1.0, squared_error));
                }
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("Final page was not decoded");
    };
    host.Submit(pages.back());
    const double first = measure();
    auto due = Clock::now();
    for (unsigned remaining = video_refinement_frames; remaining; --remaining) {
        due += VideoRepeatInterval(remaining);
        std::this_thread::sleep_until(due);
        pump();
        host.Submit(pages.back());
    }
    std::this_thread::sleep_for(150ms);
    const double final = measure();
    std::printf("Static text luma PSNR: first %.2f dB, refined %.2f dB\n", first, final);
    return final >= first + 1.0 || (first >= 40 && final >= 40) ? 0 : 1;
}

int CheckDesktopRepeats(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer,
    const std::function<void()>& pump) {
    if (!host.SupportsDesktopRepeat()) throw std::runtime_error("MiniRTC desktop repeat API is missing");
    if (!host.SetVideoBitrate(12'000'000)) throw std::runtime_error("Cannot set the desktop repeat test bitrate");
    const auto wait_for = [&](int marker, Clock::time_point deadline) {
        while (Clock::now() < deadline) {
            pump();
            if (const auto frame = viewer.TakeFrame(); frame && Matches(*frame, marker)) return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    };

    for (auto* input_device : {static_cast<ID3D11Device*>(nullptr), device}) {
        const auto still = MakeFrame(input_device, 32);
        const auto changed = MakeFrame(input_device, 220);
        host.Submit(still);
        if (!wait_for(32, Clock::now() + 1s)) throw std::runtime_error("Desktop repeat test did not show the first frame");
        DesktopRepeatCadence cadence{true};
        cadence.Captured(Clock::now());
        for (unsigned i = 0; i < DesktopRepeatCadence::burst_frames; ++i) {
            std::this_thread::sleep_until(*cadence.NextWake());
            const bool queued = host.RepeatDesktop(still);
            cadence.Complete(Clock::now(), queued);
            if (!queued || !wait_for(32, Clock::now() + 500ms))
                throw std::runtime_error("The idle link did not deliver the desktop repeat");
        }
        const auto idle_due = *cadence.NextWake();
        if (cadence.InBurst() || cadence.Due(idle_due - 1ms))
            throw std::runtime_error("Desktop repeats did not reduce to idle pacing");
        std::this_thread::sleep_until(idle_due);
        const bool idle_queued = host.RepeatDesktop(still);
        cadence.Complete(Clock::now(), idle_queued);
        if (!idle_queued || !wait_for(32, Clock::now() + 500ms))
            throw std::runtime_error("The one-second idle frame did not arrive");

        // First changed frame after a repeat must remain eligible immediately.
        // Exercise both the console's CPU NV12 path and a native DXGI texture.
        host.Submit(still);
        if (!wait_for(32, Clock::now() + 500ms))
            throw std::runtime_error("Could not start the second repeat window");
        std::this_thread::sleep_for(DesktopRepeatCadence::burst_interval);
        if (!host.RepeatDesktop(still)) throw std::runtime_error("Could not queue the interruptible repeat");
        const auto resumed = Clock::now();
        host.Submit(changed);
        if (!wait_for(220, resumed + 500ms)) throw std::runtime_error("Ordinary repeat delayed the first changed frame");
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - resumed).count();
        std::printf("Desktop repeats input=%s: %u burst frames, one-second idle frame, first changed frame %.2f ms\n",
            input_device ? "D3D11 NV12" : "CPU NV12", DesktopRepeatCadence::burst_frames, ms);
    }
    return 0;
}

double ComputeTextPsnr(const DecodedFrame& frame, const std::vector<std::uint8_t>& reference) {
    std::vector<std::uint8_t> readback;
    int stride{};
    const auto* y = ReadLuma(frame, readback, stride);
    if (!y || std::abs(y[16 * stride + 16] - reference[16 * width + 16]) > 30) return -1.0;
    double squared_error{};
    for (unsigned row = 0; row < height; ++row) {
        for (unsigned x = 100; x < 1370; ++x) {
            const int delta = y[row * stride + x] - reference[row * width + x];
            squared_error += delta * delta;
        }
    }
    return 10 * std::log10(255.0 * 255 * 1270 * height / std::max(1.0, squared_error));
}

void CheckSoftwareDecodeHighProfile(ID3D11Device* device, const std::vector<Nv12Frame>& pages) {
    const auto host_events = std::make_shared<StreamEvents>();
    const auto viewer_events = std::make_shared<StreamEvents>();
    ConnectionOptions options;
    options.ice_trace_dir = std::filesystem::temp_directory_path() / L"P2PRemote" / L"sw-decode-high-test";
    MiniRtcCall hw_host(true, host_events, options, false, 60, device);
    MiniRtcCall sw_viewer(false, viewer_events, options, false, 60, nullptr);
    PeerState a, b;
    const auto pump = [&] {
        Relay(*host_events, sw_viewer, L"host", a);
        Relay(*viewer_events, hw_host, L"viewer", b);
    };
    const auto connect_deadline = Clock::now() + 12s;
    while (!a.connected || !b.connected) {
        pump();
        if (Clock::now() >= connect_deadline) throw std::runtime_error("SW decode compatibility connect timed out");
        std::this_thread::sleep_for(1ms);
    }
    if (!hw_host.SetVideoBitrate(12'000'000)) throw std::runtime_error("Cannot set bitrate for SW decode check");
    int decoded = 0;
    const auto run_deadline = Clock::now() + 3s;
    for (int i = 0; i < 30 && Clock::now() < run_deadline; ++i) {
        hw_host.Submit(pages[i == 29 ? 31 : (i % 31)]);
        std::this_thread::sleep_for(16ms);
        pump();
        if (const auto frame = sw_viewer.TakeFrame(); frame && frame->width == width && frame->height == height) {
            ++decoded;
        }
    }
    if (decoded < 5) {
        throw std::runtime_error("OpenH264 software decoder failed to decode hardware H.264 stream");
    }
    std::printf("Software OpenH264 decoder decoded %d frames from hardware MFT stream\n", decoded);
}

int CheckSettledRecovery(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer,
    const std::function<void()>& pump, bool refine, bool allow_keyframe, bool compact_page, bool defer_keyframe,
    bool replace_reference) {
    std::vector<std::uint8_t> reference;
    const auto pages = ScrollingPage(device, &reference, compact_page ? 360 : height);
    // Start with a smaller window than the two settled scenes. The first
    // refresh IDR should replace the startup sample for the second decision.
    const auto seed = compact_page ? ScrollingPage(device, nullptr, 220).front() : Nv12Frame{};
    const auto full_screen_pages = compact_page ? ScrollingPage(device) : std::vector<Nv12Frame>{};
    const auto& motion_pages = compact_page ? full_screen_pages : pages;

    const auto run_pass = [&](int bitrate_bps, double min_sharp_psnr, bool seed_page = false,
                              bool resume_after_keyframe = false) {
        if (!host.SetVideoBitrate(bitrate_bps)) throw std::runtime_error("Cannot set settled-recovery test bitrate");
        DesktopRefreshCadence cadence(refine);
        // The second settled scene exercises severe compression without a broad-change hint.
        const bool broad_change = !compact_page || seed_page;
        if (seed_page) {
            host.Submit(seed);
            const auto deadline = Clock::now() + 2s;
            for (;;) {
                pump();
                if (viewer.TakeFrame()) break;
                if (Clock::now() >= deadline) throw std::runtime_error("Could not decode the seed keyframe");
                std::this_thread::sleep_for(2ms);
            }
        }
        for (unsigned i = 0; i < 90; ++i) {
            const auto now = DesktopRefreshCadence::Clock::now();
            cadence.SubmitCapture(now, true, broad_change && i == 0);
            host.Submit(motion_pages[(compact_page ? i * 13 : i) % 31]);
            std::this_thread::sleep_for(16ms);
            pump();
            viewer.TakeFrame();
        }
        // Drain any stale marker frame before starting the final stopped frame measurement.
        std::this_thread::sleep_for(25ms);
        pump();
        viewer.TakeFrame();

        const auto stop_time = DesktopRefreshCadence::Clock::now();
        cadence.SubmitCapture(stop_time, true, broad_change);
        host.Submit(pages.back());

        double first_psnr = -1.0;
        double best_200 = -1.0;
        double best_500 = -1.0;
        double latest_psnr = -1.0;
        double sharp_ms = -1.0;
        unsigned repeats = 0;
        unsigned decoded_after_stop = 0;
        const auto poll = [&] {
            pump();
            if (const auto frame = viewer.TakeFrame(); frame && frame->width == width && frame->height == height) {
                const double psnr = ComputeTextPsnr(*frame, reference);
                if (psnr >= 0.0) {
                    const double elapsed_ms = std::chrono::duration<double, std::milli>(
                        DesktopRefreshCadence::Clock::now() - stop_time).count();
                    if (first_psnr < 0.0) first_psnr = psnr;
                    ++decoded_after_stop;
                    if (elapsed_ms <= 220.0) best_200 = std::max(best_200, psnr);
                    if (elapsed_ms <= 550.0) best_500 = std::max(best_500, psnr);
                    latest_psnr = psnr;
                    if (sharp_ms < 0.0 && psnr >= min_sharp_psnr) sharp_ms = elapsed_ms;
                }
            }
        };

        // Keep observing beyond the old idle-refresh interval.
        while (DesktopRefreshCadence::Clock::now() - stop_time < DesktopRefreshCadence::late_recovery_window + 100ms) {
            const auto now = DesktopRefreshCadence::Clock::now();
            if (auto refresh = cadence.TakeRepeat(now); refresh && (allow_keyframe || refresh->attempt <= 2)) {
                ++repeats;
                // On the broad scene, withhold the first three reference opportunities
                // as a busy link would. The smaller scene exercises the 320 ms retry.
                const unsigned first_reference = !defer_keyframe ? 2 : seed_page ? 5 : 3;
                const bool keyframe_allowed = allow_keyframe && refresh->attempt >= first_reference;
                refresh->allow_keyframe &= keyframe_allowed;
                refresh->allow_for_high_compression &= keyframe_allowed;
                host.Submit(pages.back(), refresh);
            }
            poll();
            if (replace_reference && latest_psnr >= min_sharp_psnr && repeats >= 2) {
                const double sharp = latest_psnr;
                if (!host.SetVideoBitrate(2'000'000)) return false;
                std::this_thread::sleep_for(160ms);
                poll();
                if (!host.RequestLocalVideoKeyframe()) return false;
                host.Submit(pages.back());
                const auto decoded_before = decoded_after_stop;
                const auto time_limit = Clock::now() + 600ms;
                while (decoded_before == decoded_after_stop && Clock::now() < time_limit) {
                    poll();
                    std::this_thread::sleep_for(2ms);
                }
                if (decoded_after_stop == decoded_before || !host.SetVideoBitrate(bitrate_bps)) return false;
                const double ordinary = latest_psnr;
                const auto until = Clock::now() + 1900ms;
                if (resume_after_keyframe) {
                    host.Submit(MakeFrame(device, 32));
                    const auto first_frame_deadline = Clock::now() + 500ms;
                    bool seen_new = false;
                    while (Clock::now() < until) {
                        pump();
                        if (auto frame = viewer.TakeFrame()) {
                            if (Matches(*frame, 32)) seen_new = true;
                            else if (seen_new) return false;
                        }
                        if (!seen_new && Clock::now() >= first_frame_deadline) return false;
                        std::this_thread::sleep_for(2ms);
                    }
                    std::puts("Moving frame stayed current throughout the keyframe repair window");
                    return seen_new;
                }
                // No new capture or application refinement. The outgoing keyframe
                // itself must rearm recovery if it undid the earlier improvement.
                while (Clock::now() < until) {
                    poll();
                    std::this_thread::sleep_for(2ms);
                }
                std::printf("Ordinary IDR after recovery: before=%.2f ordinary=%.2f final=%.2f dB\n",
                    sharp, ordinary, latest_psnr);
                return latest_psnr >= sharp - 3.0 && latest_psnr >= min_sharp_psnr;
            }
            std::this_thread::sleep_for(5ms);
        }
        std::printf("Settled recovery (%d bps): first=%.2f dB, 200ms=%.2f dB, 500ms=%.2f dB, last=%.2f dB, time_to_%.0fdB=%.1f ms, attempts=%u, decoded=%u\n",
            bitrate_bps, first_psnr, best_200, best_500, latest_psnr, min_sharp_psnr, sharp_ms, repeats, decoded_after_stop);
        const unsigned expected_repeats = !refine ? 0 : !allow_keyframe ? 2 : broad_change ? 6 : 4;
        const unsigned max_decoded = !refine ? 1 : bitrate_bps < 4'000'000 ? 2 : allow_keyframe ? 4 : 3;
        const bool recovered = !compact_page || !refine || latest_psnr >= first_psnr + 3.0;
        const auto retry_at = seed_page ? DesktopRefreshCadence::late_retry : DesktopRefreshCadence::first_keyframe_retry;
        const bool recovered_on_retry = !defer_keyframe || !refine || sharp_ms >= retry_at.count();
        if (refine && defer_keyframe) {
            // The first moving P-frame must reference the same picture at both ends.
            // Keep most of the recovered text unchanged and alter only its marker.
            auto resumed_pixels = reference;
            for (unsigned row = 0; row < 32; ++row)
                std::fill_n(resumed_pixels.data() + row * width, 32, std::uint8_t{32});
            host.Submit(Upload(device, resumed_pixels));
            const auto deadline = Clock::now() + 500ms;
            bool resumed = false;
            while (!resumed && Clock::now() < deadline) {
                pump();
                if (auto frame = viewer.TakeFrame(); frame && frame->width == width && frame->height == height) {
                    const auto psnr = ComputeTextPsnr(*frame, resumed_pixels);
                    resumed = psnr >= 0 && psnr >= latest_psnr - 2.0;
                }
                std::this_thread::sleep_for(1ms);
            }
            if (!resumed) return false;
        }
        return !replace_reference && first_psnr >= 0.0 && repeats == expected_repeats &&
            decoded_after_stop <= max_decoded && recovered && recovered_on_retry;
    };

    if (compact_page) {
        const bool first = run_pass(12'000'000, 32.0, true);
        if (replace_reference) return first && run_pass(12'000'000, 32.0, true, true) ? 0 : 1;
        const bool second = run_pass(12'000'000, 32.0);
        return first && second ? 0 : 1;
    }
    const bool ok_24m = run_pass(24'000'000, 34.0);
    const bool ok_12m = run_pass(12'000'000, 32.0);
    const bool ok_2m = run_pass(2'000'000, 24.0);
    if (allow_keyframe && refine) CheckSoftwareDecodeHighProfile(device, pages);
    return (ok_2m && ok_12m && ok_24m) ? 0 : 1;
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

    if (mode == "--continuous") return CheckContinuous(device.get(), host, viewer, pump, host_state, viewer_state);
    if (mode == "--static-detail") return CheckStaticDetail(device.get(), host, viewer, pump);
    if (mode == "--ordinary-desktop-repeat") return CheckDesktopRepeats(device.get(), host, viewer, pump);
    const bool defer_keyframe = mode == "--settled-keyframe-retry";
    const bool replace_reference = mode == "--settled-overwrite";
    const bool compact_page = mode == "--settled-keyframe" || defer_keyframe || replace_reference;
    if (replace_reference && !desktop_static_refresh_enabled) return 77;
    if (compact_page || mode == "--settled-recovery" || mode == "--settled-recovery-p" ||
        mode == "--settled-recovery-none") {
        return CheckSettledRecovery(device.get(), host, viewer, pump,
            desktop_static_refresh_enabled && mode != "--settled-recovery-none",
            mode == "--settled-recovery" || compact_page, compact_page, defer_keyframe, replace_reference);
    }
    if (mode == "--encoder-backlog") return CheckEncoderBacklog(device.get(), host, viewer, pump);
    const auto still = MakeFrame(device.get(), 32);
    const auto scroll = MakeFrame(device.get(), 220);
    int misses = 0, mistimed = 0;
    std::puts("trial,repeat_to_change_ms,submit_to_decode_ms,result");
    for (int trial = 0; trial < 10;) {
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
        const auto repeat = QpcNow();
        host.Submit(still);
        const int offset_ms = trial % 2 == 0 ? 2 : 250;
        const auto due = repeat + QpcFrequency() * offset_ms / 1000;
        if (offset_ms > 2) std::this_thread::sleep_for(245ms);
        while (QpcNow() < due) YieldProcessor();
        const auto changed = QpcNow();
        const double gap = QpcMilliseconds(changed - repeat);
        if (offset_ms == 2 && gap >= 4.0) {
            if (++mistimed >= 3) throw std::runtime_error("Timing inconclusive: missed the 2 ms collision window three times");
            continue;
        }
        host.Submit(scroll); // Exactly one change. A later frame must never rescue this trial.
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
        std::printf("%d,%.2f,%.2f,%s\n", ++trial, gap, latency, latency < 0 ? "MISS" : "PASS");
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

int CheckLanVideo() {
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
    const auto first_frame = MakeFrame(device.get(), 118);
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
                host->Submit(first_frame);
                next_frame = now + 40ms;
            }
            if (const auto frame = viewer->TakeFrame(); frame && Matches(*frame, 118)) {
                std::puts("LAN viewer decoded the synthetic video frame after direct TCP signaling");
                return 0;
            }
        }
        std::this_thread::sleep_for(2ms);
    }
    throw std::runtime_error(host_connected && viewer_connected
        ? "LAN media connected but no video frame was decoded" : "LAN signaling did not establish the media connection");
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view mode = argc == 2 ? argv[1] : "";
        if (mode == "--capture-pacing") return CheckDesktopCapturePacing();
        if (argc != 1 && mode != "--continuous" && mode != "--encoder-backlog" && mode != "--diagnostics-only" &&
                mode != "--lan-video" && mode != "--static-detail" && mode != "--settled-recovery" &&
                mode != "--settled-recovery-p" && mode != "--settled-recovery-none" && mode != "--settled-keyframe" &&
                mode != "--settled-keyframe-retry" && mode != "--settled-overwrite" && mode != "--ordinary-desktop-repeat") {
            throw std::runtime_error("Usage: idle_scroll_test [--capture-pacing | --continuous | --encoder-backlog | --diagnostics-only | --lan-video | --static-detail | --settled-recovery | --settled-recovery-p | --settled-recovery-none | --settled-keyframe | --settled-keyframe-retry | --settled-overwrite | --ordinary-desktop-repeat]");
        }
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        if (mode == "--lan-video") return CheckLanVideo();
        return mode == "--diagnostics-only" ? CheckDiagnosticsConnection() : Run(mode);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Idle scroll test failed: %s\n", error.what());
        return 1;
    }
}
