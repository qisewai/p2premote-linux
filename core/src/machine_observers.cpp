#include "machine_observers.h"

#include "qpc.h"
#include "signal_socket.h"

namespace p2premote {
namespace {

constexpr std::size_t max_observers = 3;
constexpr ULONGLONG auth_timeout_ms = 10'000;
constexpr ULONGLONG negotiation_timeout_ms = 25'000;
constexpr ULONGLONG frame_interval_ms = 1000 / 15;
constexpr ULONGLONG static_refresh_ms = 500;
constexpr int observer_bitrate = 4'000'000;

void Send(ISignalTransport& signal, const std::string& id, std::string_view kind, std::string_view payload = {}) {
    std::string body = id;
    body += '\n';
    body += kind;
    body += '\n';
    body += payload;
    signal.Send("observer", std::move(body));
}

void Stop(ISignalTransport& signal, const std::string& id) noexcept {
    try { Send(signal, id, "stop"); } catch (...) {}
}

} // namespace

void MachineObservers::Receive(std::string_view body, ISignalTransport& signal, MachineHostAuth& auth,
    std::string_view number, const ConnectionOptions& connection, ID3D11Device* device) {
    const auto separator = body.find('\n');
    if (separator == std::string_view::npos || !ValidMachineNonce(body.substr(0, separator))) return;
    const std::string id(body.substr(0, separator));
    body.remove_prefix(separator + 1);
    const auto kind_end = body.find('\n');
    if (kind_end == std::string_view::npos) return;
    const auto kind = body.substr(0, kind_end);
    const auto payload = body.substr(kind_end + 1);
    try {
        if (kind == "ended") {
            viewers_.erase(id);
            return;
        }
        if (kind == "machine_verify") {
            if (viewers_.size() >= max_observers || viewers_.contains(id) ||
                payload.substr(0, payload.find('\n')) != id ||
                !auth.Verify(number, payload, connection.machine_code, connection.machine_code_expires_at)) {
                Send(signal, id, "machine_deny", id);
                return;
            }
            viewers_.try_emplace(id).first->second.deadline = GetTickCount64() + auth_timeout_ms;
            Send(signal, id, "machine_allow", id);
            return;
        }
        const auto it = viewers_.find(id);
        if (it == viewers_.end()) {
            Stop(signal, id);
            return;
        }
        auto& viewer = it->second;
        if ((kind == "request" || kind == "request_browser") && !viewer.rtc && GetTickCount64() < viewer.deadline) {
            auto options = connection;
            options.ice_servers = ParseMachineIce(payload, options.relay_only);
            ApplyIceOverrides(options, options.stun_override, options.stun_only);
            if (options.ice_servers.empty()) {
                viewers_.erase(it);
                Stop(signal, id);
                return;
            }
            viewer.events = std::make_shared<StreamEvents>();
            viewer.rtc = std::make_unique<MiniRtcCall>(true, viewer.events, options, false,
                30, device, nullptr, false, kind == "request_browser");
            viewer.deadline = GetTickCount64() + negotiation_timeout_ms;
            Send(signal, id, "accept", "view");
            return;
        }
        if (kind == "minirtc" && viewer.rtc) {
            viewer.rtc->ReceiveSignal(std::string(payload));
            return;
        }
        viewers_.erase(it);
        Stop(signal, id);
    } catch (...) {
        viewers_.erase(id);
        Stop(signal, id);
    }
}

void MachineObservers::ProcessEvents(ISignalTransport& signal) {
    const auto now = GetTickCount64();
    for (auto it = viewers_.begin(); it != viewers_.end();) {
        auto& [id, viewer] = *it;
        bool failed = viewer.failed || (!viewer.connected && now >= viewer.deadline);
        try {
            if (!failed && viewer.events) {
                for (auto& event : viewer.events->Drain()) {
                    switch (event.type) {
                    case StreamEventType::minirtc_signal:
                        if (MiniRtcCall::IsSessionSignal(event.payload)) Send(signal, id, "minirtc", event.payload);
                        break;
                    case StreamEventType::connected:
                        viewer.connected = true;
                        viewer.rtc->SetVideoBitrate(observer_bitrate);
                        break;
                    case StreamEventType::media_lost:
                    case StreamEventType::error:
                        failed = true;
                        break;
                    default:
                        break;
                    }
                    if (failed) break;
                }
            }
        } catch (...) {
            failed = true;
        }
        if (failed) {
            Stop(signal, id);
            it = viewers_.erase(it);
        } else {
            ++it;
        }
    }
}

void MachineObservers::SetFrame(std::shared_ptr<Nv12Frame> frame, std::int64_t capture_qpc) {
    frame_ = std::move(frame);
    capture_qpc_ = capture_qpc;
    ++frame_number_;
}

void MachineObservers::ClearFrame() {
    frame_.reset();
    for (auto& [id, viewer] : viewers_) {
        if (viewer.rtc) viewer.rtc->PauseVideo();
    }
}

void MachineObservers::Submit() {
    if (!frame_) return;
    const auto now = GetTickCount64();
    for (auto& [id, viewer] : viewers_) {
        if (!viewer.connected || viewer.failed) continue;
        const bool new_frame = viewer.last_frame != frame_number_;
        const auto interval = new_frame ? frame_interval_ms : static_refresh_ms;
        if (now - viewer.last_submit < interval) continue;
        try {
            viewer.rtc->Submit(*frame_, new_frame ? capture_qpc_ : QpcNow());
        } catch (...) {
            viewer.failed = true;
        }
        viewer.last_frame = frame_number_;
        viewer.last_submit = now;
    }
}

} // namespace p2premote
