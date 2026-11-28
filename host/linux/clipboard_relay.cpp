#include "clipboard_relay.h"
#include "clipboard_endpoint.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <vector>
#include <limits>
#include <chrono>
#include <filesystem>
#include <poll.h>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

// Each helper starts its file offers and read requests at 1. The viewer
// keeps both sequences for the entire remote session, across helper changes.
struct FileSequence {
    quint32 wire{}, local{};
    bool Assign(quint32 id) {
        if (!id) return false;
        if (local == id) return true;
        if (wire == std::numeric_limits<quint32>::max()) return false;
        ++wire;
        local = id;
        return true;
    }
};

struct ClipboardFileSequence {
    FileSequence offers, reads;

    std::optional<std::string> Translate(std::string_view frame, bool from_helper) {
        const auto packet = DecodePluginPacket(frame);
        if (!packet) return {};
        if (packet->id != "file-clipboard") return std::string(frame);
        auto payload = QByteArray(packet->payload.data(), packet->payload.size());
        if (from_helper && packet->type == "offer") {
            auto manifest = QJsonDocument::fromJson(payload).object();
            const auto id = manifest.value("id").toInteger();
            if (id <= 0 || id > std::numeric_limits<quint32>::max() || !offers.Assign(static_cast<quint32>(id))) return {};
            manifest.insert("id", static_cast<qint64>(offers.wire));
            payload = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        } else {
            FileSequence* sequence{};
            int offset = 0;
            if (packet->type == "read") {
                sequence = from_helper ? &reads : &offers;
                offset = from_helper ? 0 : 4;
            } else if (from_helper && packet->type == "clear") {
                sequence = &offers;
            } else if ((from_helper && packet->type == "cancel") ||
                       (!from_helper && (packet->type == "data" || packet->type == "error"))) {
                sequence = &reads;
            } else {
                return std::string(frame);
            }
            if (payload.size() < offset + 4) return {};
            const auto id = qFromLittleEndian<quint32>(payload.constData() + offset);
            if (from_helper && packet->type == "read" && !reads.Assign(id)) return {};
            if (!sequence->local || id != (from_helper ? sequence->local : sequence->wire)) return {};
            qToLittleEndian(from_helper ? sequence->wire : sequence->local, payload.data() + offset);
        }
        return EncodePluginPacket({packet->id, packet->type, {payload.constData(), static_cast<size_t>(payload.size())}});
    }
};

class ClipboardRelay final : public ClipboardBridge {
public:
    ClipboardRelay(ActiveTarget target, Send send, ClipboardConnect connect);
    void Receive(std::string_view bytes) override;

private:
    void Run(std::stop_token stop, const ActiveTarget& target, const Send& send, const ClipboardConnect& connect);
    std::mutex mutex_;
    std::deque<std::string> pending_;
    std::vector<std::string> hellos_;
    size_t queued_bytes_{};
    bool attached_{}, overflow_{};
    std::jthread worker_; // join before destroying the queue
};

ClipboardRelay::ClipboardRelay(ActiveTarget target, Send send, ClipboardConnect connect)
    : worker_([this, target = std::move(target), send = std::move(send), connect = std::move(connect)](std::stop_token stop) {
        Run(stop, target, send, connect);
    }) {}

void ClipboardRelay::Receive(std::string_view bytes) {
    if (!ClipboardFrame(bytes)) return;
    const auto packet = DecodePluginPacket(bytes);
    const std::lock_guard lock(mutex_);
    if (overflow_) return;
    if (packet->type == "hello" && bytes.size() <= 128 &&
        std::ranges::find(hellos_, bytes) == hellos_.end() && hellos_.size() < 8) {
        hellos_.emplace_back(bytes);
    }
    if (!attached_) return;
    if (pending_.size() >= 256 || queued_bytes_ + bytes.size() > 2 * 1024 * 1024) {
        overflow_ = true;
        return;
    }
    pending_.emplace_back(bytes);
    queued_bytes_ += bytes.size();
}

void ClipboardRelay::Run(std::stop_token stop, const ActiveTarget& target, const Send& send, const ClipboardConnect& connect) {
    using namespace std::chrono_literals;
    ClipboardFileSequence files;
    int fd = -1;
    std::optional<DesktopTarget> desktop;
    auto check_at = std::chrono::steady_clock::time_point{};
    std::array<char, plugin_frame_limit> buffer;
    std::string outgoing;
    auto detach = [&] {
        if (fd >= 0) close(fd);
        fd = -1;
        desktop.reset();
        outgoing.clear();
        files.offers.local = files.reads.local = 0;
        const std::lock_guard lock(mutex_);
        attached_ = false;
        overflow_ = false;
        pending_.clear();
        queued_bytes_ = 0;
    };
    while (!stop.stop_requested()) {
        const auto frame_target = target();
        if (desktop && desktop != frame_target) detach();
        const auto now = std::chrono::steady_clock::now();
        if (!desktop && frame_target && now >= check_at) {
            check_at = now + 200ms;
            fd = connect(*frame_target);
            if (fd >= 0) {
                desktop = frame_target;
                const std::lock_guard lock(mutex_);
                attached_ = true;
                for (const auto& hello : hellos_) {
                    pending_.push_back(hello);
                    queued_bytes_ += hello.size();
                }
                if (files.offers.wire) {
                    char id[4];
                    qToLittleEndian(files.offers.wire, id);
                    outgoing = *EncodePluginPacket({"file-clipboard", "clear", {id, sizeof(id)}});
                }
            }
        }
        if (fd < 0) {
            std::this_thread::sleep_for(50ms);
            continue;
        }
        bool reset_socket{};
        {
            const std::lock_guard lock(mutex_);
            reset_socket = overflow_;
            while (!reset_socket && !pending_.empty()) {
                const auto& packet = pending_.front();
                const auto translated = files.Translate(packet, false);
                if (translated) {
                    const auto n = ::send(fd, translated->data(), translated->size(), MSG_DONTWAIT | MSG_NOSIGNAL);
                    if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
                    if (n != static_cast<ssize_t>(translated->size())) {
                        reset_socket = true;
                        break;
                    }
                }
                queued_bytes_ -= packet.size();
                pending_.pop_front();
            }
        }
        if (reset_socket) {
            detach();
            continue;
        }
        if (!outgoing.empty()) {
            if (send(*desktop, outgoing)) outgoing.clear();
            else std::this_thread::sleep_for(5ms);
            continue;
        }
        pollfd wait{fd, POLLIN, 0};
        if (poll(&wait, 1, 10) <= 0) continue;
        const auto n = recv(fd, buffer.data(), buffer.size(), MSG_TRUNC);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0 || static_cast<size_t>(n) > buffer.size()) { detach(); continue; }
        const std::string_view packet(buffer.data(), n);
        if (!ClipboardFrame(packet)) { detach(); continue; }
        if (auto translated = files.Translate(packet, true); translated && !send(*desktop, *translated)) outgoing = std::move(*translated);
    }
    detach();
}

} // namespace

std::unique_ptr<ClipboardBridge> CreateClipboardBridge(ClipboardBridge::ActiveTarget target, ClipboardBridge::Send send,
    ClipboardConnect connect) {
    if (!connect) {
        std::error_code ec;
        const auto executable = std::filesystem::read_symlink("/proc/self/exe", ec);
        const auto helper = (executable.parent_path() / "p2premote_clipboard").string();
        target = [next = std::move(target), checked = std::optional<DesktopTarget>{},
                  until = std::chrono::steady_clock::time_point{}, accessible = false]() mutable -> std::optional<DesktopTarget> {
            const auto desktop = next();
            const auto now = std::chrono::steady_clock::now();
            if (desktop != checked || (desktop && now >= until)) {
                checked = desktop;
                const auto active = desktop ? ActiveUserDesktop() : std::nullopt;
                accessible = active && active->valid() && desktop->SameLogin(*active);
                until = now + std::chrono::milliseconds(200);
            }
            return accessible ? desktop : std::nullopt;
        };
        connect = [helper, valid_path = !ec](const DesktopTarget& desktop) {
            if (!valid_path) return -1;
            const int fd = OpenClipboardEndpoint(desktop, false);
            if (fd < 0 || ClipboardPeer(fd, desktop.uid, helper)) return fd;
            close(fd);
            return -1;
        };
    }
    return std::make_unique<ClipboardRelay>(std::move(target), std::move(send), std::move(connect));
}

} // namespace p2premote::linux_host
