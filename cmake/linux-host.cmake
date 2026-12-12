find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(PkgConfig REQUIRED)
find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets Network WebSockets)
option(P2PREMOTE_LINUX_HOST_X11 "Build the X11 desktop backend" ON)
pkg_check_modules(LINUX_HOST_PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3>=0.3.48)
option(P2PREMOTE_LINUX_HOST_WAYLAND "Build the Wayland Portal and PipeWire backend" ${LINUX_HOST_PIPEWIRE_FOUND})
if(P2PREMOTE_LINUX_HOST_WAYLAND AND NOT LINUX_HOST_PIPEWIRE_FOUND)
    message(FATAL_ERROR "Wayland hosting requires libpipewire-0.3 development headers (0.3.48 or newer).")
endif()
pkg_check_modules(LINUX_HOST_WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client>=1.20)
pkg_check_modules(LINUX_HOST_LIBEI QUIET IMPORTED_TARGET libei-1.0>=1.0)
find_program(P2PREMOTE_WAYLAND_SCANNER wayland-scanner)
set(linux_host_plasma_default OFF)
if(LINUX_HOST_PIPEWIRE_FOUND AND LINUX_HOST_WAYLAND_CLIENT_FOUND AND LINUX_HOST_LIBEI_FOUND AND P2PREMOTE_WAYLAND_SCANNER)
    set(linux_host_plasma_default ON)
endif()
option(P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND "Build the independent KDE Plasma Wayland desktop" ${linux_host_plasma_default})
if(P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND AND NOT linux_host_plasma_default)
    message(FATAL_ERROR "The independent Plasma desktop requires PipeWire, Wayland client headers, wayland-scanner and libei.")
endif()
pkg_check_modules(LINUX_HOST_KMS QUIET IMPORTED_TARGET libdrm>=2.4.110 gbm egl glesv2)
option(P2PREMOTE_LINUX_HOST_KMS "Build the DRM/KMS console backend" ${LINUX_HOST_KMS_FOUND})
if(P2PREMOTE_LINUX_HOST_KMS AND NOT LINUX_HOST_KMS_FOUND)
    message(FATAL_ERROR "KMS hosting requires libdrm 2.4.110 or newer, GBM, EGL and OpenGL ES development headers.")
endif()
if(P2PREMOTE_LINUX_HOST_X11)
    pkg_check_modules(LINUX_HOST_X11 REQUIRED IMPORTED_TARGET xcb xcb-shm xcb-xfixes xau)
    pkg_check_modules(LINUX_HOST_XTEST QUIET xcb-xtest)
endif()
pkg_check_modules(LINUX_HOST_AUDIO REQUIRED IMPORTED_TARGET libpulse libsystemd)
find_path(LIBYUV_INCLUDE_DIR libyuv.h REQUIRED)
find_library(LIBYUV_LIBRARY NAMES yuv REQUIRED)

set(P2PREMOTE_LINUX_MINIRTC_DIR "$ENV{HOME}/.local/share/p2premote/minirtc" CACHE PATH
    "Directory containing the Linux MiniRTC headers and library")
find_path(P2PREMOTE_LINUX_MINIRTC_INCLUDE minirtc.h
    PATHS "${P2PREMOTE_LINUX_MINIRTC_DIR}/include" NO_DEFAULT_PATH)
find_library(P2PREMOTE_LINUX_MINIRTC_LIBRARY NAMES p2premote_minirtc
    PATHS "${P2PREMOTE_LINUX_MINIRTC_DIR}/lib" NO_DEFAULT_PATH)
if(NOT P2PREMOTE_LINUX_MINIRTC_INCLUDE OR NOT P2PREMOTE_LINUX_MINIRTC_LIBRARY)
    message(FATAL_ERROR "Build the Linux MiniRTC library with bash third_party/minirtc/Build-Linux.sh first.")
endif()

add_library(p2premote_linux_host_session STATIC
    host/linux/desktop_target.cpp
    host/linux/clipboard_endpoint.cpp
    host/linux/clipboard_relay.cpp
    proto/plugin_protocol.cpp
    proto/tunnel_protocol.cpp
    core/src/tcp_tunnel.cpp
    viewer/linux/port_forward_policy.cpp
    host/linux/desktop_audio.cpp
    host/linux/spawn_helper.cpp
    host/linux/lan_signal_server.cpp
    host/linux/host_session.cpp
    host/linux/video_frame_conversion.cpp
    host/linux/service_support.cpp
    proto/input_protocol.cpp)
target_compile_definitions(p2premote_linux_host_session PRIVATE
    P2PREMOTE_LINUX_PLUGIN_DIR="${CMAKE_INSTALL_FULL_DATADIR}/p2premote/plugins"
    P2PREMOTE_INSTALLED_GUI="${CMAKE_INSTALL_FULL_LIBEXECDIR}/p2premote/gui/p2premote")
target_compile_features(p2premote_linux_host_session PUBLIC cxx_std_20)
target_compile_options(p2premote_linux_host_session PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(p2premote_linux_host_session
    PUBLIC proto/include core/include core/src third_party/minirtc/include host/linux PRIVATE core viewer/linux)
target_include_directories(p2premote_linux_host_session SYSTEM PUBLIC "${P2PREMOTE_LINUX_MINIRTC_INCLUDE}")
target_include_directories(p2premote_linux_host_session SYSTEM PRIVATE "${LIBYUV_INCLUDE_DIR}")
target_link_libraries(p2premote_linux_host_session PRIVATE p2premote_update_core Qt6::Core Qt6::Network
    p2premote_lan_trust OpenSSL::Crypto PkgConfig::LINUX_HOST_AUDIO pthread "${P2PREMOTE_LINUX_MINIRTC_LIBRARY}" "${LIBYUV_LIBRARY}")

qt6_add_executable(p2premote_linux_host
    host/linux/main.cpp
    host/linux/backend_factory.cpp
    host/linux/virtual_desktop.cpp
    host/linux/cloud_host.cpp
    viewer/linux/cloud_connection.cpp)
target_compile_definitions(p2premote_linux_host PRIVATE
    P2PREMOTE_LINUX_HOST_X11=$<BOOL:${P2PREMOTE_LINUX_HOST_X11}>
    P2PREMOTE_LINUX_HOST_VIRTUAL_X11=$<AND:$<BOOL:${P2PREMOTE_LINUX_HOST_X11}>,$<BOOL:${LINUX_HOST_XTEST_FOUND}>>
    P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND=$<BOOL:${P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND}>
    P2PREMOTE_LINUX_HOST_WAYLAND=$<BOOL:${P2PREMOTE_LINUX_HOST_WAYLAND}>
    P2PREMOTE_LINUX_HOST_KMS=$<BOOL:${P2PREMOTE_LINUX_HOST_KMS}>)
target_compile_options(p2premote_linux_host PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(p2premote_linux_host PRIVATE core core/src viewer/linux)
target_link_libraries(p2premote_linux_host PRIVATE p2premote_linux_host_session p2premote_update_core
    Qt6::Core Qt6::Network Qt6::WebSockets OpenSSL::Crypto PkgConfig::LINUX_HOST_AUDIO)
if(P2PREMOTE_LINUX_HOST_X11)
    target_sources(p2premote_linux_host PRIVATE
        host/linux/x11_desktop_session.cpp
        host/linux/x11_shm_capturer.cpp
        host/linux/uinput_injector.cpp)
    target_link_libraries(p2premote_linux_host PRIVATE PkgConfig::LINUX_HOST_X11)
    if(LINUX_HOST_XTEST_FOUND)
        target_sources(p2premote_linux_host PRIVATE host/linux/x11_virtual_desktop.cpp)
        target_include_directories(p2premote_linux_host PRIVATE ${LINUX_HOST_XTEST_INCLUDE_DIRS})
    endif()
endif()
if(P2PREMOTE_LINUX_HOST_WAYLAND)
    target_sources(p2premote_linux_host PRIVATE host/linux/wayland_desktop_session.cpp
        host/linux/wayland_portal.cpp)
endif()
if(P2PREMOTE_LINUX_HOST_WAYLAND OR P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND)
    target_sources(p2premote_linux_host PRIVATE host/linux/pipewire_capture.cpp)
    target_link_libraries(p2premote_linux_host PRIVATE PkgConfig::LINUX_HOST_PIPEWIRE)
endif()
if(P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND)
    set(plasma_screencast_xml "${CMAKE_CURRENT_SOURCE_DIR}/host/linux/zkde-screencast-unstable-v1.xml")
    set(plasma_screencast "${CMAKE_CURRENT_BINARY_DIR}/zkde-screencast-client")
    add_custom_command(OUTPUT "${plasma_screencast}.h" "${plasma_screencast}.c"
        COMMAND "${P2PREMOTE_WAYLAND_SCANNER}" client-header "${plasma_screencast_xml}" "${plasma_screencast}.h"
        COMMAND "${P2PREMOTE_WAYLAND_SCANNER}" private-code "${plasma_screencast_xml}" "${plasma_screencast}.c"
        DEPENDS "${plasma_screencast_xml}" VERBATIM)
    target_sources(p2premote_linux_host PRIVATE host/linux/plasma_virtual_desktop.cpp host/linux/plasma_input.cpp
        host/linux/plasma_cursor.cpp
        "${plasma_screencast}.h" "${plasma_screencast}.c")
    target_include_directories(p2premote_linux_host PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(p2premote_linux_host PRIVATE Qt6::Gui PkgConfig::LINUX_HOST_WAYLAND_CLIENT PkgConfig::LINUX_HOST_LIBEI)
endif()
if(P2PREMOTE_LINUX_HOST_X11 OR P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND)
    target_sources(p2premote_linux_host PRIVATE host/linux/cursor_packet.cpp)
endif()
if(P2PREMOTE_LINUX_HOST_X11 OR P2PREMOTE_LINUX_HOST_WAYLAND OR P2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND)
    target_sources(p2premote_linux_host PRIVATE host/linux/linux_key_map.cpp)
endif()
if(P2PREMOTE_LINUX_HOST_KMS)
    target_sources(p2premote_linux_host PRIVATE host/linux/kms_desktop_session.cpp)
    pkg_check_modules(LINUX_HOST_SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
    add_executable(p2premote_kms_helper host/linux/kms_helper.cpp host/linux/desktop_target.cpp
        host/linux/uinput_injector.cpp host/linux/linux_key_map.cpp proto/input_protocol.cpp)
    target_compile_features(p2premote_kms_helper PRIVATE cxx_std_20)
    target_compile_options(p2premote_kms_helper PRIVATE -Wall -Wextra -Wpedantic)
    target_include_directories(p2premote_kms_helper PRIVATE core/include proto/include)
    target_link_libraries(p2premote_kms_helper PRIVATE PkgConfig::LINUX_HOST_SYSTEMD PkgConfig::LINUX_HOST_KMS pthread)
    add_dependencies(p2premote_linux_host p2premote_kms_helper)
    install(TARGETS p2premote_kms_helper RUNTIME DESTINATION "${P2PREMOTE_LINUX_APP_DIR}")
endif()
set_target_properties(p2premote_linux_host PROPERTIES
    BUILD_RPATH "\$ORIGIN/lib"
    INSTALL_RPATH "\$ORIGIN/lib")
add_custom_command(TARGET p2premote_linux_host POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:p2premote_linux_host>/lib"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${P2PREMOTE_LINUX_MINIRTC_LIBRARY}"
        "$<TARGET_FILE_DIR:p2premote_linux_host>/lib/"
    VERBATIM)

set(P2PREMOTE_LINUX_HOST_EXECUTABLE "${CMAKE_INSTALL_FULL_LIBEXECDIR}/p2premote/p2premote_linux_host")
configure_file(host/linux/p2premote-host.service.in p2premote-host.service @ONLY)
install(TARGETS p2premote_linux_host RUNTIME DESTINATION "${P2PREMOTE_LINUX_APP_DIR}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/p2premote-host.service" DESTINATION "${P2PREMOTE_LINUX_APP_DIR}/units")
if(QT6_IS_SHARED_LIBS_BUILD AND NOT CMAKE_CROSSCOMPILING)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/p2premote-host-qt.conf" "[Paths]\nPrefix=.\nLibraries=lib\nPlugins=qt-plugins\n")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/p2premote-host-qt.conf" DESTINATION "${P2PREMOTE_LINUX_APP_DIR}" RENAME qt.conf)
    qt6_generate_deploy_script(TARGET p2premote_linux_host OUTPUT_SCRIPT p2premote_host_qt_deploy CONTENT "
qt6_deploy_runtime_dependencies(
    EXECUTABLE [[$<TARGET_FILE:p2premote_linux_host>]]
    BIN_DIR [[${P2PREMOTE_LINUX_APP_DIR}]]
    LIB_DIR [[${P2PREMOTE_LINUX_APP_DIR}/lib]]
    PLUGINS_DIR [[${P2PREMOTE_LINUX_APP_DIR}/qt-plugins]]
    NO_TRANSLATIONS
    PRE_EXCLUDE_REGEXES [[^libp2premote_minirtc[.]so$]])
")
    install(SCRIPT "${p2premote_host_qt_deploy}")
endif()

pkg_check_modules(LINUX_LUA REQUIRED IMPORTED_TARGET lua5.4)
pkg_check_modules(LINUX_FUSE3 REQUIRED IMPORTED_TARGET fuse3)
add_library(linux_host_clipboard STATIC
    host/linux/clipboard_session.cpp host/linux/clipboard_endpoint.cpp host/linux/desktop_target.cpp
    viewer/linux/file_clipboard.cpp viewer/linux/plugin_platform.cpp viewer/linux/plugin_staging.cpp
    core/src/plugin_host.cpp proto/plugin_protocol.cpp)
target_compile_features(linux_host_clipboard PUBLIC cxx_std_20)
target_compile_options(linux_host_clipboard PUBLIC -Wall -Wextra -Wpedantic)
target_compile_definitions(linux_host_clipboard PUBLIC P2PREMOTE_LINUX_PLUGIN_DIR="${CMAKE_INSTALL_FULL_DATADIR}/p2premote/plugins")
target_include_directories(linux_host_clipboard PUBLIC proto/include core/include core/src viewer/linux)
target_link_libraries(linux_host_clipboard PUBLIC Qt6::Widgets OpenSSL::Crypto PkgConfig::LINUX_LUA
    PkgConfig::LINUX_FUSE3 PkgConfig::LINUX_HOST_AUDIO dl)
qt6_add_executable(p2premote_clipboard host/linux/clipboard_agent.cpp)
target_link_libraries(p2premote_clipboard PRIVATE linux_host_clipboard)
set_target_properties(p2premote_clipboard PROPERTIES INSTALL_RPATH "\$ORIGIN/lib")
add_dependencies(p2premote_linux_host p2premote_clipboard)
install(TARGETS p2premote_clipboard RUNTIME DESTINATION "${P2PREMOTE_LINUX_APP_DIR}")
if(NOT P2PREMOTE_BUILD_LINUX_VIEWER)
    set(host_plugin_assets)
    foreach(id IN ITEMS clipboard-sync file-clipboard file-transfer keyboard-sync port-forward)
        list(APPEND host_plugin_assets COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/plugins/${id}" "$<TARGET_FILE_DIR:p2premote_linux_host>/plugins/${id}")
        install(DIRECTORY "plugins/${id}" DESTINATION "${CMAKE_INSTALL_DATADIR}/p2premote/plugins")
    endforeach()
    add_custom_target(p2premote_host_plugins ${host_plugin_assets} VERBATIM)
    add_dependencies(p2premote_linux_host p2premote_host_plugins)
endif()
set(P2PREMOTE_XDG_AUTOSTART_DIR "/etc/xdg/autostart" CACHE PATH "System XDG desktop autostart directory")
configure_file(host/linux/clipboard.desktop.in p2premote-clipboard.desktop @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/p2premote-clipboard.desktop" DESTINATION "${P2PREMOTE_XDG_AUTOSTART_DIR}")
if(QT6_IS_SHARED_LIBS_BUILD AND NOT CMAKE_CROSSCOMPILING)
    qt6_generate_deploy_script(TARGET p2premote_clipboard OUTPUT_SCRIPT clipboard_deploy CONTENT "
qt6_deploy_runtime_dependencies(
    EXECUTABLE [[$<TARGET_FILE:p2premote_clipboard>]]
    BIN_DIR [[${P2PREMOTE_LINUX_APP_DIR}]]
    LIB_DIR [[${P2PREMOTE_LINUX_APP_DIR}/lib]]
    PLUGINS_DIR [[${P2PREMOTE_LINUX_APP_DIR}/qt-plugins]]
    NO_TRANSLATIONS)
")
    install(SCRIPT "${clipboard_deploy}")
endif()

enable_testing()
add_executable(linux_clipboard_session_test host/linux/clipboard_session_test.cpp)
target_link_libraries(linux_clipboard_session_test PRIVATE linux_host_clipboard)
add_custom_command(TARGET linux_clipboard_session_test POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/clipboard-sync"
        "$<TARGET_FILE_DIR:linux_clipboard_session_test>/plugins/clipboard-sync"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/file-clipboard"
        "$<TARGET_FILE_DIR:linux_clipboard_session_test>/plugins/file-clipboard"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/file-transfer"
        "$<TARGET_FILE_DIR:linux_clipboard_session_test>/plugins/file-transfer" VERBATIM)
add_test(NAME linux_clipboard_session_test COMMAND linux_clipboard_session_test)
add_test(NAME linux_user_plugin_lock_transfer_test COMMAND linux_clipboard_session_test --lock-transfer)
add_test(NAME linux_user_plugin_terminate_transfer_test COMMAND linux_clipboard_session_test --terminate-transfer)
add_test(NAME linux_user_plugin_kill_transfer_test COMMAND linux_clipboard_session_test --kill-transfer)
add_test(NAME plugin_host_user_bridge_test COMMAND linux_clipboard_session_test --unavailable "${CMAKE_CURRENT_SOURCE_DIR}/plugins")
set_tests_properties(linux_clipboard_session_test linux_user_plugin_lock_transfer_test
    linux_user_plugin_terminate_transfer_test linux_user_plugin_kill_transfer_test plugin_host_user_bridge_test
    PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 22)

add_executable(linux_host_test
    host/linux/linux_host_test.cpp
    host/linux/linux_key_map.cpp
    host/linux/cursor_packet.cpp)
target_compile_features(linux_host_test PRIVATE cxx_std_20)
target_compile_options(linux_host_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(linux_host_test PRIVATE p2premote_linux_host_session)
add_test(NAME linux_host_test COMMAND linux_host_test)
set_tests_properties(linux_host_test PROPERTIES TIMEOUT 10)

find_program(P2PREMOTE_TEST_PYTHON python3)
if(P2PREMOTE_TEST_PYTHON)
    add_test(NAME linux_service_lifecycle_test COMMAND "${P2PREMOTE_TEST_PYTHON}"
        "${CMAKE_CURRENT_SOURCE_DIR}/host/linux/service_lifecycle_test.py" "$<TARGET_FILE:p2premote_linux_host>"
        "${CMAKE_INSTALL_FULL_LIBEXECDIR}/p2premote/gui/p2premote")
    set_tests_properties(linux_service_lifecycle_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 25)
    add_test(NAME linux_tarball_install_test COMMAND "${P2PREMOTE_TEST_PYTHON}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/p2prelease/install_test.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/p2prelease/install.sh"
        "$<TARGET_FILE:p2prelease>")
    set_tests_properties(linux_tarball_install_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()
