#include <p2premote/core_api.h>

#include "video_surface.h"

#include <QApplication>
#include <QTemporaryDir>

#include <cstring>
#include <iostream>
#include <memory>

namespace {
bool check(bool passed, const char* description) {
    if (!passed) std::cerr << description << '\n';
    return passed;
}
}

int main(int argc, char** argv) {
    QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    QCoreApplication::setApplicationName("p2premote-core-test");

    bool passed = check(p2p_core_abi_version() == P2P_CORE_ABI_VERSION, "ABI version mismatch");
    const p2p_lan_options_v2 lan{"127.0.0.1", P2P_LAN_DEFAULT_PORT, "test-code", 0, nullptr, nullptr};
    const p2p_render_target_v2 unsupported{P2P_RENDER_TARGET_WIN32_WINDOW, 1, nullptr, nullptr};
    passed &= check(!p2p_stream_create_lan_v2(0, &unsupported, &lan), "Accepted a renderer from a different platform");
    std::unique_ptr<p2p_stream, decltype(&p2p_stream_destroy)> stream(
        p2p_stream_create_lan_v2(0, nullptr, &lan), p2p_stream_destroy);
    p2p_stream_snapshot_v2 snapshot{};
    p2p_stream_events_v2 events{};
    p2p_stream_notice_v1 notice{};
    passed &= check(p2p_stream_poll_notice(nullptr, &notice) == P2P_ERROR &&
        p2p_stream_poll_notice(stream.get(), &notice) == P2P_PENDING && !notice.text,
        "Notice polling accepted a null stream or returned an idle notice");
    passed &= check(stream && p2p_stream_poll_events(stream.get(), &events) == P2P_OK && events.ready == 0,
        "Idle stream polled an unexpected event");
    passed &= check(stream && p2p_stream_stop_v2(stream.get(), "关闭连接 😀") == P2P_OK &&
        p2p_stream_poll_events(stream.get(), &events) == P2P_OK && (events.ready & P2P_STREAM_EVENT_SESSION) &&
        p2p_stream_snapshot_v2_read(stream.get(), &snapshot) == P2P_OK && !std::strcmp(snapshot.status, "关闭连接 😀"),
        "Stream events or UTF-8 status did not round-trip");

    p2p_tunnel_rule_v2 tunnel_rule{};
    passed &= check(p2p_stream_tunnel_supported(nullptr) == 0 &&
        p2p_stream_tunnel_supported(stream.get()) == 0 &&
        p2p_stream_tunnel_read(stream.get()) == 0 &&
        p2p_stream_tunnel_item(stream.get(), 0, &tunnel_rule) == P2P_ERROR &&
        p2p_stream_tunnel_add(nullptr, 0, 8080, "TCP", nullptr) == 0 &&
        p2p_stream_tunnel_add_at(stream.get(), "0.0.0.0", 0, "::1", 8080, "TCP", nullptr) == 0 &&
        *p2p_last_error_utf8() &&
        p2p_stream_tunnel_remove(stream.get(), 1) == P2P_ERROR,
        "Tunnel C API null/idle stream checks failed");
    return passed ? 0 : 1;
}
