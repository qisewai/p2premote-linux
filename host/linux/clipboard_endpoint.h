#pragma once

#include "desktop_target.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>

#include <optional>
#include <string>

namespace p2premote::linux_host {

int OpenClipboardEndpoint(const DesktopTarget& desktop, bool listen);
void RemoveClipboardEndpoint(const DesktopTarget& desktop);
bool ClipboardPeer(int fd, uid_t expected_user, const std::string& expected_image);

} // namespace p2premote::linux_host
