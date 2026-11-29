#include "win_user_plugin_pipe.h"

#include <sddl.h>
#include <iostream>
#include <memory>

using namespace p2premote;

namespace {

bool CheckPipeAcl() {
    const auto sddl = WinBridgePipeSddl(L"S-1-5-21-1-2-3-1001");
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return false;
    const std::unique_ptr<void, decltype(&LocalFree)> free_descriptor(descriptor, LocalFree);
    PSID owner{};
    BOOL defaulted{}, present{};
    PACL acl{};
    if (!GetSecurityDescriptorOwner(descriptor, &owner, &defaulted) || !IsWellKnownSid(owner, WinLocalSystemSid) ||
        !GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) || !present || !acl || acl->AceCount != 2) return false;
    PSID user{};
    if (!ConvertStringSidToSidW(L"S-1-5-21-1-2-3-1001", &user)) return false;
    const std::unique_ptr<void, decltype(&LocalFree)> free_user(user, LocalFree);
    LPVOID system_entry{}, user_entry{};
    if (!GetAce(acl, 0, &system_entry) || !GetAce(acl, 1, &user_entry)) return false;
    const auto system = static_cast<ACCESS_ALLOWED_ACE*>(system_entry);
    const auto client = static_cast<ACCESS_ALLOWED_ACE*>(user_entry);
    return system->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && IsWellKnownSid(&system->SidStart, WinLocalSystemSid) &&
        system->Mask == GENERIC_ALL && client->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
        EqualSid(&client->SidStart, user) && client->Mask == win_bridge_client_access &&
        !(client->Mask & FILE_CREATE_PIPE_INSTANCE);
}

bool CheckPipePidAndFraming() {
    winrt::handle token;
    alignas(TOKEN_USER) BYTE storage[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD size{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, token.put()) ||
        !GetTokenInformation(token.get(), TokenUser, storage, sizeof(storage), &size)) return false;
    LPWSTR sid{};
    if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(storage)->User.Sid, &sid)) return false;
    const std::unique_ptr<wchar_t, decltype(&LocalFree)> free_sid(sid, LocalFree);
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(WinBridgePipeSddl(sid).c_str(), SDDL_REVISION_1,
            &descriptor, nullptr)) return false;
    const std::unique_ptr<void, decltype(&LocalFree)> free_descriptor(descriptor, LocalFree);
    BOOL present{}, defaulted{};
    PACL acl{};
    SECURITY_DESCRIPTOR test_descriptor{};
    // Exercise the actual client ACE with the test account owning the pipe.
    if (!GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) || !present || !acl ||
        !InitializeSecurityDescriptor(&test_descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&test_descriptor, TRUE, acl, FALSE)) return false;
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), &test_descriptor, FALSE};
    const std::wstring name = std::wstring(win_bridge_pipe_prefix) + L"test-" + std::to_wstring(GetCurrentProcessId());
    const auto mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
    const auto type = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
    const auto open_server = [&] { return CreateNamedPipeW(name.c_str(), mode, type, 1, 128 * 1024, 128 * 1024, 0, &attributes); };
    const auto opened = open_server();
    if (opened == INVALID_HANDLE_VALUE) return false;
    const winrt::handle server{opened};
    const auto duplicate = open_server();
    if (duplicate != INVALID_HANDLE_VALUE) {
        CloseHandle(duplicate);
        return false;
    }
    const auto pid = GetCurrentProcessId();
    WinBridgeAccept accept(server.get(), pid);
    if (accept.Poll() != WinBridgeAccept::Status::pending) return false;
    const auto raw_client = CreateFileW(name.c_str(), win_bridge_client_access, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED, nullptr);
    if (raw_client == INVALID_HANDLE_VALUE) return false;
    const winrt::handle client{raw_client};
    const auto until = GetTickCount64() + 1500;
    auto status = accept.Poll();
    while (status == WinBridgeAccept::Status::pending && GetTickCount64() < until) {
        Sleep(5);
        status = accept.Poll();
    }
    if (status != WinBridgeAccept::Status::accepted || WinBridgeClientMatches(server.get(), pid + 1)) return false;

    WinUserPluginPipe input(server.get()), output(client.get());
    const auto data = EncodeUserBridgeLock(true);
    if (input.Read() || !output.Write(data)) return false;
    while (input.Good() && GetTickCount64() < until) {
        if (const auto read = input.Read()) return *read == data;
        Sleep(5);
    }
    return false;
}

bool CheckPendingLogoffAndWrongPid() {
    auto name = std::wstring(win_bridge_pipe_prefix) + L"revoke-" + std::to_wstring(GetCurrentProcessId());
    const auto open_server = [&] {
        const auto opened = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
        return winrt::handle{opened == INVALID_HANDLE_VALUE ? nullptr : opened};
    };
    const auto open_client = [&] {
        const auto opened = CreateFileW(name.c_str(), win_bridge_client_access, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED, nullptr);
        return winrt::handle{opened == INVALID_HANDLE_VALUE ? nullptr : opened};
    };

    auto server = open_server();
    if (!server) return false;
    const auto pid = GetCurrentProcessId();
    {
        WinBridgeAccept pending(server.get(), pid);
        if (pending.Poll() != WinBridgeAccept::Status::pending) return false;
    }
    server.close();
    if (open_client()) return false;

    name += L"-new";
    server = open_server();
    if (!server) return false;
    const auto client = open_client();
    if (!client) return false;
    WinBridgeAccept wrong_peer(server.get(), pid + 1);
    return wrong_peer.Poll() == WinBridgeAccept::Status::rejected;
}

bool CheckJob(const wchar_t* image) {
    auto job = CreateUserBridgeJob();
    if (!job) return false;
    std::wstring command = L"\"" + std::wstring(image) + L"\" --job-child";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(image, command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &child)) return false;
    const winrt::handle process{child.hProcess}, thread{child.hThread};
    if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        TerminateProcess(process.get(), 1);
        return false;
    }
    job.close();
    return WaitForSingleObject(process.get(), 3000) == WAIT_OBJECT_0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--job-child") {
        Sleep(10000);
        return 1;
    }
    const auto check = [](bool result, const char* message) {
        if (!result) std::cerr << message << '\n';
        return result;
    };
    bool ok = check(CheckPipeAcl(), "Pipe DACL did not restrict access to SYSTEM and the selected user SID");
    ok &= check(CheckPipePidAndFraming(), "Pipe first instance, strict client PID or frame delivery failed");
    ok &= check(CheckPendingLogoffAndWrongPid(), "Pending accept did not revoke, or an unrelated PID was accepted");
    ok &= check(CheckJob(argv[0]), "Closing the job did not terminate the assigned process");
    ok &= check(WinBridgeTokenError(ERROR_NO_TOKEN) == UserBridgeError::no_user_logged_in &&
        WinBridgeTokenError(ERROR_ACCESS_DENIED) == UserBridgeError::agent_offline, "Token failures produced the wrong reason");
    return ok ? 0 : 1;
}
