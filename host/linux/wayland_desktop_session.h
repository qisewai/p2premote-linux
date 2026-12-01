#pragma once

#include "desktop_session.h"
#include "latest_frame_slot.h"

#include <atomic>
#include <deque>
#include <thread>
#include <variant>

namespace p2premote::linux_host {

std::optional<DesktopTarget> CurrentWaylandDesktop();

class WaylandDesktopSession final : public DesktopSession, public InputSink {
public:
    ~WaylandDesktopSession() override { Stop(); }

    bool Start() override;
    void Stop() noexcept override;
    bool WaitForActivity(std::chrono::microseconds timeout, std::stop_token stop) override;
    std::optional<VideoFrameView> AcquireLatestFrame() override;
    bool IsFrameCurrent(const VideoFrameView& frame) const override;
    std::optional<CursorUpdate> PollCursor(bool) override { return {}; }
    void MarkFrameSent(const VideoFrameView&) override {}
    DesktopSessionState State() const override { return state_.load(std::memory_order_acquire); }
    DesktopTarget Target() const override;
    const DesktopTarget* BoundLogin() const noexcept override { return &target_; }
    DesktopCapabilities Capabilities() const override { return {true, IsAvailable(), true, true}; }
    InputSink* Input() noexcept override { return this; }
    std::string Describe() const override { return "Wayland Portal + PipeWire"; }

    bool IsAvailable() const noexcept override;
    void WakeDisplay() noexcept override {}
    void Apply(const InputPacket& packet) noexcept override;
    void ApplyCommand(const InputCommand& command) noexcept override;
    void ReleaseAll() noexcept override;

private:
    using PendingInput = std::variant<InputPacket, InputCommand>;
    void Run(std::stop_token stop);
    void Queue(const auto& input) noexcept;

    DesktopTarget target_;
    LatestFrameSlot frames_;
    std::atomic<DesktopSessionState> state_{DesktopSessionState::idle};
    std::atomic_bool control_{false};
    std::mutex input_mutex_;
    std::condition_variable_any input_ready_;
    std::deque<PendingInput> pending_;
    std::atomic_uint64_t input_generation_{};
    bool release_pending_{};
    std::jthread worker_;
};

} // namespace p2premote::linux_host
