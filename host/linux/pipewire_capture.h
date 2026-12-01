#pragma once

#include "latest_frame_slot.h"

#include <atomic>
#include <functional>
#include <pipewire/pipewire.h>
#include <spa/param/video/raw.h>

namespace p2premote::linux_host {

class PipeWireCapture {
public:
    using CursorCallback = std::function<void(const spa_meta&)>;
    static constexpr int cursor_bitmap_limit = 256;

    explicit PipeWireCapture(LatestFrameSlot& frames, CursorCallback cursor = {})
        : frames_(frames), cursor_(std::move(cursor)) {}
    ~PipeWireCapture();

    // Consumes the descriptor, even when setup fails.
    bool Start(int fd, std::uint32_t node, std::uint64_t epoch);
    void Stop() noexcept;
    bool Failed() const noexcept { return failed_.load(std::memory_order_acquire); }

private:
    void FormatChanged(std::uint32_t id, const spa_pod* format);
    void Process();
    void StateChanged(pw_stream_state state);

    LatestFrameSlot& frames_;
    CursorCallback cursor_;
    pw_thread_loop* loop_{};
    pw_context* context_{};
    pw_core* core_{};
    pw_stream* stream_{};
    spa_hook listener_{};
    spa_video_info_raw format_{};
    std::uint64_t epoch_{};
    std::uint64_t sequence_{};
    bool running_{};
    std::atomic_bool failed_{false};
};

} // namespace p2premote::linux_host
