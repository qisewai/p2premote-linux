#include "core_api_internal.h"

#include <p2premote/service_identity.h>
#include <p2premote/core_api.h>

#include <algorithm>
#include <array>
#include <optional>
#include <thread>

using namespace p2premote;
using namespace p2premote::abi;

namespace {
thread_local wchar_t error_text[1024]{};

struct AccountResult {
    int32_t status{P2P_OK};
    std::array<wchar_t, std::size(error_text)> error{};
    std::optional<AccountLogin> login;
    std::optional<AccountDeviceList> devices;
    std::optional<AccountDevice> added_device;
    std::optional<std::wstring> removed_device;
    std::optional<std::string> address_book;
};
}

struct p2p_account {
    p2p_account() { winrt::check_pointer(ready.get()); }

    template<class Job>
    void Run(Job job) {
        if (worker.joinable()) throw std::logic_error("已有账号请求正在处理");
        result = {};
        worker = std::jthread([this, job = std::move(job)](std::stop_token stop) mutable {
            {
                std::optional<WinrtApartment> apartment;
                try {
                    apartment.emplace(winrt::apartment_type::multi_threaded);
                    job(stop, result);
                } catch (...) {
                    result.status = ReportException();
                    wcsncpy_s(result.error.data(), result.error.size(), error_text, _TRUNCATE);
                }
            }
            SetEvent(ready.get());
        });
    }

    void Cancel() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
        ResetEvent(ready.get());
        result = {};
    }

    winrt::handle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::optional<AccountLogin> login;
    std::vector<AccountDevice> devices;
    mutable std::string device_id_utf8, installation_id_utf8;
    mutable std::array<std::string, 4> device_utf8;
    std::string address_book_json;
    AccountResult result;
    std::jthread worker;
};

void p2premote::abi::SetError(const wchar_t* message) noexcept {
    wcsncpy_s(error_text, message, _TRUNCATE);
}

std::wstring p2premote::abi::FromUtf8(const char* text) {
    if (!text) return {};
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (!length) throw std::invalid_argument("输入必须使用有效的 UTF-8");
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result.data(), length)) {
        throw std::invalid_argument("输入必须使用有效的 UTF-8");
    }
    result.pop_back();
    return result;
}

const char* p2p_last_error_utf8() {
    thread_local std::string result;
    try {
        result = winrt::to_string(std::wstring_view(error_text));
        return result.c_str();
    } catch (...) {
        return "Core error";
    }
}

const char* p2p_default_server_utf8() {
    try {
        static const auto result = winrt::to_string(std::wstring_view(wuhan_service_address));
        return result.c_str();
    } catch (...) {
        return "";
    }
}


int32_t p2premote::abi::ReportException() noexcept {
    try {
        try {
            throw;
        } catch (const LoginExpired& error) {
            SetError(winrt::to_hstring(error.what()).c_str());
            return P2P_LOGIN_EXPIRED;
        } catch (const AccountUnavailable& error) {
            SetError(winrt::to_hstring(error.what()).c_str());
            return P2P_ACCOUNT_UNAVAILABLE;
        } catch (const winrt::hresult_error& error) {
            SetError(error.message().c_str());
        } catch (const std::exception& error) {
            SetError(winrt::to_hstring(error.what()).c_str());
        }
    } catch (...) {
        SetError(L"核心操作失败");
    }
    return P2P_ERROR;
}

ConnectionOptions p2premote::abi::GetConnection(const p2p_account* account) {
    const auto& login = Required(account).login;
    if (!login) throw std::logic_error("请先登录");
    if (login->address_book) throw std::logic_error("请使用机器号连接公网设备");
    return login->connection;
}

std::wstring p2premote::abi::GetMachineAccessToken(const p2p_account* account, std::wstring_view machine_signal_url) {
    if (!account) throw std::logic_error("请先登录账号");
    const auto& login = Required(account).login;
    if (!login || MachineSignalUrl(login->server) != machine_signal_url) {
        throw std::logic_error("请先登录该公网服务的账号");
    }
    return login->connection.access_token;
}

uint32_t p2p_core_abi_version() { return P2P_CORE_ABI_VERSION; }
p2p_account* p2p_account_create() {
    p2p_account* account{};
    Guard([&] { account = new p2p_account; });
    return account;
}

void p2p_account_destroy(p2p_account* account) { delete account; }
void* p2p_account_event(const p2p_account* account) { return account ? account->ready.get() : nullptr; }

namespace {
int32_t StartLogin(p2p_account* account, const wchar_t* server, const wchar_t* user,
    const wchar_t* password, int32_t create, int32_t relay_only,
    std::wstring_view installation = {}, std::wstring_view service_device = {}) {
    return Guard([&] {
        auto& state = Required(account);
        if (state.login) throw std::logic_error("请先退出当前账号");
        if (!server || !*server || !user || !*user || !password || !*password) {
            throw std::invalid_argument("请输入服务地址、账号和密码");
        }
        state.Run([server = std::wstring(server), user = std::wstring(user), password = std::wstring(password),
                      create, relay_only, installation = std::wstring(installation),
                      service_device = std::wstring(service_device)](std::stop_token stop, AccountResult& result) mutable {
            struct ErasePassword {
                std::wstring& password;
                ~ErasePassword() { SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t)); }
            } erase{password};
            result.login = SignIn(stop, server, user, password, create != 0, relay_only != 0,
                installation, service_device);
        });
    });
}
} // namespace

int32_t p2p_account_login_utf8(p2p_account* account, const char* server, const char* user, const char* password,
    int32_t create, int32_t relay_only) {
    try {
        const auto url = FromUtf8(server), username = FromUtf8(user);
        auto secret = FromUtf8(password);
        const auto result = StartLogin(account, server ? url.c_str() : nullptr, user ? username.c_str() : nullptr,
            password ? secret.c_str() : nullptr, create, relay_only);
        SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
        return result;
    } catch (...) {
        return ReportException();
    }
}

int32_t p2p_account_service_login_v2(p2p_account* account, const wchar_t* server, const wchar_t* user,
    const wchar_t* password, const wchar_t* installation_id, const wchar_t* device_id,
    int32_t relay_only) {
    if (!installation_id || !*installation_id || !device_id || !*device_id) {
        SetError(L"系统服务需要绑定已添加的本机设备");
        return P2P_ERROR;
    }
    return StartLogin(account, server, user, password, 0, relay_only, installation_id, device_id);
}

int32_t p2p_account_refresh(p2p_account* account) {
    return Guard([&] {
        auto& state = Required(account);
        if (!state.login) throw std::logic_error("请先登录");
        state.Run([login = *state.login](std::stop_token stop, AccountResult& result) {
            result.devices = AccountDevices(stop, login);
        });
    });
}

int32_t p2p_account_add_local_device(p2p_account* account) {
    return Guard([&] {
        auto& state = Required(account);
        if (!state.login) throw std::logic_error("请先登录");
        state.Run([login = *state.login](std::stop_token stop, AccountResult& result) {
            result.added_device = AddCurrentDevice(stop, login);
        });
    });
}

int32_t p2p_account_remove_device_v2(p2p_account* account, const char* device_id) {
    return Guard([&] {
        auto& state = Required(account);
        if (!state.login) throw std::logic_error("请先登录");
        if (!device_id || !*device_id) throw std::invalid_argument("请选择要移除的设备");
        state.Run([login = *state.login, id = FromUtf8(device_id)](std::stop_token stop, AccountResult& result) mutable {
            RemoveAccountDevice(stop, login, id);
            result.removed_device = std::move(id);
        });
    });
}

int32_t p2p_account_logout(p2p_account* account) {
    return Guard([&] {
        auto& state = Required(account);
        if (!state.login) throw std::logic_error("请先登录");
        state.Run([login = *state.login](std::stop_token stop, AccountResult&) { SignOut(stop, login); });
        state.login.reset();
        state.devices.clear();
        state.address_book_json.clear();
    });
}

int32_t p2p_account_address_book_enabled(const p2p_account* account) {
    return account && account->login && account->login->address_book;
}

int32_t p2p_account_address_book_request(p2p_account* account, uint32_t operation, const char* json) {
    return Guard([&] {
        if (!p2p_account_address_book_enabled(account) || operation > P2P_BOOK_LOAD_LEGACY ||
            ((operation == P2P_BOOK_SAVE || operation == P2P_BOOK_STATUS) && !json)) throw std::invalid_argument("地址簿请求无效");
        account->address_book_json.clear();
        account->Run([login = *account->login, operation, body = std::string(json ? json : "")](
            std::stop_token stop, AccountResult& result) {
            result.address_book = AccountAddressBook(stop, login, operation, body);
        });
    });
}

const char* p2p_account_address_book_result(const p2p_account* account) {
    return account ? account->address_book_json.c_str() : nullptr;
}

void p2p_account_cancel(p2p_account* account) {
    if (account) Guard([&] { account->Cancel(); });
}

int32_t p2p_account_poll_events(p2p_account* account) {
    if (!account || !account->worker.joinable() || WaitForSingleObject(account->ready.get(), 0) != WAIT_OBJECT_0) {
        return P2P_PENDING;
    }
    auto status = P2P_OK;
    const auto guarded = Guard([&] {
        account->worker.join();
        ResetEvent(account->ready.get());
        auto result = std::exchange(account->result, {});
        if (result.status == P2P_LOGIN_EXPIRED) {
            account->login.reset();
            account->devices.clear();
            account->address_book_json.clear();
        }
        status = static_cast<p2p_result>(result.status);
        if (status != P2P_OK) SetError(result.error.data());
        if (result.login) account->login = std::move(result.login);
        if (result.address_book) account->address_book_json = std::move(*result.address_book);
        if (result.devices && account->login) {
            account->login->device_id = std::move(result.devices->current_device_id);
            account->devices = std::move(result.devices->devices);
        }
        if (result.added_device && account->login) {
            auto& device = *result.added_device;
            account->login->device_id = device.id;
            if (std::ranges::find(account->devices, device.id, &AccountDevice::id) == account->devices.end()) {
                account->devices.insert(account->devices.begin(), std::move(device));
            }
        }
        if (result.removed_device && account->login) {
            const auto& id = *result.removed_device;
            if (account->login->device_id == id) account->login->device_id.clear();
            std::erase_if(account->devices, [&id](const auto& device) { return device.id == id; });
        }
    });
    return guarded == P2P_OK ? status : guarded;
}

int32_t p2p_account_signed_in(const p2p_account* account) { return account && account->login; }

size_t p2p_account_device_count(const p2p_account* account) { return account ? account->devices.size() : 0; }

const char* p2p_account_device_id_v2(const p2p_account* account) {
    if (!account || !account->login || account->login->device_id.empty()) return nullptr;
    if (Guard([&] { account->device_id_utf8 = winrt::to_string(account->login->device_id); }) != P2P_OK) return nullptr;
    return account->device_id_utf8.c_str();
}

const char* p2p_account_installation_id_v2(const p2p_account* account) {
    if (!account || !account->login || account->login->installation_id.empty()) return nullptr;
    if (Guard([&] { account->installation_id_utf8 = winrt::to_string(account->login->installation_id); }) != P2P_OK) return nullptr;
    return account->installation_id_utf8.c_str();
}

int32_t p2p_account_device_v2(const p2p_account* account, size_t index, p2p_device_v2* device) {
    return Guard([&] {
        const auto& item = Required(account).devices.at(index);
        auto& fields = account->device_utf8;
        fields = {winrt::to_string(item.id), winrt::to_string(item.name),
            winrt::to_string(item.platform), winrt::to_string(item.state)};
        Required(device) = {fields[0].c_str(), fields[1].c_str(), fields[2].c_str(), fields[3].c_str()};
    });
}
