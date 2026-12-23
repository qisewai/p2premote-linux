#ifndef P2PREMOTE_CORE_API_H
#define P2PREMOTE_CORE_API_H

#include <stdint.h>
#include <stddef.h>

#if !defined(_WIN32)
#define P2P_CORE_API
#elif defined(P2PREMOTE_CORE_EXPORTS)
#define P2P_CORE_API __declspec(dllexport)
#else
#define P2P_CORE_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define P2P_CORE_ABI_VERSION 12u
#define P2P_LAN_DEFAULT_PORT 27887u
#define P2P_LAN_DISCOVERY_PORT 27888u

typedef struct p2p_account p2p_account;
typedef struct p2p_stream p2p_stream;
typedef struct p2p_lan_scanner p2p_lan_scanner;

enum p2p_result {
    P2P_OK = 0,
    P2P_ERROR = -1,
    P2P_LOGIN_EXPIRED = -2,
    P2P_ACCOUNT_UNAVAILABLE = -3, /* Transient failure. Retry reads or saved logins only. */
    P2P_PENDING = 1
};

enum p2p_state {
    P2P_IDLE, P2P_WAITING, P2P_APPROVAL, P2P_NEGOTIATING, P2P_STREAMING,
    P2P_RECONNECTING, P2P_STOPPED
};

enum p2p_ice_path { P2P_ICE_UNKNOWN, P2P_ICE_HOST, P2P_ICE_NAT, P2P_ICE_RELAY };
enum p2p_relay_state { P2P_RELAY_UNAVAILABLE, P2P_RELAY_DIRECT, P2P_RELAY_ACTIVE, P2P_RELAY_SWITCHING };
enum p2p_quality { P2P_720P = 1, P2P_1080P, P2P_1440P };
enum p2p_bitrate { P2P_ECONOMY = 1, P2P_AUTOMATIC, P2P_DETAIL };
enum p2p_wait_kind { P2P_WAIT_SESSION, P2P_WAIT_CAPTURE, P2P_WAIT_PRESENT, P2P_WAIT_INPUT };

typedef struct p2p_lan_peer_v1 {
    const wchar_t* id;
    const wchar_t* name;
    const wchar_t* address;
    uint16_t port;
    int32_t busy;
} p2p_lan_peer_v1;

typedef struct p2p_menu_item {
    const wchar_t* label;
    const char* plugin_id;
    const char* menu;
    const wchar_t* menu_title;
    /* Submenu labels, separated by U+001F. */
    const wchar_t* path;
    const char* section;
    uint32_t id;
    /* -1 means a plain command, 0 and 1 indicate a toggle. */
    int32_t checked, menu_order, order, toolbar_button;
} p2p_menu_item;

typedef struct p2p_ui_command {
    uint32_t dialog_id;
    /* UTF-8 command kind: "open", "update", or "close". */
    const char* kind;
    /* UTF-8 JSON payload. */
    const char* json;
} p2p_ui_command;

typedef struct p2p_audio_options_v1 {
    int32_t speaker_enabled;
    int32_t mic_enabled;
    /* Linear speaker gain in [0.0, 1.0]. */
    float speaker_volume;
    /* When the host has no virtual cable sink, play incoming mic audio on host speakers. */
    int32_t mic_speaker_fallback;
} p2p_audio_options_v1;

enum p2p_video_color { P2P_COLOR_STANDARD = 1, P2P_COLOR_TRUE, P2P_COLOR_HDR };

typedef struct p2p_stream_media_state_v1 {
    /* Bit (p2p_video_color - 1) is set for each supported color. */
    uint32_t colors_at_30_fps;
    uint32_t colors_at_60_fps;
    uint32_t applied_bitrate_bps;
    uint32_t applied_fps;
    uint32_t applied_color;
} p2p_stream_media_state_v1;

/*
 * Use the default C calling convention. char strings use UTF-8.
 * Use each handle from its creating thread and release it with its DLL destroy function.
 * Input pointers need only remain valid for the call. Returned pointers are borrowed.
 */
P2P_CORE_API uint32_t p2p_core_abi_version(void);

P2P_CORE_API p2p_account* p2p_account_create(void);
P2P_CORE_API void p2p_account_destroy(p2p_account* account);
/* The account event is a manual-reset HANDLE, valid until account destruction. */
P2P_CORE_API void* p2p_account_event(const p2p_account* account);
/* A Windows receive service binds to an already registered installation. */
P2P_CORE_API int32_t p2p_account_service_login_v2(p2p_account* account, const wchar_t* server,
    const wchar_t* user, const wchar_t* password, const wchar_t* installation_id, const wchar_t* device_id,
    int32_t relay_only);
P2P_CORE_API int32_t p2p_account_refresh(p2p_account* account);
P2P_CORE_API int32_t p2p_account_add_local_device(p2p_account* account);
P2P_CORE_API int32_t p2p_account_logout(p2p_account* account);
P2P_CORE_API void p2p_account_cancel(p2p_account* account);
/* Login and device registration are independent. An unregistered installation has no device ID. */
P2P_CORE_API int32_t p2p_account_signed_in(const p2p_account* account);
P2P_CORE_API size_t p2p_account_device_count(const p2p_account* account);

P2P_CORE_API p2p_lan_scanner* p2p_lan_scanner_create(void);
P2P_CORE_API void p2p_lan_scanner_destroy(p2p_lan_scanner* scanner);
P2P_CORE_API int32_t p2p_lan_scanner_probe(p2p_lan_scanner* scanner);
P2P_CORE_API size_t p2p_lan_scanner_read(p2p_lan_scanner* scanner);
P2P_CORE_API int32_t p2p_lan_scanner_peer(const p2p_lan_scanner* scanner, size_t index, p2p_lan_peer_v1* peer);
/* Borrowed nine-digit number for discovery and display until the next scanner read. */
P2P_CORE_API const char* p2p_lan_scanner_peer_number(const p2p_lan_scanner* scanner, size_t index);
/* Thread-local borrowed string listing comma-separated local IPv4 LAN addresses. */
P2P_CORE_API const wchar_t* p2p_lan_local_addresses(void);
P2P_CORE_API void p2p_stream_destroy(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_start(p2p_stream* stream, void* monitor, uint32_t fps);
P2P_CORE_API int32_t p2p_stream_approve(p2p_stream* stream, int32_t desktop);
P2P_CORE_API int32_t p2p_stream_quality(p2p_stream* stream, uint32_t quality);
P2P_CORE_API int32_t p2p_stream_bitrate(p2p_stream* stream, uint32_t bitrate);
P2P_CORE_API int32_t p2p_stream_set_media(p2p_stream* stream, uint32_t bitrate_bps, uint32_t fps, uint32_t color);
P2P_CORE_API int32_t p2p_stream_set_media_v2(p2p_stream* stream, uint32_t bitrate_bps, uint32_t fps, uint32_t color,
    int32_t automatic);
P2P_CORE_API int32_t p2p_stream_read_media(const p2p_stream* stream, p2p_stream_media_state_v1* state);
P2P_CORE_API int32_t p2p_stream_relay_state(const p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_toggle_relay(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_set_audio(p2p_stream* stream, const p2p_audio_options_v1* options);
P2P_CORE_API int32_t p2p_stream_resize(p2p_stream* stream, int32_t drawable);
P2P_CORE_API int32_t p2p_stream_display_changed(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_tick(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_poll_cursor(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_heartbeat(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_state(const p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_input_ready(const p2p_stream* stream);
/*
 * Windows HANDLE valid until the next stream operation. Duplicate it if the wait spans
 * another operation. Dispatch an activation only while that same object is still current.
 * The session event is manual-reset. Other waits may consume the signal.
 */
P2P_CORE_API void* p2p_stream_wait_handle(const p2p_stream* stream, uint32_t kind);
P2P_CORE_API int32_t p2p_stream_dispatch(p2p_stream* stream, uint32_t kind);
enum p2p_overlay_anchor {
    P2P_OVERLAY_TOP_LEFT, P2P_OVERLAY_TOP_CENTER, P2P_OVERLAY_TOP_RIGHT,
    P2P_OVERLAY_BOTTOM_LEFT, P2P_OVERLAY_BOTTOM_CENTER, P2P_OVERLAY_BOTTOM_RIGHT
};
typedef struct p2p_overlay_item_v1 {
    const wchar_t *id, *plugin_id, *title, *text;
    int32_t anchor, priority, font_size;
    uint32_t bg_rgb, text_rgb; /* 0xRRGGBB, UINT32_MAX selects the default color. */
    uint8_t opacity, monospace, visible, default_visible;
} p2p_overlay_item_v1;
/* Indexes, revision and text refer to the last read_overlays snapshot. */
P2P_CORE_API size_t p2p_stream_read_overlays(p2p_stream* stream);
P2P_CORE_API uint64_t p2p_stream_overlay_revision(const p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_overlay_item(const p2p_stream* stream, size_t index, p2p_overlay_item_v1* item);
P2P_CORE_API size_t p2p_stream_read_menu(p2p_stream* stream);
/* Menu text views expire at the next read_menu call or destruction. */
P2P_CORE_API int32_t p2p_stream_menu_item(const p2p_stream* stream, size_t index, p2p_menu_item* item);
P2P_CORE_API int32_t p2p_stream_invoke_menu(p2p_stream* stream, uint32_t id);
enum p2p_plugin_config_role {
    P2P_PLUGIN_CONFIG_VIEWER = 0,
    P2P_PLUGIN_CONFIG_HOST = 1
};
P2P_CORE_API int32_t p2p_plugin_update_config(const char* plugin_id, int32_t role, const char* updates_json);
/* Host-session thread only. Zero means there is no actionable approval. */
enum p2p_agent_tool { P2P_AGENT_SYSTEM_INFO, P2P_AGENT_SCREEN_SNAPSHOT };
enum { P2P_AGENT_IMAGE_LIMIT = 512 * 1024 };
P2P_CORE_API uint32_t p2p_stream_pending_agent_approval(const p2p_stream* stream, int32_t* tool);
P2P_CORE_API int32_t p2p_stream_decide_agent_approval(p2p_stream* stream, uint32_t id, int32_t approved,
    const char* image_png, size_t image_size);
P2P_CORE_API int32_t p2p_stream_revoke_agent_approval(p2p_stream* stream, int32_t pause);
P2P_CORE_API int32_t p2p_stream_block_agent_prompt_input(p2p_stream* stream, int32_t blocked);
typedef struct p2p_agent_summary {
    const char* status;
    const char* snapshot_json;
    const char* image_png;
    size_t image_size;
} p2p_agent_summary;
P2P_CORE_API uint32_t p2p_stream_request_agent_summary(p2p_stream* stream, int32_t tool);
P2P_CORE_API int32_t p2p_stream_take_agent_summary(p2p_stream* stream, uint32_t id, p2p_agent_summary* summary);
P2P_CORE_API int32_t p2p_stream_cancel_agent_summary(p2p_stream* stream, uint32_t id);
/*
 * Declarative plugin UI commands and events (UTF-8 JSON, frontend-agnostic).
 * poll_ui_command returns P2P_OK when a command is dequeued, P2P_PENDING when empty.
 * Borrowed strings expire at the next poll_ui_command call or stream destruction.
 */
P2P_CORE_API int32_t p2p_stream_poll_ui_command(p2p_stream* stream, p2p_ui_command* command);
P2P_CORE_API int32_t p2p_stream_send_ui_event(p2p_stream* stream, uint32_t dialog_id,
    const char* control, const char* event, const char* payload_json);
P2P_CORE_API int32_t p2p_stream_export_csv(p2p_stream* stream, const wchar_t* file);

enum {
    P2P_RENDER_TARGET_NONE = 0,
    P2P_RENDER_TARGET_WIN32_WINDOW = 1,
    P2P_RENDER_TARGET_QT_VIDEO_SURFACE = 2
};

/* The target and callback context belong to the caller and must outlive the stream.
 * If supplied, the callback runs on the stream's owner thread and may queue a UI action. */
typedef struct p2p_render_target_v2 {
    uint32_t kind;
    uintptr_t native_target;
    void (*request_fullscreen)(void* context);
    void* context;
} p2p_render_target_v2;

typedef struct p2p_connection_options_v2 {
    const char* ice_trace_directory;
    const char* latency_trace_directory;
    const char* stun_url;
    int32_t stun_only, auto_control, diagnostics;
} p2p_connection_options_v2;

typedef struct p2p_lan_options_v2 {
    const char* host_address;
    uint16_t port;
    const char* access_code; /* Empty selects persistent LAN device trust. */
    int32_t auto_control;
    const char* ice_trace_directory;
    const char* latency_trace_directory;
} p2p_lan_options_v2;

typedef struct p2p_machine_options_v1 {
    const char* server; /* HTTPS origin. */
    const char* machine_number; /* Viewer only. */
    const char* access_code;
    int32_t relay_only;
    int64_t code_expires_at; /* Host only, Unix seconds. Zero selects a fixed code. */
} p2p_machine_options_v1;

typedef struct p2p_device_v2 {
    const char *id, *name, *platform, *state;
} p2p_device_v2;

typedef struct p2p_stream_snapshot_v2 {
    const char* status;
    const char* codec;
    const char* plugin_notice;
    const char* ice_protocol;
    uint64_t captured, submitted, received, decoded, presented;
    uint32_t width, height, upload_bps, download_bps, bitrate_limit_bps;
    int32_t state, ice_path, desktop_control, input_ready, has_plugin_menu, srtp, gpu_native, gpu_conversion;
    double seconds, rtt_ms, loss_fraction, capture_to_submit_ms, draw_to_present_ms;
    double send_queue_ms, decoded_frame_wait_ms;
} p2p_stream_snapshot_v2;

enum {
    P2P_STREAM_EVENT_SESSION = 1u << 0,
    P2P_STREAM_EVENT_CAPTURE = 1u << 1,
    P2P_STREAM_EVENT_PRESENT = 1u << 2,
    P2P_STREAM_EVENT_INPUT = 1u << 3
};

typedef struct p2p_stream_events_v2 {
    uint32_t ready;
    int32_t state, input_ready;
} p2p_stream_events_v2;

/* These calls use UTF-8 strings and run on the handle owner thread.
 * Snapshot strings remain valid until the next v2 snapshot on the same stream. */
P2P_CORE_API const char* p2p_last_error_utf8(void);
P2P_CORE_API const char* p2p_default_server_utf8(void);
P2P_CORE_API int32_t p2p_account_login_utf8(p2p_account* account, const char* server, const char* user,
    const char* password, int32_t create, int32_t relay_only);
/* Borrowed UTF-8 results. Each ID is valid until the same getter is called
 * again on this account or the account changes. Device fields are valid until
 * the next device_v2 read on this account or an account change. */
P2P_CORE_API const char* p2p_account_device_id_v2(const p2p_account* account);
P2P_CORE_API const char* p2p_account_installation_id_v2(const p2p_account* account);
P2P_CORE_API int32_t p2p_account_device_v2(const p2p_account* account, size_t index, p2p_device_v2* device);
P2P_CORE_API int32_t p2p_account_remove_device_v2(p2p_account* account, const char* device_id);
/* P2P_PENDING means there was no completed account operation to consume. */
P2P_CORE_API int32_t p2p_account_poll_events(p2p_account* account);
enum p2p_address_book_operation { P2P_BOOK_LOAD, P2P_BOOK_SAVE, P2P_BOOK_STATUS, P2P_BOOK_LOAD_LEGACY };
P2P_CORE_API int32_t p2p_account_address_book_enabled(const p2p_account* account);
P2P_CORE_API int32_t p2p_account_address_book_request(p2p_account* account, uint32_t operation, const char* json);
/* Borrowed UTF-8 result after the account event is consumed. */
P2P_CORE_API const char* p2p_account_address_book_result(const p2p_account* account);
P2P_CORE_API p2p_stream* p2p_stream_create_v2(const p2p_account* account, int32_t host,
    const char* remote_device, const p2p_render_target_v2* target, const p2p_connection_options_v2* options);
P2P_CORE_API p2p_stream* p2p_stream_create_lan_v2(int32_t host, const p2p_render_target_v2* target,
    const p2p_lan_options_v2* options);
P2P_CORE_API p2p_stream* p2p_stream_create_machine_v1(int32_t host, const p2p_render_target_v2* target,
    const p2p_machine_options_v1* machine, const p2p_connection_options_v2* options);
P2P_CORE_API p2p_stream* p2p_stream_create_machine_viewer(const p2p_account* account, const p2p_render_target_v2* target,
    const p2p_machine_options_v1* machine, const p2p_connection_options_v2* options);
/* Update the code before retrying a stopped machine viewer. Call on the stream's owning thread. */
/* The destination holds nine digits and a terminating null byte. */
P2P_CORE_API int32_t p2p_lan_device_number(const char* id, char number[10]);
P2P_CORE_API int32_t p2p_stream_set_lan_code(p2p_stream* stream, const char* access_code);
P2P_CORE_API int32_t p2p_stream_expect_lan_device(p2p_stream* stream, const char* id);
P2P_CORE_API const char* p2p_stream_lan_device_id(const p2p_stream* stream);
P2P_CORE_API const char* p2p_stream_lan_device_name(const p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_set_machine_code(p2p_stream* stream, const char* access_code);
/* Borrowed code for the UI thread. Null when no host verification is pending. */
P2P_CORE_API const char* p2p_stream_lan_pairing_code(const p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_confirm_lan_host(p2p_stream* stream, int32_t verified);
P2P_CORE_API int32_t p2p_lan_forget_host(const char* address, uint16_t port);
P2P_CORE_API int32_t p2p_stream_stop_v2(p2p_stream* stream, const char* reason);
P2P_CORE_API int32_t p2p_stream_snapshot_v2_read(p2p_stream* stream, p2p_stream_snapshot_v2* snapshot);
/* Nonblocking. On Windows this pumps ready native events. On Linux the caller
 * also runs its event loop for socket and renderer callbacks. */
P2P_CORE_API int32_t p2p_stream_poll_events(p2p_stream* stream, p2p_stream_events_v2* events);

enum p2p_notice_level { P2P_NOTICE_INFO, P2P_NOTICE_WARNING, P2P_NOTICE_ERROR };
typedef struct p2p_stream_notice_v1 {
    const char *text, *source, *detail;
    int32_t level, toast;
} p2p_stream_notice_v1;

/* Removes one notice on the owner thread. P2P_PENDING means the queue is empty.
 * Strings are UTF-8 and valid until the next call on the same stream. */
P2P_CORE_API int32_t p2p_stream_poll_notice(p2p_stream* stream, p2p_stream_notice_v1* notice);

typedef struct p2p_tunnel_rule_v2 {
    uint32_t id;
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t active_connections;
    uint64_t bytes_sent;
    uint64_t bytes_received;
    int32_t listening;
    const char* label;
    const char* last_error;
} p2p_tunnel_rule_v2;

/* Native TCP port forwarding over the dedicated MiniRTC "tunnel" channel. */
P2P_CORE_API int32_t p2p_stream_tunnel_supported(const p2p_stream* stream);
P2P_CORE_API uint32_t p2p_stream_tunnel_add(p2p_stream* stream, uint16_t local_port,
    uint16_t remote_port, const char* label, uint16_t* assigned_local_port);
/* Numeric IPv4/IPv6 endpoints. A zero local port requests an available port. */
P2P_CORE_API uint32_t p2p_stream_tunnel_add_at(p2p_stream* stream, const char* listen_address, uint16_t local_port,
    const char* target_address, uint16_t remote_port, const char* label, uint16_t* assigned_local_port);
/* Address strings borrow the most recent tunnel_read snapshot, like tunnel_item. */
P2P_CORE_API int32_t p2p_stream_tunnel_addresses(const p2p_stream* stream, size_t index,
    const char** listen_address, const char** target_address);
P2P_CORE_API int32_t p2p_stream_tunnel_remove(p2p_stream* stream, uint32_t rule_id);
P2P_CORE_API size_t p2p_stream_tunnel_read(p2p_stream* stream);
P2P_CORE_API int32_t p2p_stream_tunnel_item(const p2p_stream* stream, size_t index,
    p2p_tunnel_rule_v2* item);

#ifdef __cplusplus
}
#endif
#endif
