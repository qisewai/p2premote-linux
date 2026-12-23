#include "lan_browser_file_sessions.h"

#include <cstdlib>
#include <iostream>

namespace {
void Check(bool ok, std::string_view name) {
    if (!ok) {
        std::cerr << name << '\n';
        std::exit(1);
    }
}

void RequestChecks() {
    using namespace p2premote::lan_files;
    HttpRequest page;
    Check(ParseHead("GET / HTTP/1.1\r\nHost: 127.0.0.1:27890\r\n\r\n", page), "LAN page");
    Check(!page.post && page.path == "/" && page.Header("host") == "127.0.0.1:27890", "GET headers");
    HttpRequest proxy;
    constexpr auto node = "desktop.example.ts.net:27890";
    Check(ParseHead("GET /signal HTTP/1.1\r\nHost: desktop.example.ts.net:27890\r\n"
        "X-Forwarded-Host: desktop.example.ts.net:27890\r\nX-Forwarded-Proto: https\r\n\r\n", proxy),
        "Serve forwarding headers");
    Check(IsServeRequest(proxy, node), "Serve matches the local name and port");
    Check(!IsServeRequest(proxy, {}) && !IsServeRequest(proxy, "other.example.ts.net:27890") &&
        !IsServeRequest(proxy, "desktop.example.ts.net:7443"), "reject untrusted routes");
    proxy.headers["x-forwarded-host"] = "other.example.ts.net:27890";
    Check(!IsServeRequest(proxy, node), "reject forwarded host mismatch");
    proxy.headers["x-forwarded-host"] = node;
    proxy.headers["x-forwarded-proto"] = "http";
    Check(!IsServeRequest(proxy, node), "reject non-HTTPS proxy");
    HttpRequest upload;
    Check(ParseHead("POST /api/lan-file HTTP/1.1\r\nContent-Length: 5\r\n\r\nabc", upload), "POST with prefetched data");
    Check(upload.post && upload.initial == "abc" && Length(upload.Header("content-length")) == 5, "POST byte framing");
    HttpRequest empty;
    Check(ParseHead("POST /api/lan-file HTTP/1.1\r\nContent-Length: 0\r\n\r\n", empty), "empty file");
    for (const auto bad : {
        "POST /signal HTTP/1.1\r\nContent-Length: 0\r\n\r\n",
        "POST /api/lan-file HTTP/1.1\r\n\r\n",
        "POST /api/lan-file HTTP/1.1\r\nContent-Length: 1\r\ncontent-length: 1\r\n\r\n",
        "POST /api/lan-file HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n",
        "POST /api/lan-file HTTP/1.1\r\nContent-Length: -1\r\n\r\n",
        "GET /signal HTTP/1.1\r\n\r\nabc",
        "GET /signal HTTP/1.1\r\nContent-Length: 1\r\n\r\n",
        "GET /signal HTTP/1.1\r\nHost: test",
    }) {
        HttpRequest item;
        Check(!ParseHead(bad, item), "reject incorrect request framing");
    }
    HttpRequest huge;
    Check(!ParseHead("GET / HTTP/1.1\r\nX-Pad: " + std::string(8192, 'x') + "\r\n\r\n", huge), "header cap");
    Check(!Length("9999999999999999999999999999"), "reject length overflow");
}

void NameChecks() {
    using namespace p2premote::lan_files;
    Check(Leaf("hello%20world.txt") == "hello world.txt", "spaces");
    Check(Leaf("%E6%B5%8B%E8%AF%95.zip") == "\xe6\xb5\x8b\xe8\xaf\x95.zip", "Chinese");
    Check(Leaf("50%25.txt") == "50%.txt", "decode once");
    for (const auto bad : {"", ".", "..", "sub%2Ffile.txt", "sub%5Cfile.txt", "file%00.txt",
        "file%3Astream", "CoN.txt", "LPT%C2%B2.dat", "AUX%20.log", "file%20", "file.", ".P2P-LAN-scratch", "x%Q1"}) {
        Check(!Leaf(bad), "restrict to safe leaf names");
    }
    Check(!Leaf(std::string(241, 'x')), "leaf size cap");
}

void SessionChecks() {
    using namespace p2premote::lan_files;
    Sessions sessions;
    const auto first = std::string(64, 'a'), second = std::string(64, 'b');
    Check(!sessions.Find(first), "no implicit grant");
    sessions.Grant(first, "local-desktop");
    auto old = sessions.Find(first);
    Check(old && old->owner == "local-desktop" && !old->stop.stop_requested(), "active grant");
    Check(!sessions.Find(second), "reject wrong token");
    int commits = 0;
    Check(sessions.Commit(old, [&] { ++commits; }), "commit current grant");
    sessions.Grant(second, "replacement-desktop");
    Check(old->stop.stop_requested() && !sessions.Find(first), "takeover revokes");
    Check(!sessions.Commit(old, [&] { ++commits; }), "don't commit stale grant");
    auto next = sessions.Find(second);
    Check(next && !next->stop.stop_requested(), "replacement grant");
    sessions.Revoke();
    Check(next->stop.stop_requested() && !sessions.Find(second), "stop revokes");
    Check(!sessions.Commit(next, [&] { ++commits; }) && commits == 1, "don't commit after stop");
}
} // namespace

int main() {
    RequestChecks();
    NameChecks();
    SessionChecks();
}
