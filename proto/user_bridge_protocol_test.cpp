#include <p2premote/user_bridge_protocol.h>

#include <cstdlib>
#include <iostream>

using namespace p2premote;

void Check(bool condition, const char* message) {
    if (condition) return;
    std::cerr << message << '\n';
    std::exit(1);
}

int main() {
    for (const auto id : user_session_plugins) Check(IsUserSessionPlugin(id), "Missing session plugin");
    Check(!IsUserSessionPlugin("port-forward") && !IsUserSessionPlugin("_workspace"), "Routed a service channel");

    std::string payload(plugin_frame_limit - 8 - std::string_view("file-transfer").size() - 7, '\0');
    payload.back() = '\xff';
    const auto plugin = EncodePluginPacket({"file-transfer", "up_data", payload});
    Check(plugin && plugin->size() == plugin_frame_limit, "Could not prepare largest plugin frame");
    const auto bytes = EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, *plugin);
    const auto frame = DecodeUserBridgeFrame(bytes);
    Check(frame && frame->tag == UserBridgeTag::plugin_frame && frame->body == *plugin, "Changed plugin packet bytes");
    Check(!DecodeUserBridgeFrame(bytes + 'x') && !DecodeUserBridgeFrame(bytes.substr(0, bytes.size() - 1)),
        "Accepted an oversized or truncated plugin frame");

    const UserBridgeLength expected{1, 0, 1, 0};
    Check(EncodeUserBridgeLength(bytes.size()) == expected && DecodeUserBridgeLength(expected) == bytes.size(),
        "Windows length prefix must be little endian");
    Check(!DecodeUserBridgeLength({0, 0, 0, 0}) && !DecodeUserBridgeLength({2, 0, 1, 0}), "Accepted invalid pipe length");

    for (const bool unlocked : {false, true}) {
        const auto lock_bytes = EncodeUserBridgeLock(unlocked);
        const auto lock = DecodeUserBridgeFrame(lock_bytes);
        Check(lock && lock->tag == UserBridgeTag::lock_state && lock->body.front() == unlocked, "Lock flag changed");
    }
    for (auto bad : {"\x02", "\x02\x02", "\x04", "\x03" "file-transfer,", "\x03" "file-transfer,file-transfer",
            "\x03" "port-forward"}) {
        Check(!DecodeUserBridgeFrame(bad), "Accepted malformed bridge tag or body");
    }
    for (auto good : {"\x03", "\x03" "file-transfer,keyboard-sync"}) {
        Check(DecodeUserBridgeFrame(good).has_value(), "Rejected valid list of loaded plugins");
    }
    Check(UserBridgeReadyContains("file-transfer,keyboard-sync", "keyboard-sync") &&
        !UserBridgeReadyContains("file-transfer,keyboard-sync", "keyboard"), "Registration matching was not exact");

    constexpr std::array reasons{UserBridgeError::no_user_logged_in, UserBridgeError::desktop_locked,
        UserBridgeError::plugin_disabled, UserBridgeError::agent_offline, UserBridgeError::user_logged_out};
    for (const auto reason : reasons) {
        const auto error = EncodeUserBridgeError("file-transfer", reason);
        const auto packet = DecodePluginPacket(*error);
        Check(packet && packet->type == "unavailable" && packet->payload == UserBridgeErrorCode(reason) &&
            !packet->payload.empty() && !IsUserBridgeRequest(*packet), "Changed error wire shape or allowed a response loop");
    }
    Check(IsUserBridgeRequest({"file-transfer", "list_req", ""}) &&
        !IsUserBridgeRequest({"file-transfer", "up_data", ""}) && !IsUserBridgeRequest({"file-clipboard", "data", ""}),
        "An upload or clipboard data frame must not generate an error reply");
    for (const auto type : {"manual_hello", "read_text", "write_text", "watch_copy"}) {
        Check(IsUserBridgeRequest({"clipboard-sync", type, ""}), "Browser clipboard requests need explicit bridge failures");
    }
    Check(!IsUserBridgeRequest({"clipboard-sync", "text_written", ""}), "Browser clipboard replies must not generate errors");
    Check(!IsUserBridgeRequest({"clipboard-sync", "copy_armed", "1\n"}), "Browser copy acknowledgements must not generate errors");
}
