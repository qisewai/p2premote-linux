#pragma once

#include "audio_engine.h"
#include "desktop_input.h"
#include "video_frame.h"

#include <windows.h>
#include <winrt/base.h>

#include <cstdint>
#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace p2premote {

inline constexpr int desktop_frame_max_width = 2560;
inline constexpr int desktop_frame_max_height = 1440;

// Each console attachment has its own SYSTEM-owned desktop channel.
class WinDesktopChannel final : public DesktopInputSink {
public:
    struct Frame {
        std::shared_ptr<Nv12Frame> pixels;
        std::int64_t capture_qpc{};
    };
    struct Options {
        bool input{};
        bool speaker{};
        bool microphone{};
        bool mic_fallback{};
        bool separate_cursor{};
        bool operator==(const Options&) const = default;
    };

    using Pcm = std::array<char, audio_frame_bytes>;
    using Input = std::variant<InputPacket, InputCommand>;

    struct ConsoleCommands {
        Options options;
        bool reset_input{};
        std::vector<Input> input;
        std::vector<Pcm> microphone;
    };

    struct ConsoleUpdates {
        std::vector<Pcm> speaker;
        std::string cursor;
    };

    static std::unique_ptr<WinDesktopChannel> Create();
    static std::unique_ptr<WinDesktopChannel> Open(std::wstring_view name);
    ~WinDesktopChannel() override;
    WinDesktopChannel(const WinDesktopChannel&) = delete;
    WinDesktopChannel& operator=(const WinDesktopChannel&) = delete;

    const std::wstring& Name() const noexcept { return name_; }
    HANDLE Ready() const noexcept { return ready_.get(); }
    HANDLE CommandsReady() const noexcept { return commands_ready_.get(); }
    HANDLE StopEvent() const noexcept { return stop_.get(); }
    void Stop() noexcept;
    bool SetCaptureSize(int max_width, int max_height) noexcept;
    std::optional<std::pair<int, int>> CaptureSize() const noexcept;
    bool Publish(const Nv12Frame& frame, std::int64_t capture_qpc) noexcept;
    void ClearFrame() noexcept;
    std::optional<Frame> TakeLatest();
    bool LatestFrameCurrent() const noexcept;
    bool SetOptions(Options value) noexcept;
    std::optional<ConsoleCommands> TakeCommands();
    ConsoleUpdates TakeUpdates();
    void Submit(const InputPacket& packet) override;
    void Submit(InputCommand command) override;
    bool WriteAudio(std::string_view audio) noexcept;
    bool PublishCursor(std::string_view cursor) noexcept;

private:
    struct SharedFrame;
    WinDesktopChannel(std::wstring name, winrt::handle mapping, winrt::handle mutex,
        winrt::handle ready, winrt::handle stop, winrt::handle commands_mutex,
        winrt::handle commands_ready, bool publisher);
    void QueueInput(std::span<const std::uint8_t> bytes, bool motion, bool reset = false);
    bool Running() const noexcept;

    std::wstring name_;
    winrt::handle mapping_;
    winrt::handle mutex_;
    winrt::handle ready_;
    winrt::handle stop_;
    winrt::handle commands_mutex_;
    winrt::handle commands_ready_;
    SharedFrame* frame_{};
    std::uint64_t last_frame_{};
    std::atomic_bool reset_pending_{};
    bool publisher_{};
};

} // namespace p2premote
