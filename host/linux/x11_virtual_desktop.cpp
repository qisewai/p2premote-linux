#include "x11_virtual_desktop.h"
#include "linux_key_map.h"
#include "x11_desktop_session.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QLibrary>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QStandardPaths>

#include <X11/Xauth.h>
#include <xcb/xcb.h>
#include <xcb/xtest.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <p2premote/input_state.h>

namespace p2premote::linux_host {
namespace {

class XTestInput final : public InputSink {
public:
    explicit XTestInput(const ActiveXorgTarget& target) {
        auto* extension = reinterpret_cast<xcb_extension_t*>(library_.resolve("xcb_test_id"));
        fake_input_ = reinterpret_cast<decltype(fake_input_)>(library_.resolve("xcb_test_fake_input"));
        if (!extension || !fake_input_) return;
        int screen_index{};
        connection_.reset(ConnectX11(target, screen_index));
        if (!connection_ || xcb_connection_has_error(connection_.get()) ||
            !xcb_get_extension_data(connection_.get(), extension)->present) return;
        const auto* setup = xcb_get_setup(connection_.get());
        auto screen = xcb_setup_roots_iterator(setup);
        while (screen.rem && screen_index-- > 0) xcb_screen_next(&screen);
        if (!screen.rem) return;
        root_ = screen.data->root;
        min_keycode_ = setup->min_keycode;
        max_keycode_ = setup->max_keycode;
    }

    bool IsAvailable() const noexcept override {
        return root_ && !xcb_connection_has_error(connection_.get());
    }
    std::string Describe() const override { return "XTEST"; }
    void WakeDisplay() noexcept override {}
    void ApplyCommand(const InputCommand&) noexcept override {}

    void ReleaseAll() noexcept override {
        if (IsAvailable()) {
            pressed_.ReleaseKeys([this](auto key) {
                Fake(XCB_KEY_RELEASE, key);
                return true;
            });
            pressed_.ReleaseButtons([this](auto button) {
                Fake(XCB_BUTTON_RELEASE, button);
                return true;
            });
            xcb_flush(connection_.get());
        }
        pressed_.Clear();
        wheel_delta_ = 0;
    }

    void Apply(const InputPacket& packet) noexcept override {
        if (!IsAvailable()) return;
        switch (packet.kind) {
        case InputKind::move:
            Move(packet);
            break;
        case InputKind::button_down:
        case InputKind::button_up: {
            const auto button = Button(packet.code);
            if (button) {
                const bool down = packet.kind == InputKind::button_down;
                if (Move(packet) || !down) {
                    Fake(down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, button);
                    pressed_.buttons.set(button, down);
                }
            }
            break;
        }
        case InputKind::wheel: {
            wheel_delta_ += static_cast<std::int16_t>(packet.code);
            const int steps = wheel_delta_ / 120;
            wheel_delta_ %= 120;
            const auto button = steps > 0 ? 4 : 5;
            for (int i = 0; i < std::abs(steps); ++i) {
                Fake(XCB_BUTTON_PRESS, button);
                Fake(XCB_BUTTON_RELEASE, button);
            }
            break;
        }
        case InputKind::key_down:
        case InputKind::key_up: {
            const auto key = Ps2ScancodeToLinuxKey(packet.code);
            // Xvfb uses XKB's evdev keycodes, which are offset by eight.
            if (key && key + 8 >= min_keycode_ && key + 8 <= max_keycode_) {
                const auto keycode = key + 8;
                const bool down = packet.kind == InputKind::key_down;
                Fake(down ? XCB_KEY_PRESS : XCB_KEY_RELEASE, keycode);
                pressed_.keys.set(keycode, down);
            }
            break;
        }
        case InputKind::reset:
            ReleaseAll();
            return;
        default:
            return;
        }
        xcb_flush(connection_.get());
    }

private:
    static std::uint8_t Button(std::uint16_t code) noexcept {
        switch (static_cast<InputButton>(code)) {
        case InputButton::left: return 1;
        case InputButton::middle: return 2;
        case InputButton::right: return 3;
        }
        return 0;
    }

    void Fake(std::uint8_t type, std::uint8_t detail) noexcept {
        fake_input_(connection_.get(), type, detail, XCB_CURRENT_TIME, root_, 0, 0, 0);
    }

    bool Move(const InputPacket& packet) noexcept {
        auto* connection = connection_.get();
        const std::unique_ptr<xcb_get_geometry_reply_t, decltype(&std::free)> geometry(
            xcb_get_geometry_reply(connection, xcb_get_geometry(connection, root_), nullptr), &std::free);
        if (!geometry || !geometry->width || !geometry->height) return false;
        const auto x = std::uint32_t{packet.x} * (geometry->width - 1) / 65535;
        const auto y = std::uint32_t{packet.y} * (geometry->height - 1) / 65535;
        fake_input_(connection, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, root_, x, y, 0);
        return true;
    }

    QLibrary library_{"xcb-xtest", 0};
    decltype(&xcb_test_fake_input) fake_input_{};
    std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> connection_{nullptr, &xcb_disconnect};
    xcb_window_t root_{};
    int min_keycode_{}, max_keycode_{};
    PressedInput<256> pressed_;
    int wheel_delta_{};
};

bool WriteAuthority(const QString& path) {
    const int fd = open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const std::unique_ptr<FILE, decltype(&fclose)> file(fdopen(fd, "wb"), &fclose);
    if (!file) {
        close(fd);
        return false;
    }
    std::array<std::uint32_t, 4> cookie;
    QRandomGenerator::system()->fillRange(cookie.data(), cookie.size());
    char protocol[] = "MIT-MAGIC-COOKIE-1";
    // The server allocates its display number after it opens this private cookie.
    Xauth auth{FamilyWild, 0, nullptr, 0, nullptr, sizeof(protocol) - 1, protocol,
        sizeof(cookie), reinterpret_cast<char*>(cookie.data())};
    return XauWriteAuth(file.get(), &auth) && fflush(file.get()) == 0;
}

QByteArray UbuntuSessionProfile() {
    QFile source(QStringLiteral("/usr/share/gnome-session/sessions/ubuntu.session"));
    if (!source.open(QIODevice::ReadOnly)) return {};
    auto lines = source.readAll().split('\n');
    for (auto& line : lines) {
        const QByteArray prefix("RequiredComponents=");
        if (!line.startsWith(prefix)) continue;
        auto components = line.sliced(prefix.size()).trimmed().split(';');
        if (!components.contains("org.gnome.Shell")) return {};
        // Avoid asking the user to register a color device for the virtual output.
        components.removeAll("org.gnome.SettingsDaemon.Color");
        line = prefix + components.join(';');
        return lines.join('\n');
    }
    return {};
}

bool SupportsBuiltinSession(const QString& gnome) {
    if (gnome.isEmpty()) return false;
    QProcess check;
    check.start(gnome, {QStringLiteral("--help")});
    if (!check.waitForFinished(2000)) {
        check.kill();
        check.waitForFinished(500);
        return false;
    }
    return check.exitCode() == 0 && check.readAllStandardOutput().contains("--builtin");
}

bool PrepareUbuntuProfile(const QString& config, const QByteArray& session) {
    QDir dir(config);
    if (!dir.mkpath(QStringLiteral("gnome-session/sessions")) || !dir.mkpath(QStringLiteral("autostart"))) {
        return false;
    }
    QFile profile(dir.filePath(QStringLiteral("gnome-session/sessions/p2premote-ubuntu.session")));
    if (!profile.open(QIODevice::WriteOnly | QIODevice::NewOnly) || profile.write(session) != session.size()) return false;
    QFile color(dir.filePath(QStringLiteral("autostart/org.gnome.SettingsDaemon.Color.desktop")));
    const QByteArray skip_color("[Desktop Entry]\nType=Application\nName=Color\nHidden=true\n");
    return color.open(QIODevice::WriteOnly | QIODevice::NewOnly) && color.write(skip_color) == skip_color.size() &&
        profile.flush() && color.flush();
}

struct DesktopProfile {
    std::string_view name;
    QString executable;
    QByteArray ubuntu_session;
};

std::optional<DesktopProfile> SelectProfile(std::string_view requested) {
    struct Candidate { std::string_view name; const char* program; };
    constexpr Candidate candidates[]{{"ubuntu", "gnome-session"}, {"ukui", "ukui-session"},
        {"xfce", "xfce4-session"}};
    for (const auto& candidate : candidates) {
        if (requested != "auto" && requested != candidate.name) continue;
        auto executable = QStandardPaths::findExecutable(QString::fromLatin1(candidate.program));
        if (executable.isEmpty()) continue;
        QByteArray ubuntu_session;
        if (candidate.name == "ubuntu") {
            ubuntu_session = UbuntuSessionProfile();
            if (ubuntu_session.isEmpty() || !SupportsBuiltinSession(executable)) continue;
        } else if (candidate.name == "ukui" &&
            (QStandardPaths::findExecutable("ukui-panel").isEmpty() ||
                QStandardPaths::findExecutable("peony-qt-desktop").isEmpty())) {
            continue;
        }
        return DesktopProfile{candidate.name, std::move(executable), std::move(ubuntu_session)};
    }
    return std::nullopt;
}

std::string_view RuntimeAvailability() {
    if (geteuid() == 0 || geteuid() != getuid()) return "run_as_desktop_user";
    if (QStandardPaths::findExecutable("Xvfb").isEmpty()) return "xvfb_missing";
    if (QStandardPaths::findExecutable("dbus-run-session").isEmpty()) return "dbus_run_session_missing";
    if (!QLibrary("xcb-xtest", 0).load()) return "xtest_library_missing";
    return "ready";
}

} // namespace

X11VirtualDesktop::~X11VirtualDesktop() {
    StopVirtualProcess(desktop_);
    StopVirtualProcess(server_);
}

std::string_view X11VirtualDesktop::Availability(std::string_view profile) {
    if (profile == "plasma") return "x11_profile_required";
    if (const auto runtime = RuntimeAvailability(); runtime != "ready") return runtime;
    if (SelectProfile(profile)) return "ready";
    if (profile == "ubuntu") return "ubuntu_session_missing";
    if (profile == "ukui") return "ukui_session_missing";
    return "xfce_session_missing";
}

bool X11VirtualDesktop::Start(std::string_view profile) {
    const auto availability = RuntimeAvailability();
    if (availability != "ready") {
        std::cerr << "[host] Independent X11 desktop: " << availability << '\n';
        return false;
    }
    const auto selected = SelectProfile(profile);
    if (!selected) {
        std::cerr << "[host] Independent X11 desktop: compatible desktop session not found\n";
        return false;
    }
    const auto authority = directory_.filePath("Xauthority");
    if (!directory_.isValid() || !WriteAuthority(authority)) {
        std::cerr << "[host] Could not prepare the independent X11 desktop directory\n";
        return false;
    }
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const char* name : {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS",
            "SESSION_MANAGER", "XDG_SESSION_ID", "XDG_SEAT", "XDG_VTNR", "GNOME_SHELL_SESSION_MODE",
            "P2PREMOTE_ACCESS_CODE"}) {
        environment.remove(name);
    }
    environment.insert("XDG_RUNTIME_DIR", directory_.path());
    environment.insert("XDG_CONFIG_HOME", directory_.filePath("config"));
    environment.insert("XDG_CACHE_HOME", directory_.filePath("cache"));
    if (selected->name == "ubuntu" &&
        !PrepareUbuntuProfile(environment.value("XDG_CONFIG_HOME"), selected->ubuntu_session)) {
        std::cerr << "[host] Could not create the private Ubuntu session profile\n";
        return false;
    }

    PrepareVirtualProcess(server_, environment);
    server_.start(QStandardPaths::findExecutable("Xvfb"), {"-displayfd", "1", "-screen", "0",
        "1920x1080x24", "-auth", authority, "-nolisten", "tcp", "-noreset", "-s", "0"});
    if (!server_.waitForStarted(5000)) return false;

    QByteArray response;
    QDeadlineTimer deadline(5000);
    while (!response.contains('\n') && response.size() < 32 && !deadline.hasExpired()) {
        if (!server_.waitForReadyRead(static_cast<int>(deadline.remainingTime()))) break;
        response += server_.readAllStandardOutput();
    }
    const auto number = response.trimmed();
    if (!response.endsWith('\n') || number.isEmpty() || number.size() > 5 ||
        !std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; }) ||
        server_.state() != QProcess::Running) {
        std::cerr << "[host] Xvfb did not announce its display\n";
        return false;
    }

    const auto display = QStringLiteral(":") + QString::fromLatin1(number);
    ActiveXorgTarget target{static_cast<int>(server_.processId()), getuid(), display.toStdString(),
        QFile::encodeName(authority).toStdString(), 0};
    if (!XTestInput(target).IsAvailable()) {
        std::cerr << "[host] XTEST unavailable on the independent X11 display\n";
        return false;
    }

    environment.insert("DISPLAY", display);
    environment.insert("XAUTHORITY", authority);
    environment.insert("XDG_SESSION_TYPE", "x11");
    environment.insert("GDK_BACKEND", "x11");
    environment.insert("QT_QPA_PLATFORM", "xcb");
    QStringList desktop_arguments{"--", selected->executable};
    if (selected->name == "ubuntu") {
        environment.insert("GNOME_SHELL_SESSION_MODE", "ubuntu");
        environment.insert("XDG_CURRENT_DESKTOP", "ubuntu:GNOME");
        environment.insert("XDG_SESSION_DESKTOP", "ubuntu");
        environment.insert("DESKTOP_SESSION", "ubuntu");
        environment.insert("LIBGL_ALWAYS_SOFTWARE", "1");
        desktop_arguments.append({"--builtin", "--session=p2premote-ubuntu", "--failsafe"});
    } else if (selected->name == "ukui") {
        environment.insert("XDG_CURRENT_DESKTOP", "UKUI");
        environment.insert("XDG_SESSION_DESKTOP", "ukui");
        environment.insert("DESKTOP_SESSION", "ukui");
        // Xvfb supplies no hardware compositor for the independent display.
        environment.insert("KWIN_COMPOSE", "N");
        environment.insert("QT_QUICK_BACKEND", "software");
    } else {
        environment.insert("XDG_CURRENT_DESKTOP", "XFCE");
        environment.insert("XDG_SESSION_DESKTOP", "xfce");
        environment.insert("DESKTOP_SESSION", "xfce");
    }
    PrepareVirtualProcess(desktop_, environment);
    desktop_.setStandardOutputFile(QProcess::nullDevice());
    desktop_.start(QStandardPaths::findExecutable("dbus-run-session"), desktop_arguments);
    if (!desktop_.waitForStarted(5000)) return false;
    std::cout << "[host] Independent X11 desktop on " << target.display << " (1920x1080)\n" << std::flush;
    profile_ = selected->name;
    target_ = std::move(target);
    return true;
}

std::unique_ptr<DesktopSession> X11VirtualDesktop::CreateSession() const {
    if (!target_) return {};
    auto input = std::make_unique<XTestInput>(*target_);
    if (!input->IsAvailable()) return {};
    return std::make_unique<X11DesktopSession>(*target_, std::move(input));
}

bool X11VirtualDesktop::Running() {
    return server_.state() == QProcess::Running && !server_.waitForFinished(0) &&
        desktop_.state() == QProcess::Running && !desktop_.waitForFinished(0);
}

} // namespace p2premote::linux_host
