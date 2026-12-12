#pragma once

#include <p2premote/lan_device.h>
#include <p2premote/lan_tls.h>

namespace p2premote {

constexpr bool ValidMachineNumber(std::string_view number) noexcept {
    return number.size() == 9 && number.front() != '0' &&
        number.find_first_not_of("0123456789") == std::string_view::npos;
}
constexpr bool ValidMachineCode(std::string_view code) noexcept {
    if (code.size() < 8 || code.size() > 64) return false;
    for (const unsigned char c : code) if (c < '!' || c > '~') return false;
    return true;
}
bool ValidMachineNonce(std::string_view nonce) noexcept;
std::string MachineAccessProof(std::string_view number, std::string_view nonce, std::string_view code);

class MachineHostAuth {
public:
    explicit MachineHostAuth(const std::filesystem::path& directory, HostConnectionCodeSource source = {});
    std::string PublicKey() const;
    std::string SignChallenge(std::string_view nonce) const;
    bool Verify(std::string_view number, std::string_view payload, std::string_view static_code, std::int64_t expires_at = 0);

private:
    bool VerifyCode(std::string_view number, std::string_view payload, std::string_view code, std::int64_t expires_at);
    LanTlsContext identity_;
    HostConnectionCodeSource source_;
    std::chrono::steady_clock::time_point window_{};
    unsigned failures_{};
};

} // namespace p2premote
