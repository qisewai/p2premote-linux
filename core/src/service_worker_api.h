#pragma once

#include <p2premote/core_api.h>

// Runs on the console worker's desktop thread. The Session 0 service owns the
// named channel and signals its stop event when replacing the worker.
extern "C" P2P_CORE_API int32_t p2p_service_capture_console(const wchar_t* channel, int32_t monitor_index);

// Service-side calls run on the stream's owner thread. An attached channel
// name is borrowed until the stream stops or its console is detached.
extern "C" P2P_CORE_API int32_t p2p_service_start_console_host(p2p_stream* stream);
extern "C" P2P_CORE_API int32_t p2p_service_enable_lan_browser(p2p_stream* stream, int32_t enabled);
extern "C" P2P_CORE_API uint16_t p2p_service_lan_browser_port(const p2p_stream* stream);
extern "C" P2P_CORE_API const char* p2p_service_lan_browser_authority(const p2p_stream* stream);
extern "C" P2P_CORE_API int32_t p2p_service_set_tailscale_authority(p2p_stream* stream, const char* authority);
extern "C" P2P_CORE_API int32_t p2p_service_configure_lan_identity(p2p_stream* stream, int64_t expires_at);
// The source can be called from the LAN admission thread and returns the number of bytes copied.
using p2p_service_code_source = size_t (*)(void* context, char* code, size_t capacity, int64_t* expires_at);
extern "C" P2P_CORE_API int32_t p2p_service_set_code_source(p2p_stream* stream, p2p_service_code_source source, void* context);
extern "C" P2P_CORE_API int32_t p2p_service_set_lan_machine_number(p2p_stream* stream, const char* number);
extern "C" P2P_CORE_API const char* p2p_service_machine_number(const p2p_stream* stream);
extern "C" P2P_CORE_API int32_t p2p_service_attach_console_capture(p2p_stream* stream, const wchar_t** channel);
extern "C" P2P_CORE_API int32_t p2p_service_detach_console_capture(p2p_stream* stream);
