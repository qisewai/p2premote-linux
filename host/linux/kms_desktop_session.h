#pragma once

#include "desktop_session.h"

namespace p2premote::linux_host {

std::string_view ProbeKmsDesktop(bool desktop_available);
int RunKmsDisplayWake();
// The foreground launcher drops to the active user after opening the helper.
std::unique_ptr<DesktopSession> OpenKmsDesktop(unsigned fps, bool system_service);

} // namespace p2premote::linux_host
