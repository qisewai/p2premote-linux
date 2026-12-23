#include <p2premote/lan_device.h>
#include <p2premote/lan_trust.h>
#include <p2premote/lan_trust_client.h>
#include <p2premote/machine_auth.h>
#include <p2premote/session_policy.h>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <csignal>
#endif

#include <chrono>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace {

using namespace p2premote;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto loopback = "127.0.0.1";

constexpr std::uint32_t tunnel_ip = 0x64400001; // 100.64.0.1
constexpr std::uint32_t tunnel_peer = 0x647ffffe; // 100.127.255.254
constexpr std::uint32_t host_mask = 0xffffffff;
static_assert(IsLanBrowserIpv4(tunnel_ip));
static_assert(IsLanPeerIpv4(tunnel_ip, tunnel_peer, host_mask, true));
static_assert(!IsLanPeerIpv4(tunnel_ip, tunnel_peer, host_mask, false));
static_assert(!IsLanPeerIpv4(tunnel_ip, 0x643fffff, host_mask, true));
static_assert(!IsLanPeerIpv4(tunnel_ip, 0x64800000, host_mask, true));
static_assert(!IsLanPeerIpv4(0xc0a80001, tunnel_ip, host_mask, true));
static_assert(IsLanPeerIpv4(0xc0a80001, 0xc0a80002, 0xffffff00, false));
static_assert(!IsLanPeerIpv4(0xc0a80001, 0xc0a80102, 0xffffff00, false));
static_assert(!IsLanPeerIpv4(tunnel_ip, tunnel_peer, 0, true));

#if defined(_WIN32)
using SocketId = SOCKET;
constexpr auto invalid_socket = INVALID_SOCKET;
void CloseSocket(SocketId socket) { closesocket(socket); }
bool Nonblocking(SocketId socket) { u_long mode = 1; return ioctlsocket(socket, FIONBIO, &mode) == 0; }
#else
using SocketId = int;
constexpr auto invalid_socket = -1;
void CloseSocket(SocketId socket) { close(socket); }
bool Nonblocking(SocketId socket) { return fcntl(socket, F_SETFL, O_NONBLOCK) == 0; }
#endif

void Require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct Socket {
    SocketId id;
    explicit Socket(SocketId value) : id(value) {}
    ~Socket() { if (id != invalid_socket) CloseSocket(id); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
};

struct Listener {
    Socket socket{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    std::uint16_t port{};

    Listener() {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Require(socket.id != invalid_socket && Nonblocking(socket.id), "listener socket");
        Require(bind(socket.id, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
            listen(socket.id, 4) == 0, "bind loopback listener");
#if defined(_WIN32)
        int size = sizeof(address);
#else
        socklen_t size = sizeof(address);
#endif
        Require(getsockname(socket.id, reinterpret_cast<sockaddr*>(&address), &size) == 0, "bound listener address");
        port = ntohs(address.sin_port);
    }
};

template<class Check>
void WaitFor(Check ready, const char* reason) {
    const auto deadline = Clock::now() + 6s;
    while (Clock::now() < deadline) {
        if (ready()) return;
        std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error(reason);
}

struct Attempt {
    std::mutex mutex;
    std::string code, error, received;
    bool connected{};
    std::jthread server;
    LanTrustClient client;

    Attempt(Listener& listener, LanTrustHost& host, const std::filesystem::path& viewer)
        : server([&](std::stop_token stop) {
            Socket incoming(invalid_socket);
            while (!stop.stop_requested()) {
                incoming.id = accept(listener.socket.id, nullptr, nullptr);
                if (incoming.id != invalid_socket) break;
                std::this_thread::sleep_for(10ms);
            }
            if (incoming.id == invalid_socket || !Nonblocking(incoming.id)) return;
            try {
                LanTlsSocket tls(host.Identity(), static_cast<std::uintptr_t>(incoming.id));
                if (!tls.Handshake(true, stop)) return;
                const auto result = AuthorizeLanViewer(host, tls, loopback, stop);
                if (result.decision == LanTrustDecision::deny) {
                    SendLanFrame(tls, "denied", stop);
                    return;
                }
                if (!SendLanFrame(tls, "control", stop)) return;
                LanTlsFrameReader reader;
                std::string frame;
                if (reader.Wait(tls, frame, stop, 2000)) SendLanFrame(tls, frame, stop);
                tls.Shutdown();
            } catch (...) {}
        }), client(loopback, listener.port, "Test viewer", viewer, [this](LanTrustClient::Event event, std::string value) {
            const std::lock_guard guard(mutex);
            if (event == LanTrustClient::Event::confirm_host) code = std::move(value);
            if (event == LanTrustClient::Event::denied) error = std::move(value);
            if (event == LanTrustClient::Event::accepted) connected = value == "control";
            if (event == LanTrustClient::Event::message) received = std::move(value);
        }) {}

    std::string PairCode() { const std::lock_guard guard(mutex); return code; }
    bool Accepted() { const std::lock_guard guard(mutex); return connected; }
    bool Denied() { const std::lock_guard guard(mutex); return !error.empty(); }

    void CheckSignal() {
        WaitFor([&] { return Accepted(); }, "trusted connection was not accepted");
        client.Send("media signal");
        WaitFor([&] { const std::lock_guard guard(mutex); return received == "media signal"; }, "TLS media signaling");
    }
};

std::string PairToken(LanTrustHost& host, const LanDesktopOwner& owner, Attempt& attempt) {
    WaitFor([&] { return !attempt.PairCode().empty() && host.Command("list", owner).starts_with("ok\npair\t"); },
        "pairing prompt did not reach both peers");
    const auto row = host.Command("list", owner).substr(8);
    const auto separator = row.find('\t');
    Require(separator == 64 && row.substr(separator + 1, 6) == attempt.PairCode(), "pairing numbers differ");
    return row.substr(0, separator);
}

void TestMachineAuth(const std::filesystem::path& path) {
    constexpr auto number = "123456789";
    constexpr auto nonce = "XV1dXV1dXV1dXV1dXV1dXV1dXV1dXV1dXV1dXV1dXV0";
    constexpr auto code = "LoopbackMachineCode";
    const auto proof = MachineAccessProof(number, nonce, code);
    Require(proof == std::string(nonce) + "\nQ1CqWVcy_I_kBynYszCyz6CZNbvUsHyCi6je62USLzs", "machine proof wire format");
    MachineHostAuth host(path / "machine");
    MachineHostAuth reopened(path / "machine");
    Require(!host.PublicKey().empty() && host.PublicKey() == reopened.PublicKey(), "machine identity survives reopening");
    Require(!host.SignChallenge(nonce).empty() && host.SignChallenge("short").empty(), "machine identity challenge format");
    Require(host.Verify(number, proof, code), "machine verifier rejected correct code");
    Require(!host.Verify(number, proof, code, 1), "machine verifier accepted expired code");
    Require(!host.Verify("987654321", proof, code), "machine proof accepted for different host");
    for (int i = 0; i < 9; ++i) Require(!host.Verify(number, proof, "WrongTestCode"), "wrong machine code accepted");
    Require(!host.Verify(number, proof, code), "machine verifier did not enforce cooldown");
}

void TestTrust(const std::filesystem::path& path) {
    const LanDesktopOwner owner{"1000", true};
    const LanDesktopOwner other{"1001", true};
    const auto host_path = path / "host";
    const auto viewer = path / "viewer";
    const auto viewer_id = LanTlsContext::Device(viewer).DeviceId();
    Listener listener;
    {
        LanTrustHost host(host_path, {}, [&] { return owner; });
        Attempt attempt(listener, host, viewer);
        const auto token = PairToken(host, owner, attempt);
        Require(host.Command("decide " + token + " remember", other) == "not-found\n", "different owner can approve");
        Require(host.Command("decide " + token + " remember", owner) == "ok\n", "remember approval rejected");
        Require(!host.IsTrusted(viewer_id, owner.id) && !attempt.Accepted(), "trust saved before viewer confirmed");
        attempt.client.Confirm(true);
        attempt.CheckSignal();
        Require(host.IsTrusted(viewer_id, owner.id) && !host.IsTrusted(viewer_id, other.id), "remembered owner scoping");
    }
    {
        LanTrustHost host(host_path, {}, [&] { return owner; });
        Require(host.IsTrusted(viewer_id, owner.id), "trust did not survive restart");
        {
            Attempt attempt(listener, host, viewer);
            attempt.CheckSignal();
            Require(attempt.PairCode().empty(), "matched host pin prompted again");
        }
        Require(std::filesystem::remove(LanHostPin(viewer, loopback, listener.port)), "clear the remembered host pin");
        {
            Attempt attempt(listener, host, viewer);
            const auto token = PairToken(host, owner, attempt);
            Require(host.Command("decide " + token + " remember", owner) == "ok\n", "re-pair known viewer");
            attempt.client.Confirm(true);
            attempt.CheckSignal();
        }
        Require(host.Command("revoke " + viewer_id, owner) == "ok\n", "unable to revoke");
        Require(!host.IsTrusted(viewer_id, owner.id), "revoked key is still trusted");
    }
    {
        LanTrustHost host(host_path, {}, [&] { return owner; });
        Require(!host.IsTrusted(viewer_id, owner.id), "revocation did not survive restart");
        const auto temporary_viewer = path / "once";
        Attempt attempt(listener, host, temporary_viewer);
        const auto token = PairToken(host, owner, attempt);
        Require(host.Command("decide " + token + " once", owner) == "ok\n", "one-time approval rejected");
        attempt.client.Confirm(true);
        attempt.CheckSignal();
        Require(host.Command("list", owner) == "ok\n", "one-time approval was persisted");
    }
    {
        LanTrustHost host(host_path, {}, [&] { return owner; });
        const LanTrustPeer browser{LanRandomId(), "Browser", loopback, true};
        LanTrustDecision decision{LanTrustDecision::deny};
        std::jthread request([&](std::stop_token stop) {
            decision = host.Authorize(browser, owner, "123456", stop, [] { return true; });
        });
        WaitFor([&] { return host.Command("list", owner).starts_with("ok\npair\t"); }, "browser request did not prompt");
        const auto token = host.Command("list", owner).substr(8, 64);
        Require(host.Command("decide " + token + " remember", owner) == "error\n", "browser without proof must not be remembered");
        Require(host.Command("decide " + token + " once", owner) == "ok\n", "browser one-time approval rejected");
        request.join();
        Require(decision == LanTrustDecision::once && !host.IsTrusted(browser.id, owner.id, true), "browser was persisted");
    }
    {
        LanTrustHost replacement(path / "replacement", {}, [&] { return owner; });
        Attempt attempt(listener, replacement, viewer);
        WaitFor([&] { return attempt.Denied(); }, "unknown host key was not rejected");
        Require(attempt.PairCode().empty() && !attempt.Accepted(), "host pin allowed implicit replacement");
    }
}

} // namespace

int main() {
#if defined(_WIN32)
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    const auto directory = std::filesystem::temp_directory_path() / ("p2premote-trust-" + LanRandomId());
    int status{};
    try {
        const auto id = LoadLanHostId(directory / "lan-host");
        Require(ValidLanHostId(id) && id == LoadLanHostId(directory / "lan-host"),
            "LAN host identity changed when reopened");
        Require(id != LoadLanHostId(directory / "another-installation"), "LAN installations shared an identity");
        Require(LanHostNumber("89abcdef0123456789abcdef01234567") == "746199715",
            "LAN number must use the same SHA-256 bytes and byte order on every platform");
        TestTrust(directory);
        TestMachineAuth(directory);
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; status = 1; }
    std::error_code unused;
    std::filesystem::remove_all(directory, unused);
#if defined(_WIN32)
    WSACleanup();
#endif
    return status;
}
