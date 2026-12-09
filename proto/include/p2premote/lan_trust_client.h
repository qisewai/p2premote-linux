#pragma once

#include <p2premote/lan_tls.h>
#include <p2premote/lan_file_channel.h>

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace p2premote {

inline constexpr std::size_t lan_signal_frame_limit = 256 * 1024;

bool SendLanFrame(LanTlsSocket& socket, std::string_view text, std::stop_token stop = {});
bool SendLanFileBatch(LanTlsSocket& socket, LanFileChannel& channel, std::stop_token stop);

class LanTlsFrameReader {
public:
    // Returns false only for a closed stream or malformed frame.
    bool Next(LanTlsSocket& socket, std::string& frame);
    bool Wait(LanTlsSocket& socket, std::string& frame, std::stop_token stop, unsigned timeout_ms);

private:
    std::string buffer_;
};

class LanTrustClient {
public:
    enum class Event { confirm_host, waiting, accepted, accepted_file_tcp, message, file_frame, denied, lost };
    using Notify = std::function<void(Event, std::string)>;

    LanTrustClient(std::string host, std::uint16_t port, std::string name, std::filesystem::path directory, Notify notify,
        bool takeover = false, std::shared_ptr<LanFileChannel> lan_files = {});
    ~LanTrustClient();
    void Send(std::string message);
    void Confirm(bool allowed) noexcept;
    void End(std::string message);

private:
    void Run(std::stop_token stop, std::string_view host, std::uint16_t port, std::string_view name,
        const std::filesystem::path& directory, bool takeover);

    Notify notify_;
    std::mutex mutex_;
    std::deque<std::string> outbound_;
    std::string end_;
    std::atomic_int confirm_{0};
    const std::shared_ptr<LanFileChannel> lan_files_;
    std::jthread worker_;
};

} // namespace p2premote
