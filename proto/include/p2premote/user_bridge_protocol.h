#pragma once

#include <p2premote/plugin_protocol.h>

#include <array>
#include <cstdint>

namespace p2premote {

inline constexpr std::array<std::string_view, 4> user_session_plugins{
    "file-transfer", "clipboard-sync", "file-clipboard", "keyboard-sync"};
inline constexpr std::size_t user_bridge_frame_limit = 1 + plugin_frame_limit;
inline constexpr std::size_t user_bridge_queue_frames = 256;
inline constexpr std::size_t user_bridge_queue_bytes = 2 * 1024 * 1024;

inline constexpr bool IsUserSessionPlugin(std::string_view id) noexcept {
    for (const auto plugin : user_session_plugins) {
        if (plugin == id) return true;
    }
    return false;
}

inline constexpr bool UserSessionPluginNeedsUnlock(std::string_view id) noexcept {
    return IsUserSessionPlugin(id) && id != "file-transfer";
}

enum class UserBridgeTag : std::uint8_t { plugin_frame = 1, lock_state = 2, agent_ready = 3 };

struct UserBridgeFrame {
    UserBridgeTag tag;
    std::string_view body;
};

inline std::optional<UserBridgeFrame> DecodeUserBridgeFrame(std::string_view bytes) noexcept {
    if (bytes.empty() || bytes.size() > user_bridge_frame_limit) return {};
    const auto tag = static_cast<UserBridgeTag>(bytes.front());
    const auto body = bytes.substr(1);
    switch (tag) {
    case UserBridgeTag::plugin_frame:
        if (const auto packet = DecodePluginPacket(body); !packet || !IsUserSessionPlugin(packet->id)) return {};
        break;
    case UserBridgeTag::lock_state:
        if (body.size() != 1 || (body[0] != 0 && body[0] != 1)) return {};
        break;
    case UserBridgeTag::agent_ready: {
        auto remaining = body;
        unsigned seen{};
        while (!remaining.empty()) {
            const auto comma = remaining.find(',');
            const auto id = remaining.substr(0, comma);
            unsigned bit = 1;
            for (const auto plugin : user_session_plugins) {
                if (plugin == id) break;
                bit <<= 1;
            }
            if (bit == (1u << user_session_plugins.size()) || (seen & bit)) return {};
            seen |= bit;
            if (comma == std::string_view::npos) break;
            remaining.remove_prefix(comma + 1);
            if (remaining.empty()) return {};
        }
        break;
    }
    default:
        return {};
    }
    return UserBridgeFrame{tag, body};
}

inline std::string EncodeUserBridgeFrame(UserBridgeTag tag, std::string_view body) {
    return std::string(1, static_cast<char>(tag)).append(body);
}

inline std::string EncodeUserBridgeLock(bool unlocked) {
    return EncodeUserBridgeFrame(UserBridgeTag::lock_state, unlocked ? std::string_view("\1", 1)
                                                                    : std::string_view("\0", 1));
}

using UserBridgeLength = std::array<char, 4>;

inline UserBridgeLength EncodeUserBridgeLength(std::size_t size) noexcept {
    return {static_cast<char>(size & 0xff), static_cast<char>((size >> 8) & 0xff),
        static_cast<char>((size >> 16) & 0xff), static_cast<char>((size >> 24) & 0xff)};
}

inline std::optional<std::size_t> DecodeUserBridgeLength(const UserBridgeLength& bytes) noexcept {
    std::uint32_t size{};
    for (unsigned i = 0; i < bytes.size(); ++i) {
        size |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
    }
    if (!size || size > user_bridge_frame_limit) return {};
    return size;
}

enum class UserBridgeError { no_user_logged_in, desktop_locked, plugin_disabled, agent_offline, user_logged_out };

inline constexpr std::string_view UserBridgeErrorCode(UserBridgeError error) noexcept {
    switch (error) {
    case UserBridgeError::no_user_logged_in: return "no_user_logged_in";
    case UserBridgeError::desktop_locked: return "desktop_locked";
    case UserBridgeError::plugin_disabled: return "plugin_disabled";
    case UserBridgeError::agent_offline: return "agent_offline";
    case UserBridgeError::user_logged_out: return "user_logged_out";
    }
    return {};
}

inline bool IsUserBridgeRequest(const PluginPacket& packet) noexcept {
    if (!IsUserSessionPlugin(packet.id)) return false;
    const auto type = packet.type;
    if (type == "hello") return true;
    if (packet.id == "file-transfer") {
        return type == "roots_req" || type == "list_req" || type == "list" || type == "mkdir_req" ||
            type == "up_open" || type == "up_end" || type == "dn_open";
    }
    if (packet.id == "file-clipboard") return type == "offer" || type == "read";
    if (packet.id == "clipboard-sync") {
        return type == "text" || type == "manual_hello" || type == "read_text" || type == "write_text" || type == "watch_copy";
    }
    return type == "state";
}

inline std::optional<std::string> EncodeUserBridgeError(std::string_view id, UserBridgeError error) {
    if (!IsUserSessionPlugin(id)) return {};
    return EncodePluginPacket({id, "unavailable", UserBridgeErrorCode(error)});
}

inline bool UserBridgeReadyContains(std::string_view list, std::string_view id) noexcept {
    while (!list.empty()) {
        const auto comma = list.find(',');
        if (list.substr(0, comma) == id) return true;
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

} // namespace p2premote
