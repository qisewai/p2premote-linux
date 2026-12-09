#include "browser_video_rate.h"

#include <array>
#include <cstdlib>
#include <iostream>

namespace {
using namespace p2premote;

void Check(bool condition, const char* description) {
    if (condition) return;
    std::cerr << description << '\n';
    std::exit(1);
}

void CheckWire() {
    const auto support = EncodeMediaMessage(BrowserVideoRateSupport{});
    Check(support.size() == 8 && support[1] == 4 &&
        std::holds_alternative<BrowserVideoRateSupport>(*DecodeMediaMessage(support)), "capability round trip");
    const MediaSettings fixed{30'000'000, 60, VideoColor::standard};
    auto automatic = fixed;
    automatic.automatic = true;
    const auto old_request = EncodeMediaMessage(MediaSettingsRequest{2, fixed});
    const auto new_request = EncodeMediaMessage(MediaSettingsRequest{2, automatic});
    const auto new_reply = EncodeMediaMessage(MediaSettingsReply{2, automatic});
    Check(old_request.size() == 12 && old_request[1] == 2 &&
        new_request.size() == 12 && new_request[1] == 5 && new_reply.size() == 12 && new_reply[1] == 6,
        "automatic and fixed use distinct message kinds");
    Check(std::get<MediaSettingsRequest>(*DecodeMediaMessage(new_request)).settings == automatic &&
        std::get<MediaSettingsReply>(*DecodeMediaMessage(new_reply)).settings == automatic, "mode round trip");

    std::array<std::uint8_t, 20> feedback{5, 7, 0, 0, 1, 0, 0, 0,
        0x40, 0x42, 0x0f, 0, 20, 0, 8, 0, 0xff, 0xff, 3, 2};
    const auto decoded = DecodeMediaMessage(feedback);
    Check(decoded.has_value(), "valid browser feedback");
    const auto& sample = std::get<BrowserVideoFeedback>(*decoded);
    Check(sample.sequence == 1 && sample.receive_bps == 1'000'000 && sample.rtt_ms == 20 &&
        sample.jitter_ms == 8 && sample.loss_permille == BrowserVideoFeedback::unavailable &&
        sample.path_generation == 3 && sample.path == BrowserVideoPath::relay && EncodeMediaMessage(sample) ==
            std::vector<std::uint8_t>(feedback.begin(), feedback.end()), "feedback fields and round trip");
    feedback[17] = 5;
    Check(!DecodeMediaMessage(feedback) && !DecodeMediaMessage(std::span(feedback).first(19)),
        "reject bad loss or truncated feedback");

    const BrowserVideoTarget status{14'000'000};
    auto target = EncodeMediaMessage(status);
    const auto decoded_target = DecodeMediaMessage(target);
    Check(decoded_target && std::get<BrowserVideoTarget>(*decoded_target) == status &&
        target.size() == 16 && target[1] == 8 &&
        std::ranges::all_of(std::span(target).subspan(8), [](auto byte) { return byte == 0; }),
        "bitrate status round trip");
    target[2] = 1;
    Check(!DecodeMediaMessage(target) && !DecodeMediaMessage(std::span(target).first(7)) &&
        EncodeMediaMessage(BrowserVideoTarget{0}).empty() &&
        EncodeMediaMessage(BrowserVideoTarget{30'000'001}).empty(), "reject invalid video status");
}

struct Fixture {
    static constexpr auto missing = BrowserVideoFeedback::unavailable;

    BrowserVideoRate rate;
    std::uint64_t time{1};
    std::uint32_t sequence{};

    explicit Fixture(int cap = 30'000'000) { rate.Start(cap, time); }

    void Sample(std::uint16_t loss = 0, std::uint16_t rtt = missing, std::uint16_t jitter = 12,
                std::uint64_t elapsed = 300, std::uint8_t path = 0,
                BrowserVideoPath type = BrowserVideoPath::unknown) {
        time += elapsed;
        rate.Update({++sequence, 800'000, rtt, jitter, loss, path, type}, time, 0);
    }
};

void CheckTiers() {
    Fixture link;
    Check(link.rate.Target() == 30'000'000, "auto starts at the configured high tier");
    link.Sample(100);
    Check(link.rate.Target() == 30'000'000, "one severe loss sample does not drop the tier");
    link.Sample();
    link.Sample(100);
    link.Sample(100);
    Check(link.rate.Target() == 14'000'000, "two consecutive severe loss samples drop exactly one tier");
    for (int i = 0; i < 3; ++i) link.Sample(150);
    Check(link.rate.Target() == 14'000'000, "cooldown absorbs reports from before the cut");
    for (const int expected : {8'000'000, 4'000'000, 2'000'000}) {
        link.Sample(35, Fixture::missing, 12, 1'000);
        link.Sample(35);
        Check(link.rate.Target() > expected, "ordinary loss requires a sustained window");
        link.Sample(35);
        Check(link.rate.Target() == expected, "sustained loss steps down the exact ladder");
    }
    for (int i = 0; i < 8; ++i) link.Sample(200);
    Check(link.rate.Target() == 2'000'000, "the 2 Mbps floor holds under persistent loss");
    for (int i = 0; i < 8; ++i) link.Sample();
    Check(link.rate.Target() == 2'000'000, "a stable connection keeps the settled tier until restarted");

    Fixture capped(25'000'000);
    Check(capped.rate.Target() == 25'000'000, "automatic mode respects a lower negotiated ceiling");
    capped.Sample(100);
    capped.Sample(100);
    Check(capped.rate.Target() == 14'000'000, "a custom ceiling steps down to the next lower tier");
}

void CheckDelayAndPath() {
    Fixture link;
    link.Sample(0, 20);
    link.Sample(0, 90);
    for (int i = 0; i < 7; ++i) link.Sample();
    Check(link.rate.Target() == 30'000'000, "one RTT measurement cannot trigger a cut");
    link.Sample(0, 20);
    link.Sample(0, 90);
    Check(link.rate.Target() == 30'000'000, "a recovered RTT separates two spikes");
    link.Sample(0, 85, 12, 2'100);
    Check(link.rate.Target() == 14'000'000, "two fresh elevated RTT measurements drop one tier");

    link.Sample(0, 30, 70, 300, 1, BrowserVideoPath::relay);
    Check(link.rate.Target() == 14'000'000, "switching paths preserves the chosen tier");
    for (int i = 0; i < 8; ++i) link.Sample(0, 33, 70, 300, 1, BrowserVideoPath::relay);
    Check(link.rate.Target() == 14'000'000, "a different path establishes its own baseline");
    link.Sample(0, 33, 150, 300, 1, BrowserVideoPath::relay);
    link.Sample(0, 33, 150, 1'300, 1, BrowserVideoPath::relay);
    link.Sample(0, 33, 150, 300, 1, BrowserVideoPath::relay);
    Check(link.rate.Target() == 14'000'000, "a feedback gap breaks a streak of buffering samples");
    link.Sample(0, 33, 150, 300, 1, BrowserVideoPath::relay);
    Check(link.rate.Target() == 8'000'000, "sustained buffering cuts the tier even without packet loss");
}

void CheckTimeout() {
    Fixture link;
    link.Sample();
    link.time += 2'000;
    Check(link.rate.FeedbackTimedOut(link.time), "feedback timeout can be evaluated");
    link.rate.CheckFeedbackTimeout(link.time, 0);
    Check(link.rate.Target() == 30'000'000, "an idle desktop tolerates missing feedback");
    link.time += 1'000;
    link.rate.CheckFeedbackTimeout(link.time, 100'000);
    Check(link.rate.Target() == 14'000'000, "active sending without feedback backs off one tier");
    link.rate.CheckFeedbackTimeout(link.time + 200, 300'000);
    Check(link.rate.Target() == 14'000'000, "timeout backoff honors the same cooldown");
    link.time += 1'000;
    link.rate.CheckFeedbackTimeout(link.time, 400'000);
    Check(link.rate.Target() == 8'000'000, "continued feedback loss steps down the next tier");
}

void CheckNativeNegotiation() {
    NativeVideoRate rate;
    MediaSettings automatic{30'000'000, 60, VideoColor::standard, true};
    rate.Configure(automatic, 1);
    Check(rate.Request(automatic).bitrate == 30'000'000 && !rate.Request(automatic).automatic,
        "native peers negotiate the initial 30 Mbps ceiling using a fixed media request");
    for (std::uint64_t now : {1'000, 2'000, 3'000}) {
        rate.FramePresented(12, now);
        rate.Update(now, BrowserVideoPath::direct, 25, 0.035);
    }
    Check(rate.Request(automatic).bitrate == 14'000'000, "native one-second reports trigger the shared loss ladder");
    automatic.fps = 30;
    rate.Configure(automatic, 3'100);
    rate.ResetLink(3'200);
    rate.FramePresented(20, 4'200);
    rate.Update(4'200, BrowserVideoPath::relay, 90, 0);
    Check(rate.Request(automatic).bitrate == 14'000'000 && rate.Request(automatic).fps == 30,
        "path and frame rate changes preserve the settled native tier");
    const MediaSettings fixed{8'000'000, 30, VideoColor::standard};
    rate.Configure(fixed, 4'500);
    rate.FramePresented(250, 5'500);
    rate.Update(5'500, BrowserVideoPath::relay, 120, 0.12);
    Check(rate.Request(fixed) == fixed, "manual media keeps its chosen ceiling");
    rate.Configure(automatic, 6'000);
    Check(rate.Request(automatic).bitrate == 30'000'000, "returning to auto restarts its ladder");
}
}

int main() {
    CheckWire();
    CheckTiers();
    CheckDelayAndPath();
    CheckTimeout();
    CheckNativeNegotiation();
}
