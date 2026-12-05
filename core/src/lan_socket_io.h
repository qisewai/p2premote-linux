#pragma once

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <string_view>

namespace p2premote {

inline bool SendAll(SOCKET socket, std::string_view bytes, ULONGLONG timeout_ms = 3000) noexcept {
    const auto deadline = GetTickCount64() + timeout_ms;
    while (!bytes.empty()) {
        const int sent = send(socket, bytes.data(), static_cast<int>(bytes.size()), 0);
        if (sent > 0) {
            bytes.remove_prefix(static_cast<std::size_t>(sent));
            continue;
        }
        if (sent == 0 || WSAGetLastError() != WSAEWOULDBLOCK) return false;
        const auto now = GetTickCount64();
        if (now >= deadline) return false;
        WSAPOLLFD fd{socket, POLLOUT, 0};
        const auto wait = static_cast<int>(std::min<ULONGLONG>(deadline - now, 50));
        if (WSAPoll(&fd, 1, wait) < 0) return false;
    }
    return true;
}

} // namespace p2premote
