#pragma once

#include <p2premote/media_settings.h>

#include <algorithm>

namespace p2premote {

class BrowserVideoRate {
public:
    static constexpr int StartingRate(bool relay) { return relay ? 1'200'000 : 2'000'000; }

    void Start(int cap, bool relay, std::uint64_t now) {
        *this = {};
        cap_ = cap;
        start_ = std::min(cap, StartingRate(relay));
        target_ = start_;
        last_sample_ = now;
    }

    bool Active() const { return cap_ > 0; }
    int Cap() const { return cap_; }
    int Target() const { return target_; }

    void Update(const BrowserVideoFeedback& sample, std::uint64_t now) {
        if (!Active() || sample.sequence <= sequence_) return;
        if (sequence_ && sample.path_generation != path_generation_) {
            const auto cap = Cap();
            Start(cap, true, now);
        }
        if (now - last_sample_ >= 1'200) good_ = bad_ = 0;
        sequence_ = sample.sequence;
        path_generation_ = sample.path_generation;
        last_sample_ = now;

        constexpr auto missing = BrowserVideoFeedback::unavailable;
        if (sample.jitter_ms != missing) last_playout_ = now;
        rtt_base_ = std::min(rtt_base_, sample.rtt_ms);
        jitter_base_ = std::min(jitter_base_, sample.jitter_ms);
        const bool buffered = sample.jitter_ms != missing && sample.jitter_ms > jitter_base_ + 35;
        const bool rising_buffer = buffered && previous_jitter_ != missing && sample.jitter_ms > previous_jitter_ + 15;
        const bool delayed = sample.rtt_ms != missing && sample.rtt_ms > rtt_base_ + 35;
        const bool rising_delay = delayed && previous_rtt_ != missing && sample.rtt_ms > previous_rtt_ + 15;
        previous_rtt_ = sample.rtt_ms;
        previous_jitter_ = sample.jitter_ms;
        const bool loss = sample.loss_permille != missing && sample.loss_permille >= 20;
        const bool severe_loss = sample.loss_permille != missing && sample.loss_permille >= 60;
        const bool growing_queue = rising_delay || rising_buffer;
        const int received = static_cast<int>(sample.receive_bps);
        const int previous_received = previous_receive_bps_;
        previous_receive_bps_ = received;
        bad_ = (buffered && loss) || (growing_queue && delayed) || severe_loss ? std::min(2u, bad_ + 1) : 0;
        if (((delayed && loss) || bad_ >= 2) && now >= next_change_) {
            const int reduced = target_ * 3 / 4;
            const int useful_sample = severe_loss ? target_ / 8 : target_ / 4;
            // Use the delivered rate when the sample saw substantial traffic. Give
            // the changed encoder target time to reach the receiver before cutting again.
            target_ = std::max(std::min(cap_, 600'000),
                received >= useful_sample ? std::min(reduced, received * 9 / 10) : reduced);
            trial_receive_bps_ = received;
            good_ = bad_ = 0;
            next_change_ = now + 550;
            next_increase_ = now + 600;
            return;
        }

        // Once the receiver has reported playout, two windows without a
        // frame indicate that increasing traffic could delay video recovery.
        const bool playout_stalled = last_playout_ && now - last_playout_ >= 550;
        if (growing_queue || loss || playout_stalled ||
            (sample.rtt_ms == missing && sample.loss_permille == missing)) {
            good_ = 0;
            return;
        }
        good_ = std::min(2u, good_ + 1);
        if (good_ < 2 || now < next_increase_) return;
        if (now - verified_at_ > 15'000) verified_ = 0;
        if (received >= target_ * 75 / 100 && target_ >= verified_) {
            verified_ = target_;
            verified_at_ = now;
        }
        if (target_ == cap_) return;
        // A recent measurement on this path bounds faster recovery. Receiving
        // substantially more than before the last trial also confirms progress
        // when the encoder does not use its whole budget.
        const bool recovering = target_ < verified_;
        const bool throughput_grew = received >= target_ * 3 / 5 &&
            received >= trial_receive_bps_ + std::max(300'000, trial_receive_bps_ / 8);
        const bool sustained_delivery = std::min(received, previous_received) >= target_ * 75 / 100;
        const int demand = target_ * (recovering ? 85 : 70) / 100;
        if (received < demand && !(recovering && (throughput_grew || sustained_delivery))) return;
        const int trial = recovering
            ? std::min({verified_, std::max(target_ * 2, target_ + 900'000), received * 2 + 600'000})
            : target_ * 5 / 4;
        target_ = std::min(cap_, trial);
        trial_receive_bps_ = received;
        previous_receive_bps_ = 0;
        next_increase_ = now + (recovering ? 300 : 600);
        good_ = recovering ? 1 : 0;
    }

    void Tick(std::uint64_t now) {
        if (!Active() || now - last_sample_ < 2'000) return;
        target_ = std::min(target_, start_);
        good_ = bad_ = 0;
        verified_ = 0;
        trial_receive_bps_ = 0;
        previous_receive_bps_ = 0;
        last_playout_ = 0;
        rtt_base_ = jitter_base_ = BrowserVideoFeedback::unavailable;
        previous_rtt_ = previous_jitter_ = BrowserVideoFeedback::unavailable;
    }

private:
    int cap_{}, start_{}, target_{}, verified_{}, trial_receive_bps_{}, previous_receive_bps_{};
    std::uint32_t sequence_{};
    std::uint8_t path_generation_{};
    std::uint64_t last_sample_{}, last_playout_{}, next_change_{}, next_increase_{}, verified_at_{};
    std::uint16_t rtt_base_{BrowserVideoFeedback::unavailable}, jitter_base_{BrowserVideoFeedback::unavailable};
    std::uint16_t previous_rtt_{BrowserVideoFeedback::unavailable}, previous_jitter_{BrowserVideoFeedback::unavailable};
    unsigned good_{}, bad_{};
};

} // namespace p2premote
