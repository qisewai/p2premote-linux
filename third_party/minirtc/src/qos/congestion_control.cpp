#include "congestion_control.h"

#include <algorithm>
#include <numeric>
#include <vector>

#include "bitrate_limits.h"
#include "log.h"

namespace minirtc {
namespace {
constexpr int64_t kLossUpdateInterval = 1000;

// Pacing-rate relative to our target send rate.
// Multiplicative factor that is applied to the target bitrate to calculate
// the number of bytes that can be transmitted per interval.
// Increasing this factor will result in lower delays in cases of bitrate
// overshoots from the encoder.
constexpr float kDefaultPaceMultiplier = 2.5f;

// If the probe result is far below the current throughput estimate
// it's unlikely that the probe is accurate, so we don't want to drop too far.
// However, if we actually are overusing, we want to drop to something slightly
// below the current throughput estimate to drain the network queues.
constexpr double kProbeDropThroughputFraction = 0.85;

constexpr DataRate kDirectStartingRate = DataRate::BitsPerSec(2500000);
constexpr DataRate kRelayStartingRate = DataRate::BitsPerSec(650000);
constexpr TimeDelta kDesktopStartupWindow = TimeDelta::Seconds(1);
constexpr TimeDelta kProbeEstimateSettleTime = TimeDelta::Millis(100);

}  // namespace

BandwidthLimitedCause GetBandwidthLimitedCause(LossBasedState loss_based_state,
                                               bool is_rtt_above_limit,
                                               BandwidthUsage bandwidth_usage) {
  if (bandwidth_usage == BandwidthUsage::kBwOverusing ||
      bandwidth_usage == BandwidthUsage::kBwUnderusing) {
    return BandwidthLimitedCause::kDelayBasedLimitedDelayIncreased;
  } else if (is_rtt_above_limit) {
    return BandwidthLimitedCause::kRttBasedBackOffHighRtt;
  }
  switch (loss_based_state) {
    case LossBasedState::kDecreasing:
      // Probes may not be sent in this state.
      return BandwidthLimitedCause::kLossLimitedBwe;
    case webrtc::LossBasedState::kIncreaseUsingPadding:
      // Probes may not be sent in this state.
      return BandwidthLimitedCause::kLossLimitedBwe;
    case LossBasedState::kIncreasing:
      // Probes may be sent in this state.
      return BandwidthLimitedCause::kLossLimitedBweIncreasing;
    case LossBasedState::kDelayBasedEstimate:
      return BandwidthLimitedCause::kDelayBasedLimited;
    default:
      return BandwidthLimitedCause::kLossLimitedBwe;
  }
}

CongestionControl::CongestionControl(int desktop_bitrate_bps)
    : video_budget_(DataRate::BitsPerSec(desktop_bitrate_bps)),
      quality_first_desktop_(desktop_bitrate_bps > 0),
      packet_feedback_only_(true),
      use_min_allocatable_as_lower_bound_(false),
      ignore_probes_lower_than_network_estimate_(false),
      limit_probes_lower_than_throughput_estimate_(false),
      pace_at_max_of_bwe_and_lower_link_capacity_(false),
      limit_pacingfactor_by_upper_link_capacity_estimate_(false),
      probe_controller_(new ProbeController()),
      congestion_window_pushback_controller_(
          // std::make_unique<CongestionWindowPushbackController>()
          nullptr),
      bandwidth_estimation_(new SendSideBandwidthEstimation()),
      alr_detector_(new AlrDetector()),
      probe_bitrate_estimator_(new ProbeBitrateEstimator()),
      delay_based_bwe_(new DelayBasedBwe()),
      acknowledged_bitrate_estimator_(
          AcknowledgedBitrateEstimatorInterface::Create()),
      pacing_factor_(kDefaultPaceMultiplier),
      min_total_allocated_bitrate_(DataRate::Zero()),
      max_padding_rate_(DataRate::Zero()),
      last_loss_based_target_rate_(DataRate::Zero()) {
  NetworkControllerConfig config;

  config.constraints.at_time = Timestamp::PlusInfinity();
  config.constraints.min_data_rate = DataRate::BitsPerSec(300000);
  config.constraints.max_data_rate =
      DataRate::BitsPerSec(kDefaultMaxNetworkBitrateBps);
  config.constraints.starting_rate =
      quality_first_desktop_ ? video_budget_ : kDirectStartingRate;

  config.stream_based_config.at_time = Timestamp::PlusInfinity();
  config.stream_based_config.requests_alr_probing = true;
  config.stream_based_config.enable_repeated_initial_probing = false;
  config.stream_based_config.pacing_factor = kDefaultPaceMultiplier;
  config.stream_based_config.min_total_allocated_bitrate = DataRate::Zero();
  config.stream_based_config.max_padding_rate = DataRate::Zero();
  config.stream_based_config.max_total_allocated_bitrate = DataRate::Zero();

  initial_config_ = config;
}

CongestionControl::~CongestionControl() {}

void CongestionControl::SetRepeatedInitialProbing(bool enable) {
  if (initial_config_) {
    initial_config_->stream_based_config.enable_repeated_initial_probing =
        enable;
  }
  probe_controller_->EnableRepeatedInitialProbing(enable);
}

NetworkControlUpdate CongestionControl::SetVideoBudget(int bitrate_bps,
                                                       Timestamp now) {
  video_budget_ = DataRate::BitsPerSec(bitrate_bps);
  refresh_after_loss_ = false;
  if (initial_desktop_budget_received_ || !DesktopStartupOpen(now) ||
      video_budget_.IsZero()) {
    return {};
  }
  // Allow the viewer's first settings message to replace the default during
  // connection setup. Later changes must respect the measured capacity.
  initial_desktop_budget_received_ = true;
  return ApplyStartingRate(video_budget_, now);
}

bool CongestionControl::DesktopStartupOpen(Timestamp now) const {
  return quality_first_desktop_ && now < desktop_startup_until_;
}

bool CongestionControl::IsDelayCongested(Timestamp now) const {
  return (delay_based_bwe_ &&
          delay_based_bwe_->last_state() == BandwidthUsage::kBwOverusing) ||
         (bandwidth_estimation_ && bandwidth_estimation_->IsDelayCongested(now));
}

int64_t CongestionControl::DesktopMediaBudget(int64_t available_bps,
                                              int64_t queue_ms, Timestamp now) {
  const bool clean_direct =
      !relay_path_ && !DesktopUnderPressure(now) && !IsDelayCongested(now) &&
      queue_ms < 15 && bandwidth_estimation_->fraction_loss() == 0;
  // Use nearly full capacity on clean direct links while preserving headroom on relays or under loss/queue.
  const int64_t ceiling = available_bps * (clean_direct ? 90 : 88) / 100;
  if (ceiling <= 0) return 0;
  const bool fresh = DesktopDeliveryFresh(now);
  if (!fresh || queue_ms >= 25) quiet_since_ = now;
  const bool pressure = DesktopUnderPressure(now) ||
                        (IsDelayCongested(now) && queue_ms >= 60) ||
                        (queue_ms >= 160 && !DesktopStartupOpen(now));
  if (pressure) {
    quiet_since_ = now;
    if (now >= next_change_) {
      const int64_t current = std::min(smooth_limit_bps_, ceiling);
      const int64_t delivered = fresh && delivered_bps_ > 0 ? delivered_bps_ : current;
      smooth_limit_bps_ = std::min(current, std::max<int64_t>(300000,
          std::min(current * (now < severe_loss_until_ ? 55 : 85) / 100, delivered * 80 / 100)));
      next_change_ = now + TimeDelta::Millis(200);
    }
  } else if (fresh && queue_ms < 25 && smooth_limit_bps_ < ceiling &&
             now - quiet_since_ >= TimeDelta::Seconds(1) && now >= next_change_) {
    smooth_limit_bps_ = std::min(ceiling, smooth_limit_bps_ + std::max<int64_t>(50000, smooth_limit_bps_ / 8));
    next_change_ = now + TimeDelta::Millis(500);
  }
  return std::min(smooth_limit_bps_, ceiling);
}

bool CongestionControl::TakeDesktopQualityRefresh(int64_t media_bps, int64_t queue_ms,
                                                  Timestamp now) {
  if (!refresh_after_loss_) return false;
  // Wait for measured delivery at the recovered rate. An optimistic encoder
  // target on its own can trigger a large reference on a still-limited path.
  const int64_t threshold = std::max<int64_t>(4000000, video_budget_.bps() * 3 / 5);
  if (!DesktopDeliveryFresh(now) || DesktopUnderPressure(now) || queue_ms >= 15 ||
      delivered_bps_ < threshold || media_bps < threshold ||
      now - quiet_since_ < TimeDelta::Seconds(3)) {
    refresh_good_since_ = Timestamp::PlusInfinity();
    return false;
  }
  if (!refresh_good_since_.IsFinite()) refresh_good_since_ = now;
  if (now - refresh_good_since_ < TimeDelta::Seconds(3)) return false;
  refresh_after_loss_ = false;
  refresh_good_since_ = Timestamp::PlusInfinity();
  return true;
}

NetworkControlUpdate CongestionControl::SetRelayPath(bool relay_path,
                                                     Timestamp at_time) {
  NetworkControlUpdate update;
  if (relay_path_ == relay_path) {
    return update;
  }

  pending_probe_.reset();
  refresh_after_loss_ = false;
  smooth_limit_bps_ = INT64_MAX;
  last_delivery_ = severe_loss_until_ = pressure_until_ = quiet_since_ = next_change_ = Timestamp::MinusInfinity();
  relay_path_ = relay_path;
  probe_controller_->SetRelayPath(relay_path);
  // The first nominated ICE pair uses the desktop budget, including TURN.
  if (DesktopStartupOpen(at_time)) return update;

  const DataRate desired_starting_rate =
      relay_path_ ? kRelayStartingRate : kDirectStartingRate;

  if (initial_config_) {
    initial_config_->constraints.starting_rate = desired_starting_rate;
    LOG_INFO("Congestion-control startup profile updated: path={} "
             "starting_bitrate_bps={}",
             relay_path_ ? "relay" : "direct",
             desired_starting_rate.bps());
    return update;
  }

  // Lower an established controller immediately when ICE moves onto a relay.
  // On a new direct path, measure the available headroom before raising media.
  if (!relay_path_ && network_available_) {
    update.probe_cluster_configs =
        probe_controller_->RequestProbeOnPathChange(at_time);
    LOG_INFO("Congestion-control probe profile updated: path=direct "
             "starting_bitrate_unchanged_bps={}",
             bandwidth_estimation_->target_rate().bps());
    return update;
  }

  LOG_INFO("Congestion-control startup profile applied: path={} "
           "starting_bitrate_bps={}",
           relay_path_ ? "relay" : "direct",
           desired_starting_rate.bps());
  return ApplyStartingRate(desired_starting_rate, at_time);
}

NetworkControlUpdate CongestionControl::ApplyStartingRate(DataRate rate,
                                                           Timestamp now) {
  NetworkControlUpdate update;
  if (initial_config_) {
    initial_config_->constraints.starting_rate = rate;
    return update;
  }
  TargetRateConstraints constraints;
  constraints.at_time = now;
  constraints.min_data_rate = min_data_rate_;
  constraints.max_data_rate = max_data_rate_;
  constraints.starting_rate = rate;
  update.probe_cluster_configs = ResetConstraints(constraints);
  MaybeTriggerOnNetworkChanged(&update, now);
  return update;
}

NetworkControlUpdate CongestionControl::OnNetworkAvailability(
    NetworkAvailability msg) {
  if (quality_first_desktop_) {
    if (msg.network_available && desktop_startup_until_.IsPlusInfinity()) {
      desktop_startup_until_ = msg.at_time + kDesktopStartupWindow;
    } else if (!msg.network_available && network_available_) {
      desktop_startup_until_ = msg.at_time;
    }
  }
  network_available_ = msg.network_available;
  if (!network_available_) {
    pending_probe_.reset();
    refresh_after_loss_ = false;
    smooth_limit_bps_ = INT64_MAX;
    last_delivery_ = severe_loss_until_ = pressure_until_ = quiet_since_ = next_change_ = Timestamp::MinusInfinity();
  }
  NetworkControlUpdate update;
  update.probe_cluster_configs = probe_controller_->OnNetworkAvailability(msg);
  return update;
}

NetworkControlUpdate CongestionControl::OnProcessInterval(ProcessInterval msg) {
  NetworkControlUpdate update;
  probe_bitrate_estimator_->RemoveExpiredClusters(msg.at_time);
  if (initial_config_) {
    update.probe_cluster_configs =
        ResetConstraints(initial_config_->constraints);
    update.pacer_config = GetPacingRates(msg.at_time);

    if (initial_config_->stream_based_config.requests_alr_probing) {
      probe_controller_->EnablePeriodicAlrProbing(
          *initial_config_->stream_based_config.requests_alr_probing);
    }
    if (initial_config_->stream_based_config.enable_repeated_initial_probing) {
      probe_controller_->EnableRepeatedInitialProbing(
          *initial_config_->stream_based_config
               .enable_repeated_initial_probing);
    }
    std::optional<DataRate> total_bitrate =
        initial_config_->stream_based_config.max_total_allocated_bitrate;
    if (total_bitrate) {
      auto probes = probe_controller_->OnMaxTotalAllocatedBitrate(
          *total_bitrate, msg.at_time);
      update.probe_cluster_configs.insert(update.probe_cluster_configs.end(),
                                          probes.begin(), probes.end());
    }
    initial_config_.reset();
  }

  bandwidth_estimation_->UpdateEstimate(msg.at_time);
  std::optional<int64_t> start_time_ms =
      alr_detector_->GetApplicationLimitedRegionStartTime();
  probe_controller_->SetAlrStartTimeMs(start_time_ms);

  auto probes = probe_controller_->Process(msg.at_time);
  update.probe_cluster_configs.insert(update.probe_cluster_configs.end(),
                                      probes.begin(), probes.end());
  update.congestion_window = current_data_window_;

  const bool startup_pacing = DesktopStartupOpen(msg.at_time);
  if (desktop_startup_pacing_ != startup_pacing) {
    desktop_startup_pacing_ = startup_pacing;
    update.pacer_config = GetPacingRates(msg.at_time);
  }
  MaybeTriggerOnNetworkChanged(&update, msg.at_time);
  MaybeApplyPendingProbe(&update, msg.at_time);
  return update;
}

bool CongestionControl::ProbeNetworkHealthy(Timestamp at_time) const {
  const TimeDelta rtt = bandwidth_estimation_->round_trip_time();
  return network_available_ &&
         !IsDelayCongested(at_time) &&
         bandwidth_estimation_->fraction_loss() / 255.0 < 0.12 &&
         rtt.IsFinite() && rtt < TimeDelta::Millis(300);
}

std::optional<DataRate> CongestionControl::FilterProbeResult(
    DataRate bitrate, int probe_id, Timestamp at_time) {
  if (pending_probe_ && pending_probe_->id != probe_id) {
    pending_probe_.reset();
  }
  if (!ProbeNetworkHealthy(at_time)) {
    pending_probe_.reset();
    // Do not let an upward probe cancel congestion or severe loss backoff.
    if (IsDelayCongested(at_time) ||
        bandwidth_estimation_->fraction_loss() / 255.0 >= 0.15) {
      if (bitrate > bandwidth_estimation_->target_rate()) return std::nullopt;
    }
    return bitrate;
  }
  const DataRate reference =
      pending_probe_ ? pending_probe_->reference : last_loss_based_target_rate_;
  // Compare against the capped media target, not a raw delay estimate that
  // may exceed the configured maximum. Small revisions remain immediate.
  if (probe_id <= last_settled_probe_id_ || reference <= DataRate::Zero() ||
      bitrate >= reference * 0.90) {
    pending_probe_.reset();
    return bitrate;
  }
  if (pending_probe_) {
    // Revisions update the candidate, never the original deadline.
    pending_probe_->bitrate = bitrate;
  } else {
    pending_probe_ = PendingProbe{probe_id, bitrate, reference,
                                  at_time + kProbeEstimateSettleTime};
  }
  return std::nullopt;
}

void CongestionControl::MaybeApplyPendingProbe(NetworkControlUpdate* update,
                                               Timestamp at_time) {
  if (!pending_probe_) return;
  if (!ProbeNetworkHealthy(at_time)) {
    pending_probe_.reset();
    return;
  }
  if (at_time < pending_probe_->deadline) return;
  if (at_time - pending_probe_->deadline > TimeDelta::Seconds(1)) {
    pending_probe_.reset();
    return;
  }
  const PendingProbe probe = *pending_probe_;
  pending_probe_.reset();
  last_settled_probe_id_ = probe.id;
  // Ordinary delay/loss feedback continues throughout the settling window.
  // Do not use an old candidate to undo a newer congestion-driven reduction.
  if (bandwidth_estimation_->target_rate() < probe.bitrate) {
    return;
  }
  const auto result = delay_based_bwe_->ApplyProbeResult(
      probe.bitrate, at_time, acknowledged_bitrate_estimator_->bitrate(),
      alr_detector_->GetApplicationLimitedRegionStartTime().has_value());
  if (!result.updated || !result.probe) return;
  bandwidth_estimation_->SetSendBitrate(result.target_bitrate, at_time);
  bandwidth_estimation_->UpdateDelayBasedEstimate(at_time,
                                                  result.target_bitrate);
  MaybeTriggerOnNetworkChanged(update, at_time);
}

void CongestionControl::ClampConstraints() {
  // TODO(holmer): We should make sure the default bitrates are set to 10 kbps,
  // and that we don't try to set the min bitrate to 0 from any applications.
  // The congestion controller should allow a min bitrate of 0.
  min_data_rate_ = std::max(min_target_rate_, kCongestionControllerMinBitrate);
  if (use_min_allocatable_as_lower_bound_) {
    min_data_rate_ = std::max(min_data_rate_, min_total_allocated_bitrate_);
  }
  if (max_data_rate_ < min_data_rate_) {
    LOG_WARN("max bitrate smaller than min bitrate");
    max_data_rate_ = min_data_rate_;
  }
  if (starting_rate_ && starting_rate_ < min_data_rate_) {
    LOG_WARN("start bitrate smaller than min bitrate");
    starting_rate_ = min_data_rate_;
  }
}

std::vector<ProbeClusterConfig> CongestionControl::ResetConstraints(
    TargetRateConstraints new_constraints) {
  pending_probe_.reset();
  min_target_rate_ = new_constraints.min_data_rate.value_or(DataRate::Zero());
  max_data_rate_ =
      new_constraints.max_data_rate.value_or(DataRate::PlusInfinity());
  starting_rate_ = new_constraints.starting_rate;
  ClampConstraints();

  bandwidth_estimation_->SetBitrates(starting_rate_, min_data_rate_,
                                     max_data_rate_, new_constraints.at_time);

  if (starting_rate_) delay_based_bwe_->SetStartBitrate(*starting_rate_);
  delay_based_bwe_->SetMinBitrate(min_data_rate_);

  return probe_controller_->SetBitrates(
      min_data_rate_, starting_rate_.value_or(DataRate::Zero()), max_data_rate_,
      new_constraints.at_time);
}

NetworkControlUpdate CongestionControl::OnTransportLossReport(
    TransportLossReport msg) {
  if (packet_feedback_only_) {
    return NetworkControlUpdate();
  }
  int64_t total_packets_delta =
      msg.packets_received_delta + msg.packets_lost_delta;
  bandwidth_estimation_->UpdatePacketsLost(
      msg.packets_lost_delta, total_packets_delta, msg.receive_time);
  return NetworkControlUpdate();
}

void CongestionControl::OnSentPacket(size_t bytes_sent, Timestamp at_time) {
  alr_detector_->OnBytesSent(bytes_sent, at_time.ms());
  std::optional<int64_t> alr_start_time =
      alr_detector_->GetApplicationLimitedRegionStartTime();
  acknowledged_bitrate_estimator_->SetAlr(alr_start_time.has_value());
}

NetworkControlUpdate CongestionControl::OnTransportPacketsFeedback(
    TransportPacketsFeedback report) {
  if (report.packet_feedbacks.empty()) {
    // TODO(bugs.webrtc.org/10125): Design a better mechanism to safe-guard
    // against building very large network queues.
    return NetworkControlUpdate();
  }

  // if (congestion_window_pushback_controller_) {
  //   congestion_window_pushback_controller_->UpdateOutstandingData(
  //       report.data_in_flight.bytes());
  // }
  TimeDelta max_feedback_rtt = TimeDelta::MinusInfinity();
  TimeDelta min_propagation_rtt = TimeDelta::PlusInfinity();
  Timestamp max_recv_time = Timestamp::MinusInfinity();

  std::vector<PacketResult> feedbacks = report.ReceivedWithSendInfo();
  for (const auto& feedback : feedbacks)
    max_recv_time = std::max(max_recv_time, feedback.receive_time);

  for (const auto& feedback : feedbacks) {
    TimeDelta feedback_rtt =
        report.feedback_time - feedback.sent_packet.send_time;
    TimeDelta min_pending_time = max_recv_time - feedback.receive_time;
    TimeDelta propagation_rtt = feedback_rtt - min_pending_time;
    max_feedback_rtt = std::max(max_feedback_rtt, feedback_rtt);
    min_propagation_rtt = std::min(min_propagation_rtt, propagation_rtt);
  }

  if (max_feedback_rtt.IsFinite()) {
    feedback_max_rtts_.push_back(max_feedback_rtt.ms());
    const size_t kMaxFeedbackRttWindow = 32;
    if (feedback_max_rtts_.size() > kMaxFeedbackRttWindow)
      feedback_max_rtts_.pop_front();
    // TODO(srte): Use time since last unacknowledged packet.
    bandwidth_estimation_->UpdatePropagationRtt(report.feedback_time,
                                                min_propagation_rtt);
  }
  if (packet_feedback_only_) {
    if (!feedback_max_rtts_.empty()) {
      int64_t sum_rtt_ms =
          std::accumulate(feedback_max_rtts_.begin(), feedback_max_rtts_.end(),
                          static_cast<int64_t>(0));
      int64_t mean_rtt_ms = sum_rtt_ms / feedback_max_rtts_.size();
      if (delay_based_bwe_) {
        delay_based_bwe_->OnRttUpdate(TimeDelta::Millis(mean_rtt_ms));
      }
    }

    TimeDelta feedback_min_rtt = TimeDelta::PlusInfinity();
    for (const auto& packet_feedback : feedbacks) {
      TimeDelta pending_time = max_recv_time - packet_feedback.receive_time;
      TimeDelta rtt = report.feedback_time -
                      packet_feedback.sent_packet.send_time - pending_time;
      // Value used for predicting NACK round trip time in FEC controller.
      feedback_min_rtt = std::min(rtt, feedback_min_rtt);
    }
    if (feedback_min_rtt.IsFinite()) {
      bandwidth_estimation_->UpdateRtt(feedback_min_rtt, report.feedback_time);
    }

    expected_packets_since_last_loss_update_ +=
        report.PacketsWithFeedback().size();
    for (const auto& packet_feedback : report.PacketsWithFeedback()) {
      if (!packet_feedback.IsReceived())
        lost_packets_since_last_loss_update_ += 1;
    }
    if (report.feedback_time > next_loss_update_) {
      next_loss_update_ =
          report.feedback_time + TimeDelta::Millis(kLossUpdateInterval);
      bandwidth_estimation_->UpdatePacketsLost(
          lost_packets_since_last_loss_update_,
          expected_packets_since_last_loss_update_, report.feedback_time);
      expected_packets_since_last_loss_update_ = 0;
      lost_packets_since_last_loss_update_ = 0;
    }
  }
  std::optional<int64_t> alr_start_time =
      alr_detector_->GetApplicationLimitedRegionStartTime();

  if (previously_in_alr_ && !alr_start_time.has_value()) {
    int64_t now_ms = report.feedback_time.ms();
    acknowledged_bitrate_estimator_->SetAlrEndedTime(report.feedback_time);
    probe_controller_->SetAlrEndedTimeMs(now_ms);
  }
  previously_in_alr_ = alr_start_time.has_value();

  acknowledged_bitrate_estimator_->IncomingPacketFeedbackVector(
      report.SortedByReceiveTime());
  auto acknowledged_bitrate = acknowledged_bitrate_estimator_->bitrate();
  bandwidth_estimation_->SetAcknowledgedRate(acknowledged_bitrate,
                                             report.feedback_time);
  for (const auto& feedback : report.SortedByReceiveTime()) {
    if (feedback.sent_packet.pacing_info.probe_cluster_id !=
        PacedPacketInfo::kNotAProbe) {
      auto probe_result =
          probe_bitrate_estimator_->HandleProbeAndEstimateBitrate(feedback);
      if (probe_result) {
        probe_controller_->OnProbeResult(
            feedback.sent_packet.pacing_info.probe_cluster_id,
            report.feedback_time);
      }
    }
  }

  int probe_id = -1;
  std::optional<DataRate> probe_bitrate =
      probe_bitrate_estimator_->FetchAndResetLastEstimatedBitrate(&probe_id);
  if (limit_probes_lower_than_throughput_estimate_ && probe_bitrate &&
      acknowledged_bitrate) {
    // Limit the backoff to something slightly below the acknowledged
    // bitrate. ("Slightly below" because we want to drain the queues
    // if we are actually overusing.)
    // The acknowledged bitrate shouldn't normally be higher than the delay
    // based estimate, but it could happen e.g. due to packet bursts or
    // encoder overshoot. We use std::min to ensure that a probe result
    // below the current BWE never causes an increase.
    DataRate limit =
        std::min(delay_based_bwe_->last_estimate(),
                 *acknowledged_bitrate * kProbeDropThroughputFraction);
    probe_bitrate = std::max(*probe_bitrate, limit);
  }

  if (probe_bitrate) {
    probe_bitrate =
        FilterProbeResult(*probe_bitrate, probe_id, report.feedback_time);
  }

  NetworkControlUpdate update;
  bool recovered_from_overuse = false;

  DelayBasedBwe::Result result;
  result = delay_based_bwe_->IncomingPacketFeedbackVector(
      report, acknowledged_bitrate, probe_bitrate, alr_start_time.has_value());

  if (video_budget_ > DataRate::Zero() && !report.packet_feedbacks.empty()) {
    const size_t lost = report.packet_feedbacks.size() - feedbacks.size();
    if (DesktopStartupOpen(report.feedback_time) &&
        (result.delay_detector_state == BandwidthUsage::kBwOverusing ||
         (lost >= 3 && lost * 100 >= report.packet_feedbacks.size() * 3))) {
      desktop_startup_until_ = report.feedback_time;
    }
    if (!feedbacks.empty() && acknowledged_bitrate) {
      if (!DesktopDeliveryFresh(report.feedback_time)) quiet_since_ = report.feedback_time;
      last_delivery_ = report.feedback_time;
      delivered_bps_ = acknowledged_bitrate->bps();
    }
    const bool burst = lost >= 6 && lost * 6 >= report.packet_feedbacks.size() &&
                       (result.delay_detector_state == BandwidthUsage::kBwOverusing ||
                        lost * 3 >= report.packet_feedbacks.size());
    if (burst) {
      severe_loss_until_ = report.feedback_time + TimeDelta::Millis(200);
      refresh_after_loss_ = true;
      refresh_good_since_ = Timestamp::PlusInfinity();
    }
    if (burst) {
      // React to the first congestion report even during a quality ramp.
      if (!DesktopUnderPressure(report.feedback_time))
        next_change_ = std::min(next_change_, report.feedback_time);
      pressure_until_ = report.feedback_time + TimeDelta::Millis(350);
    }
  }

  if (result.updated) {
    if (result.probe) {
      bandwidth_estimation_->SetSendBitrate(result.target_bitrate,
                                            report.feedback_time);
    }
    // Since SetSendBitrate now resets the delay-based estimate, we have to
    // call UpdateDelayBasedEstimate after SetSendBitrate.
    bandwidth_estimation_->UpdateDelayBasedEstimate(report.feedback_time,
                                                    result.target_bitrate);
  }
  bandwidth_estimation_->UpdateLossBasedEstimator(
      report, result.delay_detector_state, probe_bitrate,
      alr_start_time.has_value());
  if (!ProbeNetworkHealthy(report.feedback_time)) pending_probe_.reset();
  if (result.updated) {
    // Update the estimate in the ProbeController, in case we want to probe.
    MaybeTriggerOnNetworkChanged(&update, report.feedback_time);
  }

  if (update.probe_cluster_configs.empty()) {
    update.probe_cluster_configs = probe_controller_->MaybeProbeVideoBudget(
        video_budget_, acknowledged_bitrate.value_or(DataRate::Zero()),
        ProbeNetworkHealthy(report.feedback_time) &&
            report.feedback_time >= pressure_until_,
        report.feedback_time);
  }
  recovered_from_overuse = result.recovered_from_overuse;
  MaybeApplyPendingProbe(&update, report.feedback_time);

  if (recovered_from_overuse) {
    probe_controller_->SetAlrStartTimeMs(alr_start_time);
    auto probes = probe_controller_->RequestProbe(report.feedback_time);
    update.probe_cluster_configs.insert(update.probe_cluster_configs.end(),
                                        probes.begin(), probes.end());
  }

  // No valid RTT could be because send-side BWE isn't used, in which case
  // we don't try to limit the outstanding packets.
  // if (congestion_window_pushback_controller_ && current_data_window_) {
  //   congestion_window_pushback_controller_->SetDataWindow(
  //       *current_data_window_);
  // } else {
  //   update.congestion_window = current_data_window_;
  // }

  return update;
}

void CongestionControl::MaybeTriggerOnNetworkChanged(
    NetworkControlUpdate* update, Timestamp at_time) {
  uint8_t fraction_loss = bandwidth_estimation_->fraction_loss();
  TimeDelta round_trip_time = bandwidth_estimation_->round_trip_time();
  DataRate loss_based_target_rate = bandwidth_estimation_->target_rate();
  LossBasedState loss_based_state = bandwidth_estimation_->loss_based_state();
  DataRate pushback_target_rate = loss_based_target_rate;

  double cwnd_reduce_ratio = 0.0;
  // if (congestion_window_pushback_controller_) {
  //   int64_t pushback_rate =
  //       congestion_window_pushback_controller_->UpdateTargetBitrate(
  //           loss_based_target_rate.bps());
  //   pushback_rate = std::max<int64_t>(bandwidth_estimation_->GetMinBitrate(),
  //                                     pushback_rate);
  //   pushback_target_rate = DataRate::BitsPerSec(pushback_rate);
  //   if (rate_control_settings_.UseCongestionWindowDropFrameOnly()) {
  //     cwnd_reduce_ratio = static_cast<double>(loss_based_target_rate.bps() -
  //                                             pushback_target_rate.bps()) /
  //                         loss_based_target_rate.bps();
  //   }
  // }
  DataRate stable_target_rate =
      bandwidth_estimation_->GetEstimatedLinkCapacity();
  stable_target_rate = std::min(stable_target_rate, pushback_target_rate);

  const bool in_alr =
      alr_detector_->GetApplicationLimitedRegionStartTime().has_value();

  if ((loss_based_target_rate != last_loss_based_target_rate_) ||
      in_alr != last_reported_in_alr_ ||
      (loss_based_state != last_loss_base_state_) ||
      (fraction_loss != last_estimated_fraction_loss_) ||
      (round_trip_time != last_estimated_round_trip_time_) ||
      (pushback_target_rate != last_pushback_target_rate_) ||
      (stable_target_rate != last_stable_target_rate_)) {
    last_loss_based_target_rate_ = loss_based_target_rate;
    last_pushback_target_rate_ = pushback_target_rate;
    last_estimated_fraction_loss_ = fraction_loss;
    last_estimated_round_trip_time_ = round_trip_time;
    last_stable_target_rate_ = stable_target_rate;
    last_loss_base_state_ = loss_based_state;
    last_reported_in_alr_ = in_alr;

    alr_detector_->SetEstimatedBitrate(loss_based_target_rate.bps());

    TimeDelta bwe_period = delay_based_bwe_->GetExpectedBwePeriod();

    TargetTransferRate target_rate_msg;
    target_rate_msg.at_time = at_time;
    // if (rate_control_settings_.UseCongestionWindowDropFrameOnly()) {
    //   target_rate_msg.target_rate = loss_based_target_rate;
    //   target_rate_msg.cwnd_reduce_ratio = cwnd_reduce_ratio;
    // } else
    {
      target_rate_msg.target_rate = pushback_target_rate;
    }
    target_rate_msg.stable_target_rate = stable_target_rate;
    target_rate_msg.network_estimate.at_time = at_time;
    target_rate_msg.network_estimate.round_trip_time = round_trip_time;
    target_rate_msg.network_estimate.loss_rate_ratio = fraction_loss / 255.0f;
    target_rate_msg.network_estimate.bwe_period = bwe_period;
    target_rate_msg.network_estimate.in_alr = in_alr;

    update->target_rate = target_rate_msg;

    auto probes = probe_controller_->SetEstimatedBitrate(
        loss_based_target_rate,
        GetBandwidthLimitedCause(bandwidth_estimation_->loss_based_state(),
                                 bandwidth_estimation_->IsRttAboveLimit(),
                                 delay_based_bwe_->last_state()),
        at_time,
        !IsDelayCongested(at_time) && fraction_loss / 255.0 < 0.12 &&
            round_trip_time.IsFinite() &&
            round_trip_time < TimeDelta::Millis(300));
    update->probe_cluster_configs.insert(update->probe_cluster_configs.end(),
                                         probes.begin(), probes.end());
    update->pacer_config = GetPacingRates(at_time);
    // LOG_INFO("bwe {} pushback_target_bps={} estimate_bps={}",
    // at_time.ms(),
    //          last_pushback_target_rate_.bps(),
    //          loss_based_target_rate.bps());
  }
}

PacerConfig CongestionControl::GetPacingRates(Timestamp at_time) const {
  // Pacing rate is based on target rate before congestion window pushback,
  // because we don't want to build queues in the pacer when pushback occurs.
  DataRate pacing_rate = DataRate::Zero();
  if (pace_at_max_of_bwe_and_lower_link_capacity_ && estimate_ &&
      !bandwidth_estimation_->PaceAtLossBasedEstimate()) {
    pacing_rate =
        std::max({min_total_allocated_bitrate_, estimate_->link_capacity_lower,
                  last_loss_based_target_rate_}) *
        pacing_factor_;
  } else {
    pacing_rate =
        std::max(min_total_allocated_bitrate_, last_loss_based_target_rate_) *
        pacing_factor_;
  }
  if (limit_pacingfactor_by_upper_link_capacity_estimate_ && estimate_ &&
      estimate_->link_capacity_upper.IsFinite() &&
      pacing_rate > estimate_->link_capacity_upper) {
    pacing_rate =
        std::max({estimate_->link_capacity_upper, min_total_allocated_bitrate_,
                  last_loss_based_target_rate_});
  }

  if (video_budget_ > DataRate::Zero()) {
    const double loss_ratio = bandwidth_estimation_->fraction_loss() / 255.0;
    if (DesktopStartupOpen(at_time)) {
      // The initial estimate has no delivery samples yet. Pace the first
      // reference at that rate without the usual overshoot allowance.
      pacing_rate = std::min(pacing_rate, last_loss_based_target_rate_);
    } else if (IsDelayCongested(at_time) || loss_ratio >= 0.15) {
      pacing_rate = std::min(pacing_rate, last_loss_based_target_rate_ * 1.2);
    } else if (loss_ratio >= 0.05) {
      pacing_rate = std::min(pacing_rate, last_loss_based_target_rate_ * 2.0);
    }
  }

  DataRate padding_rate =
      (last_loss_base_state_ == LossBasedState::kIncreaseUsingPadding)
          ? std::max(max_padding_rate_, last_loss_based_target_rate_)
          : max_padding_rate_;
  padding_rate = std::min(padding_rate, last_pushback_target_rate_);
  PacerConfig msg;
  msg.at_time = at_time;
  msg.time_window = TimeDelta::Seconds(1);
  msg.data_window = pacing_rate * msg.time_window;
  msg.pad_window = padding_rate * msg.time_window;
  return msg;
}
}  // namespace minirtc
