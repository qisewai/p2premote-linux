#include "plasma_virtual_desktop.h"

#include "pipewire_capture.h"
#include "plasma_cursor.h"
#include "plasma_input.h"
#include "zkde-screencast-client.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QStandardPaths>
#include <QThread>

#include <cerrno>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace p2premote::linux_host {
namespace {

constexpr auto width = "1920";
constexpr auto height = "1080";
constexpr std::uint64_t desktop_epoch = 1;

bool Running(QProcess& process) {
    return process.state() != QProcess::NotRunning && !process.waitForFinished(0);
}

bool StartProcess(QProcess& process, const QProcessEnvironment& environment, const char* executable,
    const QStringList& arguments = {}) {
    PrepareVirtualProcess(process, environment);
    process.setStandardOutputFile(QProcess::nullDevice());
    process.start(QStandardPaths::findExecutable(QString::fromLatin1(executable)), arguments);
    if (process.waitForStarted(2000)) return true;
    std::cerr << "[host] Could not start " << executable << ": " << process.errorString().toStdString() << '\n';
    return false;
}

bool WriteSessionLauncher(const QString& path) {
    static constexpr char script[] = R"(#!/bin/sh
set -eu
export QT_QPA_PLATFORM=wayland
if [ -n "${DISPLAY:-}" ]; then
    test -s "${XAUTHORITY:-}"
    dbus-update-activation-environment DISPLAY XAUTHORITY
fi
dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR QT_QPA_PLATFORM XDG_CURRENT_DESKTOP \
    XDG_CONFIG_HOME XDG_CACHE_HOME XDG_DATA_HOME XDG_STATE_HOME PIPEWIRE_RUNTIME_DIR
printf '%s\n' "$WAYLAND_DISPLAY" >"$XDG_RUNTIME_DIR/compositor-display"
exec plasmashell
)";
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner) &&
        file.write(script, sizeof(script) - 1) == sizeof(script) - 1 && file.flush();
}

template<class Predicate>
bool WaitUntil(Predicate predicate, int milliseconds) {
    QElapsedTimer timer;
    timer.start();
    do {
        if (predicate()) return true;
        QThread::msleep(20);
    } while (timer.elapsed() < milliseconds);
    return false;
}

int ConnectSocket(const QString& path) {
    const auto name = QFile::encodeName(path);
    sockaddr_un address{};
    if (name.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) return -1;
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, name.constData(), static_cast<std::size_t>(name.size()) + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return fd;
    close(fd);
    return -1;
}

class PlasmaScreenCast {
public:
    ~PlasmaScreenCast() {
        if (stream_) zkde_screencast_stream_unstable_v1_close(stream_);
        if (manager_) zkde_screencast_unstable_v1_destroy(manager_);
        if (output_) wl_output_destroy(output_);
        if (registry_) wl_registry_destroy(registry_);
        if (display_) {
            wl_display_flush(display_);
            wl_display_disconnect(display_);
        }
    }

    bool Start(const QString& socket_path) {
        // Connect by descriptor so WAYLAND_DISPLAY and WAYLAND_SOCKET from the console never apply.
        const int fd = ConnectSocket(socket_path);
        if (fd < 0) return false;
        display_ = wl_display_connect_to_fd(fd);
        if (!display_) return false;
        registry_ = wl_display_get_registry(display_);
        if (!registry_) return false;
        static const wl_registry_listener registry_events{
            [](void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t) {
                auto& self = *static_cast<PlasmaScreenCast*>(data);
                if (!self.output_ && std::strcmp(interface, wl_output_interface.name) == 0) {
                    self.output_ = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, 1));
                } else if (!self.manager_ && std::strcmp(interface, zkde_screencast_unstable_v1_interface.name) == 0) {
                    self.manager_ = static_cast<zkde_screencast_unstable_v1*>(
                        wl_registry_bind(registry, name, &zkde_screencast_unstable_v1_interface, 1));
                }
            },
            [](void*, wl_registry*, std::uint32_t) {}
        };
        wl_registry_add_listener(registry_, &registry_events, this);
        return true;
    }

    bool Dispatch() {
        if (failed_) return false;
        while (wl_display_prepare_read(display_) != 0) {
            if (wl_display_dispatch_pending(display_) < 0) return false;
        }
        const int flushed = wl_display_flush(display_);
        pollfd descriptor{wl_display_get_fd(display_), POLLIN, 0};
        if (flushed < 0 && errno != EAGAIN) {
            wl_display_cancel_read(display_);
            return false;
        }
        const int pending = poll(&descriptor, 1, 0);
        if (pending > 0 && (descriptor.revents & POLLIN)) {
            if (wl_display_read_events(display_) < 0 || wl_display_dispatch_pending(display_) < 0) return false;
        } else {
            wl_display_cancel_read(display_);
            if (pending > 0 || (pending < 0 && errno != EINTR)) return false;
        }
        if (!stream_ && manager_ && output_) {
            stream_ = zkde_screencast_unstable_v1_stream_output(manager_, output_,
                ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_METADATA);
            if (!stream_) return false;
            static const zkde_screencast_stream_unstable_v1_listener stream_events{
                [](void* data, zkde_screencast_stream_unstable_v1*) {
                    static_cast<PlasmaScreenCast*>(data)->failed_ = true;
                },
                [](void* data, zkde_screencast_stream_unstable_v1*, std::uint32_t node) {
                    static_cast<PlasmaScreenCast*>(data)->node_ = node;
                },
                [](void* data, zkde_screencast_stream_unstable_v1*, const char* error) {
                    std::cerr << "[host] KWin screen sharing failed: " << error << '\n';
                    static_cast<PlasmaScreenCast*>(data)->failed_ = true;
                }
            };
            zkde_screencast_stream_unstable_v1_add_listener(stream_, &stream_events, this);
        }
        return !failed_;
    }

    std::optional<std::uint32_t> Node() const noexcept { return node_; }

private:
    wl_display* display_{};
    wl_registry* registry_{};
    wl_output* output_{};
    zkde_screencast_unstable_v1* manager_{};
    zkde_screencast_stream_unstable_v1* stream_{};
    std::optional<std::uint32_t> node_;
    bool failed_{};
};

} // namespace

class PlasmaDesktop {
public:
    explicit PlasmaDesktop(const QString& directory)
        : target{DisplayServer::wayland, getuid(), {}, 0, directory.toStdString(), desktop_epoch, true} {}

    bool Start(const QString& directory, const QString& display, const QByteArray& bus_address) {
        if (!source.Start(directory + '/' + display)) return Fail("Could not connect to independent KWin");
        bool running = true;
        WaitUntil([&] { return !(running = source.Dispatch()) || source.Node().has_value(); }, 4000);
        if (!running || !source.Node()) return Fail("KWin did not create a PipeWire stream");
        if (!capture.Start(ConnectSocket(directory + "/pipewire-0"), *source.Node(), desktop_epoch)) {
            return Fail("Could not attach to independent PipeWire stream");
        }
        if (!input.Start(bus_address.constData())) return Fail("Could not connect to independent KWin input");
        WaitUntil([&] { return !(running = Poll()) || (frames.Acquire() && input.IsAvailable()); }, 5500);
        if (!running || !frames.Acquire() || !input.IsAvailable()) return Fail("Plasma desktop produced no video or input");
        state.store(DesktopSessionState::ready);
        return true;
    }

    bool Poll() {
        if (source.Dispatch() && input.Dispatch() && !capture.Failed()) return true;
        state.store(DesktopSessionState::revoked);
        return false;
    }

    const DesktopTarget target;
    LatestFrameSlot frames;
    PlasmaInput input;
    PlasmaCursor cursor;
    std::atomic<DesktopSessionState> state{DesktopSessionState::waiting_desktop};

private:
    static bool Fail(const char* message) {
        std::cerr << "[host] " << message << '\n';
        return false;
    }

    PlasmaScreenCast source;
    PipeWireCapture capture{frames, [this](const spa_meta& metadata) { cursor.Update(metadata); }};
};

namespace {

class PlasmaDesktopSession final : public DesktopSession, public InputSink {
public:
    explicit PlasmaDesktopSession(std::shared_ptr<PlasmaDesktop> desktop) : desktop_(std::move(desktop)) {}
    bool Start() override { return State() == DesktopSessionState::ready; }
    void Stop() noexcept override { ReleaseAll(); }
    bool WaitForActivity(std::chrono::microseconds timeout, std::stop_token stop) override {
        return desktop_->frames.Wait(timeout, stop);
    }
    std::optional<VideoFrameView> AcquireLatestFrame() override {
        auto frame = desktop_->frames.Acquire();
        if (!frame || State() != DesktopSessionState::ready) return {};
        frame->local_cursor = separate_cursor_.load();
        if (frame->local_cursor) {
            embedded_frame_.reset();
            return frame;
        }
        const auto cursor = desktop_->cursor.Read();
        if (!embedded_frame_ || embedded_frame_->sequence != frame->sequence || embedded_cursor_revision_ != cursor.revision) {
            embedded_frame_ = cursor.Composite(std::move(*frame));
            embedded_cursor_revision_ = cursor.revision;
        }
        return embedded_frame_;
    }
    bool IsFrameCurrent(const VideoFrameView& frame) const override {
        return State() == DesktopSessionState::ready && frame.desktop_epoch == desktop_epoch &&
            frame.local_cursor == separate_cursor_.load();
    }
    void SetSeparateCursor(bool enabled) override { separate_cursor_.store(enabled); }
    std::optional<CursorUpdate> PollCursor(bool force) override {
        if (!submitted_local_cursor_) return {};
        const auto cursor = desktop_->cursor.Read();
        const auto packet = cursor.Packet();
        if (!force && packet == last_cursor_packet_) return {};
        last_cursor_packet_ = packet;
        return CursorUpdate{last_cursor_packet_};
    }
    void MarkFrameSent(const VideoFrameView& frame) override { submitted_local_cursor_ = frame.local_cursor; }
    DesktopSessionState State() const override { return desktop_->state.load(); }
    DesktopTarget Target() const override {
        return State() == DesktopSessionState::ready ? desktop_->target : DesktopTarget{};
    }
    DesktopCapabilities Capabilities() const override { return {true, true, false, false}; }
    InputSink* Input() noexcept override { return this; }
    bool IsAvailable() const noexcept override { return desktop_->input.IsAvailable(); }
    void WakeDisplay() noexcept override {}
    void Apply(const InputPacket& packet) noexcept override {
        forwarded_input_ = true;
        desktop_->input.Apply(packet);
    }
    void ApplyCommand(const InputCommand& command) noexcept override {
        forwarded_input_ = true;
        desktop_->input.ApplyCommand(command);
    }
    void ReleaseAll() noexcept override {
        // Each listener clears its input even when it never acquired the shared control lease.
        if (std::exchange(forwarded_input_, false)) desktop_->input.ReleaseAll();
    }
    std::string Describe() const override { return "Independent Plasma (1920x1080)"; }

private:
    std::shared_ptr<PlasmaDesktop> desktop_;
    std::atomic_bool separate_cursor_{};
    std::optional<VideoFrameView> embedded_frame_;
    std::uint64_t embedded_cursor_revision_{};
    std::string last_cursor_packet_;
    bool submitted_local_cursor_{};
    bool forwarded_input_{};
};

} // namespace

PlasmaVirtualDesktop::PlasmaVirtualDesktop() : directory_(QDir::temp().filePath("p2premote-plasma.XXXXXX")) {}

PlasmaVirtualDesktop::~PlasmaVirtualDesktop() {
    desktop_.reset();
    StopVirtualProcess(compositor_);
    StopVirtualProcess(wireplumber_);
    StopVirtualProcess(pipewire_);
    StopVirtualProcess(bus_);
}

std::string_view PlasmaVirtualDesktop::Availability(std::string_view profile) {
    if (profile != "auto" && profile != "plasma") return "plasma_profile_required";
    if (QStandardPaths::findExecutable("kwin_wayland").isEmpty() ||
        QStandardPaths::findExecutable("plasmashell").isEmpty()) return "plasma_session_missing";
    if (QStandardPaths::findExecutable("dbus-daemon").isEmpty() ||
        QStandardPaths::findExecutable("dbus-update-activation-environment").isEmpty()) return "dbus_session_missing";
    if (QStandardPaths::findExecutable("pipewire").isEmpty() ||
        QStandardPaths::findExecutable("wireplumber").isEmpty()) return "pipewire_session_missing";
    return "ready";
}

bool PlasmaVirtualDesktop::Start(std::string_view profile) {
    if (Availability(profile) != "ready" || !directory_.isValid() || geteuid() == 0) return false;
    const auto path = directory_.path();
    const auto bus_socket = path + "/bus";
    const auto bus_address = QStringLiteral("unix:path=") + bus_socket;
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto& key : environment.keys()) {
        if (key.startsWith("QT_") || key.startsWith("PIPEWIRE_") || key.startsWith("WIREPLUMBER_") ||
            key.startsWith("KWIN_")) environment.remove(key);
    }
    for (const auto* key : {"DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "SESSION_MANAGER",
            "DBUS_SESSION_BUS_ADDRESS", "DBUS_STARTER_ADDRESS", "DBUS_STARTER_BUS_TYPE", "XDG_SESSION_ID",
            "XDG_SEAT", "XDG_VTNR", "LD_LIBRARY_PATH", "LD_PRELOAD", "P2PREMOTE_ACCESS_CODE"}) {
        environment.remove(QString::fromLatin1(key));
    }
    environment.insert("XDG_RUNTIME_DIR", path);
    environment.insert("XDG_CONFIG_HOME", path + "/config");
    environment.insert("XDG_CACHE_HOME", path + "/cache");
    environment.insert("XDG_DATA_HOME", path + "/data");
    environment.insert("XDG_STATE_HOME", path + "/state");
    environment.insert("XDG_SESSION_TYPE", "wayland");
    environment.insert("XDG_CURRENT_DESKTOP", "KDE");
    environment.insert("XDG_SESSION_DESKTOP", "KDE");
    environment.insert("DESKTOP_SESSION", "plasma");
    environment.insert("QT_QPA_PLATFORM", "wayland");
    environment.insert("PIPEWIRE_RUNTIME_DIR", path);

    if (!StartProcess(bus_, environment, "dbus-daemon", {"--session", "--nofork", "--address=" + bus_address}) ||
        !WaitUntil([&] { return QFile::exists(bus_socket); }, 2000)) return false;
    environment.insert("DBUS_SESSION_BUS_ADDRESS", bus_address);
    if (!StartProcess(pipewire_, environment, "pipewire") ||
        !WaitUntil([&] { return QFile::exists(path + "/pipewire-0"); }, 2000) ||
        !StartProcess(wireplumber_, environment, "wireplumber", {"--profile=policy"})) return false;
    const auto launcher = path + "/start-plasma";
    if (!WriteSessionLauncher(launcher)) return false;
    QStringList arguments{"--virtual", "--width", width, "--height", height, "--output-count", "1",
        "--no-global-shortcuts", "--no-kactivities", "--exit-with-session", launcher};
    // KDE's wrapper starts Xwayland with its own Xauthority cookie.
    const bool xwayland = !QStandardPaths::findExecutable("kwin_wayland_wrapper").isEmpty() &&
        !QStandardPaths::findExecutable("Xwayland").isEmpty();
    if (xwayland) arguments.append("--xwayland");
    else arguments.append({"--socket", "wayland-0"});
    if (!StartProcess(compositor_, environment, xwayland ? "kwin_wayland_wrapper" : "kwin_wayland", arguments)) return false;
    QByteArray display;
    if (!WaitUntil([&] {
            QFile file(path + "/compositor-display");
            if (!file.open(QIODevice::ReadOnly)) return false;
            const auto line = file.readLine(64);
            if (!line.endsWith('\n')) return false;
            display = line.trimmed();
            return true;
        }, 5000) || !display.startsWith("wayland-") || display.contains('/')) {
        std::cerr << "[host] Independent Plasma session did not announce a Wayland socket\n";
        return false;
    }
    desktop_ = std::make_shared<PlasmaDesktop>(path);
    return desktop_->Start(path, QString::fromUtf8(display), bus_address.toUtf8()) && Running();
}

std::unique_ptr<DesktopSession> PlasmaVirtualDesktop::CreateSession() const {
    return desktop_ ? std::make_unique<PlasmaDesktopSession>(desktop_) : nullptr;
}

bool PlasmaVirtualDesktop::Running() {
    return desktop_ && linux_host::Running(bus_) && linux_host::Running(pipewire_) &&
        linux_host::Running(wireplumber_) && linux_host::Running(compositor_) && desktop_->Poll();
}

} // namespace p2premote::linux_host
