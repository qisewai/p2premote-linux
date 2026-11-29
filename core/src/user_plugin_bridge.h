#pragma once

#include <p2premote/user_bridge_protocol.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <vector>

namespace p2premote {

inline bool UserBridgeFrameNeedsUnlock(std::string_view bytes) noexcept {
    const auto frame = DecodeUserBridgeFrame(bytes);
    return frame && frame->tag == UserBridgeTag::plugin_frame &&
        UserSessionPluginNeedsUnlock(DecodePluginPacket(frame->body)->id);
}

class UserBridgeQueue {
public:
    bool Push(std::string_view frame) {
        const std::lock_guard lock(mutex_);
        if (frames_.size() >= user_bridge_queue_frames || size_ + frame.size() > user_bridge_queue_bytes) return false;
        frames_.emplace_back(frame);
        size_ += frame.size();
        return true;
    }

    std::optional<std::string> Pop() {
        const std::lock_guard lock(mutex_);
        if (frames_.empty()) return {};
        auto frame = std::move(frames_.front());
        frames_.pop_front();
        size_ -= frame.size();
        return frame;
    }

    void Clear() {
        const std::lock_guard lock(mutex_);
        frames_.clear();
        size_ = 0;
    }

    void DropDesktopFrames() {
        DropIf(UserBridgeFrameNeedsUnlock);
    }

    template<class Reject>
    void DropDesktopPackets(std::optional<std::string>& pending, const Reject& reject) {
        const auto drop = [&](std::string_view frame) {
            const auto packet = DecodePluginPacket(frame);
            if (!packet || !UserSessionPluginNeedsUnlock(packet->id)) return false;
            if (IsUserBridgeRequest(*packet)) reject(packet->id);
            return true;
        };
        if (pending && drop(*pending)) pending.reset();
        DropIf(drop);
    }

private:
    template<class Predicate>
    void DropIf(const Predicate& drop) {
        const std::lock_guard lock(mutex_);
        std::erase_if(frames_, [&](const auto& frame) {
            if (!drop(frame)) return false;
            size_ -= frame.size();
            return true;
        });
    }

    std::mutex mutex_;
    std::deque<std::string> frames_;
    std::size_t size_{};
};

class UserBridgeReplies {
public:
    bool Empty() const noexcept { return pending_.empty(); }

    void Add(std::string_view id, UserBridgeError reason) {
        if (auto reply = EncodeUserBridgeError(id, reason);
            reply && std::ranges::find(pending_, *reply) == pending_.end()) pending_.push_back(std::move(*reply));
    }

    void AddForLoaded(std::string_view ready, UserBridgeError reason) {
        for (auto id : user_session_plugins) {
            if (UserBridgeReadyContains(ready, id)) Add(id, reason);
        }
    }

    void UpdateLoaded(std::optional<std::string>& current, std::string_view loaded) {
        if (current) {
            for (auto id : user_session_plugins) {
                if (UserBridgeReadyContains(*current, id) && !UserBridgeReadyContains(loaded, id)) {
                    Add(id, UserBridgeError::plugin_disabled);
                }
            }
        }
        current.emplace(loaded);
    }

    template<class Send>
    void Flush(const Send& send) {
        while (!pending_.empty() && send(pending_.front())) pending_.pop_front();
    }

private:
    std::deque<std::string> pending_; // At most one reply per plugin and reason while the channel is full.
};

inline std::string EncodeUserBridgeReady(const std::vector<std::string>& ids) {
    std::string list;
    for (const auto& id : ids) {
        if (!IsUserSessionPlugin(id)) continue;
        if (!list.empty()) list += ',';
        list += id;
    }
    return EncodeUserBridgeFrame(UserBridgeTag::agent_ready, list);
}

inline std::optional<UserBridgeError> UserBridgePluginError(const PluginPacket& packet, bool unlocked,
    std::string_view ready) {
    if (!unlocked && UserSessionPluginNeedsUnlock(packet.id)) return UserBridgeError::desktop_locked;
    if (!UserBridgeReadyContains(ready, packet.id)) return UserBridgeError::plugin_disabled;
    return {};
}

} // namespace p2premote
