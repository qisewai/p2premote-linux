#include <p2premote/machine_auth.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <array>
#include <utility>

namespace p2premote {
namespace {

std::string Base64Url(std::string_view bytes) {
    std::string output((bytes.size() + 2) / 3 * 4 + 1, '\0');
    const auto size = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(output.data()),
        reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
    output.resize(static_cast<std::size_t>(size));
    while (!output.empty() && output.back() == '=') output.pop_back();
    std::ranges::replace(output, '+', '-');
    std::ranges::replace(output, '/', '_');
    return output;
}

} // namespace

bool ValidMachineNonce(std::string_view nonce) noexcept {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    return nonce.size() == 43 && nonce.find_first_not_of(alphabet) == std::string_view::npos &&
        (alphabet.find(nonce.back()) & 3) == 0;
}

std::string MachineAccessProof(std::string_view number, std::string_view nonce, std::string_view code) {
    if (!ValidMachineNumber(number) || !ValidMachineNonce(nonce) || !ValidMachineCode(code)) return {};
    const auto message = "p2premote:machine-access:v1\n" + std::string(number) + '\n' + std::string(nonce);
    std::array<unsigned char, 32> mac{};
    unsigned size{};
    if (!HMAC(EVP_sha256(), code.data(), static_cast<int>(code.size()),
            reinterpret_cast<const unsigned char*>(message.data()), message.size(), mac.data(), &size) ||
        size != mac.size()) return {};
    return std::string(nonce) + '\n' + Base64Url({reinterpret_cast<const char*>(mac.data()), mac.size()});
}

MachineHostAuth::MachineHostAuth(const std::filesystem::path& directory, HostConnectionCodeSource source)
    : identity_(LanTlsContext::Device(directory)), source_(std::move(source)) {}

std::string MachineHostAuth::PublicKey() const {
    return Base64Url(identity_.PublicKeyDer());
}

std::string MachineHostAuth::SignChallenge(std::string_view nonce) const {
    if (!ValidMachineNonce(nonce)) return {};
    return Base64Url(identity_.SignSha256("p2premote:machine-host:v1\n" + std::string(nonce)));
}

bool MachineHostAuth::Verify(std::string_view number, std::string_view payload, std::string_view static_code, std::int64_t expires_at) {
    // The primary viewer and every observer must use the same live code.
    // A missing or expired live code must never reactivate the startup code.
    if (!source_) return VerifyCode(number, payload, static_code, expires_at);
    auto current = source_();
    const bool allowed = ValidMachineCode(current.code) && VerifyCode(number, payload, current.code, current.expires_at);
    OPENSSL_cleanse(current.code.data(), current.code.size());
    return allowed;
}

bool MachineHostAuth::VerifyCode(std::string_view number, std::string_view payload, std::string_view code, std::int64_t expires_at) {
    if (expires_at > 0 && std::chrono::system_clock::now() >= std::chrono::system_clock::time_point{
            std::chrono::seconds(expires_at)}) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= window_) {
        window_ = now + std::chrono::minutes(1);
        failures_ = 0;
    }
    if (failures_ >= 10) return false;
    const auto expected = MachineAccessProof(number, payload.substr(0, payload.find('\n')), code);
    if (!expected.empty() && expected.size() == payload.size() &&
        CRYPTO_memcmp(expected.data(), payload.data(), expected.size()) == 0) return true;
    ++failures_;
    return false;
}

} // namespace p2premote
