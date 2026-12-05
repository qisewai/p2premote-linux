#pragma once

#include <p2premote/lan_trust.h>

namespace p2premote {

std::filesystem::path WinLanViewerIdentityDirectory();
std::unique_ptr<LanTrustHost> WinLanHostTrust();

} // namespace p2premote
