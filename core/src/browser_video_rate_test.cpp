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
        0x40, 0x42, 0x0f, 0, 20, 0, 8, 0, 0xff, 0xff, 3, 0};
    const auto decoded = DecodeMediaMessage(feedback);
    Check(decoded.has_value(), "valid browser feedback");
    const auto& sample = std::get<BrowserVideoFeedback>(*decoded);
    Check(sample.sequence == 1 && sample.receive_bps == 1'000'000 && sample.rtt_ms == 20 &&
        sample.jitter_ms == 8 && sample.loss_permille == BrowserVideoFeedback::unavailable &&
        sample.path_generation == 3 && EncodeMediaMessage(sample) ==
            std::vector<std::uint8_t>(feedback.begin(), feedback.end()), "feedback fields and round trip");
    feedback[17] = 5;
    Check(!DecodeMediaMessage(feedback) && !DecodeMediaMessage(std::span(feedback).first(19)),
        "reject bad loss or truncated feedback");

    std::vector<std::uint8_t> target{5, 8, 0, 0, 0xc0, 0x27, 0x09, 0};
    const auto decoded_target = DecodeMediaMessage(target);
    Check(decoded_target && std::get<BrowserVideoTarget>(*decoded_target).bitrate == 600'000 &&
        EncodeMediaMessage(BrowserVideoTarget{600'000}) == target, "live target round trip below the manual minimum");
    target[2] = 1;
    Check(!DecodeMediaMessage(target) && !DecodeMediaMessage(std::span(target).first(7)) &&
        EncodeMediaMessage(BrowserVideoTarget{0}).empty() &&
        EncodeMediaMessage(BrowserVideoTarget{30'000'001}).empty(), "reject invalid live targets");
}

void CheckRecovery() {
    BrowserVideoRate rate;
    rate.Start(16'000'000, true, 0);
    std::uint32_t sequence = 0;
    std::uint64_t time = 0;
    const auto sample = [&](int received, std::uint16_t rtt, std::uint16_t buffered,
                            std::uint16_t loss) {
        time += 300;
        rate.Update({++sequence, static_cast<std::uint32_t>(received), rtt, buffered, loss}, time);
    };
    // A receiver retaining a steady jitter buffer does not block recovery.
    sample(1'200'000, 45, 10, 0);
    sample(1'200'000, 45, 100, 0);
    sample(1'200'000, 45, 100, 0);
    sample(1'200'000, 45, 100, 0);
    Check(rate.Target() == 1'500'000, "stable buffered latency allows growth");

    for (int i = 0; i < 30 && rate.Target() < rate.Cap(); ++i) {
        sample(rate.Target(), 45, 100, 0);
    }
    Check(rate.Target() == 16'000'000, "healthy path establishes a verified upper rate");
    sample(rate.Target(), 45, 100, 0);
    sample(rate.Target(), 45, 100, 0);
    sample(4'000'000, 110, 155, 180);
    Check(rate.Target() == 3'600'000, "drops toward delivered throughput");
    sample(600'000, 110, 155, 180);
    Check(rate.Target() == 3'600'000, "queued feedback does not immediately cut rate again");

    for (int i = 0; i < 4; ++i) {
        sample(rate.Target(), 45, BrowserVideoFeedback::unavailable, 0);
    }
    Check(rate.Target() == 3'600'000, "does not increase while receiver playout is stalled");
    sample(rate.Target(), 45, 100, 0);
    Check(rate.Target() == 3'600'000, "first clean sample confirms recovery, without raising");
    sample(rate.Target(), 45, 100, 0);
    Check(rate.Target() == 7'200'000, "finite recovery trial follows recent verified throughput");
    sample(4'000'000, 45, 100, 0);
    Check(rate.Target() == 7'200'000, "does not increase without enough delivered traffic");
    sample(4'600'000, 45, 100, 0);
    Check(rate.Target() == 9'800'000, "increased delivery allows a bounded trial below full encoder demand");
    sample(4'600'000, 45, 100, 0);
    Check(rate.Target() == 9'800'000, "does not re-probe using the same delivered throughput");
    sample(8'800'000, 45, 100, 0);
    Check(rate.Target() == 16'000'000, "recovery stops at the verified ceiling and configured cap");

    sample(4'000'000, 110, 155, 180);
    sample(5'600'000, 45, 100, 0);
    sample(5'600'000, 45, 100, 0);
    Check(rate.Target() == 7'200'000, "new recovery trial");
    sample(5'600'000, 45, 100, 0);
    Check(rate.Target() == 7'200'000, "awaits a second partially utilized sample");
    sample(5'600'000, 45, 100, 0);
    Check(rate.Target() == 11'800'000, "two clean delivery samples confirm the trial without full utilization");
}
}

int main() {
    CheckWire();
    BrowserVideoRate rate;
    rate.Start(30'000'000, false, 0);
    rate.Update({1, 80'000, 20, 12, 0}, 300);
    rate.Update({2, 80'000, 20, 12, 0}, 600);
    Check(rate.Target() == 2'000'000, "idle traffic does not raise or lower the target");
    rate.Update({3, 1'900'000, 21, 12, 0}, 900);
    rate.Update({4, 1'900'000, 21, 12, 0}, 1200);
    Check(rate.Target() == 2'500'000, "healthy demand raises target");
    rate.Update({5, 1'100'000, 80, 52, 20}, 1500);
    Check(rate.Target() == 990'000, "delay and loss reduce target immediately");
    rate.Update({5, 1'100'000, 80, 52, 20}, 1800);
    Check(rate.Target() == 990'000, "duplicate telemetry does not reduce target again");
    rate.Update({6, 1'100'000, 22, 12, 0}, 1800);
    rate.Update({7, 1'100'000, 22, 12, 0}, 2100);
    Check(rate.Target() == 1'980'000, "recovery toward a recently verified rate");
    rate.Update({8, 1'200'000, 70, 12, 0, 1}, 2400);
    Check(rate.Target() == 1'200'000, "path change resets baseline and rate");
    rate.Start(2'100'000, false, 2700);
    rate.Update({9, 2'000'000, 20, 12, 0}, 3000);
    rate.Update({10, 2'000'000, 20, 12, 0}, 3300);
    Check(rate.Target() == 2'100'000, "respects configured cap");
    rate.Tick(5300);
    Check(rate.Target() == 2'000'000, "stale feedback returns to conservative rate");
    CheckRecovery();
}
