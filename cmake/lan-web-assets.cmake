set(web_dir "${CMAKE_CURRENT_SOURCE_DIR}/signaling/cmd/minirtcsignal/web")
set(tweetnacl_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tweetnacl")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${web_dir}/index.html" "${web_dir}/viewer.css" "${web_dir}/viewer.js" "${web_dir}/lan-auth.js"
    "${web_dir}/clipboard-sync.js" "${web_dir}/file-clipboard.js" "${tweetnacl_dir}/nacl-1.0.3.min.js")

function(encode_lan_web_asset var content)
    string(HEX "${content}" bytes)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1,\n" bytes "${bytes}")
    set(${var} "${bytes}" PARENT_SCOPE)
endfunction()

file(READ "${web_dir}/index.html" index)
string(REPLACE "<script src=\"/viewer.js\""
    "<script src=\"/nacl-1.0.3.min.js\" defer></script>\n    <script src=\"/lan-auth.js\" defer></script>\n    <script src=\"/clipboard-sync.js\" defer></script>\n    <script src=\"/file-clipboard.js\" defer></script>\n    <script src=\"/viewer.js\""
    index "${index}")
file(READ "${web_dir}/viewer.css" css)
file(READ "${web_dir}/viewer.js" js)
file(READ "${web_dir}/lan-auth.js" auth)
file(READ "${web_dir}/clipboard-sync.js" clipboard)
file(READ "${web_dir}/file-clipboard.js" file_clipboard)
file(READ "${tweetnacl_dir}/nacl-1.0.3.min.js" tweetnacl)
encode_lan_web_asset(lan_index "${index}")
encode_lan_web_asset(lan_css "${css}")
encode_lan_web_asset(lan_js "${js}")
encode_lan_web_asset(lan_auth_js "${auth}")
encode_lan_web_asset(lan_clipboard_js "${clipboard}")
encode_lan_web_asset(lan_file_clipboard_js "${file_clipboard}")
encode_lan_web_asset(lan_tweetnacl_js "${tweetnacl}")
configure_file("${CMAKE_CURRENT_LIST_DIR}/lan_web_assets.h.in" "${CMAKE_CURRENT_BINARY_DIR}/generated/lan_web_assets.h" @ONLY)
install(FILES "${tweetnacl_dir}/LICENSE" DESTINATION licenses RENAME tweetnacl.txt)
