#include "fec_adaptation_controller.h"

#include <cstdio>
#include <stdexcept>

namespace {

struct Link {
    minirtc::DesktopLossBudget budget;
    minirtc::FecNetworkSnapshot network;

    void Sample(std::size_t lost, int rtt_ms = 100, std::size_t packets = 100,
                int feedback_age_ms = 0, int queue_ms = 0) {
        network.now_ms += 1000;
        network.rtt_ms = rtt_ms;
        network.queue_ms = queue_ms;
        network.feedback.last_feedback_ms = network.now_ms - feedback_age_ms;
        ++network.feedback.feedback_generation;
        network.feedback.samples = packets;
        network.feedback.lost = lost;
        budget.Update(network);
    }

    void Repeat(int seconds, std::size_t lost) {
        for (int i = 0; i < seconds; ++i) Sample(lost);
    }

    void Expect(std::size_t tier, int fps, int bitrate, const char* error) const {
        if (budget.tier() != tier || budget.LimitFrameRate(60) != fps ||
            budget.LimitBitrate(8'000'000) != bitrate) {
            throw std::runtime_error(error);
        }
    }
};

void TestLossTiers() {
    Link link;
    link.Repeat(2, 3);
    link.Sample(0);
    link.Expect(0, 60, 8'000'000, "brief loss changed the tier");
    link.Repeat(3, 3);
    link.Expect(1, 30, 6'000'000, "sustained 3% loss did not reduce the tier");
    link.Repeat(5, 6);
    link.Expect(1, 30, 6'000'000, "loss below the next threshold changed the tier");
    link.Repeat(3, 7);
    link.Expect(2, 20, 4'000'000, "sustained 7% loss did not reduce the tier");
    link.Repeat(3, 12);
    link.Expect(3, 12, 2'400'000, "sustained 12% loss did not reduce the tier");
    for (int i = 0; i < 6; ++i) {
        link.Sample(0, 100, 10);
        link.Sample(0, 100, 100, 1200);
    }
    link.Expect(3, 12, 2'400'000, "incomplete feedback was treated as recovery");
    link.Repeat(12, 0);
    link.Expect(3, 12, 2'400'000, "recovery hold was shortened");
    link.Sample(0);
    link.Expect(2, 20, 4'000'000, "clean delivery did not recover by one tier");
}

void TestRecoveryAfterJitterAndRollback() {
    Link link;
    link.Repeat(3, 3);
    for (int i = 0; i < 16; ++i) link.Sample(0, i % 2 == 0 ? 80 : 140);
    for (int i = 0; i < 16; ++i) link.Sample(0, 100, 100, 0, 40);
    link.Expect(1, 30, 6'000'000, "a jittery link was promoted");
    link.Repeat(16, 2);
    link.Expect(1, 30, 6'000'000, "near-threshold loss caused a promotion");
    if (link.budget.LimitBitrate(300'000) != 225'000 ||
        link.budget.LimitFrameRate(24) != 24) {
        throw std::runtime_error("tier did not respect transport or configured frame rate");
    }
    link.Repeat(13, 0);
    link.Expect(0, 60, 8'000'000, "stable link did not recover");
    link.Repeat(3, 4);
    link.Expect(1, 30, 6'000'000, "a failed upgrade was not rolled back");
    link.Repeat(29, 0);
    link.Expect(1, 30, 6'000'000, "a failed upgrade was retried too early");
    link.Sample(0);
    link.Expect(0, 60, 8'000'000, "a stable link did not retry after cooldown");
}

void TestSparseDesktopPayloadBudget() {
    minirtc::FecProtectionConfig protection;
    protection.source_ratio = 0.10;
    constexpr int64_t wire_budget = 11'000'000;
    constexpr double sparse_payload_fraction = 0.25;
    const auto measured = minirtc::AllocateFecBudget(protection, wire_budget, sparse_payload_fraction);
    const auto after_idle = minirtc::AllocateFecBudget(protection, wire_budget, sparse_payload_fraction, 400);
    if (after_idle.media_bitrate_bps < 9'390'000 || after_idle.media_bitrate_bps > 9'400'000 ||
        after_idle.fec_bitrate_bps != measured.fec_bitrate_bps ||
        after_idle.media_bitrate_bps + after_idle.fec_bitrate_bps > wire_budget) {
        throw std::runtime_error("Tiny desktop packets consumed the motion bitrate or changed the FEC reserve");
    }
    const auto busy = minirtc::AllocateFecBudget(protection, wire_budget, sparse_payload_fraction, wire_budget);
    if (busy.media_bitrate_bps != measured.media_bitrate_bps) {
        throw std::runtime_error("A busy link did not retain its measured header cost");
    }
    const auto stopped = minirtc::AllocateFecBudget(protection, 0, sparse_payload_fraction, 400);
    if (stopped.media_bitrate_bps != 0 || stopped.fec_bitrate_bps != 0) {
        throw std::runtime_error("A stopped link received a media budget");
    }
}

}  // namespace

int main() {
    try {
        TestLossTiers();
        TestRecoveryAfterJitterAndRollback();
        TestSparseDesktopPayloadBudget();
        std::puts("desktop loss tiers and media budget passed");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "desktop_loss_budget_test failed: %s\n", e.what());
        return 1;
    }
}
