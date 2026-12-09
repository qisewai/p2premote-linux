#include <p2premote/lan_trust_client.h>
#include <p2premote/lan_trust.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace p2premote {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#if defined(_WIN32)
using Fd = SOCKET;
constexpr Fd invalid = INVALID_SOCKET;
using SockLength = int;
void Close(Fd fd) { closesocket(fd); }
bool SetNonBlocking(Fd fd) { u_long value = 1; return ioctlsocket(fd, FIONBIO, &value) == 0; }
bool Connecting() { return WSAGetLastError() == WSAEWOULDBLOCK; }
using PollFd = WSAPOLLFD;
int Poll(PollFd& fd, int ms) { return WSAPoll(&fd, 1, ms); }
struct SocketEnvironment {
    SocketEnvironment() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) throw std::runtime_error("无法初始化网络");
    }
    ~SocketEnvironment() { WSACleanup(); }
};
#else
using Fd = int;
constexpr Fd invalid = -1;
using SockLength = socklen_t;
void Close(Fd fd) { close(fd); }
bool SetNonBlocking(Fd fd) { return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0; }
bool Connecting() { return errno == EINPROGRESS; }
using PollFd = pollfd;
int Poll(PollFd& fd, int ms) { return poll(&fd, 1, ms); }
struct SocketEnvironment {
    SocketEnvironment() {
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    }
};
#endif

class Socket {
public:
    explicit Socket(Fd fd) : fd_(fd) {}
    ~Socket() { if (fd_ != invalid) Close(fd_); }
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, invalid)) {}
    Fd Get() const { return fd_; }
    explicit operator bool() const { return fd_ != invalid; }
private:
    Fd fd_;
};

Socket Connect(std::string_view host, std::uint16_t port, std::stop_token stop) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list{};
    if (getaddrinfo(std::string(host).c_str(), std::to_string(port).c_str(), &hints, &list)) return Socket(invalid);
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> resolved(list, freeaddrinfo);
    const auto deadline = Clock::now() + 5s;
    for (auto* item = list; item && !stop.stop_requested() && Clock::now() < deadline; item = item->ai_next) {
        Socket socket(::socket(item->ai_family, item->ai_socktype, item->ai_protocol));
        if (!socket || !SetNonBlocking(socket.Get())) continue;
        const int enabled = 1;
        setsockopt(socket.Get(), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
        if (connect(socket.Get(), item->ai_addr, static_cast<SockLength>(item->ai_addrlen)) == 0) return socket;
        if (!Connecting()) continue;
        while (!stop.stop_requested() && Clock::now() < deadline) {
            PollFd check{socket.Get(), POLLOUT, 0};
            const auto ready = Poll(check, 25);
            if (ready == 0) continue;
            int error{};
            SockLength length = sizeof(error);
            if (ready > 0 && (check.revents & POLLOUT) && getsockopt(socket.Get(), SOL_SOCKET, SO_ERROR,
                reinterpret_cast<char*>(&error), &length) == 0 && error == 0) return socket;
            break;
        }
    }
    return Socket(invalid);
}

} // namespace

bool SendLanFrame(LanTlsSocket& socket, std::string_view text, std::stop_token stop) {
    const auto size = text.size();
    if (size == 0 || size > lan_signal_frame_limit) return false;
    const char prefix[]{static_cast<char>(size >> 24), static_cast<char>(size >> 16),
        static_cast<char>(size >> 8), static_cast<char>(size)};
    std::string frame(prefix, sizeof(prefix));
    frame += text;
    return socket.Write(frame, stop);
}

bool SendLanFileBatch(LanTlsSocket& socket, LanFileChannel& channel, std::stop_token stop) {
    for (std::size_t i = 0; i < lan_file_batch; ++i) {
        const auto frame = channel.Take();
        if (frame.empty()) break;
        if (!SendLanFrame(socket, frame, stop)) return false;
    }
    return true;
}

bool LanTlsFrameReader::Next(LanTlsSocket& socket, std::string& frame) {
    frame.clear();
    for (;;) {
        if (buffer_.size() >= 4) {
            const auto* size = reinterpret_cast<const unsigned char*>(buffer_.data());
            const auto length = (std::size_t{size[0]} << 24) | (std::size_t{size[1]} << 16) |
                (std::size_t{size[2]} << 8) | size[3];
            if (length == 0 || length > lan_signal_frame_limit) return false;
            if (buffer_.size() >= length + 4) {
                frame = buffer_.substr(4, length);
                buffer_.erase(0, length + 4);
                return true;
            }
        }
        std::array<char, 8192> bytes{};
        const auto count = socket.Read(bytes.data(), static_cast<int>(bytes.size()));
        if (count <= 0) return count == -1;
        buffer_.append(bytes.data(), static_cast<std::size_t>(count));
    }
}

bool LanTlsFrameReader::Wait(LanTlsSocket& socket, std::string& frame, std::stop_token stop, unsigned timeout_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stop.stop_requested() && Clock::now() < deadline) {
        if (!Next(socket, frame)) return false;
        if (!frame.empty()) return true;
        std::this_thread::sleep_for(15ms);
    }
    return false;
}

LanTrustClient::LanTrustClient(std::string host, std::uint16_t port, std::string name,
    std::filesystem::path directory, Notify notify, bool takeover, std::shared_ptr<LanFileChannel> lan_files)
    : notify_(std::move(notify)), lan_files_(std::move(lan_files)), worker_([this, host = std::move(host), port, name = std::move(name),
          directory = std::move(directory), takeover](std::stop_token stop) {
        try { Run(stop, host, port, name, directory, takeover); }
        catch (const std::exception& error) { if (!stop.stop_requested()) notify_(Event::denied, error.what()); }
        catch (...) { if (!stop.stop_requested()) notify_(Event::denied, "局域网信任连接失败"); }
        if (lan_files_) lan_files_->Close();
    }) {}

LanTrustClient::~LanTrustClient() = default;

void LanTrustClient::Send(std::string message) {
    const std::lock_guard guard(mutex_);
    if (outbound_.size() >= 128) throw std::runtime_error("局域网信令发送队列已满");
    outbound_.push_back(std::move(message));
}

void LanTrustClient::Confirm(bool allowed) noexcept {
    int initial = 0;
    confirm_.compare_exchange_strong(initial, allowed ? 1 : -1);
}

void LanTrustClient::End(std::string message) {
    const std::lock_guard guard(mutex_);
    end_ = std::move(message);
    worker_.request_stop();
}

void LanTrustClient::Run(std::stop_token stop, std::string_view host, std::uint16_t port, std::string_view name,
    const std::filesystem::path& directory, bool takeover) {
    const SocketEnvironment network;
    const auto identity = LanTlsContext::Device(directory);
    const auto pin_file = LanHostPin(directory, host, port);
    const auto pin = ReadLanState(pin_file, 64);
    if (pin.empty() && std::filesystem::exists(pin_file)) throw std::runtime_error("无法读取已配对的被控端身份");
    const auto raw = Connect(host, port, stop);
    if (!raw) throw std::runtime_error("无法连接被控端局域网端口");
    LanTlsSocket connection(identity, static_cast<std::uintptr_t>(raw.Get()));
    if (!connection.Handshake(false, stop)) throw std::runtime_error("被控端未完成局域网设备信任握手");
    const auto peer = connection.PeerId();
    const auto code = connection.PairingCode();
    if (peer.empty() || code.empty()) throw std::runtime_error("被控端的局域网身份无效");
    if (!pin.empty() && pin != peer) throw std::runtime_error("被控端身份已更换。请核对设备后清除已保存的身份");
    auto greeting = (pin.empty() ? "verify\n" : "known\n") + LanDeviceName(name);
    if (lan_files_) greeting += lan_file_trust_flag;
    if (takeover) greeting += "\ntakeover";
    if (!SendLanFrame(connection, greeting, stop)) throw std::runtime_error("发送主控设备身份失败");
    if (pin.empty()) notify_(Event::confirm_host, code);

    LanTlsFrameReader reader;
    std::string mode;
    bool confirmed{};
    const auto deadline = Clock::now() + std::chrono::milliseconds(lan_pair_timeout_ms + 2000);
    while (!stop.stop_requested() && Clock::now() < deadline) {
        if (confirm_ < 0) throw std::runtime_error("已取消本次局域网配对");
        if (!confirmed && (!pin.empty() || confirm_ > 0)) {
            if (!SendLanFrame(connection, "confirmed", stop)) throw std::runtime_error("无法发送局域网配对确认");
            confirmed = true;
        }
        std::string frame;
        if (!reader.Next(connection, frame)) throw std::runtime_error("被控端已结束局域网配对");
        if (frame == "waiting") notify_(Event::waiting, code);
        else if (frame == "busy") throw std::runtime_error("被控端正在处理另一个连接");
        else if (frame == "denied") throw std::runtime_error("被控端未授权本次连接，请在已解锁桌面确认请求");
        else if (frame == "control" || frame == "view" || (lan_files_ && frame == lan_file_trust_control)) mode = std::move(frame);
        else if (!frame.empty()) throw std::runtime_error("无效的局域网信任回复");
        if (!mode.empty() && confirmed) break;
        std::this_thread::sleep_for(15ms);
    }
    if (stop.stop_requested()) return;
    if (mode.empty() || !confirmed) throw std::runtime_error("局域网配对确认超时");
    if (pin.empty() && !WriteLanState(pin_file, peer, false) && ReadLanState(pin_file, 64) != peer) {
        throw std::runtime_error("无法保存被控端设备身份");
    }
    const bool file_tcp = mode == lan_file_trust_control;
    if (file_tcp) notify_(Event::accepted_file_tcp, "control");
    else notify_(Event::accepted, std::move(mode));

    while (!stop.stop_requested()) {
        std::deque<std::string> outgoing;
        {
            const std::lock_guard guard(mutex_);
            outgoing.swap(outbound_);
        }
        for (const auto& packet : outgoing) if (!SendLanFrame(connection, packet, stop)) {
            if (!stop.stop_requested()) notify_(Event::lost, "局域网信令发送失败");
            return;
        }
        if (file_tcp && !SendLanFileBatch(connection, *lan_files_, stop)) {
            if (!stop.stop_requested()) notify_(Event::lost, "局域网文件连接已断开");
            return;
        }
        std::string frame;
        if (!reader.Next(connection, frame)) {
            if (!stop.stop_requested()) notify_(Event::lost, "局域网信令连接已断开");
            return;
        }
        if (frame.empty()) std::this_thread::sleep_for(15ms);
        else if (!IsLanFileFrame(frame)) notify_(Event::message, std::move(frame));
        else if (file_tcp && frame.size() <= plugin_frame_limit) notify_(Event::file_frame, std::move(frame));
    }
    std::string goodbye;
    {
        const std::lock_guard guard(mutex_);
        goodbye = std::move(end_);
    }
    if (!goodbye.empty()) SendLanFrame(connection, goodbye);
    connection.Shutdown();
}

} // namespace p2premote
