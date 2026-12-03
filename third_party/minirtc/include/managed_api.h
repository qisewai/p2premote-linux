#pragma once

#include "minirtc.h"

namespace p2premote::native_minirtc {

using SendSignal = void (*)(const char*, size_t, void*) noexcept;

struct Api {
    unsigned version;
    decltype(&CreatePeer) create;
    decltype(&DestroyPeer) destroy;
    decltype(&AddVideoStream) add_video;
    decltype(&AddDataStream) add_data;
    int (*init)(PeerPtr*, SendSignal, void*);
    int (*receive_signal)(PeerPtr*, const char*, size_t);
    decltype(&JoinConnection) join;
    decltype(&SendVideoFrame) send_video;
    decltype(&SendDataFrame) send_data;
    decltype(&SendReliableDataFrame) send_reliable;
    decltype(&UpdateVideoBitrateLimit) set_bitrate;
};

inline constexpr unsigned abi_version = 5;
inline constexpr unsigned desktop_refresh_api_version = 6;
inline constexpr unsigned desktop_refinement_api_version = 7;
inline constexpr unsigned desktop_adaptive_refinement_api_version = 8;
inline constexpr unsigned desktop_repeat_api_version = 9;
using GetApi = const Api* (*)(unsigned);

// The base table remains usable by clients that only need version 5.
struct DesktopRefreshApi : Api {
    decltype(&SendVideoFrame) send_refresh;
};

struct DesktopRefinementApi : Api {
    int (*send_refinement)(PeerPtr*, const MiniRtcVideoFrame*, const char*, unsigned attempt,
        bool allow_keyframe, unsigned remaining_ms);
};

struct DesktopAdaptiveRefinementApi : DesktopRefinementApi {
    int (*send_adaptive_refinement)(PeerPtr*, const MiniRtcVideoFrame*, const char*, unsigned attempt,
        bool allow_keyframe, unsigned remaining_ms, bool allow_for_high_compression);
};

struct DesktopRepeatApi : Api {
    // Returns zero when queued and positive when the transport is busy.
    decltype(&SendVideoFrame) send_repeat;
};

class DesktopRefinementSender {
public:
    DesktopRefinementSender() = default;
    explicit DesktopRefinementSender(GetApi get_api)
        : refinement_(static_cast<const DesktopRefinementApi*>(get_api(desktop_refinement_api_version))),
          adaptive_(static_cast<const DesktopAdaptiveRefinementApi*>(get_api(desktop_adaptive_refinement_api_version))) {}

    explicit operator bool() const noexcept { return adaptive_ || refinement_; }

    int Send(PeerPtr* peer, const MiniRtcVideoFrame* frame, const char* stream_id, unsigned attempt,
        bool allow_keyframe, unsigned remaining_ms, bool allow_for_high_compression) const {
        if (adaptive_) {
            return adaptive_->send_adaptive_refinement(peer, frame, stream_id, attempt,
                allow_keyframe, remaining_ms, allow_for_high_compression);
        }
        if (!refinement_ || attempt > 2) return -1;
        return refinement_->send_refinement(peer, frame, stream_id, attempt, allow_keyframe, remaining_ms);
    }

private:
    const DesktopRefinementApi* refinement_{};
    const DesktopAdaptiveRefinementApi* adaptive_{};
};

} // namespace p2premote::native_minirtc

#ifndef _WIN32
extern "C" const p2premote::native_minirtc::Api* P2PRemoteMiniRtcApi(unsigned version);
#endif
