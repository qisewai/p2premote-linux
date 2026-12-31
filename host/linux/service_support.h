#pragma once

#include <p2premote/lan_device.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace p2premote::linux_host {

struct HostConfig;

bool LoadServiceConfig(HostConfig& config);
bool LoadConnectionCode(HostConfig& config, bool& found);
bool PersistMigratedConnectionCode(const HostConfig& config);
std::optional<HostConnectionCode> RenewConnectionCode();
int ManageConnectionCode();
void SetLanStatusIdentity(std::string_view id) noexcept;
int ManageHostService(bool enable);
int InstallHostServices();
int UninstallHostServices();
int ApplyLinuxSystemUpdate(std::string_view archive_path, std::string_view manifest_path);
int SetServicePortForward(bool enabled);
int SetServiceHardwareEncoding(bool enabled);
bool IsServiceHardwareEncodingEnabled() noexcept;
bool HostReceptionAllowed(const HostConnectionCode& code);
void NotifyHostState(std::string_view state, std::uint16_t port, bool ready = false) noexcept;
void NotifyServiceReady() noexcept;

} // namespace p2premote::linux_host
