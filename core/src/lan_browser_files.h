#pragma once

#include <winsock2.h>
#include <p2premote/lan_tls.h>

#include "lan_browser_file_sessions.h"

#include <atomic>

namespace p2premote {

// One capability per accepted browser control session. Never set by an HTTP request.
class LanBrowserFiles {
public:
    void Grant(std::string token, std::string owner) { sessions_.Grant(std::move(token), std::move(owner)); }
    void Revoke() { sessions_.Revoke(); }
    void Serve(SOCKET socket, LanTlsSocket& tls, bool upload, std::string_view token,
        std::string_view name, std::size_t length, std::string_view initial, std::stop_token stop);

private:
    lan_files::Sessions sessions_;
    std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
};

std::string LanBrowserFileOwner();

} // namespace p2premote
