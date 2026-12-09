#pragma once

#include <p2premote/plugin_protocol.h>

#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace p2premote {

inline constexpr std::string_view lan_file_tls_upgrade = "start_file_tls";
inline constexpr std::string_view lan_file_trust_flag = "\nfile-tcp";
inline constexpr std::string_view lan_file_trust_control = "control-file-tcp";
inline constexpr std::size_t lan_file_batch = 8;

inline bool IsLanFileFrame(std::string_view frame) noexcept {
    return !frame.empty() && frame.front() == plugin_frame_version;
}

inline bool IsFileTransferPacket(const PluginPacket& packet) noexcept {
    return packet.id == "file-transfer";
}

inline bool IsFileTransferFrame(std::string_view frame) noexcept {
    const auto packet = DecodePluginPacket(frame);
    return packet && IsFileTransferPacket(*packet);
}

// A queue shared by one authorized peer and its file plugin worker.
class LanFileChannel {
public:
    bool Send(std::string_view frame) {
        if (!IsLanFileFrame(frame) || frame.size() > plugin_frame_limit) return false;
        const std::lock_guard lock(mutex_);
        if (closed_ || outgoing_.size() >= max_queued_frames) return false;
        outgoing_.emplace_back(frame);
        return true;
    }

    std::string Take() {
        const std::lock_guard lock(mutex_);
        if (outgoing_.empty()) return {};
        auto frame = std::move(outgoing_.front());
        outgoing_.pop_front();
        return frame;
    }

    void Close() {
        const std::lock_guard lock(mutex_);
        closed_ = true;
        outgoing_.clear();
    }

private:
    static constexpr std::size_t max_queued_frames = 64;
    std::mutex mutex_;
    std::deque<std::string> outgoing_;
    bool closed_{};
};

} // namespace p2premote
