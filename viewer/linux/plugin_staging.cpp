#include "plugin_staging.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <span>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace p2premote {
namespace {

constexpr std::string_view temp_prefix = ".p2ptmp.";
constexpr std::size_t temp_length = temp_prefix.size() + 24;
constexpr std::size_t max_staged_files = 16;
int staging_socket = -1;

enum class StagingCommand : char { create = 'C', link = 'L', release = 'R' };

struct Packet {
    std::array<char, 1 + temp_length> data{};
    std::array<int, 2> handles{-1, -1};
    std::size_t size{}, handle_count{};
    ~Packet() {
        for (int fd : handles) if (fd >= 0) close(fd);
    }
};

bool ReceivePacket(int socket, Packet& packet) {
    alignas(cmsghdr) std::array<char, CMSG_SPACE(2 * sizeof(int))> control{};
    iovec buffer{packet.data.data(), packet.data.size()};
    msghdr message{};
    message.msg_iov = &buffer;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    ssize_t bytes{};
    do { bytes = recvmsg(socket, &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT); } while (bytes < 0 && errno == EINTR);
    if (bytes <= 0) return false;
    for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS || header->cmsg_len < CMSG_LEN(0)) continue;
        const auto count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
            int fd{};
            std::memcpy(&fd, CMSG_DATA(header) + i * sizeof(fd), sizeof(fd));
            if (packet.handle_count < packet.handles.size()) packet.handles[packet.handle_count++] = fd;
            else close(fd);
        }
    }
    if (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) return false;
    packet.size = static_cast<std::size_t>(bytes);
    return true;
}

bool SendPacket(int socket, std::string_view data, std::span<const int> handles) noexcept {
    alignas(cmsghdr) std::array<char, CMSG_SPACE(2 * sizeof(int))> control{};
    iovec buffer{const_cast<char*>(data.data()), data.size()};
    msghdr message{};
    message.msg_iov = &buffer;
    message.msg_iovlen = 1;
    if (!handles.empty()) {
        message.msg_control = control.data();
        message.msg_controllen = CMSG_SPACE(handles.size_bytes());
        auto* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(handles.size_bytes());
        std::memcpy(CMSG_DATA(header), handles.data(), handles.size_bytes());
    }
    ssize_t bytes{};
    do { bytes = sendmsg(socket, &message, MSG_NOSIGNAL | MSG_DONTWAIT); } while (bytes < 0 && errno == EINTR);
    return bytes == static_cast<ssize_t>(data.size());
}

bool ValidTempName(std::string_view name) {
    return name.size() == temp_length && name.starts_with(temp_prefix) &&
        name.find_first_not_of("0123456789abcdef", temp_prefix.size()) == std::string_view::npos;
}

bool Request(StagingCommand command, std::string_view name, std::span<const int> handles,
    Packet* reply) noexcept {
    if (staging_socket < 0 || !ValidTempName(name)) return false;
    std::array<char, 1 + temp_length> request{};
    request.front() = static_cast<char>(command);
    std::ranges::copy(name, request.begin() + 1);
    if (!SendPacket(staging_socket, {request.data(), request.size()}, handles)) {
        shutdown(staging_socket, SHUT_RDWR);
        return false;
    }
    if (!reply) return true;
    pollfd ready{staging_socket, POLLIN, 0};
    int polled{};
    do { polled = poll(&ready, 1, 2000); } while (polled < 0 && errno == EINTR);
    if (polled <= 0 || !ReceivePacket(staging_socket, *reply) || reply->size != 1) {
        // A late reply cannot be mistaken for the next request.
        shutdown(staging_socket, SHUT_RDWR);
        return false;
    }
    return reply->data.front() == '\1';
}

} // namespace

void PluginStagingSupervisor::Entry::Remove() const {
    struct stat current{}, original{};
    if (!fstatat(directory, name.c_str(), &current, AT_SYMLINK_NOFOLLOW) &&
        !fstat(file, &original) && current.st_dev == original.st_dev && current.st_ino == original.st_ino) {
        unlinkat(directory, name.c_str(), 0);
    }
    close(file);
    close(directory);
}

PluginStagingSupervisor::~PluginStagingSupervisor() {
    for (const auto& file : files_) file.Remove();
    close(socket_);
}

void PluginStagingSupervisor::CloseInheritedHandles() const {
    for (const auto& file : files_) {
        close(file.file);
        close(file.directory);
    }
    close(socket_);
}

bool PluginStagingSupervisor::Receive() {
    Packet packet;
    if (!ReceivePacket(socket_, packet) || packet.size != packet.data.size()) return false;
    const auto command = static_cast<StagingCommand>(packet.data.front());
    const std::string name(packet.data.data() + 1, temp_length);
    if (!ValidTempName(name)) return false;
    const auto existing = std::ranges::find(files_, name, &Entry::name);
    if (command == StagingCommand::release && packet.handle_count == 0) {
        if (existing != files_.end()) {
            existing->Remove();
            files_.erase(existing);
        }
        return true;
    }
    const bool create = command == StagingCommand::create;
    if ((!create && command != StagingCommand::link) || packet.handle_count != (create ? 1u : 2u)) return false;
    const auto reject = [&] { return SendPacket(socket_, std::string_view("\0", 1), {}); };
    if (existing != files_.end() || files_.size() >= max_staged_files) return reject();
    struct stat directory{};
    if (fstat(packet.handles[0], &directory) || !S_ISDIR(directory.st_mode)) return reject();

    // Reserve the cleanup entry before any filesystem operation creates a name.
    auto& entry = files_.emplace_back(name, packet.handles[0], -1);
    if (create) {
        entry.file = openat(entry.directory, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    } else {
        struct stat staged{};
        const auto path = "/proc/self/fd/" + std::to_string(packet.handles[1]);
        if (!fstat(packet.handles[1], &staged) && S_ISREG(staged.st_mode) && staged.st_uid == geteuid() &&
            !staged.st_nlink && !linkat(AT_FDCWD, path.c_str(), entry.directory, name.c_str(), AT_SYMLINK_FOLLOW)) {
            entry.file = std::exchange(packet.handles[1], -1);
        }
    }
    if (entry.file < 0) {
        files_.pop_back();
        return reject();
    }
    packet.handles[0] = -1;
    return SendPacket(socket_, std::string_view("\1", 1),
        create ? std::span<const int>(&entry.file, 1) : std::span<const int>{});
}

void SetPluginStagingSocket(int socket) noexcept { staging_socket = socket; }
bool HasPluginStagingSupervisor() noexcept { return staging_socket >= 0; }

int OpenSupervisedPluginTemp(int directory, std::string_view name) {
    Packet reply;
    if (!Request(StagingCommand::create, name, std::span(&directory, 1), &reply) || reply.handle_count != 1) return -1;
    return std::exchange(reply.handles[0], -1);
}

bool LinkSupervisedPluginTemp(int directory, int file, std::string_view name) {
    const std::array handles{directory, file};
    Packet reply;
    return Request(StagingCommand::link, name, handles, &reply) && reply.handle_count == 0;
}

void ReleaseSupervisedPluginTemp(std::string_view name) noexcept {
    Request(StagingCommand::release, name, {}, nullptr);
}

} // namespace p2premote
