#include "win_lan_trust.h"

#include "../../host/service_storage.h"

#include <windows.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <winrt/base.h>

#include <stdexcept>
#include <vector>

namespace p2premote {
namespace {

LanDesktopOwner ConsoleOwner() {
    const auto session = WTSGetActiveConsoleSessionId();
    if (session == 0xffffffff) return {};
    HANDLE raw{};
    if (!WTSQueryUserToken(session, &raw)) return {};
    const winrt::handle token(raw);
    DWORD size{};
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (!size || size > 4096) return {};
    std::vector<char> attributes(size);
    if (!GetTokenInformation(token.get(), TokenUser, attributes.data(), size, &size)) return {};
    wchar_t* sid{};
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(attributes.data())->User.Sid, &sid)) return {};
    const std::unique_ptr<wchar_t, decltype(&LocalFree)> owned(sid, LocalFree);
    LanDesktopOwner user{winrt::to_string(sid), false};
    wchar_t* data{};
    DWORD bytes{};
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &data, &bytes)) {
        const std::unique_ptr<wchar_t, decltype(&WTSFreeMemory)> info(data, WTSFreeMemory);
        if (bytes >= sizeof(WTSINFOEXW)) {
            const auto& flags = *reinterpret_cast<WTSINFOEXW*>(data);
            user.unlocked = flags.Level == 1 && flags.Data.WTSInfoExLevel1.SessionState == WTSActive &&
                flags.Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
        }
    }
    if (WTSGetActiveConsoleSessionId() != session) return {};
    return user;
}

} // namespace

std::filesystem::path WinLanViewerIdentityDirectory() {
    wchar_t* path{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &path))) {
        throw std::runtime_error("无法打开本机局域网身份目录");
    }
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(path, CoTaskMemFree);
    return std::filesystem::path(path) / L"P2P Remote" / L"lan-viewer";
}

std::unique_ptr<LanTrustHost> WinLanHostTrust() {
    const auto root = service::ServiceDirectory();
    if (root.empty() || !service::IsProtectedDirectory(root)) throw std::runtime_error("局域网信任需要已安装的 Windows 被控服务");
    const auto directory = root / L"lan-trust";
    if (!service::EnsureProtectedDirectory(directory)) throw std::runtime_error("无法保护局域网信任目录");
    return std::make_unique<LanTrustHost>(directory, lan_control_pipe, ConsoleOwner);
}

} // namespace p2premote
