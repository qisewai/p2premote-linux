#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "tcp_tunnel.h"

#include <p2premote/tunnel_protocol.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

#if defined(_WIN32)
using SocketHandle = SOCKET;
inline constexpr SocketHandle kInvalid = INVALID_SOCKET;
void Close(SocketHandle fd) { if (fd != kInvalid) closesocket(fd); }
void ShutdownWrite(SocketHandle fd) { if (fd != kInvalid) shutdown(fd, SD_SEND); }
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalid = -1;
void Close(SocketHandle fd) { if (fd >= 0) close(fd); }
void ShutdownWrite(SocketHandle fd) { if (fd >= 0) shutdown(fd, SHUT_WR); }
#endif

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "tcp_tunnel_test failed at line " << __LINE__ << ": " #cond << '\n'; \
        return 1; \
    } \
} while (false)

SocketHandle BindLoopbackListener(std::uint16_t* out_port) {
    const SocketHandle fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == kInvalid) return kInvalid;
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    socklen_t len = sizeof(addr);
    if (bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(fd, 16) != 0 ||
        getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        Close(fd);
        return kInvalid;
    }
    *out_port = ntohs(addr.sin_port);
    return fd;
}

SocketHandle ConnectLoopback(std::uint16_t port) {
    const SocketHandle fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == kInvalid) return kInvalid;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        Close(fd);
        return kInvalid;
    }
    return fd;
}

bool SendAll(SocketHandle fd, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
#if defined(_WIN32)
        const int n = send(fd, data.data() + off, static_cast<int>(data.size() - off), 0);
#else
        const auto n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#endif
        if (n <= 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

std::string RecvUntilEof(SocketHandle fd, std::size_t max_bytes = 2 * 1024 * 1024) {
    std::string out;
    char buf[16384];
    while (out.size() < max_bytes) {
        const auto n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

std::string RecvExact(SocketHandle fd, std::size_t expected) {
    std::string out;
    out.reserve(expected);
    char buf[16384];
    while (out.size() < expected) {
        const auto chunk = std::min<std::size_t>(sizeof(buf), expected - out.size());
        const auto n = recv(fd, buf, static_cast<int>(chunk), 0);
        if (n <= 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

std::uint16_t FindUnusedPort() {
    std::uint16_t port = 0;
    const SocketHandle fd = BindLoopbackListener(&port);
    Close(fd);
    return port;
}

struct BridgePair {
    std::atomic_bool viewer_enabled{true}, host_enabled{true};
    std::atomic_bool allow_v2h{true};
    std::atomic_bool allow_h2v{true};
    std::unique_ptr<p2premote::TcpTunnelEndpoint> viewer;
    std::unique_ptr<p2premote::TcpTunnelEndpoint> host;

    BridgePair() {
        host = std::make_unique<p2premote::TcpTunnelEndpoint>(p2premote::TcpTunnelEndpoint::Mode::host,
            [this](std::string_view frame) {
                if (!allow_h2v.load()) return false;
                viewer->ReceiveFrame(frame);
                return true;
            }, p2premote::TcpTunnelEndpoint::OnChange{}, [this] { return host_enabled.load(); });
        viewer = std::make_unique<p2premote::TcpTunnelEndpoint>(p2premote::TcpTunnelEndpoint::Mode::viewer,
            [this](std::string_view frame) {
                if (!allow_v2h.load()) return false;
                host->ReceiveFrame(frame);
                return true;
            }, p2premote::TcpTunnelEndpoint::OnChange{}, [this] { return viewer_enabled.load(); });
    }

    ~BridgePair() {
        viewer->Stop();
        host->Stop();
    }
};

} // namespace

int main() {
#if defined(_WIN32)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#endif
    BridgePair bridge;

    // Start local echo server supporting concurrent clients and half-close.
    std::uint16_t echo_port = 0;
    const SocketHandle echo_listener = BindLoopbackListener(&echo_port);
    CHECK(echo_listener != kInvalid);
    std::atomic_bool server_stop{false};
    std::thread echo_thread([&] {
        std::vector<std::thread> workers;
        while (!server_stop.load()) {
#if defined(_WIN32)
            WSAPOLLFD pfd{echo_listener, POLLIN, 0};
            if (WSAPoll(&pfd, 1, 50) <= 0) continue;
#else
            pollfd pfd{echo_listener, POLLIN, 0};
            if (poll(&pfd, 1, 50) <= 0) continue;
#endif
            const SocketHandle client = accept(echo_listener, nullptr, nullptr);
            if (client == kInvalid) continue;
            workers.emplace_back([client] {
                char buf[16384];
                while (true) {
                    const auto n = recv(client, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    std::size_t off = 0;
                    while (off < static_cast<std::size_t>(n)) {
#if defined(_WIN32)
                        const int s = send(client, buf + off, static_cast<int>(n - off), 0);
#else
                        const auto s = send(client, buf + off, static_cast<std::size_t>(n) - off, MSG_NOSIGNAL);
#endif
                        if (s <= 0) break;
                        off += static_cast<std::size_t>(s);
                    }
                }
                ShutdownWrite(client);
                Close(client);
            });
        }
        for (auto& w : workers) if (w.joinable()) w.join();
    });

    // 1. Add auto-assigned rule, test 1 MiB echo + half-close (tests window credit replenishment!).
    std::uint16_t local_port = 0;
    std::string err;
    const auto rule_id = bridge.viewer->AddForwardRule(0, echo_port, "Echo", &local_port, &err);
    CHECK(rule_id != 0 && local_port != 0 && err.empty());
    {
        const SocketHandle cli = ConnectLoopback(local_port);
        CHECK(cli != kInvalid);
        std::string payload(1024 * 1024 + 123, '\0');
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>('A' + (i % 26));
        }
        std::string echoed;
        std::thread reader([&] { echoed = RecvUntilEof(cli); });
        CHECK(SendAll(cli, payload));
        ShutdownWrite(cli);
        reader.join();
        Close(cli);
        CHECK(echoed == payload);
    }

    // 2. Concurrent connections (6 parallel clients).
    {
        std::vector<std::thread> clients;
        std::atomic_bool all_ok{true};
        for (int c = 0; c < 6; ++c) {
            clients.emplace_back([&, c] {
                const SocketHandle cli = ConnectLoopback(local_port);
                if (cli == kInvalid) { all_ok = false; return; }
                const std::string msg(64 * 1024 + c * 137, static_cast<char>('0' + c));
                if (!SendAll(cli, msg)) { all_ok = false; Close(cli); return; }
                ShutdownWrite(cli);
                const auto got = RecvUntilEof(cli);
                if (got != msg) all_ok = false;
                Close(cli);
            });
        }
        for (auto& t : clients) t.join();
        CHECK(all_ok.load());
    }

    // 3. Verify transport backpressure does not drop data.
    {
        const SocketHandle cli = ConnectLoopback(local_port);
        CHECK(cli != kInvalid);
        std::string payload(128 * 1024, 'Z');
        bridge.allow_h2v.store(false);
        CHECK(SendAll(cli, payload));
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        bridge.allow_h2v.store(true);
        const auto got = RecvExact(cli, payload.size());
        Close(cli);
        CHECK(got == payload);
    }

    // 4. Verify disconnect & reconnect resets active streams cleanly while keeping rules working.
    {
        const SocketHandle stalled = ConnectLoopback(local_port);
        CHECK(stalled != kInvalid);
        CHECK(SendAll(stalled, "hello"));
        CHECK(RecvExact(stalled, 5) == "hello");
        bridge.viewer->SetTransportReady(false);
        bridge.host->SetTransportReady(false);
        const auto leftover = RecvUntilEof(stalled, 1024);
        Close(stalled);
        CHECK(leftover.empty());

        bridge.viewer->SetTransportReady(true);
        bridge.host->SetTransportReady(true);
        const SocketHandle after_reconnect = ConnectLoopback(local_port);
        CHECK(after_reconnect != kInvalid);
        CHECK(SendAll(after_reconnect, "reconnected"));
        const auto got = RecvExact(after_reconnect, 11);
        Close(after_reconnect);
        CHECK(got == "reconnected");
    }

    // A wildcard listener forwards bytes to the configured IPv6 target.
    {
        const SocketHandle listener = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        CHECK(listener != kInvalid);
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_loopback;
        socklen_t size = sizeof(addr);
        CHECK(bind(listener, reinterpret_cast<sockaddr*>(&addr), size) == 0);
        CHECK(listen(listener, 1) == 0);
        CHECK(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &size) == 0);
        std::uint16_t port{};
        const auto id = bridge.viewer->AddForwardRule(0, ntohs(addr.sin6_port), "IPv6", &port, &err,
            "0.0.0.0", "::1");
        CHECK(id && port);
        const auto rules = bridge.viewer->Rules();
        const auto it = std::ranges::find(rules, id, &p2premote::TunnelRuleSnapshot::id);
        CHECK(it != rules.end() && it->listen_address == "0.0.0.0" && it->target_address == "::1");
        const SocketHandle client = ConnectLoopback(port);
        CHECK(client != kInvalid && SendAll(client, "request"));
        const SocketHandle peer = accept(listener, nullptr, nullptr);
        CHECK(peer != kInvalid && RecvExact(peer, 7) == "request");
        CHECK(SendAll(peer, "reply") && RecvExact(client, 5) == "reply");
        Close(peer);
        Close(client);
        Close(listener);
        CHECK(bridge.viewer->RemoveForwardRule(id));
        CHECK(!bridge.viewer->AddForwardRule(0, echo_port, "", nullptr, &err, "invalid", "::1"));
        CHECK(!bridge.viewer->AddForwardRule(0, echo_port, "", nullptr, &err, "::1", "invalid"));
    }

    // 6. Connecting to unused remote port populates rule last_error and closes client.
    {
        const auto unused_port = FindUnusedPort();
        std::uint16_t err_local = 0;
        const auto err_rule = bridge.viewer->AddForwardRule(0, unused_port, "Unused", &err_local);
        CHECK(err_rule != 0);
        const SocketHandle cli = ConnectLoopback(err_local);
        CHECK(cli != kInvalid);
        CHECK(RecvUntilEof(cli, 1024).empty());
        Close(cli);
        const auto rules = bridge.viewer->Rules();
        const auto it = std::ranges::find(rules, err_rule, &p2premote::TunnelRuleSnapshot::id);
        CHECK(it != rules.end() && !it->last_error.empty());
        CHECK(bridge.viewer->RemoveForwardRule(err_rule));
    }

    // 7. Rule stats & RemoveForwardRule cleanup.
    {
        const auto rules = bridge.viewer->Rules();
        const auto it = std::ranges::find(rules, rule_id, &p2premote::TunnelRuleSnapshot::id);
        CHECK(it != rules.end() && it->bytes_sent > 1024 * 1024 && it->bytes_received > 1024 * 1024);
        CHECK(bridge.viewer->RemoveForwardRule(rule_id));
        CHECK(!bridge.viewer->RemoveForwardRule(rule_id));
        CHECK(bridge.viewer->Rules().empty());
    }

    // Disable each role with an established connection. The host refuses
    // subsequent OPENs; the viewer also releases its listening socket.
    {
        std::uint16_t port{};
        CHECK(bridge.viewer->AddForwardRule(0, echo_port, "Policy", &port));
        auto client = ConnectLoopback(port);
        CHECK(client != kInvalid && SendAll(client, "a") && RecvExact(client, 1) == "a");
        bridge.host_enabled = false;
        CHECK(RecvUntilEof(client).empty());
        Close(client);
        client = ConnectLoopback(port);
        CHECK(client != kInvalid && RecvUntilEof(client).empty());
        Close(client);
        CHECK(!bridge.viewer->Rules().front().last_error.empty());
        bridge.host_enabled = true;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!bridge.host->Enabled() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        client = ConnectLoopback(port);
        CHECK(client != kInvalid && SendAll(client, "b") && RecvExact(client, 1) == "b");
        bridge.viewer_enabled = false;
        CHECK(RecvUntilEof(client).empty());
        Close(client);
        CHECK(!bridge.viewer->AddForwardRule(0, echo_port));
        CHECK(bridge.viewer->Rules().empty());
        CHECK(ConnectLoopback(port) == kInvalid);
    }
    // A departing console drains its established streams on the same transport.
    server_stop.store(true);
    Close(echo_listener);
    if (echo_thread.joinable()) echo_thread.join();

#if defined(_WIN32)
    WSACleanup();
#endif
    return 0;
}
