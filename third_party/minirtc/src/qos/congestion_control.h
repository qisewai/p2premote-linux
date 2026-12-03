#ifndef _CONGESTION_CONTROL_H_
#define _CONGESTION_CONTROL_H_

#include <cstddef>
#include <deque>
#include <memory>

#include "acknowledged_bitrate_estimator.h"
#include "acknowledged_bitrate_estimator_interface.h"
#include "alr_detector.h"
#include "api/network_state_predictor.h"
#include "api/transport/network_control.h"
#include "api/transport/network_types.h"
#include "congestion_window_pushback_controller.h"
#include "delay_based_bwe.h"
#include "probe_controller.h"
#include "send_side_bandwidth_estimation.h"

namespace minirtc {

using namespace webrtc;

class CongestionControl {
 public:
  explicit CongestionControl(int desktop_bitrate_bps = 0);
  ~CongestionControl();

 public:
  NetworkControlUpdate OnNetworkAvailability(NetworkAvailability msg);

  NetworkControlUpdate OnProcessInterval(ProcessInterval msg);

  NetworkControlUpdate OnTransportLossReport(TransportLossReport msg);

  NetworkControlUpdate OnTransportPacketsFeedback(
      TransportPacketsFeedback report);

  void OnSentPacket(size_t bytes_sent, Timestamp at_time);

  void SetRepeatedInitialProbing(bool enable);

  NetworkControlUpdate SetVideoBudget(int bitrate_bps, Timestamp now);
  bool IsDelayCongested(Timestamp now) const;
  bool DesktopUnderPressure(Timestamp now) const { return now < pressure_until_; }
  bool DesktopDeliveryFresh(Timestamp now) const {
    return last_delivery_.IsFinite() && now - last_delivery_ < TimeDelta::Millis(500);
  }
  bool TakeDesktopQualityRefresh(int64_t media_bps, int64_t queue_ms, Timestamp now);
  int64_t DesktopMediaBudget(int64_t available_bps, int64_t queue_ms, Timestamp now);

  NetworkControlUpdate SetRelayPath(bool relay_path, Timestamp at_time);

  void MaybeTriggerOnNetworkChanged(NetworkControlUpdate* update,
                                    Timestamp at_time);

 private:
  void ClampConstraints();
  bool DesktopStartupOpen(Timestamp now) const;
  NetworkControlUpdate ApplyStartingRate(DataRate rate, Timestamp now);
  std::vector<ProbeClusterConfig> ResetConstraints(
      TargetRateConstraints new_constraints);
  PacerConfig GetPacingRates(Timestamp at_time) const;
  DataRate video_budget_ = DataRate::Zero();
  const bool quality_first_desktop_;
  bool initial_desktop_budget_received_ = false;
  bool desktop_startup_pacing_ = false;
  Timestamp desktop_startup_until_ = Timestamp::PlusInfinity();
  int64_t smooth_limit_bps_ = INT64_MAX;
  bool refresh_after_loss_ = false;
  Timestamp refresh_good_since_ = Timestamp::PlusInfinity();
  int64_t delivered_bps_ = 0;
  Timestamp last_delivery_ = Timestamp::MinusInfinity();
  Timestamp severe_loss_until_ = Timestamp::MinusInfinity();
  Timestamp pressure_until_ = Timestamp::MinusInfinity();
  Timestamp quiet_since_ = Timestamp::MinusInfinity();
  Timestamp next_change_ = Timestamp::MinusInfinity();
  bool ProbeNetworkHealthy(Timestamp at_time) const;
  std::optional<DataRate> FilterProbeResult(DataRate bitrate, int probe_id,
                                            Timestamp at_time);
  void MaybeApplyPendingProbe(NetworkControlUpdate* update, Timestamp at_time);

 private:
  const bool packet_feedback_only_;
  const bool use_min_allocatable_as_lower_bound_;
  const bool ignore_probes_lower_than_network_estimate_;
  const bool limit_probes_lower_than_throughput_estimate_;
  const bool pace_at_max_of_bwe_and_lower_link_capacity_;
  const bool limit_pacingfactor_by_upper_link_capacity_estimate_;

  const std::unique_ptr<ProbeController> probe_controller_;
  const std::unique_ptr<CongestionWindowPushbackController>
      congestion_window_pushback_controller_;

  std::unique_ptr<SendSideBandwidthEstimation> bandwidth_estimation_;
  std::unique_ptr<AlrDetector> alr_detector_;
  std::unique_ptr<ProbeBitrateEstimator> probe_bitrate_estimator_;
  std::unique_ptr<DelayBasedBwe> delay_based_bwe_;
  std::unique_ptr<AcknowledgedBitrateEstimatorInterface>
      acknowledged_bitrate_estimator_;

  std::optional<NetworkControllerConfig> initial_config_;

  DataRate min_target_rate_ = DataRate::Zero();
  DataRate min_data_rate_ = DataRate::Zero();
  DataRate max_data_rate_ = DataRate::PlusInfinity();
  std::optional<DataRate> starting_rate_;

  bool first_packet_sent_ = false;

  std::optional<NetworkStateEstimate> estimate_;

  Timestamp next_loss_update_ = Timestamp::MinusInfinity();
  int lost_packets_since_last_loss_update_ = 0;
  int expected_packets_since_last_loss_update_ = 0;

  std::deque<int64_t> feedback_max_rtts_;

  DataRate last_loss_based_target_rate_;
  DataRate last_pushback_target_rate_ = DataRate::Zero();
  DataRate last_stable_target_rate_;
  LossBasedState last_loss_base_state_;

  std::optional<uint8_t> last_estimated_fraction_loss_ = 0;
  TimeDelta last_estimated_round_trip_time_ = TimeDelta::PlusInfinity();

  double pacing_factor_;
  DataRate min_total_allocated_bitrate_;
  DataRate max_padding_rate_;

  bool previously_in_alr_ = false;
  bool last_reported_in_alr_ = false;
  bool network_available_ = false;
  bool relay_path_ = false;

  struct PendingProbe {
    int id;
    DataRate bitrate;
    DataRate reference;
    Timestamp deadline;
  };
  std::optional<PendingProbe> pending_probe_;
  int last_settled_probe_id_ = -1;

  std::optional<DataSize> current_data_window_;
};
}  // namespace minirtc

#endif
