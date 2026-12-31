#include "cloud_host.h"
#include <utility>
#include "host_session.h"
#include "service_support.h"
#include <p2premote/lan_device.h>
#include "backend_factory.h"
#include "virtual_desktop.h"
#include <p2premote/machine_auth.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxyFactory>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QSysInfo>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

volatile std::sig_atomic_t stopping = 0;

} // namespace

int RunVirtualDesktop(int argc, char** argv, HostConfig config, std::string_view profile, bool controlled) {
    std::signal(SIGINT, [](int) { stopping = 1; });
    std::signal(SIGTERM, [](int) { stopping = 1; });
    QCoreApplication app(argc, argv);
    config.backend = SelectVirtualBackend(config.backend, profile);
    const auto availability = VirtualDesktopAvailability(config.backend, profile);
    if (availability != "ready") {
        std::cerr << "[host] Independent desktop: " << availability << '\n';
        return 1;
    }
    auto desktop = CreateVirtualDesktop(config.backend);
    if (!desktop || !desktop->Start(profile)) return 1;
    LinuxHostSession lan(config, desktop->CreateSession());
    if (!lan.Valid() || !desktop->Running()) return 1;

    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    input.setEnabled(controlled);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
        char buffer[4096]{};
        const auto size = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (size < 0 && errno == EINTR) return;
        if (size <= 0) {
            input.setEnabled(false);
            app.exit(size == 0 ? 0 : 1);
            return;
        }
    });

    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &app, [&] {
        if (stopping) app.quit();
        else if (!desktop->Running()) {
            std::cerr << "[host] Independent desktop ended\n";
            app.exit(1);
        }
    });
    poll.start(250);
    std::cout << "P2PREMOTE_VIRTUAL_DESKTOP_READY " << desktop->Profile() << '\n' << std::flush;
    const auto result = app.exec();
    return result;
}

int RunSystemService(int argc, char** argv, HostConfig lan_base) {
    lan_base.system_service = true;
    if (const char* logs = std::getenv("LOGS_DIRECTORY"); logs && *logs) {
        lan_base.log_dir = logs;
    } else {
        char temp_logs[] = "/tmp/p2premote-minirtc.XXXXXX";
        if (mkdtemp(temp_logs)) lan_base.log_dir = temp_logs;
        else {
            std::cerr << "[host] Could not create a private MiniRTC log directory\n";
            return 1;
        }
    }

    HostConfig lan_cfg = lan_base;
    if (!LoadServiceConfig(lan_cfg)) {
        std::cerr << "[host] Could not read the protected P2P Remote LAN configuration\n";
        return 1;
    }
    const bool lan_configured = !lan_cfg.access_code.empty();

    HostConfig shared_code;
    bool code_saved{};
    if (!LoadConnectionCode(shared_code, code_saved)) {
        std::cerr << "[host] Could not read the protected connection code\n";
        return 1;
    }
    if (!code_saved) {
        if (ValidMachineCode(lan_cfg.access_code)) {
            shared_code.access_code = lan_cfg.access_code;
            shared_code.lan_code_expires_at = lan_cfg.lan_code_expires_at;
        }
        if (!shared_code.access_code.empty() && !PersistMigratedConnectionCode(shared_code)) {
            if (!LoadConnectionCode(shared_code, code_saved) || !code_saved) {
                std::cerr << "[host] Could not persist the shared connection code\n";
                return 1;
            }
        }
    }
    if (!shared_code.access_code.empty()) {
        lan_cfg.access_code = lan_configured ? shared_code.access_code : std::string{};
        lan_cfg.lan_code_expires_at = shared_code.lan_code_expires_at;
    }
    std::mutex code_mutex;
    HostConnectionCode current_code{std::move(shared_code.access_code), shared_code.lan_code_expires_at};
    lan_cfg.connection_code = [&] {
        const std::lock_guard lock(code_mutex);
        return current_code;
    };
    if (lan_configured) {
        try {
            lan_cfg.lan_host_id = LoadLanHostId("/var/lib/p2premote/lan-host");
            SetLanStatusIdentity(lan_cfg.lan_host_id);
        } catch (const std::exception& error) {
            std::cerr << "[host] " << error.what() << '\n';
            return 1;
        }
    }

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, [](int) { stopping = 1; });
    std::signal(SIGTERM, [](int) { stopping = 1; });

    QCoreApplication app(argc, argv);

    auto desktop = SelectDesktop(lan_base.backend);
    std::unique_ptr<LinuxHostSession> lan_session;
    auto next_lan_start = std::chrono::steady_clock::now();
    auto start_lan = [&]() -> std::string_view {
        next_lan_start = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        lan_cfg.backend = desktop.backend;
        auto capture = CreateDesktopSession(lan_cfg.backend, lan_cfg.fps, true);
        if (!capture) return "waiting_backend";
        auto next = std::make_unique<LinuxHostSession>(lan_cfg, std::move(capture));
        if (!next->Valid()) return "error";
        lan_session = std::move(next);
        return "waiting";
    };

    auto next_renewal = std::chrono::steady_clock::time_point{};
    const auto renew_code = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_renewal || (!current_code.code.empty() && !LanCodeExpired(current_code.expires_at))) return;
        next_renewal = now + std::chrono::seconds(1);
        try {
            if (auto next = RenewConnectionCode()) {
                const std::lock_guard lock(code_mutex);
                current_code = std::move(*next);
            }
        } catch (const std::exception&) {
            // Keep the expired credential invalid while generation or storage is unavailable.
        }
    };
    renew_code();
    const auto should_run = [&] { return HostReceptionAllowed(current_code); };
    const bool initial_active = should_run();

    if (lan_configured) {
        if (initial_active) {
            const auto status = start_lan();
            if (status == "error") {
                std::cerr << "[host] Failed to initialize Linux LAN host session\n";
                return 1;
            }
            NotifyHostState(status, lan_cfg.port, false);
        } else {
            NotifyHostState("standby", lan_cfg.port, false);
        }
    } else {
        NotifyHostState("off", 0, false);
    }

    NotifyServiceReady();

    std::cout << "[host] P2P Remote Linux Host service running (lan="
              << (lan_configured ? "enabled" : "off")
              << ")\n" << std::flush;

    QTimer poll_timer;
    QObject::connect(&poll_timer, &QTimer::timeout, &app, [&] {
        if (stopping) {
            lan_session.reset();
            app.quit();
            return;
        }
        renew_code();
        const bool active = should_run();
        bool changed{};
        if (active) {
            auto selected = SelectDesktop(lan_base.backend);
            changed = selected != desktop;
            if (changed) {
                desktop = std::move(selected);
                std::cout << "[host] Active desktop backend: " << BackendName(desktop.backend) << '\n' << std::flush;
            }
        }
        if (lan_configured) {
            if (active && (changed || (lan_session && lan_session->DesktopRevoked()))) {
                lan_session.reset();
                next_lan_start = std::chrono::steady_clock::now();
            }
            if (active && !lan_session && std::chrono::steady_clock::now() >= next_lan_start) {
                NotifyHostState(start_lan(), lan_cfg.port, false);
            } else if (!active && lan_session) {
                lan_session.reset();
                next_lan_start = std::chrono::steady_clock::now();
                NotifyHostState("standby", lan_cfg.port, false);
            }
        }
    });
    poll_timer.start(250);
    return app.exec();
}

} // namespace p2premote::linux_host
