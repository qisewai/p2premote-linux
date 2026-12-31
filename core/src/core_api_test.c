#include <p2premote/core_api.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int check(int condition, const char* description) {
    if (!condition) fprintf(stderr, "%s\n", description);
    return condition;
}

static void fullscreen_requested(void* context) {
    ++*(int*)context;
}

int main(void) {
    if (!check(p2p_core_abi_version() == P2P_CORE_ABI_VERSION, "ABI version mismatch")) return 1;
    int passed = 1;
    {
        p2p_ui_command ui_cmd = {0};
        p2p_stream_notice_v1 notice = {0};
        p2p_audio_options_v1 audio = {1, 0, 1.0f, 1};
        passed &= check(p2p_stream_poll_ui_command(NULL, &ui_cmd) == P2P_ERROR, "Null stream poll accepted")
            && check(p2p_stream_poll_notice(NULL, &notice) == P2P_ERROR, "Null stream notice poll accepted")
            && check(p2p_stream_send_ui_event(NULL, 1, "btn", "click", "{}") == P2P_ERROR, "Null stream UI event accepted")
            && check(p2p_stream_set_audio(NULL, &audio) == P2P_ERROR, "Null stream audio options accepted")
            && check(p2p_stream_tunnel_supported(NULL) == 0, "Null stream tunnel supported")
            && check(p2p_stream_tunnel_add(NULL, 0, 8080, "TCP", NULL) == 0, "Null stream tunnel add accepted")
            && check(p2p_stream_tunnel_remove(NULL, 1) == P2P_ERROR, "Null stream tunnel remove accepted")
            && check(p2p_stream_tunnel_read(NULL) == 0, "Null stream tunnel read non-zero");
    }
    {
        p2p_lan_options_v2 bad_lan = {"127.0.0.1", P2P_LAN_DEFAULT_PORT, "123", 1, NULL, NULL};
        p2p_lan_scanner* scanner = p2p_lan_scanner_create();
        passed &= check(p2p_stream_create_lan_v2(1, NULL, NULL) == NULL, "Null LAN options accepted")
            && check(p2p_stream_create_lan_v2(1, NULL, &bad_lan) == NULL, "Short LAN access code accepted")
            && check(p2p_lan_local_addresses() != NULL, "Local LAN addresses returned NULL")
            && check(scanner != NULL, "LAN scanner creation failed");
        p2p_lan_scanner_destroy(scanner);
    }
    {
        p2p_lan_options_v2 lan = {"127.0.0.1", P2P_LAN_DEFAULT_PORT, "test-code", 0, NULL, NULL};
        const p2p_render_target_v2 unsupported = {P2P_RENDER_TARGET_QT_VIDEO_SURFACE, 1, NULL, NULL};
        passed &= check(p2p_stream_create_lan_v2(0, &unsupported, &lan) == NULL,
            "Accepted a renderer from a different platform");
        HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 100, 100, NULL, NULL, NULL, NULL);
        int requests = 0;
        const p2p_render_target_v2 renderer = {
            P2P_RENDER_TARGET_WIN32_WINDOW, (uintptr_t)parent, fullscreen_requested, &requests};
        p2p_stream* stream = parent ? p2p_stream_create_lan_v2(0, &renderer, &lan) : NULL;
        if (check(stream != NULL, "Could not create a stream with a typed renderer")) {
            p2p_stream_events_v2 events = {0};
            p2p_stream_snapshot_v2 snapshot = {0};
            HWND child = FindWindowExW(parent, NULL, L"STATIC", NULL);
            if (child) SendMessageW(child, WM_KEYDOWN, VK_F11, 0);
            p2p_stream_notice_v1 notice = {0};
            passed &= check(requests == 1, "Typed renderer did not receive its fullscreen callback")
                && check(p2p_stream_poll_events(stream, &events) == P2P_OK && events.state == P2P_IDLE,
                    "Idle stream poll failed")
                && check(p2p_stream_poll_notice(stream, &notice) == P2P_PENDING && !notice.text, "Idle stream had a notice")
                && check(p2p_stream_stop_v2(stream, "关闭连接 😀") == P2P_OK, "UTF-8 stop failed")
                && check(p2p_stream_snapshot_v2_read(stream, &snapshot) == P2P_OK &&
                    strcmp(snapshot.status, "关闭连接 😀") == 0, "UTF-8 status did not round-trip")
                && check(p2p_stream_tunnel_supported(stream) == 0, "Idle stream reported tunnel supported")
                && check(p2p_stream_tunnel_read(stream) == 0, "Idle stream had tunnel rules")
                && check(p2p_stream_tunnel_add_at(stream, "0.0.0.0", 0, "::1", 8080, "TCP", NULL) == 0, "Idle stream allowed tunnel add")
                && check(p2p_stream_tunnel_remove(stream, 1) == P2P_ERROR, "Idle stream removed missing tunnel");
            p2p_stream_destroy(stream);
        } else {
            passed = 0;
        }
        if (parent) DestroyWindow(parent);
    }
    return passed ? 0 : 1;
}
