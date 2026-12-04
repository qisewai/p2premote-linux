#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>

namespace minirtc {

class VideoPacketLoss {
 public:
  using Clock = std::chrono::steady_clock;

  struct Sample {
    uint64_t expected = 0;
    uint64_t lost = 0;
  };

  void OnPacket(uint32_t ssrc, uint16_t sequence, Clock::time_point arrival);
  Sample TakeSample(Clock::time_point now);

 private:
  struct Arrival {
    int64_t sequence;
    Clock::time_point time;
  };

  struct Stream {
    int64_t highest = 0;
    int64_t reported_through = 0;
    std::deque<Arrival> arrivals;
    std::map<int64_t, int64_t> missing;  // Half-open sequence ranges.
  };

  std::map<uint32_t, Stream> streams_;
};

}  // namespace minirtc
