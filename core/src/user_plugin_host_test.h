#pragma once

#include "plugin_host.h"

#include <p2premote/user_bridge_protocol.h>

#include <chrono>
#include <stdexcept>
#include <thread>

inline void TestFileTransferUnavailable(const std::filesystem::path& packages, const std::filesystem::path& config) {
    using namespace p2premote;
    using namespace std::chrono_literals;
    struct Case { UserBridgeError reason; std::string_view message; };
    constexpr Case cases[]{
        {UserBridgeError::no_user_logged_in, "远端当前无人登录桌面"},
        {UserBridgeError::desktop_locked, "远端桌面已锁屏"},
        {UserBridgeError::plugin_disabled, "远端用户已停用文件传输插件"},
        {UserBridgeError::agent_offline, "远端用户态服务暂不可用"},
        {UserBridgeError::user_logged_out, "远端用户已注销"}
    };
    const auto wait = [](auto timeout, const auto& predicate) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        do {
            if (predicate()) return true;
            std::this_thread::sleep_for(5ms);
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };

    for (const auto& test : cases) {
        PluginHost viewer(false, [&](std::string_view bytes) {
            const auto packet = DecodePluginPacket(bytes);
            if (packet && packet->id == "file-transfer" && packet->type == "hello") {
                viewer.Receive(*EncodeUserBridgeError(packet->id, test.reason));
            }
            return true;
        }, packages, {}, config);
        viewer.SetConnected(true);
        unsigned menu_id{};
        if (!wait(3s, [&] {
            for (const auto& item : viewer.Menu()) {
                if (item.plugin_id == "file-transfer") { menu_id = item.id; return true; }
            }
            return false;
        })) throw std::runtime_error("File transfer plugin did not register a viewer menu");

        viewer.Invoke(menu_id);
        bool transfer_dialog{};
        if (!wait(1s, [&] {
            for (const auto& command : viewer.TakeUiCommands()) {
                if (command.kind == "open" && command.json.find("\"file_transfer\":true") != std::string::npos) {
                    transfer_dialog = true;
                }
                if (transfer_dialog && command.kind == "update" && command.json.find("\"file_transfer_error\"") != std::string::npos &&
                    command.json.find(test.message) != std::string::npos) return true;
            }
            return false;
        })) throw std::runtime_error("File transfer did not report " + std::string(UserBridgeErrorCode(test.reason)));
        viewer.Stop();
    }
}
