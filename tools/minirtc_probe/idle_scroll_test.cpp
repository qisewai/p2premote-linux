#include "d3d11_preview.h"
#include "direct_signal.h"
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
#include <string>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace p2premote;
using namespace std::chrono_literals;
using namespace winrt::Windows::Data::Json;

namespace {
using Clock = std::chrono::steady_clock;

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
    return Upload(device, pixels);
}

std::vector<Nv12Frame> ScrollingPage(ID3D11Device* device, std::vector<std::uint8_t>* final_pixels = nullptr,
    std::vector<std::uint8_t>* moving_document = nullptr) {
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
    if (moving_document) *moving_document = document;
    std::vector<std::uint8_t> pixels(width * height * 3 / 2, 128);
    for (unsigned phase = 0; phase < 32; ++phase) {
        for (unsigned y = 0; y < height; ++y) {
            std::copy_n(document.data() + ((y + phase * 16) % 512) * width, width, pixels.data() + y * width);
        }
        // Mark the final page so quality measurements exclude queued motion frames.
        if (final_pixels) {
            const std::uint8_t marker = phase == 31 ? 220 : 32;
            for (unsigned y = 0; y < 32; ++y) std::fill_n(pixels.data() + y * width, 32, marker);
            if (phase == 31) *final_pixels = pixels;
        }
        if (moving_document) {
            for (unsigned bit = 0; bit < 5; ++bit) {
                const std::uint8_t value = (phase >> bit) & 1 ? 220 : 32;
                for (unsigned row = 0; row < 32; ++row) std::fill_n(pixels.data() + row * width + bit * 16, 16, value);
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

double MeasureScrollResume(MiniRtcCall& host, MiniRtcCall& viewer, const std::function<void()>& pump,
    const std::vector<Nv12Frame>& pages, bool require_native) {
    // The final page has a bright corner. Observe a dark corner on a newly
    // decoded page so a queued idle frame cannot count as resumed motion.
    const auto resume = Clock::now();
    auto next = resume;
    unsigned phase = 0;
    for (;;) {
        pump();
        if (Clock::now() >= next) {
            host.Submit(pages[phase++ % 31]);
            next = Clock::now() + 16ms;
        }
        if (const auto frame = viewer.TakeFrame()) {
            if (require_native && (frame->width != width || frame->height != height))
                throw std::runtime_error("Decoded size changed on motion resume");
            std::vector<std::uint8_t> readback;
            int stride{};
            const auto* y = ReadLuma(*frame, readback, stride);
            if (y && y[(16 * frame->height / height) * stride + 16 * frame->width / width] < 90) break;
        }
        if (Clock::now() - resume >= 3s) throw std::runtime_error("Motion did not resume after idle");
        std::this_thread::sleep_for(1ms);
    }
    return std::chrono::duration<double, std::milli>(Clock::now() - resume).count();
}

int CheckStaticDetail(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer,
    const std::function<void()>& pump, const PeerState& sender, bool after_loss, bool resume_during_refinement) {
    std::vector<std::uint8_t> reference;
    const auto pages = ScrollingPage(device, &reference);
    if (!host.SetVideoBitrate(after_loss ? 16'000'000 : 2'000'000)) throw std::runtime_error("Cannot set test bitrate");
    const auto start = Clock::now();
    const auto end = start + 17s;
    bool armed = false;
    auto next_stats = start;
    unsigned scroll_frames = 0, scroll_min_height = height;
    for (unsigned i = 0; after_loss ? Clock::now() < end : i < 90; ++i) {
        if (after_loss && !armed && Clock::now() >= start + 5s) {
            std::puts("ARM");
            std::fflush(stdout);
            armed = true;
        }
        host.Submit(pages[i % 31]);
        if (after_loss && Clock::now() >= next_stats) {
            host.RequestStats();
            next_stats += 1s;
        }
        std::this_thread::sleep_for(16ms);
        pump();
        if (auto frame = viewer.TakeFrame(); armed && frame) {
            ++scroll_frames;
            scroll_min_height = std::min(scroll_min_height, static_cast<unsigned>(frame->height));
        }
    }
    std::optional<double> first, latest;
    const auto observe_until = [&](Clock::time_point until) {
        while (Clock::now() < until) {
            pump();
            if (const auto frame = viewer.TakeFrame()) {
                if (frame->width != width || frame->height != height) {
                    if (after_loss) {
                        latest.reset();
                        continue;
                    }
                    throw std::runtime_error("Decoded size changed during refinement");
                }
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
                    latest = 10 * std::log10(255.0 * 255 * 1270 * height / std::max(1.0, squared_error));
                    if (!first) first = latest;
                } else if (after_loss) {
                    latest.reset();
                }
            }
            std::this_thread::sleep_for(1ms);
        }
    };
    // In production the host refines on its timer even if the first frame
    // was delayed or lost. Keep that clock independent of decoder output.
    host.Submit(pages.back());
    auto due = Clock::now();
    if (after_loss && sender.stats.ice_path == IcePath::relay) {
        const auto stop = due;
        VideoRefinementSchedule refinement;
        refinement.Restart(true);
        for (; refinement.Active(); refinement.SubmittedRepeat()) {
            due += refinement.Interval();
            observe_until(due);
            if (resume_during_refinement && latest && *latest < 30.0) {
                const auto resume_ms = MeasureScrollResume(host, viewer, pump, pages, false);
                std::printf("RESULT preview_psnr=%.2f resume_ms=%.1f\n", *latest, resume_ms);
                return resume_ms < 1000 ? 0 : 1;
            }
            host.Submit(pages.back());
        }
        if (resume_during_refinement) throw std::runtime_error("No in-progress native preview observed");
        // Use the same wall-clock deadline as the original refinement and four idle repeats.
        observe_until(stop + 6881ms);
        std::printf("RESULT scroll_frames=%u scroll_min_height=%u idle_native=%d final_psnr=%.2f relay_refinement=1\n",
            scroll_frames, scroll_frames ? scroll_min_height : 0, latest.has_value(), latest.value_or(0));
        return scroll_frames && latest && *latest >= 30.0 ? 0 : 1;
    }
    if (resume_during_refinement) throw std::runtime_error("Test requires a relay");
    for (unsigned remaining = video_refinement_frames; remaining; --remaining) {
        due += VideoRepeatInterval(remaining);
        observe_until(due);
        host.Submit(pages.back());
    }
    observe_until(due + 150ms);
    if (!latest && !after_loss) throw std::runtime_error("No final page decoded during refinement");
    const double final = latest.value_or(0);
    latest.reset();
    for (int repeat = 0; repeat < 4; ++repeat) {
        due += VideoRepeatInterval(0);
        observe_until(due);
        host.Submit(pages.back());
    }
    observe_until(due + 150ms);
    if (after_loss) {
        std::printf("RESULT scroll_frames=%u scroll_min_height=%u idle_native=%d final_psnr=%.2f\n",
            scroll_frames, scroll_frames ? scroll_min_height : 0, latest.has_value(), latest.value_or(0));
        return scroll_frames && latest && *latest >= 30.0 ? 0 : 1;
    }
    if (!latest) throw std::runtime_error("No idle page decoded");
    const double idle = *latest;
    const double resume_ms = MeasureScrollResume(host, viewer, pump, pages, true);
    std::printf("Static text luma PSNR: first %.2f dB, refined %.2f dB, idle %.2f dB, resume %.1f ms\n",
        *first, final, idle, resume_ms);
    return (final >= *first + 1.0 || (*first >= 40 && final >= 40)) &&
           (idle >= final - 1.0 || idle >= 40) ? 0 : 1;
}

void MeasureMotionBudget(ID3D11Device* device, MiniRtcCall& host, MiniRtcCall& viewer,
    const std::function<void()>& pump, const PeerState& receiver, bool recovery, bool relay) {
    std::vector<std::uint8_t> document;
    const auto pages = ScrollingPage(device, nullptr, &document);
    winrt::handle timer{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};
    LARGE_INTEGER first{};
    first.QuadPart = -10'000;
    winrt::check_bool(SetWaitableTimer(timer.get(), &first, 1, nullptr, nullptr, FALSE));
    struct Phase { int fps, mbps; };
    const std::vector<Phase> phases = recovery ? std::vector<Phase>(4, Phase{60, 16})
        : std::vector<Phase>{{60, 8}, {60, 16}, {60, 2}, {15, 8}, {15, 16}, {15, 2}};
    bool missing_samples = false;
    for (const auto [fps, mbps] : phases) {
        if (!host.SetVideoBitrate(mbps * 1'000'000)) throw std::runtime_error("Could not apply test budget");
        const auto start = QpcNow(), hz = QpcFrequency(), begin = start + (recovery ? 12 : 3) * hz, end = begin + 6 * hz;
        auto next = start, next_stats = start, last = begin, last_update = start;
        unsigned phase = 0, decoded = 0, reports = 0, loss_reports = 0, samples = 0;
        double rates = 0, error = 0, gap = 0, phase_gap = 0, loss = 0;
        unsigned min_height = height;
        std::vector<double> update_gaps;
        while (QpcNow() < end) {
            winrt::check_bool(WaitForSingleObject(timer.get(), 100) == WAIT_OBJECT_0);
            pump();
            const auto now = QpcNow();
            if (now >= next_stats) {
                viewer.RequestStats();
                pump();
                if (now >= begin && receiver.stats.download_bps) {
                    rates += *receiver.stats.download_bps;
                    ++reports;
                    if (receiver.stats.video_loss_fraction) {
                        loss += *receiver.stats.video_loss_fraction;
                        ++loss_reports;
                    }
                }
                next_stats += hz;
            }
            if (now >= next) {
                host.Submit(pages[phase++ % pages.size()]);
                next = std::max(next + hz / fps, now + hz / (2 * fps));
            }
            const auto frame = viewer.TakeFrame();
            if (!frame) continue;
            // Healthy direct paths stay native. Recovery may use an even-sized
            // 720p or 540p image, preserving the aspect ratio of this 1080p source.
            const bool native = frame->width == width && frame->height == height;
            const bool reduced = (frame->width == 1280 && frame->height == 720) ||
                                 (frame->width == 960 && frame->height == 540);
            if (!native && (!(recovery || relay) || !reduced))
                throw std::runtime_error("Unexpected decoded size during motion test");
            if (frame->queued_qpc < start) continue;
            phase_gap = std::max(phase_gap, QpcMilliseconds(frame->queued_qpc - last_update));
            last_update = frame->queued_qpc;
            if (frame->queued_qpc < begin) continue;
            const double update_gap = QpcMilliseconds(frame->queued_qpc - last);
            if (decoded) update_gaps.push_back(update_gap);
            min_height = std::min(min_height, static_cast<unsigned>(frame->height));
            gap = std::max(gap, update_gap);
            last = frame->queued_qpc;
            if (++decoded % 6 != 1) continue;
            std::vector<std::uint8_t> readback;
            int stride{};
            const auto* y = ReadLuma(*frame, readback, stride);
            if (!y) throw std::runtime_error("No decoded luma");
            const auto luma_at = [&](unsigned x, unsigned row) {
                return y[(row * frame->height / height) * stride + x * frame->width / width];
            };
            unsigned marker = 0;
            for (unsigned bit = 0; bit < 5; ++bit) {
                if (luma_at(bit * 16 + 8, 16) > 128) marker |= 1u << bit;
            }
            for (unsigned row = 0; row < height; row += 4) {
                const auto* ref = document.data() + ((row + marker * 16) % 512) * width;
                for (unsigned x = 100; x < 1370; x += 4) {
                    const int delta = luma_at(x, row) - ref[x];
                    error += delta * delta;
                    ++samples;
                }
            }
        }
        missing_samples |= !reports || !samples;
        const double unknown = std::numeric_limits<double>::quiet_NaN();
        const double psnr = samples ? 10 * std::log10(255.0 * 255 * samples / std::max(1.0, error)) : unknown;
        std::ranges::sort(update_gaps);
        const auto p95 = update_gaps.empty() ? unknown : update_gaps[(update_gaps.size() * 95 - 1) / 100];
        std::printf("motion cap=%d input_fps=%d rx_mbps=%.2f decoded_fps=%.1f text_psnr=%.2f max_gap_ms=%.1f loss_pct=%.2f phase_max_gap_ms=%.1f p95_gap_ms=%.1f min_height=%u\n",
            mbps, fps, reports ? rates / reports / 1e6 : unknown, decoded / 6.0, psnr,
            std::max(gap, QpcMilliseconds(end - last)), loss_reports ? 100 * loss / loss_reports : unknown,
            std::max(phase_gap, QpcMilliseconds(end - last_update)), p95, decoded ? min_height : 0);
        std::fflush(stdout);
    }
    if (missing_samples) throw std::runtime_error("Missing motion probe samples");
}

std::string TestEnvironment(const char* name) {
    const auto size = GetEnvironmentVariableA(name, nullptr, 0);
    if (!size) return {};
    std::string value(size, '\0');
    const auto count = GetEnvironmentVariableA(name, value.data(), size);
    if (!count || count >= size) throw std::runtime_error("Could not read TURN test configuration");
    value.resize(count);
    return value;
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
    const bool motion_probe = mode == "--motion-budget" || mode == "--motion-recovery";
    const auto url = TestEnvironment("P2PREMOTE_TEST_TURN_URL");
    if (!url.empty()) {
        const auto user = TestEnvironment("P2PREMOTE_TEST_TURN_USER");
        const auto password = TestEnvironment("P2PREMOTE_TEST_TURN_PASSWORD");
        if (user.empty() || password.empty()) throw std::runtime_error("Missing test TURN credentials");
        options.relay_only = true;
        options.ice_servers.push_back({{url}, user, password});
    }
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

    if (!motion_probe && mode != "--diagnostics-only") {
        const auto initial = MakeFrame(device.get(), 32);
        const auto start = Clock::now();
        while (true) {
            host.Submit(initial);
            std::this_thread::sleep_for(25ms);
            pump();
            if (const auto frame = viewer.TakeFrame(); frame && Matches(*frame, 32)) break;
            if (Clock::now() - start > 12s) throw std::runtime_error("No initial decoded video frame");
        }
        std::printf("Video ready after ICE connection: %.0f ms\n",
            std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    }
    if (mode == "--continuous") return CheckContinuous(device.get(), host, viewer, pump, host_state, viewer_state);
    if (motion_probe) {
        MeasureMotionBudget(device.get(), host, viewer, pump, viewer_state, mode == "--motion-recovery", options.relay_only);
        return 0;
    }
    if (mode == "--static-detail" || mode == "--static-after-loss" || mode == "--resume-during-refinement")
        return CheckStaticDetail(device.get(), host, viewer, pump, host_state, mode != "--static-detail", mode == "--resume-during-refinement");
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
        if (argc != 1 && mode != "--continuous" && mode != "--encoder-backlog" && mode != "--diagnostics-only" &&
                mode != "--lan-video" && mode != "--static-detail" && mode != "--static-after-loss" && mode != "--resume-during-refinement" &&
                mode != "--motion-budget" && mode != "--motion-recovery") {
            throw std::runtime_error("Usage: idle_scroll_test [--continuous | --encoder-backlog | --diagnostics-only | --lan-video | --static-detail | --static-after-loss | --resume-during-refinement | --motion-budget | --motion-recovery]");
        }
        const bool local_only = mode == "--lan-video" || mode == "--diagnostics-only" ||
            TestEnvironment("P2PREMOTE_TEST_TURN_URL").empty();
        winrt::check_bool(SetEnvironmentVariableW(L"P2PREMOTE_TEST_ICE_LOOPBACK", local_only ? L"1" : L"0"));
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        if (mode == "--lan-video") return CheckLanVideo();
        return mode == "--diagnostics-only" ? CheckDiagnosticsConnection() : Run(mode);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Idle scroll test failed: %s\n", error.what());
        return 1;
    }
}
