#pragma once

#include "minirtc_call.h"

#include <p2premote/machine_auth.h>

#include <unordered_map>

namespace p2premote {

class ISignalTransport;

class MachineObservers {
public:
    void Receive(std::string_view payload, ISignalTransport& signal, MachineHostAuth& auth,
        std::string_view number, const ConnectionOptions& connection, ID3D11Device* device);
    void ProcessEvents(ISignalTransport& signal);
    void SetFrame(std::shared_ptr<Nv12Frame> frame, std::int64_t capture_qpc);
    void ClearFrame();
    void Submit();

private:
    struct Viewer {
        ULONGLONG deadline{};
        std::shared_ptr<StreamEvents> events;
        std::unique_ptr<MiniRtcCall> rtc;
        bool connected{};
        bool failed{};
        std::uint64_t last_frame{};
        ULONGLONG last_submit{};
    };

    std::unordered_map<std::string, Viewer> viewers_;
    std::shared_ptr<Nv12Frame> frame_;
    std::int64_t capture_qpc_{};
    std::uint64_t frame_number_{};
};

} // namespace p2premote
