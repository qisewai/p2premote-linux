#pragma once

#include "signal_socket.h"

#include <p2premote/lan_device.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace p2premote {

class StreamEvents;
class LanTrustClient;
class LanTrustHost;

inline constexpr std::uint16_t kLanDefaultPort = 27887;
inline constexpr std::uint16_t kLanDiscoveryPort = 27888;

struct LanPeer {
    std::wstring id;
    std::wstring name;
    std::wstring address;
    std::string number;
    std::uint16_t port{};
    bool busy{};
    std::uint64_t last_seen_ms{};
};

class DirectSignalServer final : public ISignalTransport {
public:
    DirectSignalServer(std::shared_ptr<StreamEvents> events, std::wstring bind_address, std::uint16_t port,
        std::wstring access_code, std::uint16_t discovery_port = kLanDiscoveryPort, bool browser_enabled = false,
        std::shared_ptr<LanTrustHost> trust = {}, std::filesystem::path browser_certificate_dir = {},
        std::string lan_host_id = {}, std::int64_t expires_at = 0, HostConnectionCodeSource connection_code = {});
    ~DirectSignalServer() override;

    void Send(std::string kind, std::string payload = {}) override;
    void EndSession() noexcept override { end_session_.store(true); }
    std::uint16_t BrowserPort() const noexcept { return browser_port_.load(); }
    const char* BrowserAuthority() const noexcept { return BrowserPort() ? browser_authority_.c_str() : ""; }
    void SetTailscaleAuthority(std::string_view authority);
    void ReplacePeerEvents(std::shared_ptr<StreamEvents> events);
    void SetMachineNumber(std::string_view number);

private:
    void Run(std::stop_token stop, std::wstring bind_address, std::uint16_t port, std::wstring access_code,
        std::uint16_t discovery_port, bool browser_enabled, std::shared_ptr<LanTrustHost> trust,
        const std::filesystem::path& browser_certificate_dir, std::string_view lan_host_id, std::int64_t expires_at,
        const HostConnectionCodeSource& connection_code);

    std::shared_ptr<StreamEvents> events_;
    std::mutex mutex_;
    std::shared_ptr<StreamEvents> next_events_;
    std::deque<std::pair<std::string, std::string>> pending_;
    std::string machine_number_;
    std::atomic_bool machine_number_changed_{};
    std::atomic_bool end_session_{};
    std::atomic_uint16_t browser_port_{};
    std::string browser_authority_;
    std::string tailscale_authority_;
    std::jthread worker_;
};

class DirectSignalClient final : public ISignalTransport {
public:
    DirectSignalClient(std::shared_ptr<StreamEvents> events, std::wstring host_address, std::uint16_t port,
        std::wstring access_code, bool takeover = false, std::string expected_id = {});
    ~DirectSignalClient() override;

    void Send(std::string kind, std::string payload = {}) override;
    void EndSession() noexcept override;
    void ConfirmLanHost(bool allowed) noexcept override;

private:
    void Run(std::stop_token stop, std::wstring host_address, std::uint16_t port, std::wstring access_code, bool takeover, std::string_view expected_id);

    std::shared_ptr<StreamEvents> events_;
    std::mutex mutex_;
    std::deque<std::pair<std::string, std::string>> pending_;
    std::atomic_bool end_session_{};
    std::unique_ptr<LanTrustClient> trusted_;
    std::jthread worker_;
};

class LanDiscoveryScanner final {
public:
    explicit LanDiscoveryScanner(std::uint16_t discovery_port = kLanDiscoveryPort);
    ~LanDiscoveryScanner();

    void Probe();
    std::vector<LanPeer> Snapshot() const;

private:
    void Run(std::stop_token stop, std::uint16_t discovery_port);

    mutable std::mutex mutex_;
    std::vector<LanPeer> peers_;
    std::atomic_bool probe_requested_{true};
    std::jthread worker_;
};

std::vector<std::wstring> LocalLanAddresses();
std::wstring FormatLocalLanAddresses();

} // namespace p2premote
