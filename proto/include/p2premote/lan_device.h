#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace p2premote {

struct HostConnectionCode {
    std::string code;
    std::int64_t expires_at{};
    bool operator==(const HostConnectionCode&) const = default;
};

using HostConnectionCodeSource = std::function<HostConnectionCode()>;
inline constexpr auto temporary_connection_code_lifetime = std::chrono::days{1};

constexpr bool ValidLanHostId(std::string_view id) noexcept {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
}

std::string LoadLanHostId(const std::filesystem::path& directory);
std::string LanHostNumber(std::string_view id, std::string_view machine_number = {});

inline std::string LanHostIdentityProof(std::string_view host_nonce, std::string_view viewer_nonce,
    std::string_view id) {
    return "p2premote:lan-host-id:v1:" + std::string(host_nonce) + ":" + std::string(viewer_nonce) + ":" +
        std::string(id);
}

inline bool LanCodeExpired(std::int64_t expires_at) {
    return expires_at > 0 && std::chrono::system_clock::now() >=
        std::chrono::sys_seconds(std::chrono::seconds(expires_at));
}

inline std::int64_t NewConnectionCodeExpiry() {
    return std::chrono::floor<std::chrono::seconds>(
        std::chrono::system_clock::now() + temporary_connection_code_lifetime).time_since_epoch().count();
}

} // namespace p2premote
