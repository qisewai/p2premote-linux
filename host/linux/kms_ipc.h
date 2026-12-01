#pragma once

#include <p2premote/input_protocol.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/socket.h>

namespace p2premote::linux_host::kms {

// Private socket pairs inherited by the helper and the launching host.
inline constexpr unsigned max_width = 4096;
inline constexpr unsigned max_height = 2160;

enum class FrameKind : std::uint32_t {
    ready, unavailable, image, image_with_local_cursor, nv12_image, nv12_image_with_local_cursor,
};
struct FrameHeader {
    FrameKind kind{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t unlocked{};
    std::uint64_t epoch{};
};

enum class ControlKind : std::uint32_t { reset, wake, input, embed_cursor, separate_cursor, command, keyboard_locks };
inline constexpr std::size_t max_command_size = 12 + 2 * input_text_limit;
struct Control {
    ControlKind kind{};
    InputBytes bytes{};
    std::uint64_t epoch{};
};

inline bool Read(int fd, void* buffer, std::size_t size) {
    auto* data = static_cast<char*>(buffer);
    while (size) {
        const auto n = recv(fd, data, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

inline bool Write(int fd, const void* buffer, std::size_t size) {
    const auto* data = static_cast<const char*>(buffer);
    while (size) {
        const auto n = send(fd, data, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace p2premote::linux_host::kms
