#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "tcp_tunnel.h"

#include <p2premote/tunnel_protocol.h>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <utility>

namespace p2premote {
namespace {

constexpr std::size_t kMaxForwardRules = 16;
constexpr std::size_t kMaxConcurrentStreams = 32;
constexpr std::size_t kMaxOutboundQueueFrames = 2048;
constexpr auto kConnectTimeout = std::chrono::seconds(8);

#if defined(_WIN32)
using SocketHandle = SOCKET;
inline constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
using PollStruct = WSAPOLLFD;

int LastSocketError() noexcept {
    return WSAGetLastError();
}

bool IsWouldBlock(int err) noexcept {
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool IsConnectInProgress(int err) noexcept {
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS || err == WSAEALREADY;
}

bool IsTransientSocketError(int err) noexcept {
    return err == WSAEINTR || err == WSAEWOULDBLOCK;
}

void CloseSocket(SocketHandle fd) noexcept {
    if (fd != kInvalidSocket) closesocket(fd);
}

void ShutdownWrite(SocketHandle fd) noexcept {
    if (fd != kInvalidSocket) shutdown(fd, SD_SEND);
}

bool SetNonBlocking(SocketHandle fd) noexcept {
    u_long mode = 1;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
}

void SetListenerOptions(SocketHandle fd) noexcept {
    const BOOL exclusive = TRUE;
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
}

void SetTcpNoDelay(SocketHandle fd) noexcept {
    const BOOL on = TRUE;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
}

int SocketRecv(SocketHandle fd, char* buf, std::size_t len) noexcept {
    return recv(fd, buf, static_cast<int>(len), 0);
}

int SocketSend(SocketHandle fd, const char* buf, std::size_t len) noexcept {
    return send(fd, buf, static_cast<int>(len), 0);
}

int PollSockets(PollStruct* fds, std::size_t count, int timeout_ms) noexcept {
    return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms);
}

TunnelErrorCode MapConnectError(int err) noexcept {
    if (err == WSAETIMEDOUT) return TunnelErrorCode::timeout;
    if (err == WSAECONNREFUSED) return TunnelErrorCode::refused;
    return TunnelErrorCode::io_error;
}
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalidSocket = -1;
using PollStruct = pollfd;

int LastSocketError() noexcept {
    return errno;
}

bool IsWouldBlock(int err) noexcept {
    return err == EAGAIN || err == EWOULDBLOCK;
}

bool IsConnectInProgress(int err) noexcept {
    return err == EINPROGRESS || err == EALREADY;
}

bool IsTransientSocketError(int err) noexcept {
    return err == EINTR || err == EAGAIN || err == EWOULDBLOCK;
}

void CloseSocket(SocketHandle fd) noexcept {
    if (fd >= 0) close(fd);
}

void ShutdownWrite(SocketHandle fd) noexcept {
    if (fd >= 0) shutdown(fd, SHUT_WR);
}

bool SetNonBlocking(SocketHandle fd) noexcept {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void SetListenerOptions(SocketHandle fd) noexcept {
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
}

void SetTcpNoDelay(SocketHandle fd) noexcept {
    const int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

ssize_t SocketRecv(SocketHandle fd, char* buf, std::size_t len) noexcept {
    return recv(fd, buf, len, 0);
}

ssize_t SocketSend(SocketHandle fd, const char* buf, std::size_t len) noexcept {
    return send(fd, buf, len, MSG_NOSIGNAL);
}

int PollSockets(PollStruct* fds, std::size_t count, int timeout_ms) noexcept {
    return poll(fds, static_cast<nfds_t>(count), timeout_ms);
}

TunnelErrorCode MapConnectError(int err) noexcept {
    if (err == ETIMEDOUT) return TunnelErrorCode::timeout;
    if (err == ECONNREFUSED) return TunnelErrorCode::refused;
    return TunnelErrorCode::io_error;
}
#endif

SocketHandle CreateTcpSocket(int family = AF_INET) noexcept {
#if defined(_WIN32)
    return socket(family, SOCK_STREAM, IPPROTO_TCP);
#elif defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    return socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
#else
    const int fd = socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (fd >= 0 && (!SetNonBlocking(fd) || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

struct SocketAddress {
    sockaddr_storage storage{};
    socklen_t length{};

    sockaddr* data() { return reinterpret_cast<sockaddr*>(&storage); }
    std::uint16_t port() const {
        if (storage.ss_family == AF_INET6)
            return ntohs(reinterpret_cast<const sockaddr_in6*>(&storage)->sin6_port);
        return ntohs(reinterpret_cast<const sockaddr_in*>(&storage)->sin_port);
    }
};

std::optional<SocketAddress> ParseAddress(std::string_view host, std::uint16_t port) {
    if (host.size() > 255 || host.find('\0') != host.npos) return std::nullopt;
    const std::string ip(NormalizeTunnelTarget(host));
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    addrinfo* result{};
    if (getaddrinfo(ip.c_str(), std::to_string(port).c_str(), &hints, &result) != 0) return std::nullopt;
    SocketAddress address;
    if (result->ai_addrlen <= sizeof(address.storage)) {
        address.length = static_cast<socklen_t>(result->ai_addrlen);
        std::memcpy(&address.storage, result->ai_addr, address.length);
    }
    freeaddrinfo(result);
    if (!address.length) return std::nullopt;
    return address;
}

SocketHandle AcceptTcpSocket(SocketHandle listener) noexcept {
#if defined(_WIN32)
    return accept(listener, nullptr, nullptr);
#elif defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    return accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    const int fd = accept(listener, nullptr, nullptr);
    if (fd >= 0 && (!SetNonBlocking(fd) || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

int ReadPendingSocketError(SocketHandle fd) noexcept {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0) {
        return LastSocketError();
    }
    return err;
}

std::string DescribeOpenErr(TunnelErrorCode code, std::string_view detail) {
    switch (code) {
    case TunnelErrorCode::refused:
        return "远端端口未监听或拒绝连接";
    case TunnelErrorCode::forbidden:
        return detail.empty() ? "远端拒绝该转发目标" : std::string(detail);
    case TunnelErrorCode::limit_reached:
        return "隧道并发连接数已达上限";
    case TunnelErrorCode::timeout:
        return "连接远端端口超时";
    case TunnelErrorCode::io_error:
    default:
        return detail.empty() ? "连接远端端口失败" : std::string(detail);
    }
}

struct ForwardRule {
    std::uint32_t id{};
    std::string listen_address;
    std::string target_address;
    std::uint16_t local_port{};
    std::uint16_t remote_port{};
    std::string label;
    std::string last_error;
    SocketHandle listen_fd{kInvalidSocket};
    std::uint64_t bytes_sent{};
    std::uint64_t bytes_received{};
};

struct TunnelStream {
    enum class Phase { connecting, open };

    std::uint32_t id{};
    std::uint32_t rule_id{}; // 0 on host side
    std::uint16_t remote_port{};
    SocketHandle fd{kInvalidSocket};
    Phase phase{Phase::connecting};
    std::chrono::steady_clock::time_point connect_deadline{};
    std::uint32_t send_window{tunnel_initial_window};
    std::size_t unacked_consumed{};
    std::string write_buf;
    std::size_t write_offset{};
    bool local_eof{};
    bool remote_eof{};
    bool shutdown_sent{};
    bool rst_on_close{};
};

} // namespace

struct TcpTunnelEndpoint::PendingCommand {
    enum class Kind { add_rule, remove_rule };

    Kind kind{};
    std::string listen_address;
    std::string target_address;
    std::uint16_t local_port{};
    std::uint16_t remote_port{};
    std::string label;
    std::uint32_t rule_id{};

    std::uint16_t assigned_port{};
    bool ok{};
    std::string error;
    bool done{};
};

struct TcpTunnelEndpoint::State {
    explicit State(Mode m) : mode(m) {}

    ~State() {
        for (auto& [id, stream] : streams) CloseSocket(stream.fd);
        streams.clear();
        for (auto& rule : rules) CloseSocket(rule.listen_fd);
        rules.clear();
    }

    Mode mode;
    std::vector<ForwardRule> rules;
    std::map<std::uint32_t, TunnelStream> streams;
    std::deque<std::string> outbound;
    std::uint32_t next_rule_id{1};
    std::uint32_t next_stream_id{1};
    std::size_t round_robin_offset{};
    std::uint64_t seen_epoch{};
    bool snapshots_dirty{};

    ForwardRule* FindRule(std::uint32_t rule_id) noexcept {
        for (auto& rule : rules) {
            if (rule.id == rule_id) return &rule;
        }
        return nullptr;
    }

    bool EnqueueOutbound(std::string frame) {
        if (outbound.size() >= kMaxOutboundQueueFrames) return false;
        outbound.push_back(std::move(frame));
        return true;
    }

    void CloseStream(std::uint32_t stream_id, bool send_rst, const std::function<void()>& publish_before_close = {}) {
        const auto it = streams.find(stream_id);
        if (it == streams.end()) return;
        if (send_rst) {
            if (auto rst = EncodeTunnelFrame(TunnelMessageType::rst, stream_id)) EnqueueOutbound(std::move(*rst));
        }
        const SocketHandle fd = it->second.fd;
        streams.erase(it);
        if (mode == Mode::viewer) {
            snapshots_dirty = true;
            if (publish_before_close) publish_before_close();
        }
        CloseSocket(fd);
    }

    void ResetAllStreams() {
        for (auto& [id, stream] : streams) CloseSocket(stream.fd);
        streams.clear();
        outbound.clear();
        if (mode == Mode::viewer) snapshots_dirty = true;
    }

    std::vector<TunnelRuleSnapshot> BuildSnapshots() const {
        std::vector<TunnelRuleSnapshot> out;
        out.reserve(rules.size());
        for (const auto& rule : rules) {
            std::uint32_t active{};
            for (const auto& [id, stream] : streams) {
                if (stream.rule_id == rule.id) ++active;
            }
            out.push_back({rule.id, rule.local_port, rule.remote_port, active, rule.bytes_sent, rule.bytes_received,
                rule.listen_fd != kInvalidSocket, rule.label, rule.last_error, rule.listen_address, rule.target_address});
        }
        return out;
    }
};

TcpTunnelEndpoint::TcpTunnelEndpoint(Mode mode, SendFrame send_frame, OnChange on_change,
    std::function<bool()> enabled)
    : mode_(mode), on_change_(std::move(on_change)), check_enabled_(std::move(enabled)),
      enabled_(!check_enabled_ || check_enabled_()), send_frame_(std::move(send_frame)),
      transport_ready_(static_cast<bool>(send_frame_)) {
#if defined(_WIN32)
    WSADATA wsa{};
    wsa_initialized_ = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    if (wsa_initialized_) {
        const SocketHandle listener = CreateTcpSocket();
        if (listener != kInvalidSocket) {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            socklen_t len = sizeof(addr);
            if (bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
                listen(listener, 1) == 0 &&
                getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
                const SocketHandle tx = CreateTcpSocket();
                if (tx != kInvalidSocket && connect(tx, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
                    const SocketHandle rx = accept(listener, nullptr, nullptr);
                    if (rx != kInvalidSocket && SetNonBlocking(tx) && SetNonBlocking(rx)) {
                        SetTcpNoDelay(tx);
                        wake_tx_ = static_cast<std::uintptr_t>(tx);
                        wake_rx_ = static_cast<std::uintptr_t>(rx);
                    } else {
                        CloseSocket(rx);
                        CloseSocket(tx);
                    }
                } else {
                    CloseSocket(tx);
                }
            }
            CloseSocket(listener);
        }
    }
#else
#if defined(__linux__)
    if (pipe2(wake_fds_, O_NONBLOCK | O_CLOEXEC) != 0) {
        wake_fds_[0] = wake_fds_[1] = -1;
    }
#else
    if (pipe(wake_fds_) == 0) {
        if (!SetNonBlocking(wake_fds_[0]) || !SetNonBlocking(wake_fds_[1]) ||
            fcntl(wake_fds_[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(wake_fds_[1], F_SETFD, FD_CLOEXEC) != 0) {
            close(wake_fds_[0]);
            close(wake_fds_[1]);
            wake_fds_[0] = wake_fds_[1] = -1;
        }
    }
#endif
#endif
    worker_ = std::thread([this] { Run(); });
}

TcpTunnelEndpoint::~TcpTunnelEndpoint() {
    Stop();
}

void TcpTunnelEndpoint::Stop() {
    {
        const std::lock_guard lock(inbound_mutex_);
        if (stopped_) return;
        stopped_ = true;
        inbound_.clear();
    }
    {
        const std::lock_guard lock(transport_mutex_);
        send_frame_ = {};
        transport_ready_ = false;
        ++transport_epoch_;
    }
    {
        const std::lock_guard lock(cmd_mutex_);
        while (!commands_.empty()) {
            auto* cmd = commands_.front();
            commands_.pop_front();
            cmd->ok = false;
            cmd->error = "端口转发会话已关闭";
            cmd->done = true;
        }
    }
    cmd_cv_.notify_all();
    Wake();
    if (worker_.joinable()) worker_.join();

    {
        const std::lock_guard lock(wake_mutex_);
#if defined(_WIN32)
        CloseSocket(static_cast<SocketHandle>(std::exchange(wake_tx_, ~std::uintptr_t{0})));
        CloseSocket(static_cast<SocketHandle>(std::exchange(wake_rx_, ~std::uintptr_t{0})));
#else
        if (wake_fds_[0] >= 0) close(std::exchange(wake_fds_[0], -1));
        if (wake_fds_[1] >= 0) close(std::exchange(wake_fds_[1], -1));
#endif
    }
#if defined(_WIN32)
    if (wsa_initialized_) {
        WSACleanup();
        wsa_initialized_ = false;
    }
#endif
}

void TcpTunnelEndpoint::Wake() noexcept {
    const std::lock_guard lock(wake_mutex_);
    const char byte = 1;
#if defined(_WIN32)
    const auto tx = static_cast<SocketHandle>(wake_tx_);
    if (tx != kInvalidSocket) send(tx, &byte, 1, 0);
#else
    if (wake_fds_[1] >= 0) {
        const auto written = write(wake_fds_[1], &byte, 1);
        (void)written;
    }
#endif
}

void TcpTunnelEndpoint::SetTransport(SendFrame send_frame, bool ready) {
    {
        const std::lock_guard lock(transport_mutex_);
        send_frame_ = std::move(send_frame);
        transport_ready_ = ready && static_cast<bool>(send_frame_);
        ++transport_epoch_;
    }
    if (!ready) {
        const std::lock_guard lock(inbound_mutex_);
        inbound_.clear();
    }
    Wake();
}

void TcpTunnelEndpoint::SetTransportReady(bool ready) {
    {
        const std::lock_guard lock(transport_mutex_);
        const bool next = ready && static_cast<bool>(send_frame_);
        if (transport_ready_ == next) return;
        transport_ready_ = next;
        ++transport_epoch_;
    }
    if (!ready) {
        const std::lock_guard lock(inbound_mutex_);
        inbound_.clear();
    }
    Wake();
}

void TcpTunnelEndpoint::ReceiveFrame(std::string_view frame) {
    if (frame.size() < tunnel_header_bytes || frame.size() > tunnel_frame_limit) return;
    {
        const std::lock_guard lock(inbound_mutex_);
        if (stopped_) return;
        inbound_.emplace_back(frame);
    }
    Wake();
}

bool TcpTunnelEndpoint::PostCommand(PendingCommand& command) {
    {
        const std::lock_guard lock(inbound_mutex_);
        if (stopped_) {
            command.error = "端口转发会话已关闭";
            return false;
        }
    }
    std::unique_lock lock(cmd_mutex_);
    {
        const std::lock_guard ilock(inbound_mutex_);
        if (stopped_) {
            command.error = "端口转发会话已关闭";
            return false;
        }
    }
    commands_.push_back(&command);
    lock.unlock();
    Wake();
    lock.lock();
    cmd_cv_.wait(lock, [&] { return command.done; });
    return command.ok;
}

std::uint32_t TcpTunnelEndpoint::AddForwardRule(std::uint16_t local_port, std::uint16_t remote_port, std::string label,
    std::uint16_t* assigned_local_port, std::string* error, std::string listen_address, std::string target_address) {
    if (mode_ != Mode::viewer) {
        if (error) *error = "仅主控端支持添加本地监听规则";
        return 0;
    }
    if (remote_port == 0) {
        if (error) *error = "请输入有效的远端端口 (1-65535)";
        return 0;
    }
    PendingCommand cmd;
    cmd.kind = PendingCommand::Kind::add_rule;
    if (listen_address.empty() || target_address.empty() || !ParseAddress(target_address, remote_port)) {
        if (error) *error = "请输入有效的监听和目标 IP 地址";
        return 0;
    }
    cmd.listen_address = std::move(listen_address);
    cmd.target_address = std::move(target_address);
    cmd.local_port = local_port;
    cmd.remote_port = remote_port;
    cmd.label = std::move(label);
    if (!PostCommand(cmd)) {
        if (error) *error = std::move(cmd.error);
        return 0;
    }
    if (assigned_local_port) *assigned_local_port = cmd.assigned_port;
    if (error) error->clear();
    return cmd.rule_id;
}

bool TcpTunnelEndpoint::RemoveForwardRule(std::uint32_t rule_id) {
    if (mode_ != Mode::viewer || rule_id == 0) return false;
    PendingCommand cmd;
    cmd.kind = PendingCommand::Kind::remove_rule;
    cmd.rule_id = rule_id;
    return PostCommand(cmd);
}

std::vector<TunnelRuleSnapshot> TcpTunnelEndpoint::Rules() const {
    const std::lock_guard lock(snapshot_mutex_);
    return snapshots_;
}

void TcpTunnelEndpoint::Run() {
    State state(mode_);
    std::array<char, 64> wake_drain{};
    std::array<char, tunnel_max_payload> read_buf{};

    auto update_snapshots = [&]() {
        const std::lock_guard lock(snapshot_mutex_);
        snapshots_ = state.BuildSnapshots();
    };
    auto publish_snapshots = [&](bool notify_callback) {
        update_snapshots();
        state.snapshots_dirty = false;
        if (notify_callback && on_change_) on_change_();
    };

    auto handle_command = [&](PendingCommand& cmd) {
        if (cmd.kind == PendingCommand::Kind::add_rule) {
            if (!Enabled()) {
                cmd.error = "端口转发插件已停用";
                return;
            }
            if (state.rules.size() >= kMaxForwardRules) {
                cmd.error = "端口转发规则数量已达上限";
                return;
            }
            auto addr = ParseAddress(cmd.listen_address, cmd.local_port);
            if (!addr) {
                cmd.error = "监听 IP 地址无效";
                return;
            }
            const SocketHandle listener = CreateTcpSocket(addr->storage.ss_family);
            if (listener == kInvalidSocket) {
                cmd.error = "无法创建本地监听套接字";
                return;
            }
            SetListenerOptions(listener);
            if (!SetNonBlocking(listener)) {
                CloseSocket(listener);
                cmd.error = "无法设置监听套接字为非阻塞";
                return;
            }
            if (bind(listener, addr->data(), addr->length) != 0 ||
                listen(listener, 16) != 0) {
                const int err = LastSocketError();
                CloseSocket(listener);
                cmd.error = "本地端口 " + std::to_string(cmd.local_port) + " 绑定失败（错误码 " + std::to_string(err) + "）";
                return;
            }
            if (getsockname(listener, addr->data(), &addr->length) != 0) {
                CloseSocket(listener);
                cmd.error = "无法获取监听端口";
                return;
            }
            const std::uint16_t bound_port = addr->port();
            ForwardRule rule;
            rule.id = state.next_rule_id++;
            rule.listen_address = std::move(cmd.listen_address);
            rule.target_address = std::move(cmd.target_address);
            rule.local_port = bound_port;
            rule.remote_port = cmd.remote_port;
            rule.label = cmd.label.empty() ? ("端口 " + std::to_string(cmd.remote_port)) : std::move(cmd.label);
            rule.listen_fd = listener;
            state.rules.push_back(std::move(rule));
            cmd.rule_id = state.rules.back().id;
            cmd.assigned_port = bound_port;
            cmd.ok = true;
            publish_snapshots(false);
        } else if (cmd.kind == PendingCommand::Kind::remove_rule) {
            const auto it = std::ranges::find(state.rules, cmd.rule_id, &ForwardRule::id);
            if (it == state.rules.end()) {
                cmd.ok = false;
                return;
            }
            std::vector<std::uint32_t> victim_streams;
            for (const auto& [sid, stream] : state.streams) {
                if (stream.rule_id == cmd.rule_id) victim_streams.push_back(sid);
            }
            for (const auto sid : victim_streams) state.CloseStream(sid, true);
            CloseSocket(it->listen_fd);
            state.rules.erase(it);
            cmd.ok = true;
            publish_snapshots(false);
        }
    };

    auto process_inbound = [&](const std::string& raw, bool ready) {
        if (!ready) return;
        const auto frame = DecodeTunnelFrame(raw);
        if (!frame) return;

        if (frame->type == TunnelMessageType::open) {
            if (mode_ != Mode::host) return;
            if (!Enabled()) {
                if (auto reply = EncodeTunnelOpenErr(frame->stream_id, TunnelErrorCode::forbidden, "被控端已停用端口转发插件"))
                    state.EnqueueOutbound(std::move(*reply));
                return;
            }
            const auto open = DecodeTunnelOpen(frame->payload);
            if (!open) {
                if (auto err = EncodeTunnelOpenErr(frame->stream_id, TunnelErrorCode::io_error, "无效的打开请求")) {
                    state.EnqueueOutbound(std::move(*err));
                }
                return;
            }
            if (state.streams.contains(frame->stream_id)) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            auto addr = ParseAddress(open->target_host, open->remote_port);
            if (!addr) {
                if (auto err = EncodeTunnelOpenErr(frame->stream_id, TunnelErrorCode::io_error,
                        "目标 IP 地址无效")) {
                    state.EnqueueOutbound(std::move(*err));
                }
                return;
            }
            if (state.streams.size() >= kMaxConcurrentStreams) {
                if (auto err = EncodeTunnelOpenErr(frame->stream_id, TunnelErrorCode::limit_reached)) {
                    state.EnqueueOutbound(std::move(*err));
                }
                return;
            }
            const SocketHandle fd = CreateTcpSocket(addr->storage.ss_family);
            if (fd == kInvalidSocket) {
                if (auto err = EncodeTunnelOpenErr(frame->stream_id, TunnelErrorCode::io_error)) {
                    state.EnqueueOutbound(std::move(*err));
                }
                return;
            }
            if (!SetNonBlocking(fd)) {
                CloseSocket(fd);
                if (auto err = EncodeTunnelOpenErr(frame->stream_id, TunnelErrorCode::io_error)) {
                    state.EnqueueOutbound(std::move(*err));
                }
                return;
            }
            SetTcpNoDelay(fd);

            if (connect(fd, addr->data(), addr->length) == 0) {
                TunnelStream stream;
                stream.id = frame->stream_id;
                stream.remote_port = open->remote_port;
                stream.fd = fd;
                stream.phase = TunnelStream::Phase::open;
                state.streams.emplace(stream.id, std::move(stream));
                if (auto ok = EncodeTunnelOpenOk(frame->stream_id, tunnel_initial_window)) {
                    state.EnqueueOutbound(std::move(*ok));
                }
                return;
            }
            const int err = LastSocketError();
            if (!IsConnectInProgress(err)) {
                CloseSocket(fd);
                if (auto msg = EncodeTunnelOpenErr(frame->stream_id, MapConnectError(err))) {
                    state.EnqueueOutbound(std::move(*msg));
                }
                return;
            }
            TunnelStream stream;
            stream.id = frame->stream_id;
            stream.remote_port = open->remote_port;
            stream.fd = fd;
            stream.phase = TunnelStream::Phase::connecting;
            stream.connect_deadline = std::chrono::steady_clock::now() + kConnectTimeout;
            state.streams.emplace(stream.id, std::move(stream));
            return;
        }

        const auto it = state.streams.find(frame->stream_id);
        if (it == state.streams.end()) return;
        auto& stream = it->second;

        switch (frame->type) {
        case TunnelMessageType::open_ok: {
            if (mode_ != Mode::viewer || stream.phase != TunnelStream::Phase::connecting) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            const auto window = DecodeTunnelOpenOk(frame->payload);
            if (!window) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            stream.phase = TunnelStream::Phase::open;
            stream.send_window = *window;
            if (auto* rule = state.FindRule(stream.rule_id)) {
                if (!rule->last_error.empty()) {
                    rule->last_error.clear();
                    state.snapshots_dirty = true;
                }
            }
            break;
        }
        case TunnelMessageType::open_err: {
            if (mode_ != Mode::viewer || stream.phase != TunnelStream::Phase::connecting) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            const auto err = DecodeTunnelOpenErr(frame->payload);
            if (auto* rule = state.FindRule(stream.rule_id)) {
                rule->last_error = err ? DescribeOpenErr(err->code, err->detail)
                                       : "连接远端端口失败";
                state.snapshots_dirty = true;
            }
            state.CloseStream(frame->stream_id, false, update_snapshots);
            break;
        }
        case TunnelMessageType::data: {
            if (stream.phase != TunnelStream::Phase::open || stream.remote_eof) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            const std::size_t pending = stream.write_buf.size() - stream.write_offset;
            if (pending + frame->payload.size() > tunnel_max_write_buffer) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            if (stream.write_offset > 0 && stream.write_offset == stream.write_buf.size()) {
                stream.write_buf.clear();
                stream.write_offset = 0;
            } else if (stream.write_offset > 32 * 1024) {
                stream.write_buf.erase(0, stream.write_offset);
                stream.write_offset = 0;
            }
            stream.write_buf.append(frame->payload);
            break;
        }
        case TunnelMessageType::window: {
            if (stream.phase != TunnelStream::Phase::open) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            const auto inc = DecodeTunnelWindow(frame->payload);
            if (!inc) {
                state.CloseStream(frame->stream_id, true);
                return;
            }
            const auto summed = static_cast<std::uint64_t>(stream.send_window) + *inc;
            stream.send_window = static_cast<std::uint32_t>(std::min<std::uint64_t>(summed, tunnel_max_write_buffer));
            break;
        }
        case TunnelMessageType::fin:
            stream.remote_eof = true;
            break;
        case TunnelMessageType::rst:
            state.CloseStream(frame->stream_id, false, update_snapshots);
            break;
        case TunnelMessageType::open:
            break;
        }
    };

    auto next_policy_check = std::chrono::steady_clock::now();
    for (;;) {
        const auto current = std::chrono::steady_clock::now();
        if (check_enabled_ && current >= next_policy_check) {
            next_policy_check = current + std::chrono::milliseconds(250);
            const bool enabled = check_enabled_();
            if (enabled_.exchange(enabled) && !enabled) {
                state.outbound.clear();
                while (!state.streams.empty()) state.CloseStream(state.streams.begin()->first, true);
                for (auto& rule : state.rules) CloseSocket(rule.listen_fd);
                state.rules.clear();
                publish_snapshots(true);
            }
        }
        // 1. Check stop and process synchronous control commands first.
        {
            std::deque<PendingCommand*> pending;
            {
                const std::lock_guard lock(cmd_mutex_);
                pending.swap(commands_);
            }
            if (!pending.empty()) {
                for (auto* cmd : pending) handle_command(*cmd);
                const std::lock_guard lock(cmd_mutex_);
                for (auto* cmd : pending) cmd->done = true;
                cmd_cv_.notify_all();
            }
        }

        bool stopping{};
        std::deque<std::string> inbound;
        {
            const std::lock_guard lock(inbound_mutex_);
            stopping = stopped_;
            inbound.swap(inbound_);
        }
        if (stopping) break;

        SendFrame send_fn;
        bool ready{};
        std::uint64_t epoch{};
        {
            const std::lock_guard lock(transport_mutex_);
            send_fn = send_frame_;
            ready = transport_ready_;
            epoch = transport_epoch_;
        }

        if (epoch != state.seen_epoch || !ready) {
            if (epoch != state.seen_epoch || !state.streams.empty() || !state.outbound.empty()) {
                state.ResetAllStreams();
            }
            state.seen_epoch = epoch;
        }

        for (const auto& frame : inbound) process_inbound(frame, ready);

        // 2. Drain outbound queue before deciding whether TCP reads should pause.
        if (ready && send_fn) {
            while (!state.outbound.empty()) {
                if (!send_fn(state.outbound.front())) break;
                state.outbound.pop_front();
            }
        } else {
            state.outbound.clear();
        }

        // 3. Flush writable local sockets and check connect timeouts.
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::uint32_t> to_close;
        std::vector<std::pair<std::uint32_t, bool>> to_close_rst;
        for (auto& [sid, stream] : state.streams) {
            if (stream.phase == TunnelStream::Phase::connecting && now >= stream.connect_deadline) {
                if (mode_ == Mode::host) {
                    if (auto err = EncodeTunnelOpenErr(sid, TunnelErrorCode::timeout)) {
                        state.EnqueueOutbound(std::move(*err));
                    }
                    to_close_rst.emplace_back(sid, false);
                } else {
                    if (auto* rule = state.FindRule(stream.rule_id)) {
                        rule->last_error = "打开远端连接超时";
                        state.snapshots_dirty = true;
                    }
                    to_close_rst.emplace_back(sid, true);
                }
                continue;
            }
            if (stream.phase == TunnelStream::Phase::open) {
                while (stream.write_offset < stream.write_buf.size()) {
                    const auto avail = stream.write_buf.size() - stream.write_offset;
                    const auto sent = SocketSend(stream.fd, stream.write_buf.data() + stream.write_offset, avail);
                    if (sent > 0) {
                        const auto count = static_cast<std::size_t>(sent);
                        stream.write_offset += count;
                        stream.unacked_consumed += count;
                        if (mode_ == Mode::viewer) {
                            if (auto* rule = state.FindRule(stream.rule_id)) {
                                rule->bytes_received += count;
                                state.snapshots_dirty = true;
                            }
                        }
                        continue;
                    }
                    if (sent < 0 && IsTransientSocketError(LastSocketError())) break;
                    to_close_rst.emplace_back(sid, true);
                    break;
                }
                if (stream.write_offset == stream.write_buf.size()) {
                    stream.write_buf.clear();
                    stream.write_offset = 0;
                    if (stream.remote_eof && !stream.shutdown_sent) {
                        ShutdownWrite(stream.fd);
                        stream.shutdown_sent = true;
                    }
                }
                if (!stream.remote_eof && stream.unacked_consumed >= tunnel_window_ack_threshold && ready) {
                    if (auto win = EncodeTunnelWindow(sid, static_cast<std::uint32_t>(stream.unacked_consumed))) {
                        if (state.EnqueueOutbound(std::move(*win))) stream.unacked_consumed = 0;
                    }
                }
                if (stream.local_eof && stream.remote_eof && stream.shutdown_sent &&
                    stream.write_buf.size() == stream.write_offset) {
                    to_close.push_back(sid);
                }
            }
        }
        for (const auto& [sid, rst] : to_close_rst) state.CloseStream(sid, rst, update_snapshots);
        for (const auto sid : to_close) state.CloseStream(sid, false, update_snapshots);

        // Flush any newly enqueued control frames (e.g. WINDOW/FIN/ERR) immediately.
        if (ready && send_fn) {
            while (!state.outbound.empty()) {
                if (!send_fn(state.outbound.front())) break;
                state.outbound.pop_front();
            }
        }

        if (state.snapshots_dirty) publish_snapshots(true);

        // 4. Build poll list: wakeup + listeners (viewer) + active streams.
        const bool outbound_backed_up = !state.outbound.empty();
        std::vector<PollStruct> pfds;
        enum class PollKind { wake, listener, stream };
        struct PollRef {
            PollKind kind{};
            std::uint32_t id{};
        };
        std::vector<PollRef> refs;

#if defined(_WIN32)
        const SocketHandle wake_fd = static_cast<SocketHandle>(wake_rx_);
#else
        const SocketHandle wake_fd = wake_fds_[0];
#endif
        if (wake_fd != kInvalidSocket) {
            pfds.push_back({wake_fd, POLLIN, 0});
            refs.push_back({PollKind::wake, 0});
        }

        if (mode_ == Mode::viewer) {
            for (const auto& rule : state.rules) {
                if (rule.listen_fd != kInvalidSocket && (!outbound_backed_up || !ready)) {
                    pfds.push_back({rule.listen_fd, POLLIN, 0});
                    refs.push_back({PollKind::listener, rule.id});
                }
            }
        }

        int next_timeout_ms = outbound_backed_up ? 10 : (check_enabled_ ? 250 : 1000);
        const auto check_now = std::chrono::steady_clock::now();
        for (const auto& [sid, stream] : state.streams) {
            short events = 0;
            if (stream.phase == TunnelStream::Phase::connecting) {
                if (mode_ == Mode::host) events |= POLLOUT;
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    stream.connect_deadline - check_now).count();
                next_timeout_ms = std::min(next_timeout_ms, static_cast<int>(std::max<long long>(remaining, 5)));
            } else {
                if (!stream.local_eof && !outbound_backed_up && stream.send_window > 0 && ready) {
                    events |= POLLIN;
                }
                if (stream.write_offset < stream.write_buf.size()) {
                    events |= POLLOUT;
                }
            }
            if (events != 0) {
                pfds.push_back({stream.fd, events, 0});
                refs.push_back({PollKind::stream, sid});
            }
        }

        if (pfds.empty()) break;
        const int poll_rc = PollSockets(pfds.data(), pfds.size(), next_timeout_ms);
        if (poll_rc < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) continue;
#endif
            break;
        }
        if (poll_rc == 0) continue;

        std::vector<std::uint32_t> readable_streams;
        for (std::size_t i = 0; i < pfds.size(); ++i) {
            const auto revents = pfds[i].revents;
            if (!revents) continue;
            const auto& ref = refs[i];
            if (ref.kind == PollKind::wake) {
                while (true) {
#if defined(_WIN32)
                    const int n = SocketRecv(wake_fd, wake_drain.data(), wake_drain.size());
#else
                    const auto n = read(wake_fd, wake_drain.data(), wake_drain.size());
#endif
                    if (n <= 0) break;
                }
            } else if (ref.kind == PollKind::listener && (revents & POLLIN)) {
                auto* rule = state.FindRule(ref.id);
                if (!rule) continue;
                for (int accepted = 0; accepted < 8; ++accepted) {
                    SocketHandle client;
                    {
                        // A reconnect can wake poll together with the first new TCP client.
                        // Leave that client in the backlog until we process the new epoch.
                        const std::lock_guard lock(transport_mutex_);
                        if (epoch != transport_epoch_) break;
                        client = AcceptTcpSocket(rule->listen_fd);
                    }
                    if (client == kInvalidSocket) break;
                    if (!ready || state.streams.size() >= kMaxConcurrentStreams || !SetNonBlocking(client)) {
                        if (!ready) rule->last_error = "远端隧道尚未就绪";
                        else if (state.streams.size() >= kMaxConcurrentStreams) rule->last_error = "并发连接数已达上限";
                        state.snapshots_dirty = true;
                        CloseSocket(client);
                        continue;
                    }
                    SetTcpNoDelay(client);
                    const std::uint32_t sid = state.next_stream_id;
                    state.next_stream_id += 2;
                    if (state.next_stream_id == 0) state.next_stream_id = 1;
                    TunnelStream stream;
                    stream.id = sid;
                    stream.rule_id = rule->id;
                    stream.remote_port = rule->remote_port;
                    stream.fd = client;
                    stream.phase = TunnelStream::Phase::connecting;
                    stream.connect_deadline = std::chrono::steady_clock::now() + kConnectTimeout;
                    if (auto open = EncodeTunnelOpen(sid, rule->remote_port, 0, rule->target_address)) {
                        state.streams.emplace(sid, std::move(stream));
                        state.EnqueueOutbound(std::move(*open));
                        state.snapshots_dirty = true;
                    } else {
                        CloseSocket(client);
                    }
                }
            } else if (ref.kind == PollKind::stream) {
                const auto it = state.streams.find(ref.id);
                if (it == state.streams.end()) continue;
                auto& stream = it->second;
                if (stream.phase == TunnelStream::Phase::connecting && mode_ == Mode::host &&
                    (revents & (POLLOUT | POLLERR | POLLHUP))) {
                    const int err = ReadPendingSocketError(stream.fd);
                    if (err == 0) {
                        stream.phase = TunnelStream::Phase::open;
                        if (auto ok = EncodeTunnelOpenOk(ref.id, tunnel_initial_window)) {
                            state.EnqueueOutbound(std::move(*ok));
                        }
                    } else {
                        if (auto msg = EncodeTunnelOpenErr(ref.id, MapConnectError(err))) {
                            state.EnqueueOutbound(std::move(*msg));
                        }
                        state.CloseStream(ref.id, false);
                        continue;
                    }
                }
                if (stream.phase == TunnelStream::Phase::open) {
                    if (revents & POLLOUT) {
                        while (stream.write_offset < stream.write_buf.size()) {
                            const auto avail = stream.write_buf.size() - stream.write_offset;
                            const auto sent = SocketSend(stream.fd, stream.write_buf.data() + stream.write_offset, avail);
                            if (sent > 0) {
                                const auto count = static_cast<std::size_t>(sent);
                                stream.write_offset += count;
                                stream.unacked_consumed += count;
                                if (mode_ == Mode::viewer) {
                                    if (auto* rule = state.FindRule(stream.rule_id)) {
                                        rule->bytes_received += count;
                                        state.snapshots_dirty = true;
                                    }
                                }
                                continue;
                            }
                            if (sent < 0 && IsTransientSocketError(LastSocketError())) break;
                            state.CloseStream(ref.id, true);
                            break;
                        }
                        if (!state.streams.contains(ref.id)) continue;
                        if (stream.write_offset == stream.write_buf.size()) {
                            stream.write_buf.clear();
                            stream.write_offset = 0;
                            if (stream.remote_eof && !stream.shutdown_sent) {
                                ShutdownWrite(stream.fd);
                                stream.shutdown_sent = true;
                            }
                        }
                    }
                    if (revents & POLLERR) {
                        state.CloseStream(ref.id, true);
                        continue;
                    }
                    if (revents & (POLLIN | POLLHUP)) {
                        readable_streams.push_back(ref.id);
                    }
                }
            }
        }

        // Round-robin reading across readable streams to prevent single-stream starvation.
        if (!readable_streams.empty() && ready) {
            const std::size_t count = readable_streams.size();
            const std::size_t start = state.round_robin_offset % count;
            state.round_robin_offset = (start + 1) % count;
            for (std::size_t idx = 0; idx < count && state.outbound.size() < kMaxOutboundQueueFrames; ++idx) {
                const std::uint32_t sid = readable_streams[(start + idx) % count];
                const auto it = state.streams.find(sid);
                if (it == state.streams.end()) continue;
                auto& stream = it->second;
                if (stream.phase != TunnelStream::Phase::open || stream.local_eof || stream.send_window == 0) continue;

                const std::size_t max_read = std::min<std::size_t>(read_buf.size(), stream.send_window);
                const auto received = SocketRecv(stream.fd, read_buf.data(), max_read);
                if (received > 0) {
                    const auto bytes = static_cast<std::size_t>(received);
                    stream.send_window -= static_cast<std::uint32_t>(bytes);
                    if (auto frame = EncodeTunnelFrame(
                            TunnelMessageType::data, sid, std::string_view(read_buf.data(), bytes))) {
                        state.EnqueueOutbound(std::move(*frame));
                        if (mode_ == Mode::viewer) {
                            if (auto* rule = state.FindRule(stream.rule_id)) {
                                rule->bytes_sent += bytes;
                                state.snapshots_dirty = true;
                            }
                        }
                    }
                } else if (received == 0) {
                    stream.local_eof = true;
                    if (auto fin = EncodeTunnelFrame(TunnelMessageType::fin, sid)) {
                        state.EnqueueOutbound(std::move(*fin));
                    }
                } else {
                    const int err = LastSocketError();
                    if (!IsWouldBlock(err)) state.CloseStream(sid, true);
                }
            }
        }

        // 5. Final outbound drain attempt + cleanup before next poll cycle.
        if (ready && send_fn) {
            while (!state.outbound.empty()) {
                if (!send_fn(state.outbound.front())) break;
                state.outbound.pop_front();
            }
        }
        if (state.snapshots_dirty) publish_snapshots(true);
    }
}

} // namespace p2premote
