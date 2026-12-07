#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace p2premote {

enum class IcePath { unknown, host, nat, relay };

struct IceServerOptions {
    std::vector<std::string> urls;
    std::string username;
    std::string credential;
};

struct ConnectionOptions {
    std::wstring signal_url;
    std::wstring access_token;
    std::wstring remote_device;
    std::string machine_code;
    std::int64_t machine_code_expires_at{};
    std::filesystem::path machine_identity;
    std::string stun_override;
    bool stun_only{};
    std::filesystem::path latency_trace_dir;
    std::filesystem::path ice_trace_dir;
    std::vector<IceServerOptions> ice_servers;
    bool relay_only{};
    bool auto_control{};
    bool diagnostics{};
    bool lan_direct{};
    bool lan_browser_enabled{};
    std::filesystem::path lan_browser_certificate_dir;
    std::wstring lan_host;
    std::uint16_t lan_port{27887};
    std::wstring lan_access_code;
    std::int64_t lan_code_expires_at{};
    std::filesystem::path lan_identity_directory;
    std::string expected_lan_id;
    bool video_cursor{};
};

ConnectionOptions ParseInternetConfig(std::wstring_view text, bool address_book = false);
std::wstring MachineSignalUrl(std::wstring_view server);
std::vector<IceServerOptions> ParseMachineIce(std::string_view text, bool relay_only);
void ApplyIceOverrides(ConnectionOptions& connection, const std::string& stun_url, bool stun_only);

} // namespace p2premote
