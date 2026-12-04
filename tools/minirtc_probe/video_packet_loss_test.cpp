#include "video_packet_loss.h"

#include <cstdio>

namespace {

using minirtc::VideoPacketLoss;
using namespace std::chrono_literals;
const VideoPacketLoss::Clock::time_point start{};

bool Check(VideoPacketLoss::Sample sample, uint64_t expected, uint64_t lost,
           const char* message) {
  if (sample.expected == expected && sample.lost == lost) return true;
  std::fprintf(stderr, "%s: expected %llu/%llu, got %llu/%llu\n", message,
               static_cast<unsigned long long>(lost),
               static_cast<unsigned long long>(expected),
               static_cast<unsigned long long>(sample.lost),
               static_cast<unsigned long long>(sample.expected));
  return false;
}

bool TestLateArrivalFromPreviousReport() {
  VideoPacketLoss loss;
  loss.OnPacket(1, 100, start);
  loss.OnPacket(1, 102, start + 1ms);
  bool passed = Check(loss.TakeSample(start + 1s), 3, 1, "first missing packet");

  loss.OnPacket(1, 104, start + 1100ms);
  loss.OnPacket(1, 101, start + 1101ms);
  loss.OnPacket(1, 105, start + 1102ms);
  passed &= Check(loss.TakeSample(start + 2s), 3, 1, "late previous packet cannot hide the next gap");
  passed &= Check(loss.TakeSample(start + 3s), 0, 0, "idle report has no sample");
  return passed;
}

bool TestReorderingAndDuplicates() {
  VideoPacketLoss loss;
  loss.OnPacket(1, 20, start);
  loss.OnPacket(1, 24, start + 970ms);
  bool passed = Check(loss.TakeSample(start + 1s), 1, 0, "defer the new gap at the report boundary");

  loss.OnPacket(1, 22, start + 1010ms);
  loss.OnPacket(1, 22, start + 1011ms);
  loss.OnPacket(1, 24, start + 1012ms);
  loss.OnPacket(1, 23, start + 1013ms);
  passed &= Check(loss.TakeSample(start + 2s), 4, 1, "only matching arrivals fill the gap");
  return passed;
}

bool TestSequenceWrapAndIndependentStreams() {
  VideoPacketLoss loss;
  loss.OnPacket(1, 65534, start);
  loss.OnPacket(2, 0, start);
  loss.OnPacket(1, 0, start + 1ms);
  loss.OnPacket(1, 1, start + 2ms);
  loss.OnPacket(2, 2, start + 2ms);
  loss.OnPacket(1, 65535, start + 3ms);
  bool passed = Check(loss.TakeSample(start + 1s), 7, 1, "sequence wrap and independent SSRCs");

  loss.OnPacket(2, 3, start + 1100ms);
  passed &= Check(loss.TakeSample(start + 2s), 1, 0, "one in-order packet is a valid zero-loss sample");
  return passed;
}

}  // namespace

int main() {
  bool passed = TestLateArrivalFromPreviousReport();
  passed &= TestReorderingAndDuplicates();
  passed &= TestSequenceWrapAndIndependentStreams();
  if (passed) std::puts("Video packet loss checks passed");
  return passed ? 0 : 1;
}
