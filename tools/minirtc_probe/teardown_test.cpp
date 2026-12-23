#include <windows.h>
#include <managed_api.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>

using namespace p2premote::native_minirtc;
using namespace std::chrono_literals;

namespace {
std::atomic<unsigned> offers{}, failures{}, closed{};

void Signal(const char* data, size_t size, void*) noexcept {
    if (std::string_view(data, size).find("\"offer\"") != std::string_view::npos) ++offers;
}

bool Exercise(const Api& api, const char* remote, unsigned delay, bool replace) {
    Params params{};
    params.user_id = "host";
    params.user_data = &offers;
    params.enable_srtp = true;
    strcpy_s(params.log_path, "teardown-logs");
    params.on_signal_status = [](SignalStatus, const char*, size_t, void*) {};
    params.on_connection_status = [](ConnectionStatus state, const char*, size_t, void*) {
        if (state == Closed) ++closed;
        if (state == Failed) ++failures;
    };
    params.on_net_status_report = [](const char*, size_t, TraversalMode, const MiniRtcNetTrafficStats*,
                                     const char*, size_t, void*) {};
    const auto join = std::string(R"({"type":"user_join_transmission","status":"success","transmission_id":"host","user_id":")") +
        remote + R"(","ice":{"version":1,"id":"123abc","expires_at":)" + std::to_string(std::time(nullptr) + 600) +
        R"(,"servers":[{"urls":["stun:127.0.0.1:3478"]}]}})";
    const auto before = offers.load();
    const auto previous = closed.load();
    auto* peer = api.create(&params);
    if (!peer) return false;
    bool ok = api.add_video(peer, "desktop") == 0 && api.add_data(peer, "control-v3", true) == 0 &&
        api.init(peer, Signal, &params) == 0 && api.receive_signal(peer, join.data(), join.size()) == 0;
    // Reproduce destruction while the ICE worker is still creating its agent.
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(delay);
    while (std::chrono::steady_clock::now() < until) YieldProcessor();
    if (ok && replace) {
        ok = api.receive_signal(peer, join.data(), join.size()) == 0;
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (offers == before && std::chrono::steady_clock::now() < deadline) Sleep(1);
        ok = ok && offers > before;
    }
    api.destroy(&peer);
    return ok && !peer && closed == previous + 1 && failures == 0;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 1;
    const auto module = LoadLibraryW(argv[1]);
    if (!module) return 1;
    const auto load = reinterpret_cast<GetApi>(GetProcAddress(module, "P2PRemoteMiniRtcApi"));
    const auto* api = load ? load(abi_version) : nullptr;
    if (!api) return 1;
    std::filesystem::create_directories("teardown-logs");
    for (const auto* remote : {"viewer", "viewer-web"}) {
        for (unsigned i = 0; i < 8; ++i) {
            for (unsigned delay : {0u, 25u, 65u, 70u, 500u}) {
                if (!Exercise(*api, remote, delay, i == 0)) {
                    std::fprintf(stderr, "%s iteration %u, delay %u us failed\n", remote, i, delay);
                    return 1;
                }
            }
        }
    }
    std::printf("Closed %u connections, %u offers, %u failures\n", closed.load(), offers.load(), failures.load());
}
