#pragma once

#include <p2premote/core_api.h>

#include <QString>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

class QObject;

struct HostServiceInfo {
    bool installed{};
    bool running{};
    bool pipe_connected{};
    bool cloud_enabled{};
    int state{};
    bool desktop_control{};
    bool lan_enabled{};
    std::uint16_t lan_port{P2P_LAN_DEFAULT_PORT};
    int lan_state{};
    bool lan_desktop_control{};
    bool unattended{};
    int monitor_index{};
    QString user;
    QString device_id;
    bool needs_upgrade{};
    QString foreground_lease;
    QString status;
    QString lan_status;
    QString lan_access_code;
    QString lan_device_id;
    qint64 connection_code_expires_at{};
    bool enabled{};
    bool cloud_installed{};
    bool needs_cleanup{};
    bool cloud_online{};
    bool machine_enabled{};
    QString machine_number;
#if defined(Q_OS_WIN)
    std::uint16_t lan_browser_port{};
    QString lan_browser_authority;
#endif
#if defined(Q_OS_LINUX)
    bool hardware_encoding{};
#endif
    bool operator==(const HostServiceInfo&) const = default;
};

struct HostServiceConfig {
    QString server;
    QString user;
    std::wstring password;
    QString installation_id;
    QString device_id;
    bool relay_only{};
    bool lan_enabled{};
    QString lan_access_code;
    std::uint16_t lan_port{P2P_LAN_DEFAULT_PORT};
    bool unattended{};
    int monitor_index{};
    QString machine_server;
    QString machine_code;
    qint64 machine_code_expires_at{};
    QString connection_code;
    qint64 connection_code_expires_at{};
    bool machine_relay_only{};
};

enum class HostConfigUpdate {
    install, lan, cloud, machine, connection_code, monitor, unattended, upgrade, port_forward,
#if defined(Q_OS_LINUX)
    hardware_encoding,
#endif
};

class HostServiceAdapter {
public:
    static bool available();
    static std::optional<HostServiceInfo> query();
    static void configure(QObject* owner, HostConfigUpdate update, bool enabled, const HostServiceConfig& config,
        std::function<void(QString)> completed);

#if defined(Q_OS_WIN)
    // The Windows SCM and foreground worker have separate status and command paths.
    static HostServiceInfo queryWorker(HostServiceInfo info);
    static bool configureSync(HostConfigUpdate update, bool enabled, const HostServiceConfig& config, QString* error);
#endif
};

#if defined(Q_OS_WIN)
bool isProcessElevated();
bool relaunchClientElevated(QString* error = nullptr);
#endif
