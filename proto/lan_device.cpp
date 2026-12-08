#include <p2premote/lan_device.h>
#include <p2premote/lan_tls.h>
#include <p2premote/machine_auth.h>

#include <openssl/sha.h>

#include <array>
#include <charconv>
#include <stdexcept>

namespace p2premote {

std::string LoadLanHostId(const std::filesystem::path& directory) {
    if (directory.empty()) return {};
    std::filesystem::create_directories(directory);
    const auto path = directory / "lan-device-id";
    auto id = ReadLanState(path, 32);
    if (ValidLanHostId(id)) return id;

    id = LanRandomId().substr(0, 32);
    if (WriteLanState(path, id, false)) return id;
    // If another listener was initializing, its committed ID is authoritative.
    id = ReadLanState(path, 32);
    if (ValidLanHostId(id)) return id;
    throw std::runtime_error("Unable to load the local LAN device identity.");
}

std::string LanHostNumber(std::string_view id, std::string_view machine_number) {
    if (!ValidLanHostId(id)) return {};
    if (ValidMachineNumber(machine_number)) return std::string(machine_number);
    std::array<unsigned char, 16> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto hex = id.substr(i * 2, 2);
        unsigned value{};
        std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
        bytes[i] = static_cast<unsigned char>(value);
    }
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(bytes.data(), bytes.size(), digest.data());
    std::uint64_t prefix{};
    for (std::size_t i = 0; i < 8; ++i) prefix = (prefix << 8) | digest[i];
    return std::to_string(100'000'000 + prefix % 900'000'000);
}

} // namespace p2premote
