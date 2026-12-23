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
class AddressBookDialog;
class SettingsDialog;
class TitleBar;
class ToggleSwitch;
class UpdateClient;

class AccountWindow final : public QWidget {
public:
    explicit AccountWindow(LaunchOptions options);
    ~AccountWindow() override;
    bool valid() const { return account_ != nullptr; }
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
    enum class Request { none, login, devices, add_device, remove_device, logout, address_book };

    struct SelectedDevice {
        enum class Kind { none, cloud_bound, saved_machine, lan_favorite };
        Kind kind{Kind::none};
        QString id;
        QString name;
        QString state;    // "online" | "busy" | "offline" | ""
        QString platform;
        bool is_self{};
        bool valid() const { return kind != Kind::none && !id.isEmpty(); }
        bool isLan() const { return kind == Kind::lan_favorite; }
        bool isSavedMachine() const { return kind == Kind::saved_machine; }
        bool isCloudBound() const { return kind == Kind::cloud_bound; }
    };

    QWidget* makeSidebar(QWidget* parent);
    QWidget* makeLocalPage(QWidget* parent);
    QWidget* makeDetailPage(QWidget* parent);
    void makeLoginPopup();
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
    void showLoginPopup();
    void showAccountMenu();
    void loadCredentials();
    void signIn(bool create, bool automatic = false);
    void completeRequest();
    void refresh();
    void addLocalDevice();
    void removeSelectedDevice();
    void signOut();
    void finishSignOut();
    void fillDevices();
    void refreshScreens();
    void setHostServiceEnabled(bool enabled);
#if defined(Q_OS_LINUX)
    void setLanAllowEnabled(bool enabled);
#endif
    void startClientAliveBeacon();
    void stopClientAliveBeacon();
    void syncCloudHostIfEnabled(bool enable_cloud, std::function<void(bool)> completed = {});
    void configureLanCode();
    QString localConnectionCode() const;
    qint64 localCodeExpiry() const;
    void readLanFavorites();
    void writeLanFavorites();
    void refreshLanFavorites();
    void renderLanFavorites(bool force = false);
    void showLocalPage();
    void selectSavedMachine(const QString& number);
    void selectLanFavorite(const QString& id);
    void connectLanFavorite(const QString& id, DeviceAction action);
    void startLanConnection(const LanConnectOptions& target, const QString& name, DeviceAction action,
        bool save, bool remember_code, bool existing_favorite);
    void editSelectedDevice();
    void editLanFavorite();
    void openLanConnectDialog();
    void openMachineConnectDialog();
    void startMachineConnection(const MachineConnectOptions& machine, const QString& name, DeviceAction action,
        AddressBookDialog* book, bool existing_device);
    AddressBookDialog* addressBook();
    void configureMachineHost();
    bool canConnectSelectedDevice() const;
    void connectSelectedDevice(DeviceAction action = DeviceAction::desktop);
    void refreshServiceStatus();
#if defined(Q_OS_LINUX)
    void setHardwareEncodingEnabled(bool enabled);
    void changeLinuxHostService(bool enabled, QString code = {});
    void changeLinuxCloudReceiving(bool enabled, std::function<void(bool)> completed = {});
    QWidget* makeVirtualDesktopCard(QWidget* parent);
    void toggleVirtualDesktop();
    void stopVirtualDesktop();
    void toggleVirtualDesktopCloud();
    void completeVirtualDesktopRegistration();
    void stopVirtualDesktopCloud();
    void updateVirtualDesktopCloud();
#else
    bool installOrUpdateHostService(HostConfigUpdate update, bool enable_lan, bool enable_cloud, QString* error);
#endif
    void closeSessions();
    void closeCloudSessions();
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
    std::unique_ptr<p2p_account, decltype(&p2p_account_destroy)> account_{nullptr, p2p_account_destroy};
    std::uint16_t lan_host_port_{P2P_LAN_DEFAULT_PORT};

    DeviceSessions device_sessions_;
    void showDesktop(DeviceSession* session);
    QPointer<RemoteWindow> viewer_;
    QPointer<AddressBookDialog> address_book_;
    QPointer<SettingsDialog> settings_dialog_;
    TitleBar* title_bar_{};
    QPushButton* account_btn_{};
    QTimer account_event_;
    QTimer refresh_;
    QTimer login_retry_;
    QElapsedTimer last_recovery_;
    int retry_delay_ms_{3000};
    bool automatic_login_{};
    bool retry_book_load_{};
    QTimer status_clear_timer_;
    Request request_{Request::none};
    bool add_device_after_refresh_{};
    std::optional<Credentials> pending_;
    std::optional<Credentials> active_credentials_;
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
    QListWidget* cloud_list_{};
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
    QPushButton* cloud_add_btn_{};
    QPushButton* cloud_refresh_btn_{};
    QPushButton* lan_add_btn_{};
    QPushButton* lan_refresh_btn_{};
    QStringList last_cloud_sig_;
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
    QLabel *machine_host_status_{}, *machine_number_badge_{};
    QPushButton* machine_host_configure_{};
    QPushButton* machine_number_copy_{};
#if defined(Q_OS_LINUX)
    ToggleSwitch* hardware_encoding_switch_{};
    QProcess* virtual_desktop_process_{};
    QPushButton* virtual_desktop_button_{};
    QLabel* virtual_desktop_status_{};
    QPushButton* virtual_desktop_cloud_button_{};
    QLabel* virtual_desktop_cloud_status_{};
    QTimer virtual_desktop_stop_timer_;
    QTimer virtual_desktop_registration_timer_;
    std::unique_ptr<p2p_account, decltype(&p2p_account_destroy)> virtual_desktop_account_{nullptr, p2p_account_destroy};
    QString virtual_desktop_device_id_;
    QString virtual_desktop_cloud_error_;
    QByteArray virtual_desktop_cloud_state_;
    quint64 virtual_desktop_cloud_generation_{};
    QString virtual_desktop_code_;
    bool virtual_desktop_ready_{};
#endif
    QComboBox* screens_{};
    QFrame* cloud_host_section_{};
    QLabel* cloud_host_status_{};
    QPushButton* add_device_{};

    // Remote detail page widgets
    QLabel *detail_status_pill_{}, *detail_name_{}, *detail_kind_tag_{};
    DeviceHeroWidget* hero_widget_{};
    QFrame* edit_device_sep_{};
    QPushButton *file_transfer_btn_{}, *port_forward_btn_{}, *edit_device_btn_{}, *remove_device_btn_{};
    bool file_transfer_enabled_{};
    bool port_forward_enabled_{};

    // Login popup menu widgets
    QFrame* login_popup_{};
    QLabel* login_popup_status_{};
    QElapsedTimer login_popup_closed_;
    QLineEdit *server_{}, *user_{}, *password_{};
    QCheckBox* remember_{};
    QPushButton *login_{}, *register_{};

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
