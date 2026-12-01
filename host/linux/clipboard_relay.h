#pragma once

#include "desktop_target.h"
#include <functional>
#include <memory>
#include <string_view>

namespace p2premote::linux_host {

class ClipboardBridge {
public:
    using Allowed = std::function<bool()>;
    using CaptureTarget = std::function<DesktopTarget()>;
    using FindLogin = std::function<std::optional<DesktopTarget>()>;
    using ConnectAgent = std::function<int(const DesktopTarget&)>;
    using Send = std::function<bool(std::string_view)>;
    using SetKeyboardLocks = std::function<void(bool, bool)>;
    virtual ~ClipboardBridge() = default;
    virtual void Receive(std::string_view bytes) = 0;
};

std::unique_ptr<ClipboardBridge> CreateClipboardBridge(ClipboardBridge::Allowed allowed,
    ClipboardBridge::CaptureTarget capture, ClipboardBridge::Send send,
    ClipboardBridge::FindLogin find_login = ActiveUserDesktop, ClipboardBridge::ConnectAgent connect = {},
    ClipboardBridge::SetKeyboardLocks set_keyboard_locks = {});

} // namespace p2premote::linux_host
