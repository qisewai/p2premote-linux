#include "kms_desktop_session.h"

#include "kms_ipc.h"
#include "latest_frame_slot.h"

#include <array>
#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <grp.h>
#include <iostream>
#include <poll.h>
#include <pwd.h>
#include <spawn.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <thread>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

class File {
public:
    explicit File(int fd = -1) : fd_(fd) {}
    ~File() { if (fd_ >= 0) close(fd_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    int Get() const { return fd_; }
    int Release() { return std::exchange(fd_, -1); }

private:
    int fd_;
};

int OpenHelper() {
    std::error_code error;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) return -1;
    struct stat directory{};
    if (stat(executable.parent_path().c_str(), &directory) != 0 || directory.st_uid != 0 ||
        (directory.st_mode & 0022)) return -1;
    File helper(open((executable.parent_path() / "p2premote_kms_helper").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat attributes{};
    if (helper.Get() < 0 || fstat(helper.Get(), &attributes) < 0 ||
        attributes.st_uid != 0 || !S_ISREG(attributes.st_mode) || (attributes.st_mode & 0022)) return -1;
    return helper.Release();
}

[[noreturn]] void RunHelper(int executable, char* const args[], pid_t parent) {
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(126);
    char path[] = "PATH=/usr/bin:/bin";
    char* env[]{path, nullptr};
    fexecve(executable, args, env);
    _exit(127);
}

int WaitForHelper(pid_t pid) {
    int status{};
    pid_t result{};
    do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
    return result == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

bool AuthorizedUser(std::uint32_t uid) {
    if (const char* sudo_uid = std::getenv("SUDO_UID")) {
        const std::string_view text(sudo_uid);
        std::uint32_t parsed{};
        const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
        return result.ec == std::errc{} && result.ptr == text.data() + text.size() && parsed == uid;
    }
    return getuid() == 0;
}

bool DropToDesktopUser(std::uint32_t uid) {
    const auto* account = getpwuid(uid);
    if (!account || uid == 0) return false;
    return setenv("HOME", account->pw_dir, 1) == 0 &&
        setenv("USER", account->pw_name, 1) == 0 &&
        setenv("LOGNAME", account->pw_name, 1) == 0 &&
        setgroups(0, nullptr) == 0 && setresgid(account->pw_gid, account->pw_gid, account->pw_gid) == 0 &&
        setresuid(uid, uid, uid) == 0 && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0;
}

int WakeMutterDisplayAsUser(std::uint32_t uid) {
    if (!uid || geteuid() != uid) return 1;
    const auto target = ActiveUserDesktop();
    if (!target || target->uid != uid || target->server != DisplayServer::wayland) return 1;
    sd_bus* connection{};
    if (sd_bus_new(&connection) < 0) return 1;
    const std::unique_ptr<sd_bus, decltype(&sd_bus_unref)> bus(connection, sd_bus_unref);
    const auto address = "unix:path=" + target->runtime_dir + "/bus";
    if (sd_bus_set_address(connection, address.c_str()) < 0 || sd_bus_set_bus_client(connection, 1) < 0 ||
        sd_bus_set_method_call_timeout(connection, 300'000) < 0 || sd_bus_start(connection) < 0) return 1;
    return sd_bus_set_property(connection, "org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
        "org.gnome.Mutter.DisplayConfig", "PowerSaveMode", nullptr, "i", 0) < 0;
}

void WakeMutterDisplay(std::uint32_t uid) {
    if (geteuid() != 0) {
        WakeMutterDisplayAsUser(uid);
        return;
    }
    // The existing system service retains its credentials. Talk to the
    // compositor bus in a brief subprocess running as the console owner.
    std::array<char, 16384> buffer{};
    struct passwd account{};
    struct passwd* found{};
    std::error_code error;
    auto executable = std::filesystem::read_symlink("/proc/self/exe", error).string();
    if (error || getpwuid_r(uid, &account, buffer.data(), buffer.size(), &found) != 0 || !found) return;
    std::array<std::string, 8> command{"/usr/bin/setpriv", "--reuid=" + std::to_string(uid),
        "--regid=" + std::to_string(account.pw_gid), "--clear-groups", "--no-new-privs", "--",
        std::move(executable), "--wake-kms-display"};
    std::array<char*, 9> args{};
    for (std::size_t i = 0; i < command.size(); ++i) args[i] = command[i].data();
    char* env[]{nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return;
    pid_t child{};
    const bool started = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
        posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1) == 0 &&
        posix_spawn(&child, args[0], &actions, nullptr, args.data(), env) == 0;
    posix_spawn_file_actions_destroy(&actions);
    if (started) WaitForHelper(child);
}

class KmsDesktopSession final : public DesktopSession, public InputSink {
public:
    KmsDesktopSession(int frames, int input, pid_t child, DesktopTarget login)
        : frames_fd_(frames), input_fd_(input), child_(child), login_(std::move(login)) {}
    ~KmsDesktopSession() override { Stop(); }

    bool Start() override {
        worker_ = std::jthread([this] { ReadFrames(); });
        return true;
    }

    void Stop() noexcept override {
        if (!child_) return;
        ReleaseAll();
        shutdown(frames_fd_.Get(), SHUT_RDWR);
        shutdown(input_fd_.Get(), SHUT_RDWR);
        if (worker_.joinable()) worker_.join();
        WaitForHelper(std::exchange(child_, 0));
    }

    bool WaitForActivity(std::chrono::microseconds timeout, std::stop_token stop) override { return latest_.Wait(timeout, stop); }
    std::optional<VideoFrameView> AcquireLatestFrame() override { return latest_.Acquire(); }
    bool IsFrameCurrent(const VideoFrameView& frame) const override { return Epoch() == frame.desktop_epoch; }
    void SetSeparateCursor(bool enabled) override {
        Send({enabled ? kms::ControlKind::separate_cursor : kms::ControlKind::embed_cursor});
    }
    std::optional<CursorUpdate> PollCursor(bool force) override {
        if (!submitted_epoch_ || submitted_epoch_ != Epoch()) return {};
        if (!force && reported_local_cursor_ == submitted_local_cursor_) return {};
        reported_local_cursor_ = submitted_local_cursor_;
        // The DRM cursor plane does not provide a portable hotspot. Use the
        // viewer's native arrow when the cursor was removed from the video.
        return CursorUpdate{submitted_local_cursor_ ? "CA" : "C"};
    }
    void MarkFrameSent(const VideoFrameView& frame) override {
        submitted_epoch_ = frame.desktop_epoch;
        submitted_local_cursor_ = frame.local_cursor;
    }
    DesktopSessionState State() const override {
        if (!alive_.load()) return DesktopSessionState::revoked;
        return Epoch() ? DesktopSessionState::ready : DesktopSessionState::waiting_desktop;
    }
    DesktopTarget Target() const override {
        const auto state = capture_state_.load();
        return {DisplayServer::kms_console, login_.uid, {}, 0, {}, state >> 1, (state & 1) != 0};
    }
    const DesktopTarget* BoundLogin() const noexcept override { return &login_; }
    DesktopCapabilities Capabilities() const override { return {true, IsAvailable(), false, true}; }
    InputSink* Input() noexcept override { return this; }
    std::string Describe() const override { return "DRM/KMS console"; }
    bool IsAvailable() const noexcept override { return alive_.load(); }

    void WakeDisplay() noexcept override {
        if (Epoch()) return;
        Send({kms::ControlKind::wake});
        wake_requested_.store(true);
    }
    void ReleaseAll() noexcept override { Send({kms::ControlKind::reset}); }
    void Apply(const InputPacket& packet) noexcept override {
        Send({kms::ControlKind::input, EncodeInput(packet), Epoch()});
    }
    void ApplyCommand(const InputCommand& command) noexcept override {
        try {
            auto bytes = EncodeInputCommand(command);
            if (!bytes.empty()) Send({kms::ControlKind::command, {}, Epoch()}, bytes);
        } catch (...) {}
    }
    void SetKeyboardLocks(bool caps, bool num) noexcept override {
        const auto state = capture_state_.load();
        if (state & 1) Send({kms::ControlKind::keyboard_locks, {caps, num}, state >> 1});
    }

private:
    std::uint64_t Epoch() const noexcept { return capture_state_.load() >> 1; }

    void Send(kms::Control control, std::span<std::uint8_t> command = {}) noexcept {
        iovec payload[]{{&control, sizeof(control)}, {command.data(), command.size()}};
        msghdr message{};
        message.msg_iov = payload;
        message.msg_iovlen = command.empty() ? 1 : 2;
        ssize_t n;
        do { n = sendmsg(input_fd_.Get(), &message, MSG_DONTWAIT | MSG_NOSIGNAL); }
        while (n < 0 && errno == EINTR);
        if (n != static_cast<ssize_t>(sizeof(control) + command.size())) shutdown(input_fd_.Get(), SHUT_RDWR);
    }

    void ReadFrames() noexcept {
        using namespace std::chrono_literals;
        try {
            std::uint64_t sequence{};
            auto next_wake = std::chrono::steady_clock::now();
            for (;;) {
                const auto now = std::chrono::steady_clock::now();
                if (!Epoch() && now >= next_wake && wake_requested_.exchange(false)) {
                    next_wake = now + 1s;
                    WakeMutterDisplay(login_.uid);
                }
                pollfd incoming{frames_fd_.Get(), POLLIN, 0};
                const int result = poll(&incoming, 1, 100);
                if (!result || (result < 0 && errno == EINTR)) continue;
                kms::FrameHeader header;
                if (result < 0 || !kms::Read(frames_fd_.Get(), &header, sizeof(header))) break;
                if (header.kind == kms::FrameKind::unavailable) {
                    capture_state_.store(0);
                    latest_.Clear();
                    continue;
                }
                const bool nv12 = header.kind == kms::FrameKind::nv12_image ||
                    header.kind == kms::FrameKind::nv12_image_with_local_cursor;
                const bool local_cursor = header.kind == kms::FrameKind::image_with_local_cursor ||
                    header.kind == kms::FrameKind::nv12_image_with_local_cursor;
                if ((!nv12 && !local_cursor && header.kind != kms::FrameKind::image) ||
                    !header.epoch || (header.epoch >> 63) || header.unlocked > 1 ||
                    header.width < 64 || header.height < 64 ||
                    header.width > kms::max_width || header.height > kms::max_height ||
                    (nv12 && ((header.width & 1) || (header.height & 1)))) break;
                const auto luma_size = std::size_t{header.width} * header.height;
                const auto payload_size = nv12 ? luma_size + luma_size / 2 : luma_size * 4;
                auto storage = std::make_shared<std::vector<std::uint8_t>>(payload_size);
                if (!kms::Read(frames_fd_.Get(), storage->data(), storage->size())) break;
                const auto time = std::chrono::steady_clock::now().time_since_epoch();
                wake_requested_.store(false);
                capture_state_.store((header.epoch << 1) | header.unlocked);
                const auto stride = static_cast<int>(header.width);
                latest_.Push({stride, static_cast<int>(header.height), nv12 ? VideoPixelFormat::nv12 : VideoPixelFormat::bgrx32,
                    storage->data(), nv12 ? stride : stride * 4, nv12 ? storage->data() + luma_size : nullptr,
                    nv12 ? stride : 0, ++sequence,
                    std::chrono::duration_cast<std::chrono::microseconds>(time).count(), storage, header.epoch, local_cursor, true});
            }
        } catch (...) {}
        capture_state_.store(0);
        alive_.store(false);
        latest_.Clear();
        shutdown(input_fd_.Get(), SHUT_RDWR);
    }

    File frames_fd_;
    File input_fd_;
    pid_t child_;
    const DesktopTarget login_;
    // A single snapshot keeps the capture generation and lock state together.
    std::atomic_uint64_t capture_state_{};
    std::atomic_bool alive_{true};
    std::atomic_bool wake_requested_{};
    LatestFrameSlot latest_;
    std::uint64_t submitted_epoch_{};
    bool submitted_local_cursor_{};
    std::optional<bool> reported_local_cursor_;
    std::jthread worker_;
};

} // namespace

int RunKmsDisplayWake() { return WakeMutterDisplayAsUser(geteuid()); }

std::string_view ProbeKmsDesktop(bool desktop_available) {
    if (geteuid() != 0) return "kms_admin_required";
    const File helper(OpenHelper());
    if (helper.Get() < 0) return "kms_helper_unavailable";
    if (!desktop_available) return "kms_session_or_input_unavailable";
    char name[] = "p2premote_kms_helper";
    char probe[] = "--probe";
    char* args[]{name, probe, nullptr};
    const auto parent = getpid();
    const pid_t child = fork();
    if (child == 0) RunHelper(helper.Get(), args, parent);
    if (child < 0) return "kms_helper_unavailable";
    return WaitForHelper(child) == 0 ? "ready" : "kms_output_unavailable";
}

std::unique_ptr<DesktopSession> OpenKmsDesktop(unsigned fps, bool system_service) {
    if (geteuid() != 0) {
        std::cerr << "[kms] Run the explicit KMS launcher with administrator authorization\n";
        return {};
    }
    const auto target = ActiveUserDesktop();
    if (!target || target->server != DisplayServer::wayland || (!system_service && !AuthorizedUser(target->uid))) {
        std::cerr << "[kms] The authorized desktop user must own the active Wayland session\n";
        return {};
    }
    const File helper(OpenHelper());
    if (helper.Get() < 0) {
        std::cerr << "[kms] The administrator-owned KMS helper is unavailable\n";
        return {};
    }

    int frames[2]{};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, frames) != 0) return {};
    File frame_parent(frames[0]), frame_child(frames[1]);
    int input[2]{};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, input) != 0) return {};
    File input_parent(input[0]), input_child(input[1]);

    char name[] = "p2premote_kms_helper";
    auto frames_fd = std::to_string(frame_child.Get());
    auto input_fd = std::to_string(input_child.Get());
    auto uid = std::to_string(target->uid);
    auto rate = std::to_string(fps);
    auto session = target->session_id;
    char* args[]{name, frames_fd.data(), input_fd.data(), uid.data(), rate.data(), session.data(), nullptr};
    const auto parent = getpid();
    const pid_t child = fork();
    if (child == 0) {
        if (fcntl(frame_child.Get(), F_SETFD, 0) < 0 || fcntl(input_child.Get(), F_SETFD, 0) < 0) _exit(126);
        RunHelper(helper.Get(), args, parent);
    }
    if (child < 0) return {};
    close(frame_child.Release());
    close(input_child.Release());

    auto desktop = std::make_unique<KmsDesktopSession>(frame_parent.Release(), input_parent.Release(), child, *target);
    pollfd ready{frames[0], POLLIN, 0};
    kms::FrameHeader greeting;
    if (poll(&ready, 1, 5000) <= 0 || !kms::Read(frames[0], &greeting, sizeof(greeting)) ||
        greeting.kind != kms::FrameKind::ready) {
        std::cerr << "[kms] The console helper did not start\n";
        kill(child, SIGTERM);
        return {};
    }
    if (!system_service && !DropToDesktopUser(target->uid)) {
        std::cerr << "[kms] Could not drop network host privileges\n";
        return {};
    }
    return desktop;
}

} // namespace p2premote::linux_host
