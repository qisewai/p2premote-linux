#pragma once

#include <p2premote/user_bridge_protocol.h>

#include <windows.h>
#include <winrt/base.h>
#include <utility>

namespace p2premote {

inline constexpr std::wstring_view win_bridge_pipe_prefix = L"\\\\.\\pipe\\P2PRemoteUserBridge-";
inline constexpr DWORD win_bridge_client_access =
    FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;

inline std::wstring WinBridgePipeSddl(std::wstring_view user_sid) {
    // CreateFileW also checks read-attributes access when it opens the pipe.
    // Keep FILE_CREATE_PIPE_INSTANCE out of the client's ACE.
    return L"O:SYG:SYD:P(A;;GA;;;SY)(A;;0x120083;;;" + std::wstring(user_sid) + L")";
}

inline bool WinBridgeClientMatches(HANDLE pipe, DWORD spawned_pid) noexcept {
    ULONG peer{};
    return spawned_pid && GetNamedPipeClientProcessId(pipe, &peer) && peer == spawned_pid;
}

inline UserBridgeError WinBridgeTokenError(DWORD error) noexcept {
    return error == ERROR_NO_TOKEN ? UserBridgeError::no_user_logged_in : UserBridgeError::agent_offline;
}

inline bool WinBridgeIsUnelevatedToken(HANDLE token) noexcept {
    DWORD size{}, ui_access{};
    TOKEN_ELEVATION elevation{};
    return GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) &&
        !elevation.TokenIsElevated &&
        GetTokenInformation(token, TokenUIAccess, &ui_access, sizeof(ui_access), &size) && !ui_access;
}

inline winrt::handle CreateUserBridgeJob() {
    winrt::handle job{CreateJobObjectW(nullptr, nullptr)};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return {};
    return job;
}

inline void CancelWinBridgeIo(HANDLE pipe, OVERLAPPED& operation) noexcept {
    DWORD count{};
    CancelIoEx(pipe, &operation);
    // The OVERLAPPED and the buffer must outlive cancellation.
    GetOverlappedResult(pipe, &operation, &count, TRUE);
}

class WinBridgeAccept {
public:
    enum class Status { pending, accepted, rejected };

    WinBridgeAccept(HANDLE pipe, DWORD expected_pid) noexcept : pipe_(pipe), expected_pid_(expected_pid) {
        if (!event_ || !expected_pid_) return;
        operation_.hEvent = event_.get();
        if (ConnectNamedPipe(pipe_, &operation_)) {
            ValidatePeer();
        } else {
            const auto error = GetLastError();
            if (error == ERROR_IO_PENDING) status_ = Status::pending;
            else if (error == ERROR_PIPE_CONNECTED) ValidatePeer();
        }
    }

    ~WinBridgeAccept() {
        if (status_ == Status::pending) CancelWinBridgeIo(pipe_, operation_);
    }
    WinBridgeAccept(const WinBridgeAccept&) = delete;
    WinBridgeAccept& operator=(const WinBridgeAccept&) = delete;

    Status Poll() noexcept {
        if (status_ != Status::pending) return status_;
        DWORD count{};
        if (GetOverlappedResult(pipe_, &operation_, &count, FALSE)) ValidatePeer();
        else if (GetLastError() != ERROR_IO_INCOMPLETE) status_ = Status::rejected;
        return status_;
    }

private:
    void ValidatePeer() noexcept {
        status_ = WinBridgeClientMatches(pipe_, expected_pid_) ? Status::accepted : Status::rejected;
    }

    HANDLE pipe_;
    DWORD expected_pid_;
    winrt::handle event_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED operation_{};
    Status status_{Status::rejected};
};

class WinUserPluginPipe {
public:
    explicit WinUserPluginPipe(HANDLE pipe) : pipe_(pipe) {
        read_io_.hEvent = read_event_.get();
        write_io_.hEvent = write_event_.get();
        good_ = read_event_ && write_event_;
    }
    ~WinUserPluginPipe() {
        if (reading_) CancelWinBridgeIo(pipe_, read_io_);
        if (writing_) CancelWinBridgeIo(pipe_, write_io_);
    }
    WinUserPluginPipe(const WinUserPluginPipe&) = delete;
    WinUserPluginPipe& operator=(const WinUserPluginPipe&) = delete;

    bool Good() const noexcept { return good_; }

    std::optional<std::string> Read() {
        while (good_) {
            auto* dst = input_.empty() ? length_.data() : input_.data();
            const auto size = input_.empty() ? length_.size() : input_.size();
            DWORD count{};
            if (reading_) {
                if (!GetOverlappedResult(pipe_, &read_io_, &count, FALSE)) {
                    if (GetLastError() != ERROR_IO_INCOMPLETE) good_ = false;
                    return {};
                }
                reading_ = false;
            } else {
                ResetEvent(read_io_.hEvent);
                if (!ReadFile(pipe_, dst + read_offset_, static_cast<DWORD>(size - read_offset_), &count, &read_io_)) {
                    reading_ = GetLastError() == ERROR_IO_PENDING;
                    good_ = reading_;
                    return {};
                }
            }
            if (!count) { good_ = false; return {}; }
            read_offset_ += count;
            if (read_offset_ != size) continue;
            read_offset_ = 0;
            if (!input_.empty()) return std::exchange(input_, std::string{});
            const auto length = DecodeUserBridgeLength(length_);
            if (!length) { good_ = false; return {}; }
            input_.resize(*length);
        }
        return {};
    }

    bool Writable() {
        if (!good_) return false;
        if (writing_) {
            DWORD count{};
            if (!GetOverlappedResult(pipe_, &write_io_, &count, FALSE)) {
                if (GetLastError() != ERROR_IO_INCOMPLETE) good_ = false;
                return false;
            }
            writing_ = false;
            good_ = count == output_.size();
            output_.clear();
        }
        return good_;
    }

    bool Write(std::string_view frame) {
        if (frame.empty() || frame.size() > user_bridge_frame_limit) {
            good_ = false;
            return false;
        }
        if (!Writable()) return false;
        const auto prefix = EncodeUserBridgeLength(frame.size());
        output_.assign(prefix.data(), prefix.size()).append(frame);
        DWORD count{};
        ResetEvent(write_io_.hEvent);
        if (WriteFile(pipe_, output_.data(), static_cast<DWORD>(output_.size()), &count, &write_io_)) {
            good_ = count == output_.size();
        } else {
            writing_ = GetLastError() == ERROR_IO_PENDING;
            good_ = writing_;
        }
        return good_;
    }

private:
    HANDLE pipe_;
    winrt::handle read_event_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    winrt::handle write_event_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED read_io_{}, write_io_{};
    UserBridgeLength length_{};
    std::string input_, output_;
    std::size_t read_offset_{};
    bool good_{}, reading_{}, writing_{};
};

} // namespace p2premote
