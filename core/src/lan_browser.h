#pragma once

#include <winsock2.h>
#include <websocket.h>
#include <winrt/Windows.Data.Json.h>
#include <p2premote/lan_tls.h>

#include <array>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace p2premote {

class LanBrowserFiles;

// The LAN listener owns the TCP socket. This object drives the system WebSocket
// protocol component for the lifetime of an upgraded browser connection.
class LanBrowserSocket final {
public:
    static std::unique_ptr<LanBrowserSocket> Serve(SOCKET socket, std::string_view authority,
        std::stop_token stop, bool connection_approval, const LanTlsContext* tls, LanBrowserFiles* files,
        std::string_view proxy_authority, std::string& peer_ip);
    ~LanBrowserSocket();
    bool Send(const winrt::Windows::Data::Json::JsonObject& message);
    bool ReadAuth(winrt::Windows::Data::Json::JsonObject& message, std::stop_token stop);
    bool Pump(std::vector<winrt::Windows::Data::Json::JsonObject>& messages);

private:
    explicit LanBrowserSocket(SOCKET socket) : socket_(socket) {}
    bool FinishSend(WEB_SOCKET_BUFFER* buffers, ULONG count, void* context);

    SOCKET socket_;
    std::unique_ptr<LanTlsSocket> tls_;
    WEB_SOCKET_HANDLE handle_{};
    bool receive_pending_{};
    std::array<WEB_SOCKET_BUFFER, 2> receive_buffers_{};
    void* receive_context_{};
    std::string message_;
};

} // namespace p2premote
