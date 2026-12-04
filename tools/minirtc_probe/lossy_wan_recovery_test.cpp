#include "api/ntp/ntp_time_util.h"
#include "congestion_control.h"
#include "desktop_refresh.h"
#include "fec_adaptation_controller.h"
#include "pacing_controller.h"
#include "rtp_fec.h"
#include "send_side_bandwidth_estimation.h"
#include "transport_feedback_adapter.h"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <vector>

using namespace minirtc;

namespace {

void TestDesktopStartupBudget() {
    using webrtc::TimeDelta;
    using webrtc::Timestamp;

    const auto now = Timestamp::Millis(10'000);
    CongestionControl desktop(8'000'000);
    desktop.SetRelayPath(true, now);
    desktop.OnNetworkAvailability({now, true});
    const auto initial = desktop.OnProcessInterval({now});
    if (!initial.target_rate || initial.target_rate->target_rate.bps() != 8'000'000 ||
        !initial.pacer_config || initial.pacer_config->data_rate().bps() != 8'000'000) {
        throw std::runtime_error("desktop TURN did not start at the preset with bounded pacing");
    }
    const auto negotiated = desktop.SetVideoBudget(16'000'000, now + TimeDelta::Millis(150));
    if (!negotiated.target_rate || negotiated.target_rate->target_rate.bps() != 16'000'000) {
        throw std::runtime_error("initial viewer settings did not replace the default video budget");
    }
    if (desktop.SetVideoBudget(2'000'000, now + TimeDelta::Millis(300)).target_rate) {
        throw std::runtime_error("subsequent settings reset the transport estimate");
    }

    CongestionControl clean_direct(24'000'000);
    clean_direct.SetRelayPath(false, now);
    clean_direct.OnNetworkAvailability({now, true});
    const auto high_initial = clean_direct.OnProcessInterval({now});
    if (!high_initial.target_rate || high_initial.target_rate->target_rate.bps() != 24'000'000) {
        throw std::runtime_error("24 Mbps desktop budget was clamped by old network ceiling");
    }
    if (clean_direct.DesktopMediaBudget(24'000'000, 5, now) != 21'600'000) {
        throw std::runtime_error("clean direct link did not unlock 90% desktop media budget");
    }
    if (clean_direct.DesktopMediaBudget(24'000'000, 20, now) != 21'120'000) {
        throw std::runtime_error("queued link did not retain 88% desktop media ceiling");
    }
    clean_direct.SetRelayPath(true, now + TimeDelta::Millis(10));
    if (clean_direct.DesktopMediaBudget(24'000'000, 5, now + TimeDelta::Millis(10)) != 21'120'000) {
        throw std::runtime_error("relay link did not retain 88% desktop media ceiling");
    }

    CongestionControl standard;
    standard.SetRelayPath(true, now);
    const auto relay = standard.OnProcessInterval({now});
    if (!relay.target_rate || relay.target_rate->target_rate.bps() != 650'000) {
        throw std::runtime_error("default TURN startup changed for other media");
    }
}

void TestFeedbackClockDrift() {
    using namespace webrtc;

    const auto check_timing = [](int clock_drift_ppm, int queue_growth_ms) {
        TransportFeedbackAdapter adapter;
        const auto start = Timestamp::Millis(10'000);
        const auto report_delay = TimeDelta::Millis(10);
        const auto arrival_offset = TimeDelta::Millis(2);
        constexpr uint32_t ssrc = 42;
        for (uint16_t seq = 0; seq < 80; ++seq) {
            const auto send_time = start + TimeDelta::Millis(seq * 25);
            const auto queue = TimeDelta::Millis(seq * queue_growth_ms);
            const auto received_feedback = send_time + queue + report_delay;
            const auto elapsed = (received_feedback - start).us();
            const auto drift_us = elapsed * clock_drift_ppm / 1'000'000;
            const auto remote_report = TimeDelta::Micros(20'000'000 + elapsed + drift_us);
            RtpPacketToSend packet;
            packet.SetSsrc(ssrc);
            packet.SetSequenceNumber(seq);
            packet.set_transport_sequence_number(seq);
            adapter.AddPacket(packet, {}, 0, send_time);
            adapter.ProcessSentPacket(rtc::SentPacket(seq, send_time.ms()));
            const rtcp::CongestionControlFeedback feedback({{ssrc, seq, arrival_offset}},
                                                          SaturatedToCompactNtp(remote_report));
            const auto result = adapter.ProcessCongestionControlFeedback(feedback, received_feedback);
            const auto expected_arrival = received_feedback - arrival_offset;
            if (!result || result->packet_feedbacks.size() != 1 ||
                (result->packet_feedbacks.front().receive_time - expected_arrival).Abs() > TimeDelta::Millis(1)) {
                throw std::runtime_error("feedback clock drift changed the measured network delay");
            }
        }
    };

    check_timing(64'000, 0);
    check_timing(0, 3);
}

void TestMeasuredDesktopRecoveryBudget() {
    using namespace webrtc;
    static_assert(!DesktopCaptureIsQuiet(0, 40'000));
    static_assert(!DesktopCaptureIsQuiet(1'000, 40'999));
    static_assert(DesktopCaptureIsQuiet(1'000, 41'000));

    const auto now = Timestamp::Millis(1'000);
    const auto window = TimeDelta::Millis(40);
    const PacingController::MediaPacingState direct{
        DataRate::BitsPerSec(20'000'000), DataSize::Bytes(63'000), DataSize::Bytes(30'000), now};
    if (direct.BytesAvailable(now, window, DataSize::Zero()).bytes() != 133'000 ||
        direct.BytesAvailable(now + TimeDelta::Millis(20), window, DataSize::Bytes(24'000)).bytes() != 139'000 ||
        direct.BytesAvailable(now, window, DataSize::Bytes(150'000)) != DataSize::Zero() ||
        direct.BytesAvailable(now, TimeDelta::Zero(), DataSize::Zero()) != DataSize::Zero()) {
        throw std::runtime_error("desktop reference did not account for pacer debt, backlog, and the send window");
    }
    const PacingController::MediaPacingState relay{
        DataRate::BitsPerSec(8'000'000), DataSize::Zero(), DataSize::Zero(), now};
    if (relay.BytesAvailable(now, window, DataSize::Zero()).bytes() != 40'000 ||
        relay.BytesAvailable(now, TimeDelta::Millis(120), DataSize::Zero()).bytes() != 120'000) {
        throw std::runtime_error("relayed desktop reference borrowed direct-path burst credit");
    }
}

void TestDesktopRecoveryUnderLoss() {
    constexpr DesktopRefreshSubmission broad_retry{3, true, 250};
    constexpr DesktopRefreshSubmission small_retry{3, false, 250, true};
    static_assert(CanRecoverDesktopRefreshUnderLoss(broad_retry, 1, 0, 2'400'000, 0.63f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss(broad_retry, 1, 8, 2'400'000, 0.63f));
    static_assert(CanRecoverDesktopRefreshUnderLoss(broad_retry, 1, 0, 800'000, 0.76f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss(broad_retry, 1, 0, 700'000, 0.76f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss(broad_retry, 1, 0, 2'400'000, 0.58f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss(broad_retry, 1, 0, 2'400'000, -1.0f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss(broad_retry, 2, 0, 6'000'000, 0.80f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss(small_retry, 1, 0, 6'000'000, 0.80f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss({2, true, 130}, 1, 0, 6'000'000, 0.80f));
    static_assert(!CanRecoverDesktopRefreshUnderLoss({4, true, 190}, 1, 0, 6'000'000, 0.80f));
    static_assert(!DesktopRefreshRequiresKeyframe(broad_retry, 1));
    static_assert(DesktopRefreshRequiresKeyframe(broad_retry, 0));
    static_assert(DesktopRefreshRequiresKeyframe(broad_retry, 2));
    static_assert(DesktopRefreshRequiresKeyframe({4, true, 190}, 1));
    static_assert(SettledReferenceBudget(broad_retry, 0, 0, 3'000'000, 0.72f) == 157'500);
    static_assert(SettledReferenceBudget({2, true, 130}, 1, 0, 6'000'000, 0.75f) == 150'000);
    static_assert(!SettledReferenceBudget({2, true, 130}, 1, 0, 3'000'000, 0.75f));
    static_assert(SettledReferenceBudget({4, true, 190}, 1, 0, 3'000'000, 0.72f) == 217'500);
    static_assert(SettledReferenceBudget(broad_retry, 0, 0, 24'000'000, 0.72f) == 384'000);
    static_assert(!SettledReferenceBudget(broad_retry, 2, 0, 8'000'000, 0.85f));
    static_assert(!SettledReferenceBudget(broad_retry, 1, 1, 8'000'000, 0.85f));
    static_assert(!SettledReferenceBudget(broad_retry, 0, 0, 900'000, 0.85f));
    static_assert(!SettledReferenceBudget(broad_retry, 0, 0, 8'000'000, 0.45f));
    static_assert(!SettledReferenceBudget(small_retry, 1, 0, 3'000'000, 0.72f));
    static_assert(SettledReferenceBudget(small_retry, 1, 0, 3'000'000, 0.82f) == 157'500);
    static_assert(!SettledReferenceQualityImproved(2, 0.88f, 0.65f));
    static_assert(SettledReferenceQualityImproved(2, 0.73f, 0.53f));
    static_assert(!SettledReferenceQualityImproved(3, 0.62f, 0.58f));
    static_assert(!SettledReferenceQualityImproved(4, 0.85f, -1.0f));
    static_assert(DesktopKeyframeLostDetail(0.51f, 0.71f));
    static_assert(!DesktopKeyframeLostDetail(0.51f, 0.55f));
    static_assert(!DesktopKeyframeLostDetail(-1.0f, 0.71f));
    static_assert(SettledReferenceBudget({6, true, 250}, 1, 0, 3'000'000, 0.72f) == 217'500);
    static_assert(!SettledReferenceBudget({5, false, 250, true}, 0, 0, 6'000'000, 0.88f));
    static_assert(DesktopRepeatIdrBudget(0, 0, 8'000'000, 30.0f / 51.0f, 0) == 200'000);
    static_assert(DesktopRepeatIdrBudget(0, 0, 12'000'000, 0.62f, 250'000) == 300'000);
    static_assert(DesktopRepeatIdrBudget(0, 0, 16'000'000, 0.70f, 0) == 384'000);
    static_assert(!DesktopRepeatIdrBudget(0, 0, 12'000'000, 0.80f, 250'001));
    static_assert(!DesktopRepeatIdrBudget(0, 0, 7'999'999, 0.80f, 0));
    static_assert(!DesktopRepeatIdrBudget(1, 0, 20'000'000, 0.80f, 0));
    static_assert(!DesktopRepeatIdrBudget(0, 500, 20'000'000, 0.80f, 0));
    static_assert(!DesktopRepeatIdrBudget(0, 0, 20'000'000, 29.0f / 51.0f, 0));
    static_assert(!DesktopRepeatIdrBudget(0, 0, 20'000'000, -1.0f, 0));
}

void TestBweRandomLossVsCongestion() {
    using minirtc::BandwidthUsage;
    using webrtc::DataRate;
    using webrtc::SendSideBandwidthEstimation;
    using webrtc::TimeDelta;
    using webrtc::Timestamp;
    using webrtc::TransportPacketsFeedback;

    SendSideBandwidthEstimation bwe;
    Timestamp now = Timestamp::Millis(10000);
    bwe.SetBitrates(DataRate::BitsPerSec(650000),
                    DataRate::BitsPerSec(300000),
                    DataRate::BitsPerSec(16000000),
                    now);
    bwe.UpdateDelayBasedEstimate(now, DataRate::BitsPerSec(12000000));
    bwe.SetAcknowledgedRate(DataRate::BitsPerSec(600000), now);

    // Move past the 2-second start phase with initial baseline RTT=135 ms.
    TransportPacketsFeedback report;
    report.feedback_time = now;
    for (int i = 0; i < 4; ++i) {
        now += TimeDelta::Millis(700);
        report.feedback_time = now;
        bwe.UpdateRtt(TimeDelta::Millis(135), now);
        bwe.UpdateLossBasedEstimator(report, BandwidthUsage::kBwNormal, std::nullopt, false);
        bwe.UpdatePacketsLost(0, 50, now);
    }
    const DataRate baseline_rate = bwe.target_rate();

    // 1. Random 8% loss with flat 135 ms RTT and kBwNormal must NOT collapse to 300 kbps.
    for (int i = 0; i < 8; ++i) {
        now += TimeDelta::Millis(1100);
        report.feedback_time = now;
        bwe.UpdateRtt(TimeDelta::Millis(135 + (i % 3)), now);
        bwe.UpdateDelayBasedEstimate(now, DataRate::BitsPerSec(12000000));
        bwe.UpdateLossBasedEstimator(report, BandwidthUsage::kBwNormal, std::nullopt, false);
        bwe.UpdatePacketsLost(8, 100, now);
    }
    if (bwe.target_rate() < baseline_rate) {
        throw std::runtime_error("BWE collapsed on uncongested 8% random loss");
    }

    // 2. Real congestion (kBwOverusing + RTT inflation) with 8% loss MUST decrease rate.
    const DataRate pre_congestion = bwe.target_rate();
    for (int i = 0; i < 4; ++i) {
        now += TimeDelta::Millis(600);
        report.feedback_time = now;
        bwe.UpdateRtt(TimeDelta::Millis(195), now);
        bwe.UpdateDelayBasedEstimate(now, pre_congestion);
        bwe.UpdateLossBasedEstimator(report, BandwidthUsage::kBwOverusing, std::nullopt, false);
        bwe.UpdatePacketsLost(8, 100, now);
    }
    if (!bwe.IsDelayCongested(now) || bwe.target_rate() >= pre_congestion) {
        throw std::runtime_error("BWE did not reduce under delay congestion + 8% loss");
    }

    // 3. Extreme 20% loss without RTT inflation still decreases safely.
    SendSideBandwidthEstimation extreme;
    Timestamp t = Timestamp::Millis(20000);
    extreme.SetBitrates(DataRate::BitsPerSec(2000000),
                        DataRate::BitsPerSec(300000),
                        DataRate::BitsPerSec(16000000),
                        t);
    extreme.UpdateRtt(TimeDelta::Millis(135), t);
    extreme.UpdateDelayBasedEstimate(t, DataRate::BitsPerSec(12000000));
    TransportPacketsFeedback r2;
    for (int i = 0; i < 4; ++i) {
        t += TimeDelta::Millis(1000);
        r2.feedback_time = t;
        extreme.UpdateRtt(TimeDelta::Millis(135), t);
        extreme.UpdateLossBasedEstimator(r2, BandwidthUsage::kBwNormal, std::nullopt, false);
        extreme.UpdatePacketsLost(0, 50, t);
    }
    const DataRate before_extreme = extreme.target_rate();
    t += TimeDelta::Millis(1000);
    r2.feedback_time = t;
    extreme.UpdateLossBasedEstimator(r2, BandwidthUsage::kBwNormal, std::nullopt, false);
    extreme.UpdatePacketsLost(20, 100, t);
    if (extreme.target_rate() >= before_extreme) {
        throw std::runtime_error("Extreme 20% loss did not trigger safe decrease");
    }
}

void TestFecAdaptationController() {
    FecAdaptationController controller;
    FecNetworkSnapshot snap;
    snap.now_ms = 1000;
    snap.rtt_ms = 135;
    snap.transport_bps = 1500000;

    // Startup before fresh samples should already protect keyframes strongly with RTT-scaled window.
    const auto startup = controller.Update(FecMode::kAdaptive, snap);
    if (startup.keyframe_source_ratio < 0.35 || startup.recovery_window_ms < 350) {
        throw std::runtime_error("Startup keyframe FEC or window too small");
    }

    // Transient IDR pacer queue (140 ms, uncongested) must NOT shut down FEC.
    FecProtectionConfig spike;
    for (int i = 0; i < 3; ++i) {
        snap.now_ms += 300;
        snap.queue_ms = 140;
        snap.delay_congested = false;
        snap.feedback.last_feedback_ms = snap.now_ms;
        snap.feedback.feedback_generation = static_cast<uint64_t>(i + 1);
        snap.feedback.samples = 100;
        snap.feedback.lost = 6;
        snap.feedback.max_loss_run = 3;
        snap.feedback.sent_bps[static_cast<size_t>(FecPacketKind::kMedia)] = 1000000;
        spike = controller.Update(FecMode::kAdaptive, snap);
    }
    if (spike.reason == FecDecision::kCongested || spike.source_ratio <= 0.0 ||
        spike.keyframe_source_ratio < 0.35 || spike.recovery_window_ms < 380) {
        throw std::runtime_error("Transient IDR queue spike wrongly disabled FEC");
    }

    // True delay congestion + queue must drop delta FEC to 0 while keeping keyframe floor.
    snap.now_ms += 300;
    snap.queue_ms = 140;
    snap.delay_congested = true;
    const auto congested = controller.Update(FecMode::kAdaptive, snap);
    if (congested.reason != FecDecision::kCongested || congested.source_ratio != 0.0 ||
        congested.keyframe_source_ratio < 0.20) {
        throw std::runtime_error("Real congestion FEC handling mismatch");
    }
}

void TestKeyframeBurst3FecRecovery() {
    RtpFecSender sender;
    RtpFecReceiver receiver(1111, 2222, 96);

    FecProtectionConfig cfg;
    cfg.version = 1;
    cfg.source_ratio = 0.20;
    cfg.keyframe_source_ratio = 0.50;
    cfg.fec_bitrate_bps = 60000;  // Intentionally tight delta budget to prove keyframe repairs aren't starved.
    cfg.recovery_window_ms = 390;
    cfg.keyframe_priority = true;
    sender.SetProtection(cfg, 1000);

    auto make_packet = [](uint16_t seq, bool marker) {
        std::vector<uint8_t> pkt(1020, 0x41);
        pkt[0] = 0x80;
        pkt[1] = static_cast<uint8_t>(96 | (marker ? 0x80 : 0x00));
        pkt[2] = static_cast<uint8_t>(seq >> 8);
        pkt[3] = static_cast<uint8_t>(seq);
        pkt[4] = 0x00; pkt[5] = 0x01; pkt[6] = 0x5f; pkt[7] = 0x90;  // ts = 90000
        pkt[8] = 0x00; pkt[9] = 0x00; pkt[10] = 0x04; pkt[11] = 0x57;  // ssrc = 1111
        return pkt;
    };

    size_t generated_repairs = 0;
    int64_t send_ms = 1000;
    for (uint16_t seq = 1; seq <= 24; ++seq) {
        auto pkt = make_packet(seq, seq == 24);
        // Drop a 3-packet burst inside each 8-packet block: (2,3,4), (10,11,12), (18,19,20).
        const uint16_t mod = static_cast<uint16_t>((seq - 1) % 8);
        if (mod < 1 || mod > 3) {
            receiver.AddPacket(pkt.data(), pkt.size(), send_ms + 135);
        }
        auto repairs = sender.AddPacket(pkt.data(), pkt.size(), 2222, send_ms, true);
        const auto& flags = sender.LastRepairKeyframeFlags();
        if (flags.size() != repairs.size()) {
            throw std::runtime_error("Repair keyframe metadata size mismatch");
        }
        for (size_t i = 0; i < repairs.size(); ++i) {
            if (!flags[i]) throw std::runtime_error("Expected keyframe priority on repair packet");
            const auto& r = repairs[i];
            if (r.size() < 28 || r[12] != 'M' || r[13] != 'F') {
                throw std::runtime_error("Invalid RS FEC header");
            }
            const size_t k = r[15];
            const size_t rem = r[16];
            if (k != 8 || rem < 3 || rem > 4) {
                throw std::runtime_error("Expected 8-source block with 3-4 repairs for rs-v1 keyframe");
            }
            receiver.AddPacket(r.data(), r.size(), send_ms + 135);
            ++generated_repairs;
        }
        send_ms += 15;
    }

    const auto& s = sender.Stats();
    const auto& rx = receiver.Stats();
    if (s.budget_skips != 0 || s.expired_blocks != 0 || generated_repairs < 9) {
        throw std::runtime_error("Unexpected keyframe FEC sender skip or expiry");
    }
    if (rx.recovered_packets != 9 || rx.expired_blocks != 0 || rx.rejected_packets != 0) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "Keyframe FEC receiver mismatch: rec=%llu exp=%llu rej=%llu",
                      static_cast<unsigned long long>(rx.recovered_packets),
                      static_cast<unsigned long long>(rx.expired_blocks),
                      static_cast<unsigned long long>(rx.rejected_packets));
        throw std::runtime_error(buf);
    }

    // Slow keyframe pacing (25 ms/pkt): 120 ms flush still fires at k=5, r>=3 and recovers burst-3.
    RtpFecSender slow_sender;
    RtpFecReceiver slow_receiver(1111, 2222, 96);
    slow_sender.SetProtection(cfg, 2000);
    int64_t slow_ms = 2000;
    size_t slow_repairs = 0;
    for (uint16_t seq = 1; seq <= 10; ++seq) {
        auto pkt = make_packet(seq, seq == 10);
        if (seq < 2 || seq > 4) {
            slow_receiver.AddPacket(pkt.data(), pkt.size(), slow_ms + 135);
        }
        auto repairs = slow_sender.AddPacket(pkt.data(), pkt.size(), 2222, slow_ms, true);
        for (const auto& r : repairs) {
            const size_t k = r[15];
            const size_t rem = r[16];
            if (k != 5 || rem < 3 || rem > 4) {
                throw std::runtime_error("Expected 5-source 120ms-flushed block with >=3 repairs");
            }
            slow_receiver.AddPacket(r.data(), r.size(), slow_ms + 135);
            ++slow_repairs;
        }
        slow_ms += 25;
    }
    if (slow_repairs < 3 || slow_sender.Stats().expired_blocks != 0 ||
        slow_receiver.Stats().recovered_packets != 3 ||
        slow_receiver.Stats().expired_blocks != 0) {
        throw std::runtime_error("Slow-paced 120ms-flushed keyframe FEC failed burst-3 recovery");
    }
}

}  // namespace

int main() {
    try {
        TestDesktopStartupBudget();
        TestFeedbackClockDrift();
        TestMeasuredDesktopRecoveryBudget();
        TestDesktopRecoveryUnderLoss();
        TestBweRandomLossVsCongestion();
        TestFecAdaptationController();
        TestKeyframeBurst3FecRecovery();
        std::puts("lossy wan recovery test passed");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "lossy_wan_recovery_test failed: %s\n", e.what());
        return 1;
    }
}
