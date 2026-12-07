#include "lan_browser_files.h"

#include "lan_browser_file_rules.h"

#include <windows.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <bcrypt.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <thread>

namespace p2premote {
namespace {

struct User {
    winrt::handle token;
    std::string identity;
};

User ConsoleUser() {
    const auto session = WTSGetActiveConsoleSessionId();
    if (session == 0xffffffff) return {};
    HANDLE raw{};
    if (!WTSQueryUserToken(session, &raw)) return {};
    winrt::handle token(raw);
    wchar_t* data{};
    DWORD size{};
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &data, &size)) return {};
    const std::unique_ptr<wchar_t, decltype(&WTSFreeMemory)> info(data, WTSFreeMemory);
    if (size < sizeof(WTSINFOEXW)) return {};
    const auto& state = *reinterpret_cast<WTSINFOEXW*>(data);
    if (state.Level != 1 || state.Data.WTSInfoExLevel1.SessionState != WTSActive ||
        state.Data.WTSInfoExLevel1.SessionFlags != WTS_SESSIONSTATE_UNLOCK) return {};
    alignas(TOKEN_USER) std::array<unsigned char, 1024> buffer{};
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), static_cast<DWORD>(buffer.size()), &size)) return {};
    wchar_t* sid{};
    if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid, &sid)) return {};
    const std::unique_ptr<wchar_t, decltype(&LocalFree)> owned_sid(sid, LocalFree);
    if (WTSGetActiveConsoleSessionId() != session) return {};
    return {std::move(token), std::to_string(session) + ":" + winrt::to_string(sid)};
}

struct Impersonation {
    bool active{};
    bool Enter(HANDLE token) { return active = ImpersonateLoggedOnUser(token) != FALSE; }
    void Leave() {
        if (active && !RevertToSelf()) std::terminate();
        active = false;
    }
    ~Impersonation() { Leave(); }
};

using File = winrt::file_handle;

bool PlainHandle(HANDLE handle, bool directory) {
    FILE_ATTRIBUTE_TAG_INFO attrs{};
    return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attrs, sizeof(attrs)) &&
        !(attrs.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        static_cast<bool>(attrs.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory &&
        GetFileType(handle) == FILE_TYPE_DISK;
}

File OpenDirectory(const std::filesystem::path& path) {
    File handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (handle && !PlainHandle(handle.get(), true)) handle.close();
    return handle;
}

std::wstring TempName() {
    std::array<unsigned char, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    std::wstring result(L".p2p-lan-");
    constexpr wchar_t hex[] = L"0123456789abcdef";
    for (auto c : random) {
        result += hex[c >> 4];
        result += hex[c & 15];
    }
    return result;
}

constexpr auto chunks_per_second = 64;
constexpr auto chunk_size = 64 * 1024;

class TransferClock {
public:
    TransferClock(std::stop_token worker, std::stop_token grant) : worker_(worker), grant_(grant) {}
    bool Active() const {
        return !worker_.stop_requested() && !grant_.stop_requested() && GetTickCount64() < started_ + 90'000;
    }
    bool Pace(std::size_t total) const {
        const auto target = started_ + total * 1000ULL / (chunk_size * chunks_per_second);
        while (Active() && GetTickCount64() < target) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return Active();
    }
private:
    std::stop_token worker_, grant_;
    ULONGLONG started_ = GetTickCount64();
};

bool Response(LanTlsSocket& tls, std::string_view status, std::size_t size = 0, std::stop_token stop = {}) {
    const auto head = std::string("HTTP/1.1 ") + std::string(status) +
        "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "Content-Type: application/octet-stream\r\nContent-Disposition: attachment\r\n"
        "Content-Length: " + std::to_string(size) + "\r\n\r\n";
    return tls.Write(head, stop, 1000);
}
} // namespace

std::string LanBrowserFileOwner() { return ConsoleUser().identity; }

void LanBrowserFiles::Serve(SOCKET socket, LanTlsSocket& tls, bool upload, std::string_view token,
    std::string_view name, std::size_t length, std::string_view initial, std::stop_token stop) {
    const auto grant = sessions_.Find(token);
    const auto status = [&](std::string_view value) { Response(tls, value, 0, stop); };
    if (!grant) return status("403 Forbidden");
    const auto file_name = lan_files::Leaf(name);
    if (!file_name) return status("400 Bad Request");
    const auto n = static_cast<int>(file_name->size());
    wchar_t leaf[256];
    const auto wide = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, file_name->data(), n, leaf, 256);
    if (!wide) return status("400 Bad Request");
    if (length > lan_files::max_size) return status("413 Content Too Large");
    if (initial.size() > length) return status("400 Bad Request");
    if (busy_.test_and_set()) return status("409 Conflict");
    const struct Unlock { std::atomic_flag& flag; ~Unlock() { flag.clear(); } } unlock{busy_};
    const auto revoked = grant->stop.get_token();
    TransferClock clock(stop, revoked);
    if (!clock.Active()) return;
    if (upload && grant->uploaded + length > 256ULL * 1024 * 1024) return status("413 Content Too Large");
    const auto user = ConsoleUser();
    if (!user.token || user.identity != grant->owner) return status("403 Forbidden");
    wchar_t* path{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, user.token.get(), &path))) {
        return status("403 Forbidden");
    }
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned_path(path, CoTaskMemFree);
    Impersonation impersonation;
    if (!impersonation.Enter(user.token.get())) return status("403 Forbidden");
    const auto profile = std::filesystem::path(path);
    if (!profile.is_absolute() || GetDriveTypeW(profile.root_path().c_str()) != DRIVE_FIXED) return status("403 Forbidden");
    const auto app_data = OpenDirectory(profile);
    const auto app_path = profile / L"P2P Remote";
    const auto app = app_data ? OpenDirectory(app_path) : File{};
    const auto folder = app_path / L"LAN Share";
    // Directory creation is deliberate local opt-in; this service does not create it.
    const auto share = app ? OpenDirectory(folder) : File{};
    if (!share) return status("412 Precondition Failed");
    const auto wide_leaf = std::wstring_view(leaf, static_cast<std::size_t>(wide));
    const auto target = folder / std::wstring(wide_leaf);
    std::array<char, chunk_size> buffer{};
    if (!upload) {
        File file(CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file || !PlainHandle(file.get(), false)) return status("404 Not Found");
        // Reject short-name aliases as well as direct references to transfer scratch files.
        wchar_t final_path[32768];
        const auto final_size = GetFinalPathNameByHandleW(file.get(), final_path, static_cast<DWORD>(std::size(final_path)),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!final_size || final_size >= std::size(final_path)) return status("404 Not Found");
        const auto absolute = std::wstring_view(final_path, final_size);
        const auto actual_leaf = absolute.substr(absolute.find_last_of(L'\\') + 1);
        if (CompareStringOrdinal(actual_leaf.data(), static_cast<int>(actual_leaf.size()), wide_leaf.data(),
            static_cast<int>(wide_leaf.size()), TRUE) != CSTR_EQUAL) return status("404 Not Found");
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file.get(), &info) || info.nNumberOfLinks != 1) return status("404 Not Found");
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.get(), &size) || size.QuadPart < 0 ||
            static_cast<unsigned long long>(size.QuadPart) > lan_files::max_size) return status("413 Content Too Large");
        const auto bytes = static_cast<std::size_t>(size.QuadPart);
        if (!clock.Active() || !Response(tls, "200 OK", bytes, revoked)) return;
        for (std::size_t sent = 0; sent < bytes;) {
            const auto wanted = static_cast<DWORD>(std::min(buffer.size(), bytes - sent));
            DWORD count{};
            if (!clock.Pace(sent + wanted) || !ReadFile(file.get(), buffer.data(), wanted, &count, nullptr) ||
                count != wanted || !tls.Write({buffer.data(), count}, revoked, 500)) return;
            sent += count;
        }
        return;
    }

    const auto temp_name = TempName();
    if (temp_name.empty()) return status("500 Internal Server Error");
    const auto temp = folder / temp_name;
    File file(CreateFileW(temp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file) return status("500 Internal Server Error");
    FILE_DISPOSITION_INFO discard{TRUE};
    if (!SetFileInformationByHandle(file.get(), FileDispositionInfo, &discard, sizeof(discard))) {
        file.close();
        DeleteFileW(temp.c_str());
        return status("500 Internal Server Error");
    }
    const auto write = [&](std::string_view bytes) {
        if (bytes.empty()) return true;
        const auto size = static_cast<DWORD>(bytes.size());
        DWORD written{};
        return WriteFile(file.get(), bytes.data(), size, &written, nullptr) && written == size;
    };
    if (!clock.Active() || !write(initial)) return;
    auto received = initial.size();
    auto last_data = GetTickCount64();
    while (received < length) {
        if (!clock.Pace(received) || GetTickCount64() >= last_data + 8000) return;
        const auto count = tls.Read(buffer.data(), static_cast<int>(std::min(buffer.size(), length - received)));
        if (count == -1) {
            WSAPOLLFD fd{socket, POLLIN, 0};
            if (WSAPoll(&fd, 1, 25) < 0) return;
            continue;
        }
        if (count <= 0) return;
        if (!write({buffer.data(), static_cast<std::size_t>(count)})) return status("500 Internal Server Error");
        received += static_cast<std::size_t>(count);
        last_data = GetTickCount64();
    }
    if (!clock.Pace(received) || !FlushFileBuffers(file.get())) return;
    // Recheck the live desktop before the last step. WTSQueryUserToken requires the
    // service identity; all filesystem operations still use the desktop identity.
    impersonation.Leave();
    if (LanBrowserFileOwner() != grant->owner || !impersonation.Enter(user.token.get())) return;
    // Revocation and final publication are serialized; the file is never partially published.
    std::string_view response;
    if (!sessions_.Commit(grant, [&] {
        if (!clock.Active()) return;
        discard.DeleteFile = FALSE;
        if (!SetFileInformationByHandle(file.get(), FileDispositionInfo, &discard, sizeof(discard))) {
            response = "500 Internal Server Error";
            return;
        }
        file.close();
        if (!MoveFileExW(temp.c_str(), target.c_str(), 0)) {
            const auto error = GetLastError();
            DeleteFileW(temp.c_str());
            response = error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS
                ? "409 Conflict" : "500 Internal Server Error";
            return;
        }
        grant->uploaded += length;
        response = "201 Created";
    }) || response.empty()) return;
    Response(tls, response, 0, revoked);
}

} // namespace p2premote
