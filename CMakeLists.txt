cmake_minimum_required(VERSION 3.22)
option(P2PREMOTE_BUILD_QT "Build the Qt 6 Widgets frontend" OFF)
if(P2PREMOTE_BUILD_QT)
    list(APPEND VCPKG_MANIFEST_FEATURES qt-ui)
endif()
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" P2PREMOTE_VERSION_RAW)
string(STRIP "${P2PREMOTE_VERSION_RAW}" P2PREMOTE_VERSION_RAW)
project(p2premote VERSION "${P2PREMOTE_VERSION_RAW}" LANGUAGES C CXX)

set(CMAKE_CXX_EXTENSIONS OFF)

option(P2PREMOTE_RELEASE_TOOLS_ONLY "Build the update packager and its core tests only" OFF)
if(P2PREMOTE_RELEASE_TOOLS_ONLY OR P2PREMOTE_BUILD_QT OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(cmake/update-core.cmake)
endif()
if(P2PREMOTE_RELEASE_TOOLS_ONLY)
    return()
endif()

enable_testing()
add_executable(lan_browser_file_test core/src/lan_browser_file_test.cpp)
target_compile_features(lan_browser_file_test PRIVATE cxx_std_20)
add_test(NAME lan_browser_file_test COMMAND lan_browser_file_test)

add_executable(browser_video_rate_test core/src/browser_video_rate_test.cpp proto/input_protocol.cpp)
target_include_directories(browser_video_rate_test PRIVATE proto/include)
target_compile_features(browser_video_rate_test PRIVATE cxx_std_20)
add_test(NAME browser_video_rate_test COMMAND browser_video_rate_test)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(GNUInstallDirs)
    option(P2PREMOTE_BUILD_LINUX_HOST "Build the Linux unattended host daemon" ON)
    option(P2PREMOTE_BUILD_LINUX_VIEWER "Build the Linux Qt 6 viewer" ON)
    set(P2PREMOTE_LINUX_APP_DIR "${CMAKE_INSTALL_LIBEXECDIR}/p2premote")
    if(P2PREMOTE_BUILD_LINUX_HOST OR P2PREMOTE_BUILD_LINUX_VIEWER)
        include(cmake/lan-trust.cmake)
    endif()
    if(P2PREMOTE_BUILD_LINUX_HOST)
        include(cmake/linux-host.cmake)
    endif()
    if(P2PREMOTE_BUILD_LINUX_VIEWER)
        include(cmake/linux-viewer.cmake)
    endif()
    if(P2PREMOTE_BUILD_LINUX_HOST OR P2PREMOTE_BUILD_LINUX_VIEWER)
        install(FILES "${P2PREMOTE_LINUX_MINIRTC_LIBRARY}" DESTINATION "${P2PREMOTE_LINUX_APP_DIR}/lib")
        install(DIRECTORY "${P2PREMOTE_LINUX_MINIRTC_DIR}/licenses/" DESTINATION "${P2PREMOTE_LINUX_APP_DIR}/licenses" OPTIONAL)
        add_executable(user_bridge_protocol_test proto/user_bridge_protocol_test.cpp proto/plugin_protocol.cpp)
        target_compile_features(user_bridge_protocol_test PRIVATE cxx_std_20)
        target_include_directories(user_bridge_protocol_test PRIVATE proto/include)
        add_test(NAME user_bridge_protocol_test COMMAND user_bridge_protocol_test)
    endif()
    return()
endif()

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "p2premote requires a 64-bit Windows build with MSVC")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
include(cmake/lan-trust.cmake)

set(P2PREMOTE_MINIRTC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/out/minirtc" CACHE PATH "Directory containing minirtc.h and p2premote_minirtc.dll")
foreach(file minirtc.h p2premote_minirtc.dll)
    if(NOT EXISTS "${P2PREMOTE_MINIRTC_DIR}/${file}")
        message(FATAL_ERROR "Build MiniRTC first with third_party/minirtc/Build-Windows.ps1 -OutputDirectory out/minirtc. Missing ${file} in ${P2PREMOTE_MINIRTC_DIR}")
    endif()
endforeach()

enable_testing()

add_library(input_protocol STATIC proto/input_protocol.cpp)
target_include_directories(input_protocol PUBLIC proto/include)
target_compile_features(input_protocol PUBLIC cxx_std_20)
target_compile_options(input_protocol PRIVATE /W4 /permissive- /utf-8)

add_library(plugin_protocol STATIC proto/plugin_protocol.cpp)
target_include_directories(plugin_protocol PUBLIC proto/include)
target_compile_features(plugin_protocol PUBLIC cxx_std_20)
target_compile_options(plugin_protocol PRIVATE /W4 /permissive- /utf-8)

add_library(tunnel_protocol STATIC proto/tunnel_protocol.cpp)
target_include_directories(tunnel_protocol PUBLIC proto/include)
target_compile_features(tunnel_protocol PUBLIC cxx_std_20)
target_compile_options(tunnel_protocol PRIVATE /W4 /permissive- /utf-8)

include(cmake/lua-target.cmake)
add_library(plugin_host STATIC core/src/plugin_host.cpp core/src/clipboard_bridge.cpp core/src/file_clipboard.cpp core/src/plugin_settings.cpp core/src/agent_audit.cpp)
target_include_directories(plugin_host PUBLIC core/include)
target_compile_features(plugin_host PRIVATE cxx_std_20)
target_compile_definitions(plugin_host PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(plugin_host PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(plugin_host PUBLIC input_protocol PRIVATE plugin_protocol p2premote_lua advapi32 bcrypt user32 imm32 shell32 ole32 windowsapp)

include(cmake/lan-web-assets.cmake)
add_library(core STATIC
    core/src/audio_engine.cpp
    core/src/capture_pixels.cpp
    core/src/d3d11_preview.cpp
    core/src/d3d11_video.cpp
    core/src/dxgi_capturer.cpp
    core/src/stream_session.cpp
    core/src/machine_observers.cpp
    core/src/minirtc_call.cpp
    core/src/signal_socket.cpp
    core/src/direct_signal.cpp
    core/src/lan_browser.cpp
    core/src/lan_browser_files.cpp
    core/src/win_lan_trust.cpp
    core/src/desktop_input.cpp
    core/src/cursor_shape.cpp
    core/src/latency_trace.cpp
    core/src/connection_options.cpp
    core/src/service_identity.cpp
    core/src/tcp_tunnel.cpp
    core/src/viewer_input.cpp
    core/src/win_desktop_capture.cpp
    core/src/win_desktop_channel.cpp
    core/src/win_user_plugin_bridge.cpp
)
target_include_directories(core PUBLIC core/include PRIVATE "${P2PREMOTE_MINIRTC_DIR}" third_party/minirtc/include
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_features(core PUBLIC cxx_std_20)
target_compile_definitions(core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(core PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(core PUBLIC input_protocol PRIVATE p2premote_lan_trust plugin_host plugin_protocol tunnel_protocol d3d11 dxgi d3dcompiler dxguid crypt32 ole32 avrt mmdevapi ws2_32 iphlpapi bcrypt websocket windowsapp advapi32 userenv wtsapi32 shell32)

add_library(account_service STATIC core/src/account_api.cpp)
target_include_directories(account_service PRIVATE core/include)
target_compile_features(account_service PRIVATE cxx_std_20)
target_compile_definitions(account_service PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(account_service PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(account_service PRIVATE advapi32 windowsapp)

add_library(p2premote_core SHARED core/src/core_account_api.cpp core/src/core_stream_api.cpp)
target_include_directories(p2premote_core INTERFACE core/include)
target_compile_definitions(p2premote_core PRIVATE P2PREMOTE_CORE_EXPORTS)
target_compile_options(p2premote_core PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(p2premote_core PRIVATE core account_service comctl32)

add_executable(p2premote_service WIN32 host/service_main.cpp host/desktop_client.cpp)
target_compile_features(p2premote_service PRIVATE cxx_std_20)
target_compile_definitions(p2premote_service PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(p2premote_service PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_include_directories(p2premote_service PRIVATE core/src)
target_link_libraries(p2premote_service PRIVATE p2premote_core plugin_host plugin_protocol advapi32 bcrypt crypt32 delayimp shell32 userenv wtsapi32 windowsapp)
target_link_options(p2premote_service PRIVATE "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/host/dpi.manifest"
    "/DELAYLOAD:p2premote_core.dll")
set_property(TARGET p2premote_service APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/host/dpi.manifest")

add_custom_target(p2premote_minirtc_runtime
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${P2PREMOTE_MINIRTC_DIR}/p2premote_minirtc.dll" "$<TARGET_FILE_DIR:p2premote_core>"
    VERBATIM)

set(plugin_assets)
set(P2PREMOTE_BUILTIN_PLUGINS clipboard-sync file-clipboard shortcut-macros keyboard-sync file-transfer port-forward connection-status)
foreach(plugin IN LISTS P2PREMOTE_BUILTIN_PLUGINS)
    set(plugin_dir "${CMAKE_CURRENT_SOURCE_DIR}/plugins/${plugin}")
    set(plugin_output "$<TARGET_FILE_DIR:p2premote_core>/plugins/${plugin}")
    list(APPEND plugin_assets
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${plugin_output}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${plugin_dir}/plugin.json" "${plugin_dir}/main.lua" "${plugin_output}")
endforeach()
add_custom_target(p2premote_plugins
    ${plugin_assets}
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${P2PREMOTE_LUA_NOTICE}" "$<TARGET_FILE_DIR:p2premote_core>/lua-notice.html"
    VERBATIM)
add_dependencies(p2premote_core p2premote_minirtc_runtime p2premote_plugins)

add_library(agent_snapshot STATIC agent/snapshot.cpp agent/live_client.cpp)
target_compile_features(agent_snapshot PUBLIC cxx_std_20)
target_link_libraries(agent_snapshot PUBLIC windowsapp ole32)
add_executable(p2premote_mcp agent/mcp_main.cpp)
add_executable(p2p_cli agent/cli_main.cpp)
set_target_properties(p2p_cli PROPERTIES OUTPUT_NAME p2p-cli)
foreach(target p2premote_mcp p2p_cli)
    target_link_libraries(${target} PRIVATE agent_snapshot)
endforeach()
foreach(target agent_snapshot p2premote_mcp p2p_cli)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc)
endforeach()

if(P2PREMOTE_BUILD_QT)
    include(cmake/qt-frontend.cmake)
endif()

add_executable(core_api_test core/src/core_api_test.c)
target_link_libraries(core_api_test PRIVATE p2premote_core)
target_compile_options(core_api_test PRIVATE /W4 /utf-8)
add_test(NAME core_api_test COMMAND core_api_test)

add_executable(stream_events_test core/src/stream_events_test.cpp)
target_link_libraries(stream_events_test PRIVATE core)
add_test(NAME stream_events_test COMMAND stream_events_test)
set_tests_properties(core_api_test PROPERTIES TIMEOUT 12)

add_executable(direct_signal_test core/src/direct_signal_test.cpp)
target_include_directories(direct_signal_test PRIVATE core/src "${P2PREMOTE_MINIRTC_DIR}" third_party/minirtc/include)
target_link_libraries(direct_signal_test PRIVATE core p2premote_lan_trust OpenSSL::Crypto ws2_32 bcrypt winhttp windowsapp)
target_compile_options(direct_signal_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
add_test(NAME direct_signal_test COMMAND direct_signal_test)
set_tests_properties(direct_signal_test PROPERTIES TIMEOUT 15)

add_executable(minirtc_teardown_test tools/minirtc_probe/teardown_test.cpp)
target_compile_features(minirtc_teardown_test PRIVATE cxx_std_20)
target_include_directories(minirtc_teardown_test PRIVATE "${P2PREMOTE_MINIRTC_DIR}" third_party/minirtc/include)
target_compile_options(minirtc_teardown_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
add_test(NAME minirtc_teardown_test COMMAND minirtc_teardown_test "${P2PREMOTE_MINIRTC_DIR}/p2premote_minirtc.dll")
set_tests_properties(minirtc_teardown_test PROPERTIES TIMEOUT 60 LABELS "loopback")

add_executable(idle_scroll_test tools/minirtc_probe/idle_scroll_test.cpp)
target_include_directories(idle_scroll_test PRIVATE core/src "${P2PREMOTE_MINIRTC_DIR}" third_party/minirtc/include)
target_link_libraries(idle_scroll_test PRIVATE core windowsapp)
target_compile_options(idle_scroll_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
add_dependencies(idle_scroll_test p2premote_minirtc_runtime)
add_test(NAME idle_scroll_test COMMAND idle_scroll_test)
add_test(NAME desktop_capture_pacing_test COMMAND idle_scroll_test --capture-pacing)
add_test(NAME continuous_scroll_test COMMAND idle_scroll_test --continuous)
add_test(NAME static_repeat_video_test COMMAND idle_scroll_test --static-repeat)
set_tests_properties(static_repeat_video_test PROPERTIES LABELS "gpu;loopback" TIMEOUT 25 SKIP_RETURN_CODE 77)
add_test(NAME diagnostics_transport_test COMMAND idle_scroll_test --diagnostics-only)
add_test(NAME lan_video_test COMMAND idle_scroll_test --lan-video)
set_tests_properties(lan_video_test PROPERTIES LABELS "gpu;loopback" TIMEOUT 18)
add_test(NAME native_raster_video_test COMMAND idle_scroll_test --native-raster)
set_tests_properties(native_raster_video_test PROPERTIES LABELS "gpu;loopback" TIMEOUT 18)
add_test(NAME media_settings_test COMMAND idle_scroll_test --media-settings)
set_tests_properties(media_settings_test PROPERTIES LABELS "gpu;loopback" TIMEOUT 20 SKIP_RETURN_CODE 77)
set_tests_properties(diagnostics_transport_test PROPERTIES LABELS "loopback" TIMEOUT 12)
set_tests_properties(idle_scroll_test continuous_scroll_test PROPERTIES LABELS "gpu;loopback" TIMEOUT 60
    SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)

add_executable(desktop_client_test host/desktop_client_test.cpp host/desktop_client.cpp)
target_compile_features(desktop_client_test PRIVATE cxx_std_20)
target_compile_definitions(desktop_client_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(desktop_client_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(desktop_client_test PRIVATE crypt32 user32 windowsapp)
add_test(NAME desktop_client_test COMMAND desktop_client_test)
set_tests_properties(desktop_client_test PROPERTIES TIMEOUT 10)

add_executable(input_protocol_test proto/input_protocol_test.cpp)
target_link_libraries(input_protocol_test PRIVATE input_protocol)
target_compile_options(input_protocol_test PRIVATE /W4 /permissive- /utf-8)
add_test(NAME input_protocol_test COMMAND input_protocol_test)

add_executable(audio_engine_test core/src/audio_engine_test.cpp core/src/audio_engine.cpp)
target_include_directories(audio_engine_test PRIVATE core/src)
target_compile_features(audio_engine_test PRIVATE cxx_std_20)
target_compile_definitions(audio_engine_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(audio_engine_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(audio_engine_test PRIVATE ole32 avrt mmdevapi windowsapp)
add_test(NAME audio_engine_test COMMAND audio_engine_test)

add_executable(plugin_protocol_test proto/plugin_protocol_test.cpp)
target_link_libraries(plugin_protocol_test PRIVATE plugin_protocol)
target_compile_options(plugin_protocol_test PRIVATE /W4 /permissive- /utf-8)
add_test(NAME plugin_protocol_test COMMAND plugin_protocol_test)

add_executable(user_bridge_protocol_test proto/user_bridge_protocol_test.cpp)
target_link_libraries(user_bridge_protocol_test PRIVATE plugin_protocol)
target_compile_options(user_bridge_protocol_test PRIVATE /W4 /permissive- /utf-8)
add_test(NAME user_bridge_protocol_test COMMAND user_bridge_protocol_test)

add_executable(win_user_plugin_bridge_test core/src/win_user_plugin_bridge_test.cpp)
target_link_libraries(win_user_plugin_bridge_test PRIVATE plugin_protocol advapi32)
target_compile_definitions(win_user_plugin_bridge_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(win_user_plugin_bridge_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
add_test(NAME win_user_plugin_bridge_test COMMAND win_user_plugin_bridge_test)
set_tests_properties(win_user_plugin_bridge_test PROPERTIES TIMEOUT 10)

add_executable(tunnel_protocol_test proto/tunnel_protocol_test.cpp)
target_link_libraries(tunnel_protocol_test PRIVATE tunnel_protocol)
target_compile_features(tunnel_protocol_test PRIVATE cxx_std_20)
target_compile_options(tunnel_protocol_test PRIVATE /W4 /permissive- /utf-8)
add_test(NAME tunnel_protocol_test COMMAND tunnel_protocol_test)

add_executable(tcp_tunnel_test core/src/tcp_tunnel_test.cpp core/src/tcp_tunnel.cpp)
target_include_directories(tcp_tunnel_test PRIVATE core/src)
target_compile_features(tcp_tunnel_test PRIVATE cxx_std_20)
target_compile_definitions(tcp_tunnel_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(tcp_tunnel_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(tcp_tunnel_test PRIVATE tunnel_protocol ws2_32)
add_test(NAME tcp_tunnel_test COMMAND tcp_tunnel_test)
set_tests_properties(tcp_tunnel_test PROPERTIES TIMEOUT 20)

add_executable(plugin_host_test core/src/plugin_host_test.cpp)
target_link_libraries(plugin_host_test PRIVATE plugin_host plugin_protocol user32)
target_compile_definitions(plugin_host_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(plugin_host_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
add_test(NAME plugin_host_test COMMAND plugin_host_test)
add_test(NAME plugin_host_user_bridge_test COMMAND plugin_host_test --user-bridge "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
add_test(NAME clipboard_plugin_test COMMAND plugin_host_test "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
add_test(NAME file_clipboard_plugin_test COMMAND plugin_host_test --file-clipboard "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
add_test(NAME office_plugin_test COMMAND plugin_host_test --office "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
add_test(NAME file_transfer_plugin_test COMMAND plugin_host_test --file-transfer "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
add_test(NAME connection_status_plugin_test COMMAND plugin_host_test --connection-status "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
set_tests_properties(connection_status_plugin_test PROPERTIES TIMEOUT 10)
add_executable(connection_overlay_test viewer/connection_overlay_test.cpp viewer/connection_overlay.cpp)
target_include_directories(connection_overlay_test PRIVATE core/include)
target_compile_features(connection_overlay_test PRIVATE cxx_std_20)
target_link_libraries(connection_overlay_test PRIVATE comctl32 gdi32 user32)
target_compile_definitions(connection_overlay_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(connection_overlay_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_options(connection_overlay_test PRIVATE "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/host/dpi.manifest")
add_test(NAME connection_overlay_test COMMAND connection_overlay_test)
set_tests_properties(connection_overlay_test PROPERTIES TIMEOUT 10)
set_tests_properties(plugin_host_test clipboard_plugin_test file_clipboard_plugin_test office_plugin_test file_transfer_plugin_test PROPERTIES TIMEOUT 20)
set_tests_properties(clipboard_plugin_test file_clipboard_plugin_test PROPERTIES SKIP_RETURN_CODE 77)
