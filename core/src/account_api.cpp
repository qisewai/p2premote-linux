#include "account_api.h"

#include <p2premote/service_identity.h>
#include <p2premote/core_api.h>

#include <windows.h>
#include <wininet.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>

namespace p2premote {
namespace {

using namespace winrt::Windows::Data::Json;
using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Foundation::Uri;
using winrt::Windows::Security::Cryptography::CryptographicBuffer;
using namespace winrt::Windows::Web::Http;

std::wstring AccountOrigin(std::wstring_view server) {
    const Uri uri{winrt::hstring(server)};
    const bool local = uri.SchemeName() == L"http" && uri.Host() == L"127.0.0.1";
    if ((!local && uri.SchemeName() != L"https") || uri.Host().empty() || uri.Path() != L"/"
        || !uri.UserName().empty() || !uri.Password().empty() || !uri.Query().empty() || !uri.Fragment().empty()) {
        throw std::invalid_argument("请填写 HTTPS 服务根地址。本机测试可使用 http://127.0.0.1:8788");
    }
    std::wstring origin(uri.AbsoluteUri());
    origin.pop_back();
    return origin;
}

std::wstring InstallationId() {
    constexpr wchar_t key[] = L"Software\\P2PRemote\\Account";
    constexpr wchar_t value[] = L"InstallationId";
    const winrt::handle lock{CreateMutexW(nullptr, FALSE, L"Local\\P2PRemote.Account.InstallationId")};
    winrt::check_pointer(lock.get());
    const auto waited = WaitForSingleObject(lock.get(), 3'000);
    if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) {
        throw std::runtime_error("无法读取本机设备标识");
    }
    struct Unlock {
        HANDLE handle;
        ~Unlock() { ReleaseMutex(handle); }
    } unlock{lock.get()};
    std::array<wchar_t, 44> saved{};
    DWORD size = sizeof(saved);
    if (RegGetValueW(HKEY_CURRENT_USER, key, value, RRF_RT_REG_SZ, nullptr, saved.data(), &size) == ERROR_SUCCESS
        && size == sizeof(saved)) {
        return std::wstring(saved.data(), 43);
    }
    std::wstring id(CryptographicBuffer::EncodeToBase64String(CryptographicBuffer::GenerateRandom(32)));
    std::replace(id.begin(), id.end(), L'+', L'-');
    std::replace(id.begin(), id.end(), L'/', L'_');
    id.resize(43);
    const auto result = RegSetKeyValueW(HKEY_CURRENT_USER, key, value, REG_SZ, id.c_str(),
        static_cast<DWORD>((id.size() + 1) * sizeof(wchar_t)));
    winrt::check_hresult(HRESULT_FROM_WIN32(result));
    return id;
}

winrt::hstring ComputerName() {
    std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> name{};
    DWORD length = static_cast<DWORD>(name.size());
    winrt::check_bool(GetComputerNameW(name.data(), &length));
    return winrt::hstring(name.data(), length);
}

template <typename Operation>
auto AwaitAccount(const Operation& operation, std::stop_token stop) {
    const std::stop_callback cancel(stop, [&] {
        try { operation.Cancel(); } catch (...) {}
    });
    if (operation.wait_for(std::chrono::seconds(8)) == AsyncStatus::Started) {
        operation.Cancel();
        throw AccountUnavailable("账号服务请求超时");
    }
    try {
        return operation.GetResults();
    } catch (const winrt::hresult_error& e) {
        const auto code = e.code().value;
        if (code == HRESULT_FROM_WIN32(ERROR_INTERNET_TIMEOUT) || code == HRESULT_FROM_WIN32(ERROR_INTERNET_NAME_NOT_RESOLVED) ||
            code == HRESULT_FROM_WIN32(ERROR_INTERNET_CANNOT_CONNECT) || code == HRESULT_FROM_WIN32(ERROR_INTERNET_CONNECTION_ABORTED) ||
            code == HRESULT_FROM_WIN32(ERROR_INTERNET_CONNECTION_RESET) || code == HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE) ||
            code == HRESULT_FROM_WIN32(ERROR_INTERNET_DISCONNECTED)) {
            throw AccountUnavailable("无法连接账号服务");
        }
        throw;
    }
}

winrt::hstring AccountRequest(std::stop_token stop, const std::wstring& endpoint, const HttpMethod& method,
    const std::wstring& token = {}, const JsonObject& body = nullptr) {
    const Filters::HttpBaseProtocolFilter filter;
    filter.AllowAutoRedirect(false);
    const Uri address(endpoint);
    if (const auto* identity = FindBundledServiceIdentity(address)) {
        filter.UseProxy(false);
        filter.ServerCustomValidationRequested([identity](const Filters::HttpBaseProtocolFilter&,
            const Filters::HttpServerCustomValidationRequestedEventArgs& args) {
            if (!MatchesBundledServiceKey(args.ServerCertificate(), *identity)) args.Reject();
        });
        filter.IgnorableServerCertificateErrors().Append(
            winrt::Windows::Security::Cryptography::Certificates::ChainValidationResult::Untrusted);
    }
    const HttpClient client(filter);
    const HttpRequestMessage request(method, address);
    if (!token.empty()) request.Headers().Append(L"Authorization", L"Bearer " + token);
    if (body) {
        request.Content(HttpStringContent(body.Stringify(),
            winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8, L"application/json"));
    }
    const auto response = AwaitAccount(client.SendRequestAsync(request, HttpCompletionOption::ResponseContentRead), stop);
    const long status = static_cast<long>(response.StatusCode());
    const auto text = response.StatusCode() == HttpStatusCode::NoContent
        ? winrt::hstring{} : AwaitAccount(response.Content().ReadAsStringAsync(), stop);
    if (!token.empty() && status == static_cast<long>(HttpStatusCode::Unauthorized)) {
        throw LoginExpired("登录已失效，请重新登录");
    }
    if (status == 408 || status == 429 || status >= 500) {
        throw AccountUnavailable("账号服务暂不可用");
    }
    if (status < 200 || status >= 300) {
        JsonObject error{nullptr};
        if (JsonObject::TryParse(text, error)) {
            throw std::runtime_error(winrt::to_string(error.GetNamedString(L"error", L"账号服务请求失败")));
        }
        throw std::runtime_error("账号服务请求失败，HTTP " + std::to_string(status));
    }
    return text;
}

AccountDevice ReadDevice(const JsonObject& item) {
    return {std::wstring(item.GetNamedString(L"id")), std::wstring(item.GetNamedString(L"name")),
        std::wstring(item.GetNamedString(L"platform")), std::wstring(item.GetNamedString(L"state", L"offline"))};
}

} // namespace

AccountLogin SignIn(std::stop_token stop, const std::wstring& server, const std::wstring& user,
    const std::wstring& password, bool create_account, bool relay_only,
    std::wstring_view installation_id, std::wstring_view service_device_id) {
    const auto origin = AccountOrigin(server);
    auto installation = installation_id.empty() ? InstallationId() : std::wstring(installation_id);
    const JsonObject body;
    body.SetNamedValue(L"username", JsonValue::CreateStringValue(user));
    body.SetNamedValue(L"password", JsonValue::CreateStringValue(password));
    body.SetNamedValue(L"installationId", JsonValue::CreateStringValue(installation));
    body.SetNamedValue(L"deviceName", JsonValue::CreateStringValue(ComputerName()));
    body.SetNamedValue(L"platform", JsonValue::CreateStringValue(L"Windows x64"));
    if (!service_device_id.empty()) {
        body.SetNamedValue(L"serviceDeviceId", JsonValue::CreateStringValue(service_device_id));
    }
    auto auth = JsonObject::Parse(AccountRequest(stop,
        origin + (create_account ? L"/api/v2/register" : L"/api/v2/login"), HttpMethod::Post(), {}, body));
    auto signal = origin;
    const bool secure = signal.starts_with(L"https:");
    signal.replace(0, secure ? 5 : 4, secure ? L"wss" : L"ws");
    auth.SetNamedValue(L"signalUrl", JsonValue::CreateStringValue(signal + L"/signal"));
    if (relay_only) auth.SetNamedValue(L"iceTransportPolicy", JsonValue::CreateStringValue(L"relay"));
    const bool address_book = auth.GetNamedBoolean(L"addressBook", false);
    auto connection = ParseInternetConfig(auth.Stringify(), address_book);
    return {origin, std::wstring(auth.GetNamedString(L"currentDeviceId")), std::move(installation),
        std::move(connection), address_book};
}

AccountDeviceList AccountDevices(std::stop_token stop, const AccountLogin& login) {
    const auto data = JsonObject::Parse(AccountRequest(stop, login.server + L"/api/v2/devices",
        HttpMethod::Get(), login.connection.access_token));
    AccountDeviceList snapshot{std::wstring(data.GetNamedString(L"currentDeviceId")), {}};
    for (const auto& entry : data.GetNamedArray(L"devices")) {
        snapshot.devices.push_back(ReadDevice(entry.GetObject()));
    }
    std::sort(snapshot.devices.begin(), snapshot.devices.end(), [&snapshot](const AccountDevice& a, const AccountDevice& b) {
        if ((a.id == snapshot.current_device_id) != (b.id == snapshot.current_device_id)) return a.id == snapshot.current_device_id;
        if (a.name == b.name) return a.id < b.id;
        return a.name < b.name;
    });
    return snapshot;
}

AccountDevice AddCurrentDevice(std::stop_token stop, const AccountLogin& login) {
    return ReadDevice(JsonObject::Parse(AccountRequest(stop, login.server + L"/api/v2/devices/current",
        HttpMethod::Post(), login.connection.access_token)));
}

void RemoveAccountDevice(std::stop_token stop, const AccountLogin& login, const std::wstring& device_id) {
    if (device_id.size() != 24 || device_id.find_first_not_of(
            L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != std::wstring::npos) {
        throw std::invalid_argument("设备编号无效");
    }
    AccountRequest(stop, login.server + L"/api/v2/devices/" + device_id,
        HttpMethod::Delete(), login.connection.access_token);
}

void SignOut(std::stop_token stop, const AccountLogin& login) {
    AccountRequest(stop, login.server + L"/api/v2/logout", HttpMethod::Post(), login.connection.access_token);
}

std::string AccountAddressBook(std::stop_token stop, const AccountLogin& login, unsigned operation, std::string_view json) {
    const auto target = login.server + (operation == P2P_BOOK_STATUS ? L"/api/v2/address-book/status" :
        operation == P2P_BOOK_LOAD_LEGACY ? L"/api/v2/address-book" : L"/api/v2/saved-devices");
    const bool loading = operation == P2P_BOOK_LOAD || operation == P2P_BOOK_LOAD_LEGACY;
    return winrt::to_string(AccountRequest(stop, target, loading ? HttpMethod::Get() : HttpMethod::Post(),
        login.connection.access_token, loading ? JsonObject{nullptr} : JsonObject::Parse(winrt::to_hstring(json))));
}

} // namespace p2premote
