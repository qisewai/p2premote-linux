#include "lan_browser.h"

#include "lan_browser_files.h"
#include "lan_browser_file_rules.h"
#include "lan_socket_io.h"
#include "lan_web_assets.h"
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <shlobj.h>

#include <array>
#include <string_view>

namespace p2premote {
namespace {

using winrt::Windows::Data::Json::JsonObject;
constexpr std::size_t max_message_size = 128 * 1024;

using lan_files::HttpRequest;
using lan_files::LowerAscii;
using lan_files::Trim;

// A local program can also connect to loopback. Only tailscaled may supply
// the peer address used by the connection-code throttling logic.
bool FromTailscale(SOCKET socket) {
    sockaddr_in local{}, peer{};
    int size = sizeof(local);
    if (getsockname(socket, reinterpret_cast<sockaddr*>(&local), &size) ||
        getpeername(socket, reinterpret_cast<sockaddr*>(&peer), &size)) return false;
    ULONG bytes{};
    if (GetExtendedTcpTable(nullptr, &bytes, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0)
        != ERROR_INSUFFICIENT_BUFFER) return false;
    std::vector<BYTE> buffer(bytes);
    auto* table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    if (GetExtendedTcpTable(table, &bytes, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0)) return false;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwLocalAddr != peer.sin_addr.s_addr || row.dwLocalPort != peer.sin_port ||
            row.dwRemoteAddr != local.sin_addr.s_addr || row.dwRemotePort != local.sin_port) continue;
        const winrt::handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, row.dwOwningPid)};
        DWORD session{};
        wchar_t image[MAX_PATH]{};
        DWORD length = MAX_PATH;
        if (!process || !ProcessIdToSessionId(row.dwOwningPid, &session) || session != 0 ||
            !QueryFullProcessImageNameW(process.get(), 0, image, &length)) return false;
        PWSTR root{};
        if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &root))) return false;
        const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> folder(root, CoTaskMemFree);
        const auto expected = std::wstring(root) + L"\\Tailscale\\tailscaled.exe";
        return _wcsicmp(image, expected.c_str()) == 0;
    }
    return false;
}

int Read(SOCKET socket, LanTlsSocket* tls, char* bytes, int size) {
    if (tls) return tls->Read(bytes, size);
    const int count = recv(socket, bytes, size, 0);
    return count >= 0 ? count : (WSAGetLastError() == WSAEWOULDBLOCK ? -1 : -2);
}

bool ReadRequest(SOCKET socket, LanTlsSocket* tls, HttpRequest& request, std::stop_token stop) {
    const auto deadline = GetTickCount64() + 1500;
    std::string header;
    char buffer[2048];
    while (header.size() <= lan_files::max_header_size && !stop.stop_requested() && GetTickCount64() < deadline) {
        const auto count = Read(socket, tls, buffer, sizeof(buffer));
        if (count > 0) {
            header.append(buffer, static_cast<std::size_t>(count));
            if (header.find("\r\n\r\n") != std::string::npos) break;
        } else {
            if (count != -1) return false;
            WSAPOLLFD fd{socket, POLLIN, 0};
            if (WSAPoll(&fd, 1, 25) < 0) return false;
        }
    }
    return lan_files::ParseHead(header, request);
}

bool HasUpgradeToken(std::string_view value) {
    while (!value.empty()) {
        const auto comma = value.find(',');
        if (LowerAscii(Trim(value.substr(0, comma))) == "upgrade") return true;
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1);
    }
    return false;
}

bool Write(SOCKET socket, LanTlsSocket* tls, std::string_view bytes) {
    return tls ? tls->Write(bytes, {}, 1000) : SendAll(socket, bytes, 1000);
}

void Reply(SOCKET socket, LanTlsSocket* tls, std::string_view status, std::string_view type, std::string_view body,
    std::string_view authority) {
    const auto headers = std::string("HTTP/1.1 ") + std::string(status) +
        "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "Referrer-Policy: no-referrer\r\nX-Frame-Options: DENY\r\n"
        "Content-Security-Policy: default-src 'self'; img-src 'self' data:; connect-src 'self' " + (tls ? "wss://" : "ws://") + std::string(authority) +
        "; frame-ancestors 'none'; object-src 'none'; base-uri 'none'; form-action 'none'\r\nContent-Type: " +
        std::string(type) + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    if (Write(socket, tls, headers)) Write(socket, tls, body);
}

template<std::size_t Size>
std::string_view Asset(const unsigned char (&bytes)[Size]) {
    return {reinterpret_cast<const char*>(bytes), Size};
}

} // namespace

std::unique_ptr<LanBrowserSocket> LanBrowserSocket::Serve(SOCKET socket, std::string_view authority,
    std::stop_token stop, bool connection_approval, const LanTlsContext* tls_context, LanBrowserFiles* files,
    std::string_view proxy_authority, std::string& peer_ip) {
    auto connection = std::unique_ptr<LanBrowserSocket>(new LanBrowserSocket(socket));
    if (tls_context) {
        connection->tls_ = std::make_unique<LanTlsSocket>(*tls_context, socket);
        if (!connection->tls_->Handshake(true, stop)) return {};
    }
    const auto tls = connection->tls_.get();
    HttpRequest request;
    if (!ReadRequest(socket, tls, request, stop)) return {};
    if (tls && lan_files::IsServeRequest(request, proxy_authority)) {
        if (!FromTailscale(socket)) return {};
        // Keep code-attempt limits per tailnet peer instead of locking out the whole proxy.
        const std::string source(request.Header("x-forwarded-for"));
        IN6_ADDR address{};
        if (InetPtonA(AF_INET, source.c_str(), &address) != 1 && InetPtonA(AF_INET6, source.c_str(), &address) != 1)
            return {};
        peer_ip = source;
        authority = proxy_authority;
    } else if (request.Header("host") != authority || request.headers.contains("x-forwarded-host")) {
        return {};
    }
    if (request.path == lan_files::route) {
        const auto origin = request.Header("origin");
        if (!tls || !files) Reply(socket, tls, "404 Not Found", "text/plain", {}, authority);
        else if ((request.post || request.headers.contains("origin")) && origin != "https://" + std::string(authority)) {
            Reply(socket, tls, "403 Forbidden", "text/plain", {}, authority);
        } else if (request.post && request.Header("content-type") != "application/octet-stream") {
            Reply(socket, tls, "415 Unsupported Media Type", "text/plain", {}, authority);
        } else {
            const auto length = request.post ? *lan_files::Length(request.Header("content-length")) : 0;
            files->Serve(socket, *tls, request.post, request.Header("x-p2p-file-token"),
                request.Header("x-p2p-file-name"), length, request.initial, stop);
        }
        if (tls) tls->Shutdown();
        return {};
    }
    if (request.path != "/signal") {
        if (request.path == "/") {
            const auto index = Asset(lan_index);
            std::string html(index);
            if (connection_approval) {
                if (const auto head = html.find("</head>"); head != std::string::npos) {
                    html.insert(head, "<meta name=\"p2premote-lan-approval\" content=\"trust\">\n");
                }
            }
            Reply(socket, tls, "200 OK", "text/html; charset=utf-8", html, authority);
        } else if (request.path == "/viewer.css") Reply(socket, tls, "200 OK", "text/css; charset=utf-8", Asset(lan_css), authority);
        else if (request.path == "/viewer.js") Reply(socket, tls, "200 OK", "text/javascript; charset=utf-8", Asset(lan_js), authority);
        else if (request.path == "/lan-auth.js") Reply(socket, tls, "200 OK", "text/javascript; charset=utf-8", Asset(lan_auth_js), authority);
        else if (request.path == "/nacl-1.0.3.min.js") Reply(socket, tls, "200 OK", "text/javascript; charset=utf-8", Asset(lan_tweetnacl_js), authority);
        else if (request.path == "/clipboard-sync.js") Reply(socket, tls, "200 OK", "text/javascript; charset=utf-8", Asset(lan_clipboard_js), authority);
        else if (request.path == "/file-clipboard.js") Reply(socket, tls, "200 OK", "text/javascript; charset=utf-8", Asset(lan_file_clipboard_js), authority);
        else Reply(socket, tls, "404 Not Found", "text/plain", {}, authority);
        if (tls) tls->Shutdown();
        return {};
    }
    if (request.Header("origin") != (tls ? "https://" : "http://") + std::string(authority) ||
        LowerAscii(request.Header("upgrade")) != "websocket" || !HasUpgradeToken(request.Header("connection"))) {
        Reply(socket, tls, "403 Forbidden", "text/plain", {}, authority);
        return {};
    }

    if (FAILED(WebSocketCreateServerHandle(nullptr, 0, &connection->handle_))) return {};
    std::vector<WEB_SOCKET_HTTP_HEADER> headers;
    for (auto& [name, value] : request.headers) {
        headers.push_back({const_cast<char*>(name.data()), static_cast<ULONG>(name.size()),
            value.data(), static_cast<ULONG>(value.size())});
    }
    WEB_SOCKET_HTTP_HEADER* response{};
    ULONG response_count{};
    if (FAILED(WebSocketBeginServerHandshake(connection->handle_, nullptr, nullptr, 0, headers.data(),
            static_cast<ULONG>(headers.size()), &response, &response_count))) return {};
    std::string upgrade = "HTTP/1.1 101 Switching Protocols\r\n";
    for (ULONG i = 0; i < response_count; ++i) {
        upgrade.append(response[i].pcName, response[i].ulNameLength).append(": ")
            .append(response[i].pcValue, response[i].ulValueLength).append("\r\n");
    }
    if (!Write(socket, tls, upgrade + "\r\n") || FAILED(WebSocketEndServerHandshake(connection->handle_)) ||
        FAILED(WebSocketReceive(connection->handle_, nullptr, nullptr))) return {};
    return connection;
}

LanBrowserSocket::~LanBrowserSocket() {
    if (handle_) {
        if (receive_context_) WebSocketCompleteAction(handle_, receive_context_, 0);
        WebSocketAbortHandle(handle_);
        WebSocketDeleteHandle(handle_);
    }
}

bool LanBrowserSocket::FinishSend(WEB_SOCKET_BUFFER* buffers, ULONG count, void* context) {
    ULONG transferred{};
    for (ULONG i = 0; i < count; ++i) {
        const auto& data = buffers[i].Data;
        if (!Write(socket_, tls_.get(), {reinterpret_cast<const char*>(data.pbBuffer), data.ulBufferLength})) {
            WebSocketCompleteAction(handle_, context, transferred);
            return false;
        }
        transferred += data.ulBufferLength;
    }
    WebSocketCompleteAction(handle_, context, transferred);
    return true;
}

bool LanBrowserSocket::Send(const JsonObject& message) {
    auto wire = winrt::to_string(message.Stringify());
    if (wire.size() > max_message_size) return false;
    WEB_SOCKET_BUFFER data{};
    data.Data = {reinterpret_cast<BYTE*>(wire.data()), static_cast<ULONG>(wire.size())};
    if (FAILED(WebSocketSend(handle_, WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, &data, nullptr))) return false;
    for (;;) {
        WEB_SOCKET_BUFFER buffers[2]{};
        ULONG count = 2;
        WEB_SOCKET_ACTION action{};
        WEB_SOCKET_BUFFER_TYPE type{};
        void* context{};
        if (FAILED(WebSocketGetAction(handle_, WEB_SOCKET_SEND_ACTION_QUEUE, buffers, &count, &action,
                &type, nullptr, &context))) return false;
        if (action == WEB_SOCKET_SEND_TO_NETWORK_ACTION) {
            if (!FinishSend(buffers, count, context)) return false;
        } else {
            if (action != WEB_SOCKET_NO_ACTION) WebSocketCompleteAction(handle_, context, 0);
            return action == WEB_SOCKET_INDICATE_SEND_COMPLETE_ACTION;
        }
    }
}

bool LanBrowserSocket::ReadAuth(JsonObject& message, std::stop_token stop) {
    const auto deadline = GetTickCount64() + 3000;
    while (!stop.stop_requested() && GetTickCount64() < deadline) {
        std::vector<JsonObject> messages;
        if (!Pump(messages)) return false;
        if (!messages.empty()) {
            if (messages.size() != 1) return false;
            message = std::move(messages.front());
            return true;
        }
        WSAPOLLFD fd{socket_, POLLIN, 0};
        if (WSAPoll(&fd, 1, 25) < 0) return false;
    }
    return false;
}

bool LanBrowserSocket::Pump(std::vector<JsonObject>& messages) {
    for (unsigned actions = 0; actions < 128; ++actions) {
        if (receive_pending_) {
            const auto& data = receive_buffers_.front().Data;
            const auto read = Read(socket_, tls_.get(), reinterpret_cast<char*>(data.pbBuffer), static_cast<int>(data.ulBufferLength));
            if (read == -1) return true;
            WebSocketCompleteAction(handle_, receive_context_, read > 0 ? static_cast<ULONG>(read) : 0);
            receive_pending_ = false;
            receive_context_ = nullptr;
            if (read <= 0) return false;
        }

        ULONG count = static_cast<ULONG>(receive_buffers_.size());
        WEB_SOCKET_ACTION action{};
        WEB_SOCKET_BUFFER_TYPE type{};
        void* context{};
        if (FAILED(WebSocketGetAction(handle_, WEB_SOCKET_RECEIVE_ACTION_QUEUE, receive_buffers_.data(), &count,
                &action, &type, nullptr, &context))) return false;
        if (action == WEB_SOCKET_NO_ACTION) return true;
        if (action == WEB_SOCKET_RECEIVE_FROM_NETWORK_ACTION) {
            if (count == 0 || receive_buffers_.front().Data.ulBufferLength == 0) {
                WebSocketCompleteAction(handle_, context, 0);
                return false;
            }
            receive_context_ = context;
            receive_pending_ = true;
            continue;
        }
        if (action == WEB_SOCKET_SEND_TO_NETWORK_ACTION) {
            if (!FinishSend(receive_buffers_.data(), count, context)) return false;
            continue;
        }
        bool complete_message{};
        if (action == WEB_SOCKET_INDICATE_RECEIVE_COMPLETE_ACTION) {
            const auto& data = receive_buffers_.front().Data;
            if (count == 0 || (type != WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE && type != WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) ||
                data.ulBufferLength > max_message_size - message_.size()) {
                WebSocketCompleteAction(handle_, context, 0);
                return false;
            }
            if (data.ulBufferLength) message_.append(reinterpret_cast<const char*>(data.pbBuffer), data.ulBufferLength);
            complete_message = type == WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
        }
        WebSocketCompleteAction(handle_, context, 0);
        if (complete_message) {
            JsonObject json{nullptr};
            try {
                if (!JsonObject::TryParse(winrt::to_hstring(message_), json)) return false;
            } catch (const winrt::hresult_error&) {
                return false;
            }
            messages.push_back(std::move(json));
            message_.clear();
        }
        if (action == WEB_SOCKET_INDICATE_RECEIVE_COMPLETE_ACTION &&
            FAILED(WebSocketReceive(handle_, nullptr, nullptr))) return false;
    }
    return true;
}

} // namespace p2premote
