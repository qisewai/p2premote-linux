#include "direct_signal.h"
#include "machine_observers.h"
#include "stream_events.h"
#include "../../host/service_protocol.h"

#include <p2premote/lan_trust.h>
#include <p2premote/lan_device.h>
#include <p2premote/lan_trust_client.h>

#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <openssl/evp.h>

#include <array>
#include <cstdio>
#include <memory>
#include <span>
#include <string>

using namespace p2premote;

namespace {

using winrt::Windows::Data::Json::JsonObject;

static_assert(service::ValidServeAuthority("desktop.example.ts.net:27890"));
static_assert(!service::ValidServeAuthority("desktop.example.ts.net:7443"));
static_assert(!service::ValidServeAuthority("desktop.example.ts.net.attacker.org:27890"));
static_assert(!service::ValidServeAuthority("desktop.example.ts.net:27890\r\nHost: other.ts.net:27890"));
static_assert(!service::ValidServeAuthority("desktop..ts.net:27890"));

bool Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        return false;
    }
    return true;
}

std::optional<StreamEvent> WaitForEvent(StreamEvents& events, std::string_view expected_name,
    StreamEventType expected_type = StreamEventType::signal, DWORD timeout_ms = 5000) {
    const auto deadline = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < deadline) {
        for (auto& ev : events.Drain()) {
            if (ev.type == expected_type && (expected_name.empty() || ev.name == expected_name)) {
                return ev;
            }
        }
        WaitForSingleObject(events.Ready(), 50);
    }
    return std::nullopt;
}

struct HttpHandle {
    HINTERNET value{};
    ~HttpHandle() { if (value) WinHttpCloseHandle(value); }
};

struct BrowserViewer {
    HttpHandle session{WinHttpOpen(L"P2P Remote test", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0)};
    HttpHandle host;
    HttpHandle socket;

    bool Open(std::uint16_t port) {
        if (!session.value || !WinHttpSetTimeouts(session.value, 2000, 2000, 2000, 2000)) return false;
        host.value = WinHttpConnect(session.value, L"127.0.0.1", port, 0);
        if (!host.value) return false;
        HttpHandle request{WinHttpOpenRequest(host.value, L"GET", L"/signal", nullptr, nullptr, nullptr, 0)};
        const auto origin = L"Origin: http://127.0.0.1:" + std::to_wstring(port);
        if (!request.value || !WinHttpSetOption(request.value, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(request.value, origin.c_str(), static_cast<DWORD>(origin.size()), nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(request.value, nullptr)) return false;
        socket.value = WinHttpWebSocketCompleteUpgrade(request.value, 0);
        return socket.value != nullptr;
    }

    bool Send(std::string message) const {
        return WinHttpWebSocketSend(socket.value, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            message.data(), static_cast<DWORD>(message.size())) == NO_ERROR;
    }

    JsonObject Receive() const {
        std::array<char, 4096> buffer{};
        DWORD count{};
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
        JsonObject object;
        const auto result = WinHttpWebSocketReceive(socket.value, buffer.data(), static_cast<DWORD>(buffer.size()), &count, &type);
        if (result == NO_ERROR && type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
            JsonObject::TryParse(winrt::to_hstring(std::string_view(buffer.data(), count)), object);
        } else {
            std::fprintf(stderr, "WebSocket receive failed: result=%lu type=%u bytes=%lu\n",
                result, static_cast<unsigned>(type), count);
        }
        return object ? object : JsonObject{};
    }
};

struct TestDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() / ("p2premote-takeover-" + LanRandomId());
    ~TestDirectory() { std::error_code error; std::filesystem::remove_all(path, error); }
};

std::string Hex(std::span<const unsigned char> bytes) {
    std::string result;
    constexpr char digits[] = "0123456789abcdef";
    for (const auto value : bytes) {
        result += digits[value >> 4];
        result += digits[value & 15];
    }
    return result;
}

std::string Pairing(LanTrustHost& trust, const LanDesktopOwner& owner) {
    const auto deadline = GetTickCount64() + 2000;
    while (GetTickCount64() < deadline) {
        auto rows = trust.Command("list", owner);
        if (rows.starts_with("ok\npair\t")) return rows.substr(8, rows.find('\n', 8) - 8);
        Sleep(10);
    }
    return {};
}

bool TestTakeover() {
    constexpr std::uint16_t port = 39889;
    const LanDesktopOwner owner{"1000", true};
    const TestDirectory directory;
    auto trust = std::make_shared<LanTrustHost>(directory.path / "host", "", [owner] { return owner; });
    auto first_events = std::make_shared<StreamEvents>();
    DirectSignalServer server(first_events, L"127.0.0.1", port, {}, 0, true, trust);
    if (!Check(WaitForEvent(*first_events, "ready").has_value() && server.BrowserPort(), "trusted host ready")) return false;

    auto native_events = std::make_shared<StreamEvents>();
    const auto notify = [native_events](LanTrustClient::Event event, std::string payload) {
        switch (event) {
        case LanTrustClient::Event::confirm_host: native_events->Push({StreamEventType::signal, "pair", payload}); break;
        case LanTrustClient::Event::accepted: native_events->Push({StreamEventType::signal, "accepted", payload}); break;
        case LanTrustClient::Event::message: native_events->Push({StreamEventType::signal, "message", payload}); break;
        default: break;
        }
    };
    LanTrustClient native("127.0.0.1", port, "Native viewer", directory.path / "native", notify);
    const auto pairing = Pairing(*trust, owner);
    if (!Check(!pairing.empty() && !pairing.ends_with("\ttakeover") && WaitForEvent(*native_events, "pair"),
            "first native viewer requests ordinary pairing")) return false;
    native.Confirm(true);
    if (!Check(trust->Command("decide " + pairing.substr(0, 64) + " remember", owner) == "ok\n" &&
            WaitForEvent(*first_events, "request"), "first native viewer authorized")) return false;
    server.Send("accept", "control");
    if (!Check(WaitForEvent(*native_events, "accepted").has_value(), "first native viewer accepted")) return false;

    StreamEvents retry_events;
    LanTrustClient retry("127.0.0.1", port, "Reconnecting viewer", directory.path / "retry",
        [&](LanTrustClient::Event event, std::string payload) {
            if (event == LanTrustClient::Event::denied) retry_events.Push({StreamEventType::signal, "denied", std::move(payload)});
        });
    const auto busy = WaitForEvent(retry_events, "denied");
    if (!Check(busy && busy->payload == "被控端正在处理另一个连接", "reconnect cannot take over busy host")) return false;

    BrowserViewer browser;
    if (!Check(browser.Open(server.BrowserPort()) && browser.Send(R"({"type":"request_control"})"), "browser sends takeover")) return false;
    const auto waiting = browser.Receive();
    const auto handoff = Pairing(*trust, owner);
    if (!Check(waiting.GetNamedString(L"type", L"") == L"waiting", "browser receives pairing request") ||
        !Check(waiting.GetNamedBoolean(L"takeover", false), "browser shows takeover") ||
        !Check(handoff.ends_with("\ttakeover"), "host shows takeover")) return false;

    server.Send("probe", "first viewer still active");
    const auto probe = WaitForEvent(*native_events, "message");
    if (!Check(probe && JsonObject::Parse(winrt::to_hstring(probe->payload)).GetNamedString(L"payload") == L"first viewer still active",
            "first viewer stays connected during approval")) return false;
    if (!Check(trust->Command("decide " + handoff.substr(0, 64) + " once", owner) == "ok\n", "approve browser takeover")) return false;
    const auto terminal = WaitForEvent(*native_events, "message");
    if (!Check(terminal && JsonObject::Parse(winrt::to_hstring(terminal->payload)).GetNamedString(L"payload") == L"另一台主控已接管连接" &&
            WaitForEvent(*first_events, "lan_peer_closed"), "first viewer gets terminal message and cleanup begins")) return false;
    if (!Check(!WaitForEvent(*first_events, "request_browser", StreamEventType::signal, 100), "handoff waits for session cleanup")) return false;

    auto second_events = std::make_shared<StreamEvents>();
    server.ReplacePeerEvents(second_events);
    if (!Check(WaitForEvent(*second_events, "request_browser").has_value(), "browser request reaches the new event queue")) return false;
    server.Send("accept", "control");
    if (!Check(browser.Receive().GetNamedString(L"type", L"") == L"accepted" &&
            browser.Send(R"({"type":"join_transmission","user_id":"viewer-web","transmission_id":"host"})") &&
            WaitForEvent(*second_events, "minirtc"), "browser can join after handoff")) return false;

    LanTrustClient trusted("127.0.0.1", port, "Native viewer", directory.path / "native", notify, true);
    const auto browser_end = browser.Receive();
    if (!Check(browser_end.GetNamedString(L"type", L"") == L"ended" &&
            browser_end.GetNamedString(L"payload", L"") == L"另一台主控已接管连接" &&
            WaitForEvent(*second_events, "lan_peer_closed"), "trusted native viewer takes over the browser without approval")) return false;
    auto third_events = std::make_shared<StreamEvents>();
    server.ReplacePeerEvents(third_events);
    if (!Check(WaitForEvent(*third_events, "request").has_value() &&
            !trust->Command("list", owner).starts_with("ok\npair\t"), "trusted takeover skips pairing")) return false;
    server.Send("accept", "control");
    if (!Check(WaitForEvent(*native_events, "accepted").has_value(), "trusted viewer accepted")) return false;

    BrowserViewer denied;
    if (!Check(denied.Open(server.BrowserPort()) && denied.Send(R"({"type":"request_control"})") &&
            denied.Receive().GetNamedBoolean(L"takeover", false), "second browser can request takeover")) return false;
    const auto rejected = Pairing(*trust, owner);
    if (!Check(rejected.ends_with("\ttakeover") &&
            trust->Command("decide " + rejected.substr(0, 64) + " deny", owner) == "ok\n" &&
            denied.Receive().GetNamedString(L"type", L"") == L"error", "host denies second browser")) return false;
    server.Send("probe", "trusted viewer still active");
    const auto after_denial = WaitForEvent(*native_events, "message");
    if (!Check(after_denial && JsonObject::Parse(winrt::to_hstring(after_denial->payload)).GetNamedString(L"payload") ==
            L"trusted viewer still active", "denial preserves the current viewer")) return false;
    trusted.End(R"({"type":"ended"})");
    return Check(WaitForEvent(*third_events, "lan_peer_closed").has_value(), "viewer can disconnect after taking over");
}

bool TestBrowserTrust() {
    const TestDirectory directory;
    const auto host_path = directory.path / "host";
    const LanDesktopOwner owner{"1000", true};
    const auto desktop = [owner] { return owner; };
    auto trust = std::make_shared<LanTrustHost>(host_path, "", desktop);
    auto host_events = std::make_shared<StreamEvents>();
    DirectSignalServer server(host_events, L"127.0.0.1", 39891, {}, 0, true, trust);
    if (!Check(WaitForEvent(*host_events, "ready").has_value(), "browser trust server ready")) return false;

    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), EVP_PKEY_free);
    std::array<unsigned char, 32> public_key{};
    auto key_size = public_key.size();
    if (!Check(key && EVP_PKEY_get_raw_public_key(key.get(), public_key.data(), &key_size) == 1 &&
            key_size == public_key.size(), "create browser identity")) return false;
    const auto id = Hex(public_key);
    const auto challenge = [&](BrowserViewer& browser) -> std::string {
        if (!browser.Open(server.BrowserPort()) ||
            !browser.Send(R"({"type":"request_control","browser_key":")" + id + "\"}")) return {};
        const auto message = browser.Receive();
        if (message.GetNamedString(L"type", L"") != L"browser_challenge") return {};
        return winrt::to_string(message.GetNamedString(L"payload", L""));
    };
    const auto sign = [&](std::string_view nonce) -> std::string {
        if (!IsLanDeviceId(nonce)) return {};
        const auto message = LanBrowserProofMessage(nonce);
        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        std::array<unsigned char, 64> signature{};
        auto size = signature.size();
        if (!context || EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
            EVP_DigestSign(context.get(), signature.data(), &size,
                reinterpret_cast<const unsigned char*>(message.data()), message.size()) != 1 || size != signature.size()) return {};
        return R"({"type":"browser_proof","payload":")" + Hex(signature) + "\"}";
    };

    BrowserViewer first;
    const auto first_nonce = challenge(first);
    const auto proof = sign(first_nonce);
    if (!Check(!proof.empty() && first.Send(proof) &&
            first.Receive().GetNamedString(L"type", L"") == L"waiting", "new browser requests approval")) return false;
    const auto pairing = Pairing(*trust, owner);
    if (!Check(pairing.ends_with("\ttrust") && !trust->IsTrusted(id, owner.id, true) &&
            trust->Command("decide " + pairing.substr(0, 64) + " remember", owner) == "ok\n" &&
            WaitForEvent(*host_events, "request_browser"), "remember verified browser after user approval")) return false;
    server.Send("accept", "control");
    if (!Check(first.Receive().GetNamedString(L"type", L"") == L"accepted" &&
            trust->IsTrusted(id, owner.id, true) && !trust->IsTrusted(id, owner.id), "trust belongs to browser identity")) return false;
    {
        const LanTrustHost reopened(host_path, "", desktop);
        if (!Check(reopened.IsTrusted(id, owner.id, true) && !reopened.IsTrusted(id, "2000", true),
                "saved browser trust survives restart and is scoped to owner")) return false;
    }

    BrowserViewer second;
    const auto second_nonce = challenge(second);
    if (!Check(second_nonce != first_nonce && second.Send(sign(second_nonce)) &&
            first.Receive().GetNamedString(L"type", L"") == L"ended" &&
            WaitForEvent(*host_events, "lan_peer_closed"), "trusted browser immediately takes over")) return false;
    auto new_events = std::make_shared<StreamEvents>();
    server.ReplacePeerEvents(new_events);
    if (!Check(WaitForEvent(*new_events, "request_browser").has_value() &&
            !trust->Command("list", owner).starts_with("ok\npair\t"), "trusted browser skips approval")) return false;
    server.Send("accept", "control");
    if (!Check(second.Receive().GetNamedString(L"type", L"") == L"accepted", "replacement browser accepted")) return false;

    BrowserViewer replayed;
    const auto replay_nonce = challenge(replayed);
    if (!Check(IsLanDeviceId(replay_nonce) && replay_nonce != first_nonce && replayed.Send(proof) &&
            replayed.Receive().GetNamedString(L"type", L"") == L"error", "stale signature cannot take over")) return false;
    server.Send("probe", "current viewer still active");
    if (!Check(second.Receive().GetNamedString(L"payload", L"") == L"current viewer still active",
            "replay leaves current connection active")) return false;

    return Check(trust->Command("revoke " + id, owner) == "ok\n" &&
        second.Receive().GetNamedString(L"type", L"") == L"ended" &&
        WaitForEvent(*new_events, "lan_peer_closed") && !trust->IsTrusted(id, owner.id, true), "revocation ends browser session");
}

} // namespace

static bool CheckObserverCodeRotation(const std::filesystem::path& directory) {
    struct Signal final : ISignalTransport {
        std::string reply;
        void Send(std::string kind, std::string payload) override {
            if (kind == "observer") reply = std::move(payload);
        }
        void EndSession() noexcept override {}
    } signal;
    constexpr auto number = "123456789";
    ConnectionOptions connection;
    connection.machine_code = "OriginalTestCode";
    HostConnectionCode current{connection.machine_code};
    MachineHostAuth auth(directory, [&] { return current; });
    MachineObservers observers;
    auto verify = [&](char seed, std::string_view code, std::string_view verdict) {
        const auto nonce = std::string(42, seed) + "A";
        signal.reply.clear();
        observers.Receive(nonce + "\nmachine_verify\n" + MachineAccessProof(number, nonce, code),
            signal, auth, number, connection, nullptr);
        return signal.reply == nonce + "\n" + std::string(verdict) + "\n" + nonce;
    };
    current = {"ReplacementTestCode", 0};
    if (!Check(verify('a', connection.machine_code, "machine_deny"), "Observer accepted old connection code") ||
        !Check(verify('b', current.code, "machine_allow"), "Observer rejected updated connection code")) return false;
    current.expires_at = 1;
    if (!Check(verify('c', current.code, "machine_deny"), "Observer accepted expired connection code")) return false;
    current = {};
    return Check(verify('d', connection.machine_code, "machine_deny"), "Missing code source reverted to original code");
}

int main() {
    winrt::init_apartment();
    using winrt::Windows::Data::Json::JsonObject;
    constexpr std::uint16_t tcp_port = 39887;
    constexpr std::uint16_t udp_port = 39888;
    const std::wstring code(64, L'x');
    TestDirectory host_identity;
    if (!CheckObserverCodeRotation(host_identity.path / "machine")) return 1;
    const auto device_id = LoadLanHostId(host_identity.path);
    const auto other_id = LoadLanHostId(host_identity.path / "other-installation");
    if (!Check(ValidLanHostId(device_id) && device_id == LoadLanHostId(host_identity.path) &&
        ValidLanHostId(other_id) && device_id != other_id && LanHostNumber(device_id).size() == 9,
        "reopened LAN identities are stable and separate across installations")) return 1;

    auto host_events = std::make_shared<StreamEvents>();
    DirectSignalServer server(host_events, L"127.0.0.1", tcp_port, code, udp_port, false, {}, {}, device_id);
    if (!Check(WaitForEvent(*host_events, "ready").has_value(), "server did not emit ready")) return 1;

    // 1. Test UDP auto-discovery on dedicated test port.
    {
        LanDiscoveryScanner scanner(udp_port);
        const auto wait_for_number = [&](std::string_view number) {
            scanner.Probe();
            for (int i = 0; i < 60; ++i) {
                Sleep(50);
                for (const auto& peer : scanner.Snapshot()) {
                    if (peer.port == tcp_port && !peer.busy && winrt::to_string(peer.id) == device_id &&
                        peer.number == number) return true;
                }
            }
            return false;
        };
        const auto local_number = LanHostNumber(device_id);
        const auto public_number = local_number == "123456789" ? "123456788" : "123456789";
        if (!Check(wait_for_number(local_number), "UDP discovery shows the offline LAN number")) return 1;
        server.SetMachineNumber(public_number);
        if (!Check(wait_for_number(public_number), "UDP discovery switches to the public machine number")) return 1;
        server.SetMachineNumber({});
        if (!Check(wait_for_number(local_number), "UDP discovery restores the LAN number on disconnect")) return 1;
        server.SetMachineNumber(public_number);
        if (!Check(wait_for_number(public_number), "UDP discovery restores the public number on reconnect")) return 1;
    }

    // 2. Test wrong access code rejection.
    {
        auto bad_events = std::make_shared<StreamEvents>();
        DirectSignalClient bad_client(bad_events, L"127.0.0.1", tcp_port, L"WrongCode999");
        const auto err = WaitForEvent(*bad_events, "", StreamEventType::error, 5000);
        if (!Check(err.has_value(), "wrong access code was not rejected with error")) return 1;
    }

    {
        auto wrong_device = std::make_shared<StreamEvents>();
        DirectSignalClient client(wrong_device, L"127.0.0.1", tcp_port, code, false, other_id);
        if (!Check(WaitForEvent(*wrong_device, "", StreamEventType::error).has_value(),
            "a LAN favorite cannot connect to a different device with the same code")) return 1;
    }
    {
        auto expired_events = std::make_shared<StreamEvents>();
        const std::wstring renewed_code = L"test-renewed-code";
        std::atomic_bool renewed{};
        DirectSignalServer expired(expired_events, L"127.0.0.1", 39895, code, 0, false, {}, {}, device_id, 1, [&] {
            return renewed ? HostConnectionCode{winrt::to_string(renewed_code), NewConnectionCodeExpiry()}
                : HostConnectionCode{winrt::to_string(code), 1};
        });
        if (!Check(WaitForEvent(*expired_events, "ready").has_value(), "expired-code test listener")) return 1;
        {
            auto expired_viewer = std::make_shared<StreamEvents>();
            DirectSignalClient client(expired_viewer, L"127.0.0.1", 39895, code);
            if (!Check(WaitForEvent(*expired_viewer, "", StreamEventType::error).has_value(),
                "expired code must fail LAN authentication")) return 1;
        }
        renewed = true;
        auto renewed_viewer = std::make_shared<StreamEvents>();
        DirectSignalClient client(renewed_viewer, L"127.0.0.1", 39895, renewed_code);
        if (!Check(WaitForEvent(*expired_events, "request").has_value(),
                "the running LAN listener must authenticate the renewed code")) return 1;
        expired.Send("accept", "control");
        if (!Check(WaitForEvent(*renewed_viewer, "accepted").has_value(),
                "viewer must verify the host with the renewed code")) return 1;
    }

    // 3. Test mutual HMAC authentication, file frames and media signaling on the same connection.
    std::shared_ptr<LanFileChannel> closed_file_queue;
    {
        auto viewer_events = std::make_shared<StreamEvents>();
        DirectSignalClient client(viewer_events, L"127.0.0.1", tcp_port, code, false, device_id);
        const auto req = WaitForEvent(*host_events, "request", StreamEventType::signal, 5000);
        if (!Check(req && req->lan_files, "server did not offer TLS file transfer for the authenticated native viewer")) return 1;

        server.Send("accept", "control");
        // The two events can arrive in a single batch.
        bool authenticated{}, identified{};
        std::shared_ptr<LanFileChannel> viewer_files;
        const auto deadline = GetTickCount64() + 5000;
        while ((!authenticated || !identified) && GetTickCount64() < deadline) {
            WaitForSingleObject(viewer_events->Ready(), 50);
            for (const auto& event : viewer_events->Drain()) {
                if (event.type != StreamEventType::signal) continue;
                if (event.name == "accepted") {
                    authenticated = event.payload == "control";
                    viewer_files = event.lan_files;
                }
                if (event.name == "lan_identity") identified = event.payload == device_id;
            }
        }
        if (!Check(authenticated && identified, "viewer verified the device ID and accepted the 64-character code")) return 1;
        if (!Check(viewer_files != nullptr, "control session did not negotiate TLS file transfer")) return 1;

        std::string chunk(57344, '\0');
        for (std::size_t i = 0; i < chunk.size(); ++i) chunk[i] = static_cast<char>(i % 256);
        const auto upload = EncodePluginPacket({"file-transfer", "up_data", chunk}).value();
        const auto download = EncodePluginPacket({"file-transfer", "dn_data", chunk}).value();
        const auto other_plugin = EncodePluginPacket({"clipboard-sync", "hello", "test"}).value();
        if (!Check(viewer_files->Send(other_plugin) && viewer_files->Send(upload) && req->lan_files->Send(download),
            "failed to queue TLS frames")) return 1;
        const auto received_upload = WaitForEvent(*host_events, "", StreamEventType::lan_file_transfer);
        const auto received_download = WaitForEvent(*viewer_events, "", StreamEventType::lan_file_transfer);
        if (!Check(received_upload && received_upload->payload == upload, "host only received the binary file frame") ||
            !Check(received_download && received_download->payload == download, "viewer received the binary file frame")) return 1;
        closed_file_queue = viewer_files;

        client.Send("minirtc", R"({"type":"join_transmission","user_id":"viewer","transmission_id":"host"})");
        const auto joined = WaitForEvent(*host_events, "minirtc");
        if (!Check(joined.has_value(), "host did not receive the join notification")) return 1;
        const auto notice = JsonObject::Parse(winrt::to_hstring(joined->payload));
        if (!Check(notice.GetNamedString(L"type") == L"user_join_transmission" &&
                notice.GetNamedString(L"status") == L"success" && notice.GetNamedString(L"user_id") == L"viewer",
                "native join request was not translated for the host")) return 1;

        server.Send("minirtc", R"({"type":"offer","sdp":"v=0","remote_user_id":"viewer"})");
        const auto offer = WaitForEvent(*viewer_events, "minirtc");
        if (!Check(offer.has_value(), "viewer did not receive the offer")) return 1;
        const auto description = JsonObject::Parse(winrt::to_hstring(offer->payload));
        if (!Check(description.GetNamedString(L"sdp") == L"v=0" && description.GetNamedString(L"remote_user_id") == L"host",
                "offer did not identify the sender")) return 1;

        client.Send("minirtc", R"({"type":"answer","sdp":"v=0","remote_user_id":"host"})");
        const auto answer = WaitForEvent(*host_events, "minirtc");
        if (!Check(answer.has_value() && JsonObject::Parse(winrt::to_hstring(answer->payload)).GetNamedString(L"remote_user_id") ==
                L"viewer", "answer did not identify the sender")) return 1;

        // 4. Test concurrent second viewer is rejected as busy.
        {
            auto busy_events = std::make_shared<StreamEvents>();
            DirectSignalClient busy_client(busy_events, L"127.0.0.1", tcp_port, code);
            const auto busy_err = WaitForEvent(*busy_events, "", StreamEventType::error, 5000);
            if (!Check(busy_err.has_value(), "second concurrent viewer was not rejected")) return 1;
        }

        client.EndSession();
    }

    // Server should detect viewer disconnect and emit ended.
    if (!Check(WaitForEvent(*host_events, "ended", StreamEventType::signal, 5000).has_value(),
            "server did not emit ended after viewer disconnect")) return 1;
    if (!Check(!closed_file_queue->Send(EncodePluginPacket({"file-transfer", "hello", "1"}).value()),
            "disconnected viewer accepted a queued file frame")) return 1;

    if (!TestTakeover() || !TestBrowserTrust()) return 1;
    std::puts("PASS direct_signal_test");
    return 0;
}
