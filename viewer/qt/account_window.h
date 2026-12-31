#pragma once

#include "credentials.h"
#include "remote_window.h"
#include "service_control.h"
#if defined(Q_OS_WIN)
#include "tailscale_serve.h"
#endif

#include <QElapsedTimer>
#include <QPointer>
#include <QMap>
#include <QWidget>

#include <thread>

class QAbstractButton;
class QAction;
class QCheckBox;
class QCloseEvent;
class QComboBox;
class QFrame;
class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QProcess;
class QStackedWidget;
class QSocketNotifier;
class QSystemTrayIcon;
class QVBoxLayout;
class DeviceHeroWidget;
class SettingsDialog;
class TitleBar;
class ToggleSwitch;
class UpdateClient;

class AccountWindow final : public QWidget {
public:
    explicit AccountWindow(LaunchOptions options);
    ~AccountWindow() override;
#if defined(Q_OS_WIN)
    void startLanHostFromCli(std::uint16_t port = P2P_LAN_DEFAULT_PORT);
#endif
    void connectLanFromCli(const QString& target, const QString& code);

protected:
    void showEvent(QShowEvent* event) override;
    void changeEvent(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    bool nativeEvent(const QByteArray& type, void* message, qintptr* result) override;

private:

    struct SelectedDevice {
        enum class Kind { none, lan_favorite };
        Kind kind{Kind::none};
        QString id;
        QString name;
        QString state;    // "online" | "busy" | "offline" | ""
        QString platform;
        bool is_self{};
        bool valid() const { return kind != Kind::none && !id.isEmpty(); }
        bool isLan() const { return kind == Kind::lan_favorite; }
    };

    QWidget* makeSidebar(QWidget* parent);
    QWidget* makeLocalPage(QWidget* parent);
    QWidget* makeDetailPage(QWidget* parent);
    void makeTray();
    void restore();
    void quit();
    void openSettings();
    bool port_forward_update_pending_{};
    void setStatus(const QString& text, bool persistent = false);
    void setHostServiceError(const QString& text, bool persistent = true);
    void updateControls();
    void updateLocalPage();
    void updateDetailView();
    void removeSelectedDevice();
    void refreshScreens();
    void setHostServiceEnabled(bool enabled);
#if defined(Q_OS_LINUX)
    void setLanAllowEnabled(bool enabled);
#endif
    void startClientAliveBeacon();
    void stopClientAliveBeacon();
    void configureLanCode();
    QString localConnectionCode() const;
    qint64 localCodeExpiry() const;
    void readLanFavorites();
    void writeLanFavorites();
    void refreshLanFavorites();
    void renderLanFavorites(bool force = false);
    void showLocalPage();
    void selectLanFavorite(const QString& id);
    void connectLanFavorite(const QString& id, DeviceAction action);
    void startLanConnection(const LanConnectOptions& target, const QString& name, DeviceAction action,
        bool save, bool remember_code, bool existing_favorite);
    void editSelectedDevice();
    void editLanFavorite();
    void openLanConnectDialog();
    bool canConnectSelectedDevice() const;
    void connectSelectedDevice(DeviceAction action = DeviceAction::desktop);
    void refreshServiceStatus();
#if defined(Q_OS_LINUX)
    void setHardwareEncodingEnabled(bool enabled);
    void changeLinuxHostService(bool enabled, QString code = {});
    QWidget* makeVirtualDesktopCard(QWidget* parent);
    void toggleVirtualDesktop();
    void stopVirtualDesktop();
#else
    bool installOrUpdateHostService(HostConfigUpdate update, bool enable_lan, QString* error);
#endif
    void closeSessions();
    void initUpdater(QWidget* banner_parent, QVBoxLayout* right_layout);
    void refreshUpdateBanner();
    bool isRemoteSessionBusy() const;

    LaunchOptions options_;
    UpdateClient* updater_{};
    QFrame* update_banner_{};
    QLabel* update_banner_text_{};
    QProgressBar* update_progress_{};
    QPushButton* update_primary_btn_{};
    QPushButton* update_notes_btn_{};
    QPushButton* update_skip_btn_{};
    QPushButton* update_close_btn_{};
    std::uint16_t lan_host_port_{P2P_LAN_DEFAULT_PORT};

    DeviceSessions device_sessions_;
    void showDesktop(DeviceSession* session);
    QPointer<RemoteWindow> viewer_;
    QPointer<SettingsDialog> settings_dialog_;
    TitleBar* title_bar_{};
    QTimer status_clear_timer_;
    HostServiceInfo service_info_;
#if defined(Q_OS_WIN)
    TailscaleServe tailscale_;
#endif
    QTimer service_refresh_;
    QElapsedTimer service_status_age_;
    std::jthread service_status_thread_;
    std::uint64_t service_status_generation_{};
    bool service_status_pending_{};
    bool service_operation_pending_{};
    QString loaded_server_;
    bool quitting_{};
    bool viewing_local_{true};
    SelectedDevice selected_;

    // Left sidebar
    QPushButton* local_nav_btn_{};
    QListWidget* lan_favorites_list_{};
    struct LanFavorite {
        QString name, address;
        std::uint16_t port{};
        qint64 last_connected{};
    };
    struct LanDiscovery {
        QString address, number;
        std::uint16_t port{};
        bool busy{};
        bool operator==(const LanDiscovery&) const = default;
    };
    QMap<QString, LanFavorite> lan_favorites_;
    QMap<QString, LanDiscovery> lan_locations_;
    std::shared_ptr<p2p_lan_scanner> lan_favorite_scanner_;
    QTimer lan_favorites_refresh_;
    QPushButton* lan_add_btn_{};
    QPushButton* lan_refresh_btn_{};
    QStringList last_lan_fav_sig_;
    int book_refresh_ticks_{};

    // Right stage
    QStackedWidget* right_stack_{};
    QWidget *local_page_{}, *detail_page_{};

    // Local machine page widgets
    QLabel *local_title_{}, *local_status_pill_{};
    QLineEdit* local_code_value_{};
    QLabel* local_code_sub_{};
    QPushButton *local_code_copy_btn_{}, *local_code_edit_btn_{};
#if defined(Q_OS_WIN)
    QPushButton* tailscale_copy_{};
#endif
    QFrame* local_host_card_{};
    QFrame* host_div_{};
    ToggleSwitch* host_enable_switch_{};
    QLabel* local_host_desc_{};
    QWidget* host_active_area_{};
#if defined(Q_OS_LINUX)
    ToggleSwitch* lan_allow_switch_{};
    QLabel* local_lan_desc_{};
#endif
#if defined(Q_OS_LINUX)
    ToggleSwitch* hardware_encoding_switch_{};
    QProcess* virtual_desktop_process_{};
    QPushButton* virtual_desktop_button_{};
    QLabel* virtual_desktop_status_{};
    QTimer virtual_desktop_stop_timer_;
    QString virtual_desktop_code_;
    bool virtual_desktop_ready_{};
#endif
    QComboBox* screens_{};
    QPushButton* add_device_{};

    // Remote detail page widgets
    QLabel *detail_status_pill_{}, *detail_name_{}, *detail_kind_tag_{};
    DeviceHeroWidget* hero_widget_{};
    QFrame* edit_device_sep_{};
    QPushButton *file_transfer_btn_{}, *port_forward_btn_{}, *edit_device_btn_{}, *remove_device_btn_{};
    bool file_transfer_enabled_{};
    bool port_forward_enabled_{};

    QLabel* status_{};
    QSystemTrayIcon* tray_{};
    QAction* tray_host_enable_{};
    QAction* tray_lan_allow_{};
#if defined(Q_OS_WIN)
    QPushButton* upgrade_service_{};
#else
    QSocketNotifier* client_notifier_{};
    int client_alive_fd_{-1};
    QString service_connection_code_;
    qint64 service_connection_code_expiry_{};
#endif
};
