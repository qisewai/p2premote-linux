#include "fec_adaptation_controller.h"

#include <cstdio>
#include <stdexcept>

int main() {
    try {
        minirtc::DesktopLossBudget budget;
        minirtc::FecNetworkSnapshot network;
        auto sample = [&](size_t lost, int64_t sent, int64_t available = 16000000,
                          bool delay_congested = false, int64_t queue_ms = 0) {
            network.now_ms += 1000;
            network.queue_ms = queue_ms;
            network.delay_congested = delay_congested;
            network.feedback.last_feedback_ms = network.now_ms;
            ++network.feedback.feedback_generation;
            network.feedback.samples = 1000;
            network.feedback.lost = lost;
            network.feedback.sent_bps[static_cast<size_t>(minirtc::FecPacketKind::kMedia)] = sent;
            return budget.Update(available, network);
        };
        auto pair = [&](size_t lost, int64_t sent, int64_t available = 16000000,
                        bool delay_congested = false, int64_t queue_ms = 0) {
            sample(lost, sent, available, delay_congested, queue_ms);
            return sample(lost, sent, available, delay_congested, queue_ms);
        };

        // 1. Rate-dependent congestion loss continues cutting.
        const auto first = pair(40, 15000000);
        if (first >= 15000000) throw std::runtime_error("high loss did not reduce budget");
        const auto second = pair(24, first);
        if (second >= first) throw std::runtime_error("effective reduction did not continue");
        for (int i = 0; i < 20; ++i) {
            if (sample(10, second) != second) throw std::runtime_error("unstable loss deadband");
        }

        // 2. Random WAN loss (noisy 3% -> 6% -> 4%) without congestion does not ratchet down.
        budget = {};
        const auto random = pair(30, 14000000);
        for (int i = 0; i < 10; ++i) {
            const size_t noisy = (i % 3 == 1) ? 60 : (i % 3 == 2 ? 40 : 30);
            if (sample(noisy, random) < random) {
                throw std::runtime_error("ratcheted down on non-congested random loss");
            }
        }

        // 3. Transient low available bandwidth followed by recovery must unlatch even with 3% random loss.
        budget = {};
        const auto dip_cut = pair(30, 600000, 600000);
        if (dip_cut >= 600000) throw std::runtime_error("dip did not cut");
        pair(30, dip_cut, 600000);  // Proves random loss (loss stays 3% despite lower send rate).
        int64_t unlatched = dip_cut;
        for (int i = 0; i < 16; ++i) {
            unlatched = sample(30, unlatched, 8000000);
        }
        if (unlatched <= 2000000) {
            throw std::runtime_error("failed to unlatch after transient dip under random loss");
        }

        // 4. Clean delivery recovers up to available.
        budget = {};
        const auto cut = pair(30, 14000000);
        network.now_ms += 5000;
        if (budget.Update(16000000, network) != cut) throw std::runtime_error("stale feedback");
        for (int i = 0; i < 10; ++i) sample(0, cut);
        if (sample(0, cut) <= cut) throw std::runtime_error("no recovery on clean delivery");
        if (budget.Update(2000000, network) > 2000000) throw std::runtime_error("exceeded transport budget");
        std::puts("desktop loss budget passed");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "desktop_loss_budget_test failed: %s\n", e.what());
        return 1;
    }
}
