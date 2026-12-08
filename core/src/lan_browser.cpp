#include "lan_browser.h"

#include "lan_socket_io.h"
#include "lan_web_assets.h"

#include <array>
#include <map>
#include <string_view>

namespace p2premote {
namespace {

using winrt::Windows::Data::Json::JsonObject;
constexpr std::size_t max_header_size = 8192;
constexpr std::size_t max_message_size = 128 * 1024;

struct HttpRequest {
    std::string path;
    std::map<std::string, std::string, std::less<>> headers;

    std::string_view Header(std::string_view name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string_view{} : std::string_view(it->second);
    }
};

std::string LowerAscii(std::string_view text) {
    std::string lower(text);
    for (auto& ch : lower) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    return lower;
}

std::string_view Trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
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
    while (header.size() <= max_header_size && !stop.stop_requested() && GetTickCount64() < deadline) {
        const auto count = Read(socket, tls, buffer, sizeof(buffer));
        if (count > 0) {
            header.append(buffer, static_cast<std::size_t>(count));
            if (header.ends_with("\r\n\r\n")) break;
            if (header.find("\r\n\r\n") != std::string::npos) return false;
        } else {
            if (count != -1) return false;
            WSAPOLLFD fd{socket, POLLIN, 0};
            if (WSAPoll(&fd, 1, 25) < 0) return false;
        }
    }
    if (header.size() > max_header_size || !header.ends_with("\r\n\r\n")) return false;
    std::string_view remaining(header);
    const auto first_line = remaining.find("\r\n");
    const auto line = remaining.substr(0, first_line);
    if (line.size() < 14 || !line.starts_with("GET ") || !line.ends_with(" HTTP/1.1")) return false;
    request.path = line.substr(4, line.size() - 13);
    remaining.remove_prefix(first_line + 2);
    while (!remaining.starts_with("\r\n")) {
        const auto end = remaining.find("\r\n");
        const auto field = remaining.substr(0, end);
        remaining.remove_prefix(end + 2);
        const auto colon = field.find(':');
        if (colon == 0 || colon == std::string_view::npos) return false;
        const auto name = LowerAscii(field.substr(0, colon));
        if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) return false;
        const auto value = Trim(field.substr(colon + 1));
        for (const unsigned char c : value) if ((c < 32 && c != '\t') || c == 127) return false;
        if (!request.headers.emplace(name, value).second) return false;
    }
    const auto length = request.Header("content-length");
    return !request.headers.contains("transfer-encoding") && (length.empty() || length == "0");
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
    std::stop_token stop, bool connection_approval, const LanTlsContext* tls_context) {
    auto connection = std::unique_ptr<LanBrowserSocket>(new LanBrowserSocket(socket));
    if (tls_context) {
        connection->tls_ = std::make_unique<LanTlsSocket>(*tls_context, socket);
        if (!connection->tls_->Handshake(true, stop)) return {};
    }
    const auto tls = connection->tls_.get();
    HttpRequest request;
    if (!ReadRequest(socket, tls, request, stop) || request.Header("host") != authority) return {};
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
