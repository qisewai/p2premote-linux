#pragma once

#include <string_view>

namespace p2premote::linux_host {

struct HostConfig;

bool ValidCloudHostConfig(std::string_view data);
bool ValidMachineHostConfig(std::string_view data);
int RunSystemService(int argc, char** argv, HostConfig lan_base);
int RunVirtualDesktop(int argc, char** argv, HostConfig config, std::string_view profile, bool controlled);

} // namespace p2premote::linux_host
