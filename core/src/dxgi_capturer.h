#pragma once

#include <d3d11.h>
#include <windows.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>
#include <optional>

namespace p2premote {

struct FrameMetadata {
    std::uint64_t frame_id{};
    std::int64_t capture_qpc{};
    unsigned width{};
    unsigned height{};
    std::int64_t source_qpc{};
};

class DesktopCapturePacing {
public:
    explicit DesktopCapturePacing(std::int64_t interval = 0) noexcept : interval_(interval) {}

    static DesktopCapturePacing ForDisplay(HMONITOR monitor, unsigned target_fps) noexcept;
    bool PollDue(std::int64_t now) const noexcept;
    void Captured(const FrameMetadata& frame) noexcept;
    void Reset() noexcept { next_poll_ = 0; }

private:
    std::int64_t interval_{};
    std::int64_t next_poll_{};
};

struct CapturedFrame {
    FrameMetadata metadata;
    std::int64_t ready_qpc{};
    // Keep the captured texture valid until its GPU work is queued.
    std::shared_ptr<void> desktop_lease;
    winrt::com_ptr<ID3D11Texture2D> texture;
};

struct CaptureProgress {
    unsigned acquired{};
    unsigned dropped{};
    unsigned width{};
    unsigned height{};
};

class IVideoCapturer {
public:
    virtual ~IVideoCapturer() = default;
    [[nodiscard]] virtual HANDLE ReadyEvent() const noexcept = 0;
    [[nodiscard]] virtual bool IsSourceClosed() const noexcept = 0;
    [[nodiscard]] virtual HRESULT SourceError() const noexcept { return S_OK; }
    virtual bool SetCursorCapture(bool enabled) noexcept = 0;
    virtual CaptureProgress Poll() = 0;
    virtual std::optional<CapturedFrame> TakeFrame() noexcept = 0;
};

std::unique_ptr<IVideoCapturer> StartDesktopDuplication(
    HMONITOR monitor, ID3D11Device* device, bool capture_cursor = true);

} // namespace p2premote
