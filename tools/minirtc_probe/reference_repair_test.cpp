#include "h264_bitstream_parser.h"
#include "rtp_video_receiver.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>

using namespace minirtc;

namespace {
// The first FU-A fragment carries the Annex B IDR start used by MiniRTC.
void SendFragment(RtpVideoReceiver& receiver, uint16_t sequence, uint8_t flags) {
    uint8_t bytes[]{0x80, 96, uint8_t(sequence >> 8), uint8_t(sequence),
                    0, 0, 0, 1, 0, 0, 0, 7, 0x7c, uint8_t(flags | 5),
                    0, 0, 1, 0x65, 0x11};
    RtpPacket packet;
    if (!packet.Build(bytes, sizeof(bytes))) throw std::runtime_error("Invalid test packet");
    receiver.InsertRtpPacket(packet);
}
}

int main() {
    const uint8_t reference[]{0, 0, 0, 1, 0x67, 0x11, 0, 0, 1, 0x68, 0x11,
                              0, 0, 1, 0x65, 0x11};
    const uint8_t intra_without_idr[]{0, 0, 1, 0x67, 0x11, 0, 0, 1, 0x68, 0x11,
                                      0, 0, 1, 0x61, 0x11};
    if (!H264HasIndependentIdr(reference, sizeof(reference)) ||
        H264HasIndependentIdr(reference + 6, sizeof(reference) - 6) ||
        H264HasIndependentIdr(intra_without_idr, sizeof(intra_without_idr))) {
        std::puts("A replacement reference needs SPS, PPS and an IDR");
        return 1;
    }

    std::atomic<int64_t> time_ns{1'000'000'000};
    const auto now = [&] { return time_ns.load(); };
    auto clock = std::make_shared<SystemClock>(now, now);
    std::atomic<int> fir_count{};
    RtpVideoReceiver receiver(clock);
    receiver.SetMediaConfig(7, 8, rtp::PAYLOAD_TYPE::H264);
    receiver.SetSendDataFunc([&](const char* data, size_t size) {
        if (size >= 2 && (uint8_t(data[0]) & 31) == 4 && uint8_t(data[1]) == 206)
            ++fir_count;
        return static_cast<int>(size);
    });

    SendFragment(receiver, 65534, 0x80);
    SendFragment(receiver, 2, 0x40);
    // Run one receiver tick while the IDR still has pending NACKs.
    // This exercises the same locking path as the receive worker.
    static_cast<ThreadBase&>(receiver).Process();
    time_ns += 260'000'000;
    SendFragment(receiver, 0, 0);
    receiver.RequestKeyFrame();
    if (fir_count != 0) {
        std::puts("New middle fragment must keep the current IDR alive");
        return 1;
    }
    time_ns += 260'000'000;
    SendFragment(receiver, 0, 0);
    receiver.RequestKeyFrame();
    if (fir_count != 1) {
        std::puts("A duplicate must not extend the recovery window");
        return 1;
    }
    time_ns += 2'600'000'000;
    SendFragment(receiver, 65535, 0);
    receiver.RequestKeyFrame();
    if (fir_count != 2) {
        std::puts("A new fragment must still respect the total recovery deadline");
        return 1;
    }
    return 0;
}
