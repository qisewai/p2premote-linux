#include "win_desktop_channel.h"
#include <p2premote/media_settings.h>

#include "cursor_shape.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>

#include <array>
#include <cstring>
#include <utility>

namespace p2premote {
namespace {

constexpr std::wstring_view frame_prefix = L"Global\\P2PRemote.DesktopFrames-";
constexpr auto max_frame_size = std::size_t{desktop_video_max_pixels} * 3 / 2;
constexpr wchar_t hex[] = L"0123456789abcdef";

bool ValidName(std::wstring_view name) noexcept {
    return name.starts_with(frame_prefix) && name.size() == frame_prefix.size() + 64 &&
        name.find_first_not_of(hex, frame_prefix.size()) == std::wstring_view::npos;
}

std::wstring RandomName() {
    std::array<UCHAR, 32> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return {};
    std::wstring result(frame_prefix);
    for (const auto byte : bytes) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

bool SystemOwned(HANDLE handle) {
    PSID owner{};
    PSECURITY_DESCRIPTOR info{};
    if (!handle || GetSecurityInfo(handle, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
            &owner, nullptr, nullptr, nullptr, &info) != ERROR_SUCCESS) return false;
    const std::unique_ptr<void, decltype(&LocalFree)> release(info, LocalFree);
    return owner && IsWellKnownSid(owner, WinLocalSystemSid);
}

bool ValidSize(int width, int height) noexcept {
    return ((width | height) & 1) == 0 && ValidDesktopVideoSize(width, height);
}

bool ValidLimits(int width, int height) noexcept {
    return width > 0 && height > 0 && width <= static_cast<int>(desktop_video_max_dimension) &&
        height <= static_cast<int>(desktop_video_max_dimension) && ((width | height) & 1) == 0;
}

class SectionLock {
public:
    explicit SectionLock(HANDLE mutex, DWORD timeout = 0) noexcept
        : mutex_(mutex), result_(WaitForSingleObject(mutex, timeout)) {}
    ~SectionLock() { if (result_ == WAIT_OBJECT_0 || result_ == WAIT_ABANDONED) ReleaseMutex(mutex_); }
    explicit operator bool() const noexcept { return result_ == WAIT_OBJECT_0; }
    bool Abandoned() const noexcept { return result_ == WAIT_ABANDONED; }

private:
    HANDLE mutex_;
    DWORD result_;
};

template<class Value, std::size_t capacity>
struct Ring {
    std::array<Value, capacity> entries;
    std::size_t head;
    std::size_t size;

    bool Full() const noexcept { return size == capacity; }
    void Clear() noexcept { head = size = 0; }
    Value& Tail() noexcept { return entries[(head + size - 1) % capacity]; }
    Value& Push() noexcept {
        if (Full()) Pop();
        return entries[(head + size++) % capacity];
    }
    Value& Pop() noexcept {
        auto& value = entries[head];
        head = (head + 1) % capacity;
        --size;
        return value;
    }
};

struct ConsoleInputFrame {
    std::array<std::uint8_t, 16 + input_text_limit * sizeof(std::uint16_t)> bytes;
    std::size_t size;
    bool motion;
};

struct ConsoleControl {
    WinDesktopChannel::Options options;
    Ring<ConsoleInputFrame, 64> inputs;
    Ring<WinDesktopChannel::Pcm, 8> microphone;
    Ring<WinDesktopChannel::Pcm, 8> speaker;
    bool reset_input;
    std::size_t cursor_size;
    std::array<char, cursor_max_packet> cursor;

    void Reset() noexcept {
        options = {};
        inputs.Clear();
        microphone.Clear();
        speaker.Clear();
        reset_input = true;
        cursor_size = 0;
    }
};

} // namespace

struct WinDesktopChannel::SharedFrame {
    std::uint64_t number;
    std::int64_t capture_qpc;
    int width;
    int height;
    int max_width;
    int max_height;
    volatile LONG fps;
    std::array<std::uint8_t, max_frame_size> pixels;
    ConsoleControl control;
};

WinDesktopChannel::WinDesktopChannel(std::wstring name, winrt::handle mapping, winrt::handle mutex,
    winrt::handle ready, winrt::handle stop, winrt::handle commands_mutex,
    winrt::handle commands_ready, bool publisher)
    : name_(std::move(name)), mapping_(std::move(mapping)), mutex_(std::move(mutex)), ready_(std::move(ready)),
      stop_(std::move(stop)), commands_mutex_(std::move(commands_mutex)), commands_ready_(std::move(commands_ready)),
      frame_(static_cast<SharedFrame*>(MapViewOfFile(mapping_.get(), FILE_MAP_READ | FILE_MAP_WRITE,
          0, 0, sizeof(SharedFrame)))), publisher_(publisher) {}

WinDesktopChannel::~WinDesktopChannel() {
    Stop();
    if (frame_) UnmapViewOfFile(frame_);
}

std::unique_ptr<WinDesktopChannel> WinDesktopChannel::Create() {
    auto name = RandomName();
    PSECURITY_DESCRIPTOR descriptor{};
    if (name.empty() || !ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:SYG:SYD:P(A;;GA;;;SY)", SDDL_REVISION_1, &descriptor, nullptr)) return {};
    const std::unique_ptr<void, decltype(&LocalFree)> release(descriptor, LocalFree);
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
    winrt::handle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(SharedFrame)), name.c_str())};
    if (!mapping || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    winrt::handle mutex{CreateMutexW(&security, FALSE, (name + L"-lock").c_str())};
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    winrt::handle ready{CreateEventW(&security, FALSE, FALSE, (name + L"-ready").c_str())};
    if (!ready || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    winrt::handle stop{CreateEventW(&security, TRUE, FALSE, (name + L"-stop").c_str())};
    if (!stop || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    winrt::handle commands_mutex{CreateMutexW(&security, FALSE, (name + L"-commands-lock").c_str())};
    if (!commands_mutex || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    winrt::handle commands_ready{CreateEventW(&security, FALSE, FALSE, (name + L"-commands-ready").c_str())};
    if (!commands_ready || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    std::unique_ptr<WinDesktopChannel> result(new WinDesktopChannel(
        std::move(name), std::move(mapping), std::move(mutex), std::move(ready), std::move(stop),
        std::move(commands_mutex), std::move(commands_ready), false));
    if (!result->frame_) return {};
    result->frame_->max_width = 1920;
    result->frame_->max_height = 1080;
    return result;
}

std::unique_ptr<WinDesktopChannel> WinDesktopChannel::Open(std::wstring_view name) {
    if (!ValidName(name)) return {};
    const std::wstring base(name);
    winrt::handle mapping{OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE | READ_CONTROL, FALSE, base.c_str())};
    winrt::handle mutex{OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE | READ_CONTROL, FALSE, (base + L"-lock").c_str())};
    winrt::handle ready{OpenEventW(EVENT_MODIFY_STATE | READ_CONTROL, FALSE, (base + L"-ready").c_str())};
    winrt::handle stop{OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, (base + L"-stop").c_str())};
    winrt::handle commands_mutex{OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE | READ_CONTROL, FALSE,
        (base + L"-commands-lock").c_str())};
    winrt::handle commands_ready{OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, (base + L"-commands-ready").c_str())};
    if (!SystemOwned(mapping.get()) || !SystemOwned(mutex.get()) || !SystemOwned(ready.get()) ||
        !SystemOwned(stop.get()) || !SystemOwned(commands_mutex.get()) || !SystemOwned(commands_ready.get())) return {};
    std::unique_ptr<WinDesktopChannel> result(new WinDesktopChannel(
        base, std::move(mapping), std::move(mutex), std::move(ready), std::move(stop),
        std::move(commands_mutex), std::move(commands_ready), true));
    if (!result->frame_) return {};
    return result;
}

void WinDesktopChannel::Stop() noexcept {
    if (!publisher_) SetEvent(stop_.get());
}

bool WinDesktopChannel::Running() const noexcept {
    return WaitForSingleObject(stop_.get(), 0) == WAIT_TIMEOUT;
}

bool WinDesktopChannel::SetCaptureSize(int max_width, int max_height) noexcept {
    if (publisher_ || !ValidLimits(max_width, max_height) || !Running()) return false;
    const SectionLock lock(mutex_.get());
    if (!lock) {
        if (lock.Abandoned()) frame_->number = 0;
        return false;
    }
    frame_->max_width = max_width;
    frame_->max_height = max_height;
    return true;
}

std::optional<std::pair<int, int>> WinDesktopChannel::CaptureSize() const noexcept {
    if (!publisher_ || !Running()) return {};
    const SectionLock lock(mutex_.get());
    if (!lock) {
        if (lock.Abandoned()) frame_->number = 0;
        return {};
    }
    if (!ValidLimits(frame_->max_width, frame_->max_height)) return {};
    return std::pair{frame_->max_width, frame_->max_height};
}

void WinDesktopChannel::SetFrameRate(unsigned fps) noexcept {
    if (!publisher_ && (fps == 30 || fps == 60)) InterlockedExchange(&frame_->fps, static_cast<LONG>(fps));
}

unsigned WinDesktopChannel::CaptureFrameRate() const noexcept {
    return InterlockedCompareExchange(&frame_->fps, 0, 0) == 30 ? 30 : 60;
}

bool WinDesktopChannel::Publish(const Nv12Frame& frame, std::int64_t capture_qpc) noexcept {
    if (!publisher_ || !Running() ||
        !ValidSize(frame.width, frame.height) || !frame.IsTightlyPacked() || capture_qpc <= 0) return false;
    {
        const SectionLock lock(mutex_.get());
        if (!lock) {
            if (lock.Abandoned()) frame_->number = 0;
            return false;
        }
        frame_->width = frame.width;
        frame_->height = frame.height;
        frame_->capture_qpc = capture_qpc;
        std::memcpy(frame_->pixels.data(), frame.data.data(), frame.ContiguousSize());
        frame_->number = ++last_frame_;
    }
    return SetEvent(ready_.get()) != FALSE;
}

void WinDesktopChannel::ClearFrame() noexcept {
    if (!publisher_) return;
    {
        const SectionLock lock(mutex_.get());
        if (!lock && !lock.Abandoned()) return;
        frame_->number = 0;
    }
    SetEvent(ready_.get());
}

bool WinDesktopChannel::IsFrameCleared() const noexcept {
    if (!Running()) return true;
    const SectionLock lock(mutex_.get());
    if (lock.Abandoned()) {
        frame_->number = 0;
        return true;
    }
    return lock && frame_->number == 0;
}

std::optional<WinDesktopChannel::Frame> WinDesktopChannel::TakeLatest() {
    if (publisher_ || !Running()) return {};
    const SectionLock lock(mutex_.get());
    if (!lock) {
        if (lock.Abandoned()) frame_->number = 0;
        return {};
    }
    if (!frame_->number || frame_->number == last_frame_ || frame_->capture_qpc <= 0 ||
        !ValidSize(frame_->width, frame_->height)) return {};
    auto pixels = Nv12Frame::Create(frame_->width, frame_->height);
    std::memcpy(pixels->data.data(), frame_->pixels.data(), pixels->ContiguousSize());
    last_frame_ = frame_->number;
    return Frame{std::move(pixels), frame_->capture_qpc};
}

bool WinDesktopChannel::SetOptions(Options value) noexcept {
    if (publisher_ || !Running()) return false;
    auto& control = frame_->control;
    {
        const SectionLock lock(commands_mutex_.get(), 2);
        if (lock.Abandoned()) control.Reset();
        else if (!lock) return false;
        if (!Running()) return false;
        const bool missed_input = reset_pending_.exchange(false);
        if (value == control.options && !control.reset_input && !missed_input) return true;
        if (!value.input || missed_input) {
            control.inputs.Clear();
            control.reset_input |= control.options.input;
        }
        if (!value.microphone || !value.input) control.microphone.Clear();
        if (!value.speaker) control.speaker.Clear();
        if (!value.separate_cursor || !value.input) control.cursor_size = 0;
        value.microphone &= value.input;
        value.separate_cursor &= value.input;
        control.options = value;
    }
    return SetEvent(commands_ready_.get()) != FALSE;
}

void WinDesktopChannel::Submit(const InputPacket& packet) {
    // A local release can be generated without a network sequence number.
    if (packet.kind == InputKind::reset) QueueInput({}, false, true);
    else QueueInput(EncodeInput(packet), packet.kind == InputKind::move);
}

void WinDesktopChannel::Submit(InputCommand command) {
    QueueInput(EncodeInputCommand(command), false);
}

void WinDesktopChannel::QueueInput(std::span<const std::uint8_t> bytes, bool motion, bool reset) {
    if (publisher_ || (!reset && bytes.empty()) || bytes.size() > ConsoleInputFrame{}.bytes.size() || !Running()) return;
    auto& control = frame_->control;
    {
        const SectionLock lock(commands_mutex_.get(), 2);
        if (!lock) {
            if (lock.Abandoned()) control.Reset();
            if (!motion) reset_pending_ = true;
            return;
        }
        if (!Running() || !control.options.input) return;
        auto& inputs = control.inputs;
        const bool missed_input = reset_pending_.exchange(false);
        if (reset || missed_input || (!motion && inputs.Full())) {
            inputs.Clear();
            control.reset_input = true;
        }
        if (!reset) {
            const bool replace_motion = motion && inputs.size && inputs.Tail().motion;
            if (inputs.Full() && !replace_motion) return;
            auto& record = replace_motion ? inputs.Tail() : inputs.Push();
            std::memcpy(record.bytes.data(), bytes.data(), bytes.size());
            record.size = bytes.size();
            record.motion = motion;
        }
    }
    SetEvent(commands_ready_.get());
}

std::optional<WinDesktopChannel::ConsoleCommands> WinDesktopChannel::TakeCommands() {
    if (!publisher_ || !Running()) return {};
    auto& control = frame_->control;
    const SectionLock lock(commands_mutex_.get(), 2);
    if (lock.Abandoned()) control.Reset();
    else if (!lock) return {};
    if (!Running()) return {};
    ConsoleCommands commands{};
    commands.options = control.options;
    commands.reset_input = std::exchange(control.reset_input, false);
    while (control.inputs.size) {
        const auto& frame = control.inputs.Pop();
        if (frame.size > frame.bytes.size()) continue;
        const auto bytes = std::span(frame.bytes).first(frame.size);
        if (auto packet = DecodeInput(bytes)) commands.input.emplace_back(*packet);
        else if (auto command = DecodeInputCommand(bytes)) commands.input.emplace_back(std::move(*command));
    }
    while (control.microphone.size) commands.microphone.push_back(control.microphone.Pop());
    return commands;
}

bool WinDesktopChannel::WriteAudio(std::string_view audio) noexcept {
    if (!Running() || audio.empty() || audio.size() % audio_frame_bytes != 0 ||
        audio.size() > 8 * audio_frame_bytes) return false;
    auto& control = frame_->control;
    {
        const SectionLock lock(commands_mutex_.get(), 2);
        if (!lock) {
            if (lock.Abandoned()) control.Reset();
            return false;
        }
        if (!Running() || !(publisher_ ? control.options.speaker : control.options.microphone)) return false;
        auto& output = publisher_ ? control.speaker : control.microphone;
        for (std::size_t offset = 0; offset < audio.size(); offset += audio_frame_bytes) {
            std::memcpy(output.Push().data(), audio.data() + offset, audio_frame_bytes);
        }
    }
    return SetEvent(publisher_ ? ready_.get() : commands_ready_.get()) != FALSE;
}

bool WinDesktopChannel::PublishCursor(std::string_view cursor) noexcept {
    if (!publisher_ || cursor.empty() || cursor.size() > cursor_max_packet || !Running()) return false;
    auto& control = frame_->control;
    {
        const SectionLock lock(commands_mutex_.get(), 2);
        if (!lock) {
            if (lock.Abandoned()) control.Reset();
            return false;
        }
        if (!Running() || !control.options.separate_cursor) return false;
        std::memcpy(control.cursor.data(), cursor.data(), cursor.size());
        control.cursor_size = cursor.size();
    }
    return SetEvent(ready_.get()) != FALSE;
}

WinDesktopChannel::ConsoleUpdates WinDesktopChannel::TakeUpdates() {
    if (publisher_ || !Running()) return {};
    auto& control = frame_->control;
    const SectionLock lock(commands_mutex_.get(), 2);
    if (!lock) {
        if (lock.Abandoned()) control.Reset();
        return {};
    }
    if (!Running()) return {};
    ConsoleUpdates updates;
    while (control.speaker.size) updates.speaker.push_back(control.speaker.Pop());
    if (control.cursor_size && control.cursor_size <= control.cursor.size()) {
        updates.cursor.assign(control.cursor.data(), control.cursor_size);
    }
    control.cursor_size = 0;
    return updates;
}

} // namespace p2premote
