#include <p2premote/connection_options.h>

#include <algorithm>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <stdexcept>
#include <string_view>
#include <utility>

namespace p2premote {
namespace {

using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Foundation::Uri;

bool ValidToken(std::wstring_view token) {
    constexpr std::wstring_view alphabet = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    return token.size() == 43 && token.find_first_not_of(alphabet) == std::wstring_view::npos;
}

std::vector<IceServerOptions> ParseIceServers(const JsonArray& entries, bool relay_only) {
    std::vector<IceServerOptions> servers;
    bool has_turn{};
    if (entries.Size() > 32) throw std::invalid_argument("ICE 服务数量无效");
    for (const auto& value : entries) {
        const auto server = value.GetObject();
        IceServerOptions ice;
        ice.username = winrt::to_string(server.GetNamedString(L"username", L""));
        ice.credential = winrt::to_string(server.GetNamedString(L"credential", L""));
        const auto add_url = [&](const auto& address) {
            auto url = winrt::to_string(address);
            const auto scheme_end = url.find(':');
            if (scheme_end == std::string::npos || scheme_end + 1 == url.size() ||
                url.find_first_of(" \r\n\t") != std::string::npos) {
                throw std::invalid_argument("ICE 服务地址格式无效");
            }
            const auto scheme = std::string_view(url).substr(0, scheme_end);
            if (scheme == "turn" || scheme == "turns") {
                if (ice.username.empty() || ice.credential.empty()) throw std::invalid_argument("TURN 需要用户名与凭据");
                has_turn = true;
            } else if (scheme != "stun") {
                throw std::invalid_argument("ICE 服务地址需要使用 stun:、turn: 或 turns:");
            }
            ice.urls.push_back(std::move(url));
        };
        const auto urls = server.GetNamedValue(L"urls");
        if (urls.ValueType() == winrt::Windows::Data::Json::JsonValueType::String) add_url(urls.GetString());
        else {
            const auto addresses = urls.GetArray();
            if (addresses.Size() > 32) throw std::invalid_argument("ICE 地址数量无效");
            for (const auto& url : addresses) add_url(url.GetString());
        }
        if (ice.urls.empty()) throw std::invalid_argument("ICE 服务地址为空");
        servers.push_back(std::move(ice));
    }
    if (servers.empty()) throw std::invalid_argument("请配置 STUN 或 TURN");
    if (relay_only && !has_turn) throw std::invalid_argument("relay 策略需要 TURN 服务");
    return servers;
}

} // namespace

std::wstring MachineSignalUrl(std::wstring_view server) {
    try {
        const Uri origin{winrt::hstring(server)};
        const bool local = origin.SchemeName() == L"http" && origin.Host() == L"127.0.0.1";
        if ((!local && origin.SchemeName() != L"https") || origin.Host().empty() || origin.Path() != L"/" ||
            !origin.UserName().empty() || !origin.Password().empty() || !origin.Query().empty() || !origin.Fragment().empty()) {
            throw std::invalid_argument("请输入 HTTPS 公网服务地址");
        }
        const std::wstring url(origin.AbsoluteUri());
        return (local ? L"ws" : L"wss") + url.substr(url.find(L"://")) + L"signal/machine";
    } catch (const winrt::hresult_error&) {
        throw std::invalid_argument("公网服务地址格式无效");
    }
}

std::vector<IceServerOptions> ParseMachineIce(std::string_view text, bool relay_only) {
    return ParseIceServers(JsonArray::Parse(winrt::to_hstring(text)), relay_only);
}

ConnectionOptions ParseInternetConfig(std::wstring_view text, bool address_book) {
    try {
        const auto json = JsonObject::Parse(winrt::hstring(text));
        ConnectionOptions result;
        const Uri endpoint(json.GetNamedString(L"signalUrl"));
        const bool local = endpoint.SchemeName() == L"ws" && endpoint.Host() == L"127.0.0.1";
        if ((!local && endpoint.SchemeName() != L"wss") || endpoint.Host().empty() || endpoint.Path() != L"/signal"
            || !endpoint.UserName().empty() || !endpoint.Password().empty() || !endpoint.Query().empty()
            || !endpoint.Fragment().empty()) {
            throw std::invalid_argument("公网信令需要 wss://主机/signal 地址");
        }
        result.signal_url = endpoint.AbsoluteUri().c_str();
        result.access_token = json.GetNamedString(L"accessToken").c_str();
        if (!ValidToken(result.access_token)) throw std::invalid_argument("公网访问密钥格式无效");
        const auto policy = json.GetNamedString(L"iceTransportPolicy", L"all");
        if (policy != L"all" && policy != L"relay") throw std::invalid_argument("ICE 策略只能是 all 或 relay");
        result.relay_only = policy == L"relay";
        if (!address_book) result.ice_servers = ParseIceServers(json.GetNamedArray(L"iceServers"), result.relay_only);
        return result;
    } catch (const winrt::hresult_error&) {
        throw std::invalid_argument("公网连接配置格式无效，请检查 signalUrl、accessToken 和 iceServers");
    }
}

void ApplyIceOverrides(ConnectionOptions& connection, const std::string& stun_url, bool stun_only) {
    if (stun_only && connection.relay_only) {
        throw std::invalid_argument("服务要求通过 TURN 中继，此会话无法使用 --stun-only");
    }
    if (!stun_url.empty()) {
        if (!stun_url.starts_with("stun:")) throw std::invalid_argument("--stun 需要以 stun: 开头");
        bool replaced{};
        for (auto& server : connection.ice_servers) {
            for (auto& url : server.urls) {
                if (url.starts_with("stun:")) {
                    url = stun_url;
                    replaced = true;
                }
            }
        }
        if (!replaced) connection.ice_servers.insert(connection.ice_servers.begin(), {{stun_url}, {}, {}});
    }
    if (stun_only) {
        for (auto& server : connection.ice_servers) {
            std::erase_if(server.urls, [](const std::string& url) {
                return url.starts_with("turn:") || url.starts_with("turns:");
            });
        }
        std::erase_if(connection.ice_servers, [](const auto& server) { return server.urls.empty(); });
    }
}

} // namespace p2premote
