#pragma once

#include <p2premote/media_settings.h>

#include <algorithm>
#include <array>

namespace p2premote {

class BrowserVideoRate {
public:
    // Used before web media settings are negotiated.
    static constexpr int BootstrapRate(bool relay) { return relay ? 1'200'000 : 2'000'000; }

    void Start(int cap, std::uint64_t now) {
        *this = {};
        cap_ = target_ = cap;
        last_feedback_ = now;
    }

    bool Active() const { return cap_ > 0; }
    int Cap() const { return cap_; }
    int Target() const { return target_; }
    bool FeedbackTimedOut(std::uint64_t now) const {
        return target_ > tiers_.back() && now - last_feedback_ >= 2'000 && now >= next_cut_;
    }

    void ResetLink(std::uint64_t now) {
        path_ = BrowserVideoPath::unknown;
        rtt_base_ = jitter_base_ = BrowserVideoFeedback::unavailable;
        last_high_rtt_.reset();
        sent_bytes_.reset();
        last_feedback_ = now;
        next_cut_ = std::max(next_cut_, now + 1'000);
        ClearPressure();
    }

    void Update(const BrowserVideoFeedback& sample, std::uint64_t now, std::optional<std::uint64_t> sent_bytes) {
        if (!Active() || sample.sequence <= sequence_) return;
        const bool known_path = sample.path != BrowserVideoPath::unknown;
        if ((sequence_ && sample.path_generation != path_generation_) ||
            (known_path && path_ != BrowserVideoPath::unknown && path_ != sample.path)) {
            ResetLink(now);
        }
        if (known_path) path_ = sample.path;
        if (now - last_feedback_ > 750) ClearPressure();
        sequence_ = sample.sequence;
        path_generation_ = sample.path_generation;
        last_feedback_ = now;
        sent_bytes_ = sent_bytes;

        constexpr auto missing = BrowserVideoFeedback::unavailable;
        rtt_base_ = std::min(rtt_base_, sample.rtt_ms);
        jitter_base_ = std::min(jitter_base_, sample.jitter_ms);
        if (now < next_cut_ || target_ == tiers_.back()) return;

        // Each reported RTT is a fresh ICE measurement, which is less frequent
        // than the video feedback. Require two distinct elevated RTT samples.
        if (sample.rtt_ms != missing) {
            if (sample.rtt_ms <= rtt_base_ + 35) {
                last_high_rtt_.reset();
            } else {
                if (last_high_rtt_ && now - *last_high_rtt_ <= 10'000) {
                    Downgrade(now);
                    return;
                }
                last_high_rtt_ = now;
            }
        }

        const bool buffered = sample.jitter_ms != missing &&
            (sample.jitter_ms > jitter_base_ + 45 || sample.jitter_ms >= 180);
        const bool loss = sample.loss_permille != missing && sample.loss_permille >= 20;
        const bool severe_loss = sample.loss_permille != missing && sample.loss_permille >= 60;
        if (!buffered && !loss) {
            ClearPressure();
            return;
        }
        if (!bad_samples_) pressure_since_ = now;
        ++bad_samples_;
        severe_samples_ = severe_loss ? severe_samples_ + 1 : 0;
        if ((bad_samples_ >= 3 && now - pressure_since_ >= 500) ||
            (severe_samples_ >= 2 && now - pressure_since_ >= 200)) Downgrade(now);
    }

    void CheckFeedbackTimeout(std::uint64_t now, std::optional<std::uint64_t> sent_bytes) {
        if (!FeedbackTimedOut(now)) return;
        // Keep a static desktop on its current tier. If video is still being
        // sent and feedback is lost, back off one tier per cooldown.
        if (sent_bytes && sent_bytes_ && *sent_bytes >= *sent_bytes_ &&
            *sent_bytes - *sent_bytes_ >= 64'000) {
            Downgrade(now);
        } else {
            next_cut_ = now + 1'000;
        }
        sent_bytes_ = sent_bytes;
    }

private:
    void ClearPressure() {
        bad_samples_ = severe_samples_ = 0;
    }

    void Downgrade(std::uint64_t now) {
        const auto next = std::ranges::find_if(tiers_, [&](int tier) { return tier < target_; });
        if (next == tiers_.end()) return;
        target_ = *next;
        next_cut_ = now + 1'000;
        last_high_rtt_.reset();
        ClearPressure();
    }

    static constexpr std::array tiers_{30'000'000, 14'000'000, 8'000'000, 4'000'000, 2'000'000};
    std::optional<std::uint64_t> sent_bytes_, last_high_rtt_;
    int cap_{}, target_{};
    std::uint32_t sequence_{};
    std::uint8_t path_generation_{};
    BrowserVideoPath path_{BrowserVideoPath::unknown};
    std::uint64_t last_feedback_{}, next_cut_{}, pressure_since_{};
    std::uint16_t rtt_base_{BrowserVideoFeedback::unavailable}, jitter_base_{BrowserVideoFeedback::unavailable};
    unsigned bad_samples_{}, severe_samples_{};
};

} // namespace p2premote
