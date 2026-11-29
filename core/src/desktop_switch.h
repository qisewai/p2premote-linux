#pragma once

#include <windows.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace p2premote {

inline HMONITOR SelectDesktopMonitor(int index) {
    struct Monitor { HMONITOR handle; bool primary; };
    std::vector<Monitor> monitors;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM context) -> BOOL {
        MONITORINFO info{sizeof(info)};
        if (GetMonitorInfoW(monitor, &info)) {
            auto& result = *reinterpret_cast<std::vector<Monitor>*>(context);
            result.push_back({monitor, (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&monitors));
    std::stable_sort(monitors.begin(), monitors.end(), [](const auto& a, const auto& b) {
        return a.primary && !b.primary;
    });
    if (monitors.empty()) return MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (index >= 0 && static_cast<std::size_t>(index) < monitors.size()) return monitors[index].handle;
    return monitors.front().handle;
}

// Attaches the calling thread to the currently active Windows input desktop
// (Default, Winlogon for UAC/Lock Screen, or Screensaver) when it differs from
// the thread's current desktop. Returns true if the desktop switched.
inline bool SyncThreadToInputDesktop(HDESK& attached, std::wstring& current_name) noexcept {
    HDESK input = OpenInputDesktop(0, FALSE,
        DESKTOP_CREATEMENU | DESKTOP_CREATEWINDOW | DESKTOP_ENUMERATE | DESKTOP_HOOKCONTROL |
        DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP | GENERIC_WRITE);
    if (!input) {
        input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
    }
    if (!input) return false;

    wchar_t name_buf[256]{};
    DWORD needed{};
    std::wstring next_name;
    if (GetUserObjectInformationW(input, UOI_NAME, name_buf, sizeof(name_buf), &needed)) {
        next_name = name_buf;
    }

    if (!next_name.empty() && next_name == current_name) {
        CloseDesktop(input);
        return false;
    }

    if (SetThreadDesktop(input)) {
        if (attached) CloseDesktop(attached);
        attached = input;
        current_name = std::move(next_name);
        return true;
    }

    CloseDesktop(input);
    return false;
}

inline bool IsSecureDesktopName(const std::wstring& name) noexcept {
    return !name.empty() && _wcsicmp(name.c_str(), L"Default") != 0;
}

inline bool SendSecureAttentionSequence() noexcept {
    using SendSasFn = VOID(WINAPI*)(BOOL as_user);
    static const SendSasFn send_sas = []() -> SendSasFn {
        if (HMODULE mod = LoadLibraryW(L"sas.dll")) {
            return reinterpret_cast<SendSasFn>(GetProcAddress(mod, "SendSAS"));
        }
        return nullptr;
    }();
    if (!send_sas) return false;
    send_sas(FALSE);
    return true;
}

} // namespace p2premote
