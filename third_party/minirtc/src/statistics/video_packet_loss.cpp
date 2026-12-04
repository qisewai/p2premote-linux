#include "video_packet_loss.h"

#include <iterator>

namespace minirtc {

void VideoPacketLoss::OnPacket(uint32_t ssrc, uint16_t sequence,
                               Clock::time_point arrival) {
  const auto [it, inserted] = streams_.try_emplace(ssrc);
  auto& stream = it->second;
  if (inserted) {
    stream.highest = sequence;
    stream.reported_through = stream.highest - 1;
    stream.arrivals.push_back({stream.highest, arrival});
    return;
  }

  const auto offset = static_cast<uint16_t>(
      sequence - static_cast<uint16_t>(stream.highest));
  const int64_t unwrapped = stream.highest +
      (offset < 0x8000 ? static_cast<int>(offset) : offset - 0x10000);
  if (unwrapped > stream.highest) {
    if (unwrapped > stream.highest + 1) {
      stream.missing.emplace(stream.highest + 1, unwrapped);
    }
    stream.highest = unwrapped;
    stream.arrivals.push_back({unwrapped, arrival});
    return;
  }

  const auto next = stream.missing.upper_bound(unwrapped);
  if (next == stream.missing.begin()) return;
  const auto gap = std::prev(next);
  if (unwrapped >= gap->second) return;

  const auto [begin, end] = *gap;
  stream.missing.erase(gap);
  if (begin < unwrapped) stream.missing.emplace(begin, unwrapped);
  if (unwrapped + 1 < end) stream.missing.emplace(unwrapped + 1, end);
}

VideoPacketLoss::Sample VideoPacketLoss::TakeSample(Clock::time_point now) {
  // Give gaps near the report boundary time to be filled by reordered packets.
  const auto cutoff = now - std::chrono::milliseconds(100);
  Sample sample;
  for (auto& entry : streams_) {
    auto& stream = entry.second;
    auto end = stream.reported_through;
    while (!stream.arrivals.empty() && stream.arrivals.front().time <= cutoff) {
      end = stream.arrivals.front().sequence;
      stream.arrivals.pop_front();
    }
    sample.expected += end - stream.reported_through;
    stream.reported_through = end;

    // Each gap ends at the packet that revealed it, so it fits in one report.
    auto gap = stream.missing.begin();
    while (gap != stream.missing.end() && gap->first <= end) {
      sample.lost += gap->second - gap->first;
      gap = stream.missing.erase(gap);
    }
  }
  return sample;
}

}  // namespace minirtc
