#pragma once

#include <windows.h>
#include <aclapi.h>
#include <winrt/base.h>

#include <optional>
#include <string>
#include <string_view>

namespace p2premote::service {

inline constexpr wchar_t kServiceName[] = L"P2PRemoteService";
inline constexpr wchar_t kServiceDisplayName[] = L"P2P Remote Host Service";
inline constexpr wchar_t kServiceDescription[] = L"P2P Remote 无人值守后台服务";
inline constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\P2PRemoteServiceStatus";
inline constexpr wchar_t kClientWindow[] = L"P2PRemote.Host.Client";
inline constexpr wchar_t kDiagnosticWindow[] = L"P2PRemote.Host.Diagnostics";
inline constexpr DWORD kPipeClientAccess = FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;

inline DWORD RemainingPipeTime(ULONGLONG deadline) {
    const auto now = GetTickCount64();
    return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
}

inline bool CompletePipeIo(HANDLE pipe, OVERLAPPED& operation, HANDLE stop, DWORD timeout, DWORD& size) {
    HANDLE handles[]{operation.hEvent, stop};
    if (WaitForMultipleObjects(stop ? 2 : 1, handles, FALSE, timeout) == WAIT_OBJECT_0) {
        return GetOverlappedResult(pipe, &operation, &size, FALSE);
    }
    CancelIoEx(pipe, &operation);
    // Keep the OVERLAPPED and buffer alive until cancellation completes.
    GetOverlappedResult(pipe, &operation, &size, TRUE);
    return false;
}

inline bool TransferPipeBytes(HANDLE pipe, HANDLE event, bool writing, void* buffer, DWORD length,
    DWORD& size, ULONGLONG deadline, HANDLE stop = nullptr) {
    if (!RemainingPipeTime(deadline)) return false;
    ResetEvent(event);
    OVERLAPPED operation{};
    operation.hEvent = event;
    const BOOL immediate = writing ? WriteFile(pipe, buffer, length, &size, &operation)
                                   : ReadFile(pipe, buffer, length, &size, &operation);
    return immediate || (GetLastError() == ERROR_IO_PENDING
        && CompletePipeIo(pipe, operation, stop, RemainingPipeTime(deadline), size));
}

inline bool SystemOwnedObject(HANDLE handle) {
    PSID owner{};
    PSECURITY_DESCRIPTOR descriptor{};
    if (GetSecurityInfo(handle, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
        &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) return false;
    const bool trusted = owner && IsWellKnownSid(owner, WinLocalSystemSid);
    LocalFree(descriptor);
    return trusted;
}

// Only the registered desktop client may report its transient Serve route.
// The acknowledgement contains no commands, paths, or connection credentials.
constexpr bool ValidServeAuthority(std::string_view authority) {
    constexpr std::string_view suffix = ".ts.net:27890";
    if (!authority.ends_with(suffix) || authority.size() > 259) return false;
    auto labels = authority.substr(0, authority.size() - suffix.size());
    if (labels.empty() || labels.ends_with('.')) return false;
    while (!labels.empty()) {
        const auto dot = labels.find('.');
        const auto label = labels.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string_view::npos) return false;
        if (dot == std::string_view::npos) break;
        labels.remove_prefix(dot + 1);
    }
    return true;
}

inline std::optional<std::string> ReadServiceStatus(DWORD timeout_ms, std::string_view serve_authority = {}) {
    const auto deadline = GetTickCount64() + timeout_ms;
    if (!WaitNamedPipeW(kPipeName, timeout_ms)) return std::nullopt;
    const HANDLE opened = CreateFileW(kPipeName, kPipeClientAccess | READ_CONTROL, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (opened == INVALID_HANDLE_VALUE) return std::nullopt;
    const winrt::handle pipe{opened};
    if (!SystemOwnedObject(pipe.get())) return std::nullopt;
    const winrt::handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event) return std::nullopt;

    std::string response;
    char buffer[1024];
    DWORD size{};
    while (response.size() < 16 * 1024
            && TransferPipeBytes(pipe.get(), event.get(), false, buffer, sizeof(buffer), size, deadline) && size) {
        response.append(buffer, size);
        if (const auto end = response.find('\n'); end != std::string::npos) {
            std::string ack(1, '\1');
            if (ValidServeAuthority(serve_authority)) ack.append(serve_authority);
            TransferPipeBytes(pipe.get(), event.get(), true, ack.data(), static_cast<DWORD>(ack.size()), size, deadline);
            response.resize(end);
            return response;
        }
    }
    return std::nullopt;
}

} // namespace p2premote::service
