#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string>
#include <string_view>

struct ssl_st;
struct ssl_ctx_st;

namespace p2premote {

inline constexpr unsigned lan_pair_timeout_ms = 30'000;

bool IsLanDeviceId(std::string_view id) noexcept;
std::string LanRandomId();
std::string LanDigest(std::string_view bytes);
std::string LanDeviceName(std::string_view name);
std::string LanBrowserProofMessage(std::string_view nonce);
bool VerifyLanBrowserProof(std::string_view public_key, std::string_view nonce, std::string_view signature);

// Native connections use mutual TLS with locally issued device identities. The caller
// authorizes the proven key through a pin, a trust entry or a confirmed pairing.
class LanTlsContext {
public:
    LanTlsContext() = default;
    static LanTlsContext Device(const std::filesystem::path& directory);
    static LanTlsContext AccessCode(bool server);
    static LanTlsContext Browser(const std::filesystem::path& directory, std::span<const std::string> addresses);
    const std::string& CertificateAuthority() const noexcept { return ca_pem_; }
    const std::string& DeviceId() const noexcept { return id_; }
    std::string PublicKeyDer() const;
    std::string SignSha256(std::string_view message) const;
    explicit operator bool() const noexcept { return static_cast<bool>(context_); }

private:
    friend class LanTlsSocket;
    std::shared_ptr<ssl_ctx_st> context_;
    std::string id_;
    std::string ca_pem_;
};

class LanTlsSocket {
public:
    LanTlsSocket(const LanTlsContext& context, std::uintptr_t socket);
    ~LanTlsSocket();
    LanTlsSocket(const LanTlsSocket&) = delete;
    LanTlsSocket& operator=(const LanTlsSocket&) = delete;

    bool Handshake(bool server, std::stop_token stop);
    // Incremental server handshake for a nonblocking listener.
    enum class AcceptStatus { pending, established, failed };
    AcceptStatus AcceptStep();
    std::string PeerId() const;
    std::string ServerCertificateDigest(bool server) const;
    std::string PairingCode() const;
    // Positive byte count, 0 for closure, -1 for would-block, -2 for an error.
    int Read(char* bytes, int length);
    bool Write(std::string_view data, std::stop_token stop = {}, unsigned timeout_ms = 3000);
    void Shutdown() noexcept;

private:
    std::uintptr_t socket_;
    ssl_st* ssl_{};
};

// The directory is created beneath a trusted per-user or system-service data directory.
// Files are replaced atomically so readers never authorize a partial record.
bool WriteLanState(const std::filesystem::path& path, std::string_view bytes, bool replace = true);
std::string ReadLanState(const std::filesystem::path& path, std::size_t limit);

} // namespace p2premote
