#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace p2premote {

struct TunnelRuleSnapshot {
    std::uint32_t id{};
    std::uint16_t local_port{};
    std::uint16_t remote_port{};
    std::uint32_t active_connections{};
    std::uint64_t bytes_sent{};
    std::uint64_t bytes_received{};
    bool listening{};
    std::string label;
    std::string last_error;
    std::string listen_address;
    std::string target_address;

    bool operator==(const TunnelRuleSnapshot&) const = default;
};

class TcpTunnelEndpoint final {
public:
    enum class Mode { viewer, host };
    using SendFrame = std::function<bool(std::string_view)>;
    using OnChange = std::function<void()>;

    explicit TcpTunnelEndpoint(Mode mode, SendFrame send_frame = {}, OnChange on_change = {},
        std::function<bool()> enabled = {});
    bool Enabled() const noexcept { return enabled_.load(); }
    ~TcpTunnelEndpoint();

    TcpTunnelEndpoint(const TcpTunnelEndpoint&) = delete;
    TcpTunnelEndpoint& operator=(const TcpTunnelEndpoint&) = delete;

    void SetTransport(SendFrame send_frame, bool ready);
    void SetTransportReady(bool ready);
    void ReceiveFrame(std::string_view frame);

    std::uint32_t AddForwardRule(std::uint16_t local_port, std::uint16_t remote_port, std::string label = {},
        std::uint16_t* assigned_local_port = nullptr, std::string* error = nullptr,
        std::string listen_address = "127.0.0.1", std::string target_address = "127.0.0.1");
    bool RemoveForwardRule(std::uint32_t rule_id);
    std::vector<TunnelRuleSnapshot> Rules() const;

    void Stop();

private:
    struct PendingCommand;
    struct State;

    void Run();
    void Wake() noexcept;
    bool PostCommand(PendingCommand& command);

    Mode mode_;
    OnChange on_change_;
    std::function<bool()> check_enabled_;
    std::atomic_bool enabled_{true};

    mutable std::mutex transport_mutex_;
    SendFrame send_frame_;
    bool transport_ready_{};
    std::uint64_t transport_epoch_{1};

    mutable std::mutex inbound_mutex_;
    std::deque<std::string> inbound_;
    bool stopped_{};

    std::mutex cmd_mutex_;
    std::condition_variable cmd_cv_;
    std::deque<PendingCommand*> commands_;

    mutable std::mutex snapshot_mutex_;
    std::vector<TunnelRuleSnapshot> snapshots_;

    std::mutex wake_mutex_;
#if defined(_WIN32)
    std::uintptr_t wake_rx_{~std::uintptr_t{0}};
    std::uintptr_t wake_tx_{~std::uintptr_t{0}};
    bool wsa_initialized_{};
#else
    int wake_fds_[2]{-1, -1};
#endif

    std::thread worker_;
};

} // namespace p2premote
