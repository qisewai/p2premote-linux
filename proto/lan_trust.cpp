#include <p2premote/lan_trust.h>
#include <p2premote/lan_trust_client.h>

#if defined(_WIN32)
#include "../host/service_protocol.h"
#include <sddl.h>
#include <wtsapi32.h>
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace p2premote {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::size_t max_peers = 64;
constexpr std::string_view header = "p2premote-lan-trust-v1\n";

std::vector<std::string_view> Split(std::string_view value, char separator) {
    std::vector<std::string_view> fields;
    for (;;) {
        const auto end = value.find(separator);
        fields.push_back(value.substr(0, end));
        if (end == std::string_view::npos) return fields;
        value.remove_prefix(end + 1);
    }
}

std::int64_t Timestamp() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t Number(std::string_view value) {
    std::int64_t number{};
    const auto result = std::from_chars(value.data(), value.data() + value.size(), number);
    return result.ec == std::errc{} && result.ptr == value.data() + value.size() ? number : 0;
}

bool ValidOwner(std::string_view id) {
    return !id.empty() && id.size() <= 192 && id.find_first_not_of("0123456789S-") == std::string_view::npos;
}

std::string PeerFields(const LanTrustPeer& peer) {
    return peer.id + '\t' + (peer.browser ? "web" : "native") + '\t' + peer.name + '\t' + peer.address;
}

#if defined(_WIN32)
bool PipeClientOwnsDesktop(HANDLE pipe, ULONG session, std::string_view owner) {
    if (session != WTSGetActiveConsoleSessionId() || owner.empty() || !ImpersonateNamedPipeClient(pipe)) return false;
    HANDLE token{};
    const bool opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token) != FALSE;
    if (!RevertToSelf()) std::terminate();
    if (!opened) return false;
    const std::unique_ptr<void, decltype(&CloseHandle)> holder(token, CloseHandle);
    DWORD size{};
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (!size || size > 4096) return false;
    std::vector<char> record(size);
    if (!GetTokenInformation(token, TokenUser, record.data(), size, &size)) return false;
    char* sid{};
    if (!ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(record.data())->User.Sid, &sid)) return false;
    const std::unique_ptr<char, decltype(&LocalFree)> free_sid(sid, LocalFree);
    return sid == owner;
}
#endif

} // namespace

LanTrustHost::LanTrustHost(std::filesystem::path directory, std::string local_control, DesktopOwner owner)
    : directory_(std::move(directory)), identity_(LanTlsContext::Device(directory_)), owner_(std::move(owner)) {
    const auto file = directory_ / "trusted.dat";
    const auto saved = ReadLanState(file, 65536);
    if (std::filesystem::exists(file) && !saved.starts_with(header)) throw std::runtime_error("Invalid LAN trust list");
    if (saved.starts_with(header)) for (const auto row : Split(std::string_view(saved).substr(header.size()), '\n')) {
        if (row.empty()) continue;
        const auto fields = Split(row, '\t');
        if (fields.size() != 7 || !ValidOwner(fields[0]) || !IsLanDeviceId(fields[1]) ||
            (fields[2] != "web" && fields[2] != "native") || fields[3] != LanDeviceName(fields[3]) ||
            fields[4].size() > 45 || Number(fields[5]) <= 0 || Number(fields[6]) <= 0 || peers_.size() >= max_peers) {
            throw std::runtime_error("Invalid LAN trust record");
        }
        peers_.push_back({{std::string(fields[1]), std::string(fields[3]), std::string(fields[4]), fields[2] == "web"},
            std::string(fields[0]), Number(fields[5]), Number(fields[6])});
    }
    if (!local_control.empty()) {
        control_ = std::jthread([this, address = std::move(local_control)](std::stop_token stop) {
            try { ServeLocal(stop, address); } catch (...) {}
        });
    }
}

LanTrustHost::~LanTrustHost() = default;

bool LanTrustHost::Save() const {
    std::string storage(header);
    for (const auto& peer : peers_) {
        storage += peer.owner + '\t' + PeerFields(peer.peer) + '\t' + std::to_string(peer.added) + '\t' +
            std::to_string(peer.seen) + '\n';
    }
    try { return WriteLanState(directory_ / "trusted.dat", storage); }
    catch (...) { return false; }
}

bool LanTrustHost::IsTrusted(std::string_view peer, std::string_view owner, bool browser) const {
    const std::lock_guard guard(mutex_);
    return std::ranges::any_of(peers_, [&](const auto& saved) {
        return saved.peer.id == peer && saved.owner == owner && saved.peer.browser == browser;
    });
}

LanTrustDecision LanTrustHost::Authorize(const LanTrustPeer& peer, const LanDesktopOwner& owner, std::string code,
    std::stop_token stop, const std::function<bool()>& connected, const std::function<bool()>& confirmed, bool verify_host,
    const std::function<bool()>& notify_pairing) {
    if (!ValidOwner(owner.id) || !IsLanDeviceId(peer.id)) return LanTrustDecision::deny;
    const auto find_peer = [&] {
        return std::ranges::find_if(peers_, [&](const auto& entry) {
            return entry.owner == owner.id && entry.peer.id == peer.id && entry.peer.browser == peer.browser;
        });
    };
    {
        const std::lock_guard guard(mutex_);
        const auto saved = find_peer();
        if (peer.CanRemember() && !verify_host && saved != peers_.end()) {
            saved->peer.address = peer.address;
            saved->seen = Timestamp();
            Save();
            return LanTrustDecision::remember;
        }
        if (!owner.unlocked || code.size() != 6 || pairing_) return LanTrustDecision::deny;
        pairing_ = Pairing{peer, owner.id, LanRandomId(), std::move(code), {}};
    }

    const auto deadline = Clock::now() + std::chrono::milliseconds(lan_pair_timeout_ms);
    const bool notified = !notify_pairing || notify_pairing();
    while (notified && !stop.stop_requested() && Clock::now() < deadline && connected()) {
        {
            const std::lock_guard guard(mutex_);
            if (pairing_->decision && (*pairing_->decision == LanTrustDecision::deny || !confirmed || confirmed())) {
                auto decision = *pairing_->decision;
                pairing_.reset();
                const auto current = Owner();
                if (current.id != owner.id || !current.unlocked) return LanTrustDecision::deny;
                if (decision == LanTrustDecision::remember) {
                    const auto now = Timestamp();
                    if (const auto saved = find_peer(); saved != peers_.end()) {
                        auto previous = *saved;
                        saved->peer = peer;
                        saved->seen = now;
                        if (!Save()) {
                            *saved = std::move(previous);
                            return LanTrustDecision::deny;
                        }
                    } else {
                        if (peers_.size() >= max_peers) return LanTrustDecision::deny;
                        peers_.push_back({peer, owner.id, now, now});
                        if (!Save()) {
                            peers_.pop_back();
                            return LanTrustDecision::deny;
                        }
                    }
                }
                return decision;
            }
        }
        std::this_thread::sleep_for(25ms);
    }
    const std::lock_guard guard(mutex_);
    pairing_.reset();
    return LanTrustDecision::deny;
}

LanViewerAuthorization AuthorizeLanViewer(LanTrustHost& trust, LanTlsSocket& socket,
    std::string address, std::stop_token stop, bool occupied) {
    LanTlsFrameReader reader;
    std::string greeting;
    constexpr std::string_view takeover_suffix = "\ntakeover";
    if (!reader.Wait(socket, greeting, stop, 3000) ||
        greeting.size() > 135 + takeover_suffix.size() + lan_file_trust_flag.size()) return {};
    const auto separator = greeting.find('\n');
    if (separator == std::string::npos) return {};
    const auto mode = std::string_view(greeting).substr(0, separator);
    const bool verify_host = mode == "verify";
    if (!verify_host && mode != "known") return {};
    auto name = std::string_view(greeting).substr(separator + 1);
    const bool takeover = name.ends_with(takeover_suffix);
    if (takeover) name.remove_suffix(takeover_suffix.size());
    const bool file_tcp = name.ends_with(lan_file_trust_flag);
    if (file_tcp) name.remove_suffix(lan_file_trust_flag.size());
    if (occupied && !takeover) return {{}, {}, LanTrustDecision::deny, true};
    const auto owner = trust.Owner();
    const auto code = socket.PairingCode();
    const LanTrustPeer peer{socket.PeerId(), LanDeviceName(name), std::move(address), false, occupied};
    const bool known = !verify_host && trust.IsTrusted(peer.id, owner.id);
    if (peer.id.empty() || code.empty() || owner.id.empty()) return {};
    if (!known && owner.unlocked && !SendLanFrame(socket, "waiting", stop)) return {};

    bool confirmed{};
    const auto decision = trust.Authorize(peer, owner, code, stop, [&] {
        std::string frame;
        if (!reader.Next(socket, frame)) return false;
        if (frame.empty()) return true;
        if (frame != "confirmed" || confirmed) return false;
        confirmed = true;
        return true;
    }, [&] { return confirmed; }, verify_host);
    if (decision == LanTrustDecision::deny || trust.Owner().id != owner.id) return {};
    if (!confirmed) {
        std::string frame;
        if (!reader.Wait(socket, frame, stop, lan_pair_timeout_ms) || frame != "confirmed") return {};
    }
    return {.peer_id = peer.id, .owner_id = owner.id, .decision = decision, .file_tcp = file_tcp};
}

std::string LanTrustHost::Command(std::string_view text, const LanDesktopOwner& caller) {
    if (!caller.unlocked || !ValidOwner(caller.id) || text.size() > 128) return "denied\n";
    const auto words = Split(text, ' ');
    const std::lock_guard guard(mutex_);
    if (text == "list") {
        std::string reply = "ok\n";
        if (pairing_ && pairing_->owner == caller.id && !pairing_->decision) {
            reply += "pair\t" + pairing_->token + '\t' + pairing_->code + '\t' + PeerFields(pairing_->peer) +
                (pairing_->peer.takeover ? "\ttakeover" : "") +
                (pairing_->peer.browser_key_verified ? "\ttrust" : "") + '\n';
        }
        for (const auto& entry : peers_) if (entry.owner == caller.id) {
            reply += "peer\t" + PeerFields(entry.peer) + '\t' + std::to_string(entry.added) + '\t' +
                std::to_string(entry.seen) + '\n';
        }
        return reply;
    }
    if (words.size() == 2 && words[0] == "revoke" && IsLanDeviceId(words[1])) {
        const auto entry = std::ranges::find_if(peers_, [&](const auto& item) {
            return item.owner == caller.id && item.peer.id == words[1];
        });
        if (entry == peers_.end()) return "not-found\n";
        auto saved = std::move(*entry);
        peers_.erase(entry);
        if (Save()) return "ok\n";
        peers_.push_back(std::move(saved));
        return "error\n";
    }
    if (words.size() == 3 && words[0] == "decide" && pairing_ && !pairing_->decision &&
        pairing_->owner == caller.id && pairing_->token == words[1]) {
        if (words[2] == "remember" && pairing_->peer.CanRemember()) pairing_->decision = LanTrustDecision::remember;
        else if (words[2] == "once") pairing_->decision = LanTrustDecision::once;
        else if (words[2] == "deny") pairing_->decision = LanTrustDecision::deny;
        else return "error\n";
        return "ok\n";
    }
    return "not-found\n";
}

void LanTrustHost::ServeLocal(std::stop_token stop, std::string address) {
#if defined(_WIN32)
    const std::wstring name = L"\\\\.\\pipe\\" + std::wstring(address.begin(), address.end());
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"O:SYG:SYD:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x120083;;;IU)", SDDL_REVISION_1, &descriptor, nullptr)) return;
    const std::unique_ptr<void, decltype(&LocalFree)> free_descriptor(descriptor, LocalFree);
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
    const winrt::handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    const winrt::handle stopped(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event || !stopped) return;
    const std::stop_callback cancel(stop, [&] { SetEvent(stopped.get()); });
    winrt::handle pipe;
    while (!stop.stop_requested()) {
        if (!pipe) {
            const auto opened = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 256, 0, &security);
            if (opened == INVALID_HANDLE_VALUE) {
                WaitForSingleObject(stopped.get(), 200);
                continue;
            }
            pipe.attach(opened);
        }
        ResetEvent(event.get());
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        if (!ConnectNamedPipe(pipe.get(), &operation)) {
            const auto error = GetLastError();
            DWORD ignored{};
            if (error != ERROR_PIPE_CONNECTED && (error != ERROR_IO_PENDING ||
                !service::CompletePipeIo(pipe.get(), operation, stopped.get(), INFINITE, ignored))) {
                pipe.close();
                continue;
            }
        }
        ULONG session{};
        const auto active = WTSGetActiveConsoleSessionId();
        if (active == 0xffffffff || !GetNamedPipeClientSessionId(pipe.get(), &session) || session != active) {
            DisconnectNamedPipe(pipe.get());
            continue;
        }

        const auto deadline = GetTickCount64() + 750;
        std::string incoming;
        char bytes[129];
        DWORD count{};
        while (incoming.size() <= 128 && service::TransferPipeBytes(pipe.get(), event.get(), false, bytes,
                   sizeof(bytes), count, deadline, stopped.get()) && count) {
            incoming.append(bytes, count);
            if (!incoming.ends_with('\n')) continue;
            incoming.pop_back();
            const auto owner = Owner();
            auto response = PipeClientOwnsDesktop(pipe.get(), session, owner.id) ? Command(incoming, owner) + '\n' : "denied\n\n";
            if (service::TransferPipeBytes(pipe.get(), event.get(), true, response.data(), static_cast<DWORD>(response.size()),
                count, deadline, stopped.get()) && count == response.size()) {
                // Keep the reply available until the client has read it and closed its handle.
                char consumed{};
                service::TransferPipeBytes(pipe.get(), event.get(), false, &consumed, sizeof(consumed), count, deadline, stopped.get());
            }
            break;
        }
        DisconnectNamedPipe(pipe.get());
    }
#else
    sockaddr_un endpoint{};
    endpoint.sun_family = AF_UNIX;
    if (address.size() >= sizeof(endpoint.sun_path)) return;
    std::memcpy(endpoint.sun_path, address.c_str(), address.size() + 1);
    const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener < 0) return;
    struct Listener {
        int fd;
        const std::string& path;
        bool bound{};
        ~Listener() { if (bound) unlink(path.c_str()); close(fd); }
    } guard{listener, address};
    struct stat old{};
    if (lstat(address.c_str(), &old) == 0) {
        if (!S_ISSOCK(old.st_mode) || old.st_uid != geteuid() || unlink(address.c_str()) != 0) return;
    }
    if (bind(listener, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0) return;
    guard.bound = true;
    if (chmod(address.c_str(), 0666) != 0 || listen(listener, 4) != 0) return;
    while (!stop.stop_requested()) {
        pollfd ready{listener, POLLIN, 0};
        if (poll(&ready, 1, 50) <= 0) continue;
        const auto peer = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (peer < 0) continue;
        const auto deadline = Clock::now() + 500ms;
        ucred caller{};
        socklen_t length = sizeof(caller);
        std::string incoming;
        if (getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &caller, &length) == 0) {
            while (!stop.stop_requested() && Clock::now() < deadline && incoming.size() <= 128) {
                char bytes[129];
                pollfd readable{peer, POLLIN, 0};
                if (poll(&readable, 1, 25) <= 0) continue;
                const auto count = recv(peer, bytes, sizeof(bytes), 0);
                if (count <= 0) break;
                incoming.append(bytes, static_cast<std::size_t>(count));
                if (incoming.ends_with('\n')) {
                    incoming.pop_back();
                    const auto owner = Owner();
                    const auto response = owner.id == std::to_string(caller.uid)
                        ? Command(incoming, owner) + '\n' : "denied\n\n";
                    std::string_view remaining(response);
                    while (!remaining.empty() && Clock::now() < deadline && !stop.stop_requested()) {
                        const auto sent = send(peer, remaining.data(), remaining.size(), MSG_NOSIGNAL);
                        if (sent > 0) remaining.remove_prefix(static_cast<std::size_t>(sent));
                        else if (sent == 0 || (errno != EAGAIN && errno != EINTR)) break;
                        else { pollfd writable{peer, POLLOUT, 0}; poll(&writable, 1, 25); }
                    }
                    break;
                }
            }
        }
        close(peer);
    }
#endif
}

std::filesystem::path LanHostPin(const std::filesystem::path& directory, std::string_view host, std::uint16_t port) {
    auto endpoint = std::string(host);
    for (auto& ch : endpoint) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    endpoint += ':' + std::to_string(port);
    return directory / ("pin-" + LanDigest(endpoint));
}

} // namespace p2premote
