#include "account_window.h"
#include "app_settings.h"
#include "app_theme.h"
#include "event_log.h"
#include "frameless_chrome.h"
#include "settings_dialog.h"
#include "single_instance.h"
#include "update_client.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLinearGradient>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QProgressBar>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScreen>
#include <QScrollArea>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QVBoxLayout>

#if defined(Q_OS_WIN)
#include <windows.h>
#include "../../host/service_protocol.h"
#else
#include "account.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSysInfo>
#include <QLocalSocket>
#include <QSocketNotifier>
#include <csignal>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstddef>
#include <cstring>
#endif

#include <algorithm>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int service_poll_interval_ms = 1500;
#if defined(Q_OS_WIN)
constexpr int service_status_grace_ms = 2 * service_poll_interval_ms;
#endif
constexpr int device_state_role = Qt::UserRole + 1;
constexpr int device_name_role = Qt::UserRole + 2;
constexpr int lan_port_role = Qt::UserRole + 3;
constexpr int device_platform_role = Qt::UserRole + 4;
#if defined(Q_OS_LINUX)
constexpr int virtual_desktop_port = 27889;
constexpr int virtual_desktop_stop_ms = 5000;
#endif

QString winText(const wchar_t* text) { return text ? QString::fromWCharArray(text) : QString{}; }

bool setStyledProperty(QWidget* widget, const char* name, const QVariant& value) {
    if (widget->property(name) == value) return false;
    widget->setProperty(name, value);
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
    return true;
}

QString localComputerName() {
#if defined(Q_OS_WIN)
    wchar_t buf[256]{};
    DWORD size = static_cast<DWORD>(std::size(buf));
    if (GetComputerNameExW(ComputerNamePhysicalDnsHostname, buf, &size) && size > 0) {
        return QString::fromWCharArray(buf, static_cast<qsizetype>(size));
    }
    size = static_cast<DWORD>(std::size(buf));
    if (GetComputerNameW(buf, &size) && size > 0) {
        return QString::fromWCharArray(buf, static_cast<qsizetype>(size));
    }
#else
    const auto name = QSysInfo::machineHostName();
    if (!name.isEmpty()) return name;
#endif
    return QStringLiteral("此电脑");
}

QString generateDefaultAccessCode() {
    static constexpr char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    constexpr int count = static_cast<int>(sizeof(alphabet) - 1);
    QString code;
    code.reserve(8);
    auto* rng = QRandomGenerator::system();
    for (int i = 0; i < 8; ++i) {
        code.append(QLatin1Char(alphabet[rng->bounded(count)]));
    }
    return code;
}

QIcon makeSidebarDeviceIcon(const QString& state, bool lan_badge = false) {
    QPixmap pix(28, 18);
    pix.fill(Qt::transparent);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto& theme = AppTheme::current();
    QColor dot_color(theme.text_muted);
    QColor monitor_bg = theme.is_dark ? QColor(255, 255, 255, 28) : QColor(0, 0, 0, 20);
    QColor monitor_fg = QColor(theme.text_muted);
    if (state == QStringLiteral("online")) {
        dot_color = QColor(0x22, 0xc5, 0x5e);
        monitor_bg = QColor(theme.accent);
        monitor_fg = QColor(Qt::white);
    } else if (state == QStringLiteral("busy")) {
        dot_color = QColor(theme.accent);
        monitor_bg = QColor(theme.accent);
        monitor_fg = QColor(Qt::white);
    }

    // Status dot
    p.setPen(Qt::NoPen);
    p.setBrush(dot_color);
    p.drawEllipse(QRectF(1.0, 6.0, 6.0, 6.0));

    // Mini monitor/window icon (UU Remote style)
    const QRectF box(10.0, 1.5, 15.0, 15.0);
    p.setBrush(monitor_bg);
    p.drawRoundedRect(box, 3.5, 3.5);

    p.setPen(Qt::NoPen);
    p.setBrush(monitor_fg);
    if (lan_badge) {
        // Clean monitor + small base inside rounded icon
        p.drawRoundedRect(QRectF(13.0, 4.5, 9.0, 6.0), 1.0, 1.0);
        p.drawRect(QRectF(15.5, 11.5, 4.0, 1.5));
    } else {
        // 4-pane Windows glyph inside rounded icon
        p.drawRect(QRectF(13.5, 5.0, 3.5, 3.5));
        p.drawRect(QRectF(18.0, 5.0, 3.5, 3.5));
        p.drawRect(QRectF(13.5, 9.5, 3.5, 3.5));
        p.drawRect(QRectF(18.0, 9.5, 3.5, 3.5));
    }
    return QIcon(pix);
}

#if defined(Q_OS_WIN)
struct Monitor {
    HMONITOR handle{};
    QSize size;
    bool primary{};
};

BOOL CALLBACK enumMonitors(HMONITOR monitor, HDC, LPRECT, LPARAM context) {
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
    try {
        auto& monitors = *reinterpret_cast<std::vector<Monitor>*>(context);
        const auto& rect = info.rcMonitor;
        monitors.push_back({monitor, QSize(rect.right - rect.left, rect.bottom - rect.top),
            (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}
#endif

} // namespace

class DeviceHeroWidget final : public QWidget {
public:
    explicit DeviceHeroWidget(QWidget* parent = nullptr) : QWidget(parent) {
        setMinimumHeight(216);
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(24, 24, 24, 24);
        layout->setSpacing(10);
        layout->addStretch(2);
        layout->addSpacing(58); // room for painted center icon

        subtitle_ = new QLabel(this);
        subtitle_->setAlignment(Qt::AlignCenter);
        subtitle_->setWordWrap(true);
        subtitle_->setStyleSheet(QStringLiteral("color: rgba(255,255,255,0.86); font-size: 13px; background: transparent;"));
        layout->addWidget(subtitle_);

        action_ = new QPushButton(QStringLiteral("连接设备"), this);
        action_->setObjectName(QStringLiteral("primary"));
        action_->setCursor(Qt::PointingHandCursor);
        action_->setMinimumWidth(148);
        action_->setMinimumHeight(34);
        layout->addWidget(action_, 0, Qt::AlignHCenter);
        layout->addStretch(1);
    }

    QPushButton* actionButton() const noexcept { return action_; }

    void setContent(const QString& subtitle, const QString& button_text, bool button_enabled, bool online_style) {
        subtitle_->setText(subtitle);
        action_->setText(button_text);
        action_->setEnabled(button_enabled);
        online_style_ = online_style;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        const auto& theme = AppTheme::current();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        QPainterPath clip;
        clip.moveTo(0, 11);
        clip.arcTo(QRectF(0, 0, 22, 22), 180, -90);
        clip.lineTo(width() - 11, 0);
        clip.arcTo(QRectF(width() - 22, 0, 22, 22), 90, -90);
        clip.lineTo(width(), height());
        clip.lineTo(0, height());
        clip.closeSubpath();
        p.setClipPath(clip);

        QLinearGradient grad(0, 0, width(), height());
        if (online_style_) {
            const QColor accent(theme.accent);
            grad.setColorAt(0.0, accent.darker(155));
            grad.setColorAt(0.55, accent.darker(195));
            grad.setColorAt(1.0, QColor(0x0b, 0x20, 0x42));
        } else {
            grad.setColorAt(0.0, theme.is_dark ? QColor(0x1e, 0x26, 0x36) : QColor(0x47, 0x55, 0x69));
            grad.setColorAt(1.0, theme.is_dark ? QColor(0x13, 0x18, 0x22) : QColor(0x33, 0x41, 0x55));
        }
        p.fillRect(rect(), grad);

        // Subtle atmospheric Windows 4-pane watermark on right (UU Remote inspired)
        p.save();
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 16));
        const qreal wx = width() * 0.68;
        const qreal wy = height() * 0.28;
        p.drawRoundedRect(QRectF(wx, wy, 48, 42), 4, 4);
        p.drawRoundedRect(QRectF(wx + 54, wy - 4, 58, 46), 4, 4);
        p.drawRoundedRect(QRectF(wx, wy + 48, 48, 44), 4, 4);
        p.drawRoundedRect(QRectF(wx + 54, wy + 48, 58, 48), 4, 4);
        p.restore();

        // Centered remote monitor + signal arcs icon
        const qreal cx = width() / 2.0;
        const qreal cy = height() * 0.34;
        QPen icon_pen(QColor(255, 255, 255, online_style_ ? 235 : 150), 2.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(icon_pen);
        p.setBrush(Qt::NoBrush);
        // Monitor frame
        p.drawRoundedRect(QRectF(cx - 24, cy - 10, 48, 30), 6, 6);
        // Stand
        p.drawLine(QPointF(cx - 10, cy + 25), QPointF(cx + 10, cy + 25));
        // Signal waves above monitor
        p.drawArc(QRectF(cx - 11, cy - 22, 22, 16), 35 * 16, 110 * 16);
        p.drawArc(QRectF(cx - 18, cy - 29, 36, 24), 40 * 16, 100 * 16);
    }

private:
    QLabel* subtitle_{};
    QPushButton* action_{};
    bool online_style_{true};
};

AccountWindow::AccountWindow(LaunchOptions options)
    : QWidget(nullptr, Qt::Window | Qt::FramelessWindowHint), options_(std::move(options)), device_sessions_(this) {
    account_.reset(p2p_account_create());
    startClientAliveBeacon();
    setWindowTitle(QStringLiteral("P2P Remote"));
    resize(960, 640);
    setMinimumSize(820, 540);

    lan_host_code_ = SecretStore::readLan(QStringLiteral("HostAccessCode"));

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    auto* shell = new QFrame(this);
    shell->setObjectName(QStringLiteral("framelessShell"));
    auto* shell_layout = new QVBoxLayout(shell);
    shell_layout->setContentsMargins(1, 1, 1, 1);
    shell_layout->setSpacing(0);

    // Top TitleBar with Account dropdown button
    title_bar_ = new TitleBar(this, QStringLiteral("P2P Remote"), true, true, shell);

    account_btn_ = new QPushButton(QStringLiteral("登录账号 ▾"), title_bar_);
    account_btn_->setObjectName(QStringLiteral("titleToolBtn"));
    account_btn_->setFocusPolicy(Qt::NoFocus);
    connect(account_btn_, &QPushButton::clicked, this, [this] {
        if (p2p_account_signed_in(account_.get())) {
            showAccountMenu();
            return;
        }
        if (login_popup_ && login_popup_->isVisible()) {
            login_popup_->hide();
            return;
        }
        if (login_popup_closed_.isValid() && login_popup_closed_.elapsed() < 200) return;
        showLoginPopup();
    });
    title_bar_->addToolWidget(account_btn_);
    shell_layout->addWidget(title_bar_);

    // Main Master-Detail split (UU Remote style)
    auto* workspace = new QWidget(shell);
    auto* split = new QHBoxLayout(workspace);
    split->setContentsMargins(0, 0, 0, 0);
    split->setSpacing(0);

    split->addWidget(makeSidebar(workspace));

    auto* right_pane = new QWidget(workspace);
    auto* right_layout = new QVBoxLayout(right_pane);
    right_layout->setContentsMargins(28, 22, 28, 16);
    right_layout->setSpacing(14);

    initUpdater(right_pane, right_layout);

    right_stack_ = new QStackedWidget(right_pane);
    local_page_ = makeLocalPage(right_stack_);
    detail_page_ = makeDetailPage(right_stack_);
    right_stack_->addWidget(local_page_);
    right_stack_->addWidget(detail_page_);
    right_stack_->setCurrentWidget(local_page_);
    right_layout->addWidget(right_stack_, 1);
    makeLoginPopup();

    status_ = new QLabel(right_pane);
    status_->setObjectName(QStringLiteral("status"));
    status_->setWordWrap(true);
    status_->setTextFormat(Qt::PlainText);
    status_->hide();
    right_layout->addWidget(status_);

    split->addWidget(right_pane, 1);
    shell_layout->addWidget(workspace, 1);
    outer->addWidget(shell);

    if (!account_) {
        setStatus(QString::fromUtf8(p2p_last_error_utf8()));
        return;
    }

    account_event_.setInterval(50);
    connect(&account_event_, &QTimer::timeout, this, &AccountWindow::completeRequest);
    refresh_.setInterval(3000);
    connect(&refresh_, &QTimer::timeout, this, &AccountWindow::refresh);

    status_clear_timer_.setSingleShot(true);
    status_clear_timer_.setInterval(5000);
    connect(&status_clear_timer_, &QTimer::timeout, this, [this] {
        if (status_) status_->hide();
    });

    connect(&AppSettings::instance(), &AppSettings::changed, this, [this](const AppSettingsData& next) {
        if (updater_) {
            updater_->applySettings(next.auto_check_updates, next.auto_download_updates, next.update_mirror_url);
        }
        fillDevices();
        if (local_nav_btn_ && local_status_pill_) {
            local_nav_btn_->setIcon(makeSidebarDeviceIcon(local_status_pill_->property("state").toString()));
        }
        if (host_enable_switch_) host_enable_switch_->update();
#if defined(Q_OS_LINUX)
        if (hardware_encoding_switch_) hardware_encoding_switch_->update();
#endif
        if (lan_allow_switch_) lan_allow_switch_->update();
        if (hero_widget_) hero_widget_->update();
    });

    for (const auto& plugin : AppSettings::discoverPlugins()) {
        if (plugin.id == QStringLiteral("file-transfer")) file_transfer_enabled_ = plugin.enabled;
        if (plugin.id == QStringLiteral("port-forward")) port_forward_enabled_ = plugin.enabled;
    }
    connect(&AppSettings::instance(), &AppSettings::pluginRegistrationChanged, this,
        [this](const QString& id, bool enabled) {
            if (id == QStringLiteral("file-transfer")) file_transfer_enabled_ = enabled;
            else if (id == QStringLiteral("port-forward")) port_forward_enabled_ = enabled;
            else return;
            updateDetailView();
        });

    connect(&device_sessions_, &DeviceSessions::toolError, this, [this](const QString& text) { setStatus(text, true); });
    makeTray();
    refreshServiceStatus();
    connect(&service_refresh_, &QTimer::timeout, this, &AccountWindow::refreshServiceStatus);
    service_refresh_.start(service_poll_interval_ms);
#if defined(Q_OS_WIN)
    refreshScreens();
#endif
    loadCredentials();
    fillDevices();
    updateControls();
    if (QSettings().value(QStringLiteral("autoLogin"), true).toBool() && remember_->isChecked() &&
        !user_->text().isEmpty() && !password_->text().isEmpty()) {
        QTimer::singleShot(0, this, [this] { signIn(false); });
    }
}

AccountWindow::~AccountWindow() {
    service_refresh_.stop();
    if (service_status_thread_.joinable()) service_status_thread_.join();
    account_event_.stop();
    closeSessions();
}

QWidget* AccountWindow::makeSidebar(QWidget* parent) {
    auto* sidebar = new QFrame(parent);
    sidebar->setObjectName(QStringLiteral("navSidebar"));
    sidebar->setFixedWidth(236);

    auto* root = new QVBoxLayout(sidebar);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto* nav_body = new QWidget(sidebar);
    auto* nav = new QVBoxLayout(nav_body);
    nav->setContentsMargins(10, 12, 10, 10);
    nav->setSpacing(6);

    // Standalone top navigation item: 本机 (independent of cloud login)
    local_nav_btn_ = new QPushButton(QStringLiteral("本机"), nav_body);
    local_nav_btn_->setObjectName(QStringLiteral("sidebarNavItem"));
    local_nav_btn_->setCheckable(true);
    local_nav_btn_->setChecked(true);
    local_nav_btn_->setFocusPolicy(Qt::NoFocus);
    local_nav_btn_->setIconSize(QSize(28, 18));
    local_nav_btn_->setIcon(makeSidebarDeviceIcon(QStringLiteral("offline"), false));
    local_nav_btn_->setToolTip(localComputerName());
    connect(local_nav_btn_, &QPushButton::clicked, this, [this] {
        viewing_local_ = true;
        selected_ = {};
        if (local_nav_btn_) local_nav_btn_->setChecked(true);
        if (cloud_list_) {
            const QSignalBlocker b(cloud_list_);
            cloud_list_->clearSelection();
            cloud_list_->setCurrentRow(-1);
        }
        right_stack_->setCurrentWidget(local_page_);
        updateControls();
    });
    nav->addWidget(local_nav_btn_);

    auto* nav_div = new QFrame(nav_body);
    nav_div->setObjectName(QStringLiteral("divider"));
    nav->addSpacing(2);
    nav->addWidget(nav_div);
    nav->addSpacing(2);

    // Cloud account section: 我的设备 (strictly cloud-bound devices after sign-in)
    auto* cloud_hdr = new QHBoxLayout;
    cloud_hdr->setContentsMargins(0, 0, 0, 0);
    auto* cloud_lbl = new QLabel(QStringLiteral("我的设备"), nav_body);
    cloud_lbl->setObjectName(QStringLiteral("sidebarSection"));
    cloud_hdr->addWidget(cloud_lbl, 1);
    cloud_refresh_btn_ = new QPushButton(QStringLiteral("↻"), nav_body);
    cloud_refresh_btn_->setObjectName(QStringLiteral("sidebarIconBtn"));
    cloud_refresh_btn_->setToolTip(QStringLiteral("刷新账号设备列表"));
    cloud_refresh_btn_->setFocusPolicy(Qt::NoFocus);
    connect(cloud_refresh_btn_, &QPushButton::clicked, this, &AccountWindow::refresh);
    cloud_hdr->addWidget(cloud_refresh_btn_);
    nav->addLayout(cloud_hdr);

    cloud_list_ = new QListWidget(nav_body);
    cloud_list_->setObjectName(QStringLiteral("sidebarList"));
    cloud_list_->setIconSize(QSize(28, 18));
    cloud_list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    nav->addWidget(cloud_list_, 1);

    // Second Section: 远程直连 (LAN discovery + direct connect in dedicated dialog)
    auto* direct_lbl = new QLabel(QStringLiteral("远程直连"), nav_body);
    direct_lbl->setObjectName(QStringLiteral("sidebarSection"));
    nav->addSpacing(6);
    nav->addWidget(direct_lbl);

    auto* direct_btn = new QPushButton(QStringLiteral("＋  局域网直连…"), nav_body);
    direct_btn->setObjectName(QStringLiteral("sidebarActionBtn"));
    direct_btn->setFocusPolicy(Qt::NoFocus);
    connect(direct_btn, &QPushButton::clicked, this, &AccountWindow::openLanConnectDialog);
    nav->addWidget(direct_btn);


    root->addWidget(nav_body, 1);

    // Bottom pinned footer: 设置 (UU Remote style)
    auto* footer = new QFrame(sidebar);
    footer->setObjectName(QStringLiteral("navFooter"));
    auto* footer_layout = new QHBoxLayout(footer);
    footer_layout->setContentsMargins(10, 8, 10, 8);
    auto* settings_btn = new QPushButton(QStringLiteral("⚙  设置"), footer);
    settings_btn->setObjectName(QStringLiteral("sidebarFooterBtn"));
    settings_btn->setFocusPolicy(Qt::NoFocus);
    connect(settings_btn, &QPushButton::clicked, this, &AccountWindow::openSettings);
    footer_layout->addWidget(settings_btn);
    auto* log_btn = new QPushButton(QStringLiteral("运行日志"), footer);
    log_btn->setObjectName(QStringLiteral("sidebarFooterBtn"));
    log_btn->setFocusPolicy(Qt::NoFocus);
    connect(log_btn, &QPushButton::clicked, this, &showEventLog);
    footer_layout->addWidget(log_btn);
    root->addWidget(footer);

    connect(cloud_list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return;
        const auto id = item->data(Qt::UserRole).toString();
        const auto local = QString::fromUtf8(p2p_account_device_id_v2(account_.get()));
        const bool is_self = !id.isEmpty() &&
            (id == local || (service_info_.running && service_info_.cloud_enabled && id == service_info_.device_id));
        viewing_local_ = false;
        if (local_nav_btn_) local_nav_btn_->setChecked(false);
        selected_ = {
            id,
            item->data(device_name_role).toString(),
            item->data(device_state_role).toString(),
            item->data(device_platform_role).toString(),
            is_self
        };
        right_stack_->setCurrentWidget(detail_page_);
        updateControls();
    });
    connect(cloud_list_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return;
        connectSelectedDevice();
    });

    return sidebar;
}

QWidget* AccountWindow::makeLocalPage(QWidget* parent) {
    auto* scroll = new QScrollArea(parent);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);

    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(18);

    // Top Header: Local computer name + 本机 tag + live status pill + quick connect CTA
    auto* hdr = new QHBoxLayout;
    hdr->setSpacing(10);
    local_title_ = new QLabel(localComputerName(), page);
    local_title_->setObjectName(QStringLiteral("deviceTitle"));
    local_title_->setTextFormat(Qt::PlainText);
    hdr->addWidget(local_title_);

    auto* self_tag = new QLabel(QStringLiteral("本机"), page);
    self_tag->setObjectName(QStringLiteral("selfTag"));
    hdr->addWidget(self_tag);

    local_status_pill_ = new QLabel(QStringLiteral("● 未开启被控"), page);
    local_status_pill_->setObjectName(QStringLiteral("statusPill"));
    local_status_pill_->setProperty("state", QStringLiteral("offline"));
    hdr->addWidget(local_status_pill_);

    hdr->addStretch(1);

    auto* quick_lan_btn = new QPushButton(QStringLiteral("＋  局域网直连"), page);
    quick_lan_btn->setObjectName(QStringLiteral("primary"));
    quick_lan_btn->setCursor(Qt::PointingHandCursor);
    quick_lan_btn->setFocusPolicy(Qt::NoFocus);
    quick_lan_btn->setMinimumHeight(32);
    connect(quick_lan_btn, &QPushButton::clicked, this, &AccountWindow::openLanConnectDialog);
    hdr->addWidget(quick_lan_btn);
    layout->addLayout(hdr);

    // Card 1: 允许远程控制本机 (master service switch) + 允许局域网直连 (sub-switch when enabled)
    local_host_card_ = new QFrame(page);
    local_host_card_->setObjectName(QStringLiteral("localLanCard"));
    auto* host_vbox = new QVBoxLayout(local_host_card_);
    host_vbox->setContentsMargins(22, 20, 22, 20);
    host_vbox->setSpacing(16);

    auto* host_hdr = new QHBoxLayout;
    host_hdr->setSpacing(16);
    auto* host_title_col = new QVBoxLayout;
    host_title_col->setContentsMargins(0, 0, 0, 0);
    host_title_col->setSpacing(4);
    auto* host_title = new QLabel(QStringLiteral("允许远程控制本机"), local_host_card_);
    host_title->setObjectName(QStringLiteral("cardTitle"));
    host_title_col->addWidget(host_title);
    local_host_desc_ = new QLabel(
        QStringLiteral("开启后将安装并启动被控系统服务，关闭后将停止并移除服务"), local_host_card_);
    local_host_desc_->setObjectName(QStringLiteral("muted"));
    local_host_desc_->setWordWrap(true);
    host_title_col->addWidget(local_host_desc_);
    host_hdr->addLayout(host_title_col, 1);

#if defined(Q_OS_WIN)
    upgrade_service_ = new QPushButton(QStringLiteral("更新被控服务"), local_host_card_);
    upgrade_service_->hide();
    host_hdr->addWidget(upgrade_service_);
    connect(upgrade_service_, &QPushButton::clicked, this, [this] {
        QString error;
        if (HostServiceAdapter::configureSync(HostConfigUpdate::upgrade, true, {}, &error)) {
            ++service_status_generation_;
            setStatus(QStringLiteral("被控服务已更新。"));
        } else {
            setHostServiceError(error);
        }
        refreshServiceStatus();
    });
#endif
    host_enable_switch_ = new ToggleSwitch(local_host_card_);
    host_enable_switch_->setToolTip(QStringLiteral("开启后安装并启动被控服务，关闭后停止并移除服务"));
    connect(host_enable_switch_, &QAbstractButton::toggled, this, &AccountWindow::setHostServiceEnabled);
    host_hdr->addWidget(host_enable_switch_, 0, Qt::AlignVCenter);
    host_vbox->addLayout(host_hdr);

    auto* host_div = new QFrame(local_host_card_);
    host_div->setObjectName(QStringLiteral("divider"));
    host_vbox->addWidget(host_div);

    // Active host area: LAN direct sub-switch + IP & verification code
    host_active_area_ = new QWidget(local_host_card_);
    auto* lan_vbox = new QVBoxLayout(host_active_area_);
    lan_vbox->setContentsMargins(0, 0, 0, 0);
    lan_vbox->setSpacing(14);

    auto* lan_hdr = new QHBoxLayout;
    lan_hdr->setSpacing(16);
    auto* lan_title_col = new QVBoxLayout;
    lan_title_col->setContentsMargins(0, 0, 0, 0);
    lan_title_col->setSpacing(4);
    auto* lan_title = new QLabel(QStringLiteral("允许局域网直连"), host_active_area_);
    lan_title->setObjectName(QStringLiteral("summaryValue"));
    lan_title_col->addWidget(lan_title);
    local_lan_desc_ = new QLabel(
        QStringLiteral("开启后，同网段设备可通过本机 IP 与连接验证码直接控制此电脑"), host_active_area_);
    local_lan_desc_->setObjectName(QStringLiteral("muted"));
    local_lan_desc_->setWordWrap(true);
    lan_title_col->addWidget(local_lan_desc_);
    lan_hdr->addLayout(lan_title_col, 1);

    lan_allow_switch_ = new ToggleSwitch(host_active_area_);
    lan_allow_switch_->setToolTip(QStringLiteral("允许同网段设备通过 IP 与连接验证码直连本机"));
    connect(lan_allow_switch_, &QAbstractButton::toggled, this, &AccountWindow::setLanAllowEnabled);
    lan_hdr->addWidget(lan_allow_switch_, 0, Qt::AlignVCenter);
    lan_vbox->addLayout(lan_hdr);

    // Active LAN info & verification code area (generous 2-tile layout)
    lan_info_area_ = new QWidget(host_active_area_);
    auto* info_vbox = new QVBoxLayout(lan_info_area_);
    info_vbox->setContentsMargins(0, 0, 0, 0);
    info_vbox->setSpacing(14);

    auto* tiles = new QHBoxLayout;
    tiles->setSpacing(14);

    auto* ip_tile = new QFrame(lan_info_area_);
    ip_tile->setObjectName(QStringLiteral("metricTile"));
    auto* ip_vbox = new QVBoxLayout(ip_tile);
    ip_vbox->setContentsMargins(18, 14, 18, 14);
    ip_vbox->setSpacing(6);
    auto* ip_caption = new QLabel(QStringLiteral("本机局域网 IP"), ip_tile);
    ip_caption->setObjectName(QStringLiteral("metricLabel"));
    ip_vbox->addWidget(ip_caption);
    local_ip_value_ = new QLabel(QStringLiteral("—"), ip_tile);
    local_ip_value_->setObjectName(QStringLiteral("ipDisplay"));
    local_ip_value_->setTextFormat(Qt::PlainText);
    local_ip_value_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    ip_vbox->addWidget(local_ip_value_);
    local_ip_extra_ = new QLabel(QStringLiteral("同网段设备可自动发现或手动输入此地址"), ip_tile);
    local_ip_extra_->setObjectName(QStringLiteral("muted"));
    local_ip_extra_->setTextFormat(Qt::PlainText);
    local_ip_extra_->setWordWrap(true);
    ip_vbox->addWidget(local_ip_extra_);
    tiles->addWidget(ip_tile, 1);

    auto* code_tile = new QFrame(lan_info_area_);
    code_tile->setObjectName(QStringLiteral("metricTile"));
    auto* code_vbox = new QVBoxLayout(code_tile);
    code_vbox->setContentsMargins(18, 14, 18, 14);
    code_vbox->setSpacing(6);
    auto* code_caption = new QLabel(QStringLiteral("连接验证码"), code_tile);
    code_caption->setObjectName(QStringLiteral("metricLabel"));
    code_vbox->addWidget(code_caption);
    local_code_value_ = new QLabel(QStringLiteral("••••••••"), code_tile);
    local_code_value_->setObjectName(QStringLiteral("codeDisplay"));
    local_code_value_->setTextFormat(Qt::PlainText);
    local_code_value_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    code_vbox->addWidget(local_code_value_);
    auto* code_sub = new QLabel(QStringLiteral("固定连接验证码 · 校验通过后即可远控"), code_tile);
    code_sub->setObjectName(QStringLiteral("muted"));
    code_sub->setWordWrap(true);
    code_vbox->addWidget(code_sub);
    tiles->addWidget(code_tile, 1);

    info_vbox->addLayout(tiles);

    auto* lan_actions = new QHBoxLayout;
    lan_actions->setSpacing(10);
    lan_toggle_code_btn_ = new QPushButton(QStringLiteral("显示验证码"), lan_info_area_);
    lan_toggle_code_btn_->setFocusPolicy(Qt::NoFocus);
    lan_toggle_code_btn_->setMinimumHeight(30);
    connect(lan_toggle_code_btn_, &QPushButton::clicked, this, [this] {
        lan_code_visible_ = !lan_code_visible_;
        updateLocalPage();
    });
    lan_actions->addWidget(lan_toggle_code_btn_);

    lan_copy_btn_ = new QPushButton(QStringLiteral("复制连接信息"), lan_info_area_);
    lan_copy_btn_->setFocusPolicy(Qt::NoFocus);
    lan_copy_btn_->setMinimumHeight(30);
    connect(lan_copy_btn_, &QPushButton::clicked, this, &AccountWindow::copyLanConnectionInfo);
    lan_actions->addWidget(lan_copy_btn_);

    lan_edit_btn_ = new QPushButton(QStringLiteral("修改验证码"), lan_info_area_);
    lan_edit_btn_->setFocusPolicy(Qt::NoFocus);
    lan_edit_btn_->setMinimumHeight(30);
    connect(lan_edit_btn_, &QPushButton::clicked, this, &AccountWindow::editLanAccessCode);
    lan_actions->addWidget(lan_edit_btn_);

    lan_actions->addStretch(1);

#if defined(Q_OS_WIN)
    screens_ = new QComboBox(lan_info_area_);
    screens_->setAccessibleName(QStringLiteral("共享显示器"));
    screens_->setMinimumWidth(168);
    connect(screens_, qOverload<int>(&QComboBox::activated), this, [this](int) {
        if (service_info_.installed) {
            QString error;
            if (!installOrUpdateHostService(HostConfigUpdate::monitor, false, false, &error)) {
                setHostServiceError(error, false);
            } else {
                setStatus(QStringLiteral("系统服务已切换共享显示器。"));
            }
        }
        updateLocalPage();
    });
    lan_actions->addWidget(screens_);
#endif
    info_vbox->addLayout(lan_actions);
#if defined(Q_OS_WIN)
    auto* browser_row = new QHBoxLayout;
    auto* browser_title = new QLabel(QStringLiteral("允许浏览器访问"), lan_info_area_);
    browser_title->setObjectName(QStringLiteral("summaryValue"));
    browser_row->addWidget(browser_title, 1);
    lan_browser_copy_ = new QPushButton(QStringLiteral("复制网页地址"), lan_info_area_);
    lan_browser_copy_->setToolTip(QStringLiteral("网页使用上方的局域网验证码"));
    connect(lan_browser_copy_, &QPushButton::clicked, this, [this] {
        const auto ips = winText(p2p_lan_local_addresses()).split(QLatin1Char(','), Qt::SkipEmptyParts);
        const auto port = service_info_.lan_browser_port;
        if (ips.isEmpty() || !port) return;
        const auto address = [port](const QString& ip) {
            return QStringLiteral("http://%1:%2/").arg(ip.trimmed()).arg(port);
        };
        if (ips.size() == 1) {
            QApplication::clipboard()->setText(address(ips.front()));
        } else {
            QMenu choices(lan_browser_copy_);
            for (const auto& ip : ips) choices.addAction(address(ip));
            const auto* selected = choices.exec(lan_browser_copy_->mapToGlobal(QPoint(0, lan_browser_copy_->height())));
            if (!selected) return;
            QApplication::clipboard()->setText(selected->text());
        }
        setStatus(QStringLiteral("已复制浏览器访问地址。"));
    });
    browser_row->addWidget(lan_browser_copy_);
    lan_browser_switch_ = new ToggleSwitch(lan_info_area_);
    lan_browser_switch_->setAccessibleName(browser_title->text());
    lan_browser_switch_->setToolTip(QStringLiteral("允许同网段设备在浏览器中使用本机局域网验证码连接"));
    connect(lan_browser_switch_, &QAbstractButton::toggled, this, [this](bool enabled) {
        QString error;
        HostServiceConfig config;
        config.lan_browser_enabled = enabled;
        if (!HostServiceAdapter::configureSync(HostConfigUpdate::browser, enabled, config, &error)) {
            setHostServiceError(error);
        } else {
            service_info_.lan_browser_enabled = enabled;
            service_info_.lan_browser_port = 0;
            setStatus(enabled ? QStringLiteral("已开启局域网浏览器访问。") : QStringLiteral("已关闭局域网浏览器访问。"));
        }
        refreshServiceStatus();
        updateControls();
    });
    browser_row->addWidget(lan_browser_switch_);
    info_vbox->addLayout(browser_row);
#endif
    lan_vbox->addWidget(lan_info_area_);

    lan_off_hint_ = new QWidget(host_active_area_);
    auto* lan_off_row = new QHBoxLayout(lan_off_hint_);
    lan_off_row->setContentsMargins(0, 0, 0, 0);
    auto* lan_off_label = new QLabel(
        QStringLiteral("未开启局域网直连。开启上方开关后将显示本机 IP 与连接验证码，允许同网段设备直连。"),
        lan_off_hint_);
    lan_off_label->setObjectName(QStringLiteral("muted"));
    lan_off_label->setWordWrap(true);
    lan_off_row->addWidget(lan_off_label, 1);
    lan_vbox->addWidget(lan_off_hint_);

    auto* unattended_div = new QFrame(host_active_area_);
    unattended_div->setObjectName(QStringLiteral("divider"));
    lan_vbox->addWidget(unattended_div);

    unattended_check_ = new QCheckBox(
        QStringLiteral("无人值守模式（退出软件或开机登录界面仍允许被控，适合虚拟机/服务器）"), host_active_area_);
    unattended_check_->setFocusPolicy(Qt::NoFocus);
    unattended_check_->setToolTip(
        QStringLiteral("默认关闭：退出本软件后被控服务将自动休眠断网；勾选后即使软件退出或重启停在登录界面仍可被控。"));
    connect(unattended_check_, &QCheckBox::toggled, this, &AccountWindow::setUnattendedEnabled);
    lan_vbox->addWidget(unattended_check_);

#if defined(Q_OS_LINUX)
    auto* encoding_row = new QHBoxLayout;
    encoding_row->setSpacing(16);
    auto* encoding_labels = new QVBoxLayout;
    encoding_labels->setSpacing(4);
    auto* encoding_title = new QLabel(QStringLiteral("优先使用硬件编码"), host_active_area_);
    encoding_title->setObjectName(QStringLiteral("summaryValue"));
    encoding_labels->addWidget(encoding_title);
    auto* encoding_hint = new QLabel(
        QStringLiteral("对下一次被控连接生效。显卡或驱动不支持时使用软件编码。"), host_active_area_);
    encoding_hint->setObjectName(QStringLiteral("muted"));
    encoding_hint->setWordWrap(true);
    encoding_labels->addWidget(encoding_hint);
    encoding_row->addLayout(encoding_labels, 1);
    hardware_encoding_switch_ = new ToggleSwitch(host_active_area_);
    hardware_encoding_switch_->setObjectName(QStringLiteral("hostHardwareEncoding"));
    hardware_encoding_switch_->setAccessibleName(encoding_title->text());
    connect(hardware_encoding_switch_, &QAbstractButton::toggled, this, &AccountWindow::setHardwareEncodingEnabled);
    encoding_row->addWidget(hardware_encoding_switch_, 0, Qt::AlignVCenter);
    lan_vbox->addLayout(encoding_row);
#endif

    host_vbox->addWidget(host_active_area_);

    host_off_hint_ = new QWidget(local_host_card_);
    auto* off_row = new QHBoxLayout(host_off_hint_);
    off_row->setContentsMargins(0, 2, 0, 2);
    auto* off_label = new QLabel(
        QStringLiteral("当前未开启被控。开启上方开关后将安装并启动系统服务；已添加到云端的本机将自动支持云端远控，也可按需开启局域网直连。"),
        host_off_hint_);
    off_label->setObjectName(QStringLiteral("muted"));
    off_label->setWordWrap(true);
    off_row->addWidget(off_label, 1);
    host_vbox->addWidget(host_off_hint_);

    layout->addWidget(local_host_card_);
#if defined(Q_OS_LINUX)
    layout->addWidget(makeVirtualDesktopCard(page));
#endif

    // Card 2: 本机信息与云端连接状态
    auto* info_card = new QFrame(page);
    info_card->setObjectName(QStringLiteral("accountCard"));
    auto* info_card_vbox = new QVBoxLayout(info_card);
    info_card_vbox->setContentsMargins(22, 18, 22, 18);
    info_card_vbox->setSpacing(14);

    auto* info_hdr = new QHBoxLayout;
    auto* info_title = new QLabel(QStringLiteral("本机信息与云端状态"), info_card);
    info_title->setObjectName(QStringLiteral("cardTitle"));
    info_hdr->addWidget(info_title, 1);
    info_card_vbox->addLayout(info_hdr);

    auto makeSummaryCol = [&](const QString& label_text, QLabel*& value_out) {
        auto* col = new QVBoxLayout;
        col->setContentsMargins(0, 0, 0, 0);
        col->setSpacing(4);
        auto* lbl = new QLabel(label_text, info_card);
        lbl->setObjectName(QStringLiteral("metricLabel"));
        col->addWidget(lbl);
        value_out = new QLabel(QStringLiteral("—"), info_card);
        value_out->setObjectName(QStringLiteral("summaryValue"));
        value_out->setTextFormat(Qt::PlainText);
        value_out->setWordWrap(true);
        col->addWidget(value_out);
        return col;
    };

    auto* summary_row = new QHBoxLayout;
    summary_row->setSpacing(20);
    summary_row->addLayout(makeSummaryCol(QStringLiteral("局域网 IP"), local_summary_ip_), 1);
    summary_row->addLayout(makeSummaryCol(QStringLiteral("当前显示器"), local_summary_display_), 1);
#if defined(Q_OS_WIN)
    summary_row->addLayout(makeSummaryCol(QStringLiteral("运行权限"), privilege_status_), 1);
#else
    summary_row->addLayout(makeSummaryCol(QStringLiteral("云端账号"), local_summary_account_), 1);
#endif
    local_summary_ip_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    info_card_vbox->addLayout(summary_row);

    auto* info_div = new QFrame(info_card);
    info_div->setObjectName(QStringLiteral("divider"));
    info_card_vbox->addWidget(info_div);

    cloud_host_section_ = new QWidget(info_card);
    auto* ch_row = new QHBoxLayout(cloud_host_section_);
    ch_row->setContentsMargins(0, 0, 0, 0);
    ch_row->setSpacing(10);
    cloud_host_status_ = new QLabel(cloud_host_section_);
    cloud_host_status_->setObjectName(QStringLiteral("muted"));
    cloud_host_status_->setTextFormat(Qt::PlainText);
    cloud_host_status_->setWordWrap(true);
    ch_row->addWidget(cloud_host_status_, 1);
    add_device_ = new QPushButton(QStringLiteral("添加到云端"), cloud_host_section_);
    add_device_->setFocusPolicy(Qt::NoFocus);
    connect(add_device_, &QPushButton::clicked, this, [this] {
        if (p2p_account_device_id_v2(account_.get())) syncCloudHostIfEnabled(true);
        else addLocalDevice();
    });
    ch_row->addWidget(add_device_);
    info_card_vbox->addWidget(cloud_host_section_);
    cloud_guest_hint_ = new QLabel(
        QStringLiteral("云端跨网访问：未登录账号 · 登录并添加本机后，开启「允许远程控制本机」即可自动支持云端远控。"),
        info_card);
    cloud_guest_hint_->setObjectName(QStringLiteral("muted"));
    cloud_guest_hint_->setWordWrap(true);
    info_card_vbox->addWidget(cloud_guest_hint_);

    layout->addWidget(info_card);
    layout->addStretch(1);
    scroll->setWidget(page);
    return scroll;
}

QWidget* AccountWindow::makeDetailPage(QWidget* parent) {
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(16);

    auto* hdr = new QHBoxLayout;
    hdr->setSpacing(10);
    detail_status_pill_ = new QLabel(QStringLiteral("● 在线"), page);
    detail_status_pill_->setObjectName(QStringLiteral("statusPill"));
    hdr->addWidget(detail_status_pill_);

    detail_name_ = new QLabel(page);
    detail_name_->setObjectName(QStringLiteral("deviceTitle"));
    detail_name_->setTextFormat(Qt::PlainText);
    hdr->addWidget(detail_name_);

    hdr->addStretch(1);
    layout->addLayout(hdr);

    // Hero card + attached quick-action strip
    auto* hero_container = new QFrame(page);
    hero_container->setObjectName(QStringLiteral("heroContainer"));
    auto* hero_vbox = new QVBoxLayout(hero_container);
    hero_vbox->setContentsMargins(0, 0, 0, 0);
    hero_vbox->setSpacing(0);

    hero_widget_ = new DeviceHeroWidget(hero_container);
    connect(hero_widget_->actionButton(), &QPushButton::clicked, this, [this] {
        connectSelectedDevice();
    });
    hero_vbox->addWidget(hero_widget_);

    auto* strip = new QFrame(hero_container);
    strip->setObjectName(QStringLiteral("heroActionBar"));
    auto* strip_row = new QHBoxLayout(strip);
    strip_row->setContentsMargins(10, 6, 10, 6);
    strip_row->setSpacing(8);

    auto makeStripBtn = [&](const QString& text) {
        auto* btn = new QPushButton(text, strip);
        btn->setObjectName(QStringLiteral("heroStripBtn"));
        btn->setFocusPolicy(Qt::NoFocus);
        return btn;
    };
    file_transfer_btn_ = makeStripBtn(QStringLiteral("文件传输"));
    port_forward_btn_ = makeStripBtn(QStringLiteral("端口转发"));
    remove_device_btn_ = makeStripBtn(QStringLiteral("移除设备"));

    auto addSep = [&] {
        auto* s = new QFrame(strip);
        s->setObjectName(QStringLiteral("titleSeparator"));
        strip_row->addWidget(s);
    };
    strip_row->addWidget(file_transfer_btn_, 1);
    addSep();
    strip_row->addWidget(port_forward_btn_, 1);
    addSep();
    strip_row->addWidget(remove_device_btn_, 1);
    hero_vbox->addWidget(strip);

    layout->addWidget(hero_container);

    connect(file_transfer_btn_, &QPushButton::clicked, this, [this] {
        connectSelectedDevice(DeviceAction::file_transfer);
    });
    connect(port_forward_btn_, &QPushButton::clicked, this, [this] {
        connectSelectedDevice(DeviceAction::port_forward);
    });
    connect(remove_device_btn_, &QPushButton::clicked, this, &AccountWindow::removeSelectedDevice);


    // Lower section: Quick direct connect
    auto* quick_title = new QLabel(QStringLiteral("快速启动"), page);
    quick_title->setObjectName(QStringLiteral("sectionTitle"));
    layout->addWidget(quick_title);

    auto* quick_row = new QHBoxLayout;
    quick_row->setSpacing(12);
    auto* add_direct = new QPushButton(QStringLiteral("＋  局域网直连"), page);
    add_direct->setObjectName(QStringLiteral("quickAddTile"));
    add_direct->setCursor(Qt::PointingHandCursor);
    add_direct->setFocusPolicy(Qt::NoFocus);
    connect(add_direct, &QPushButton::clicked, this, &AccountWindow::openLanConnectDialog);
    quick_row->addWidget(add_direct, 1);
    layout->addLayout(quick_row);
    layout->addStretch(1);
    return page;
}

void AccountWindow::makeLoginPopup() {
    class PopupFrame final : public QFrame {
    public:
        PopupFrame(QWidget* parent, std::function<void()> on_hide)
            : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint), on_hide_(std::move(on_hide)) {
            setAttribute(Qt::WA_TranslucentBackground, true);
        }
    protected:
        void hideEvent(QHideEvent* event) override {
            QFrame::hideEvent(event);
            if (on_hide_) on_hide_();
        }
    private:
        std::function<void()> on_hide_;
    };

    login_popup_ = new PopupFrame(this, [this] {
        login_popup_closed_.start();
        if (account_btn_) {
            account_btn_->setProperty("menuOpen", false);
            account_btn_->style()->unpolish(account_btn_);
            account_btn_->style()->polish(account_btn_);
        }
    });
    login_popup_->setFixedWidth(348);

    auto* outer = new QVBoxLayout(login_popup_);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    auto* card = new QFrame(login_popup_);
    card->setObjectName(QStringLiteral("accountPopup"));
    outer->addWidget(card);

    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(10);

    auto* title = new QLabel(QStringLiteral("登录云端账号"), login_popup_);
    title->setObjectName(QStringLiteral("sectionTitle"));
    layout->addWidget(title);

    auto* notice = new QLabel(
        QStringLiteral("登录后可跨外网管理云端设备；局域网直连无需登录。"), login_popup_);
    notice->setObjectName(QStringLiteral("muted"));
    notice->setWordWrap(true);
    layout->addWidget(notice);

    auto* fields = new QFormLayout;
    fields->setContentsMargins(0, 4, 0, 0);
    fields->setHorizontalSpacing(12);
    fields->setVerticalSpacing(10);
    fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    QSettings settings;
    server_ = new QLineEdit(settings.value(QStringLiteral("lastServer"), QString::fromUtf8(p2p_default_server_utf8())).toString(), login_popup_);
    server_->setObjectName(QStringLiteral("server"));
    server_->setMaxLength(256);
    server_->setPlaceholderText(QStringLiteral("https://"));
    user_ = new QLineEdit(login_popup_);
    user_->setObjectName(QStringLiteral("user"));
    user_->setMaxLength(32);
    user_->setPlaceholderText(QStringLiteral("输入账号"));
    password_ = new QLineEdit(login_popup_);
    password_->setObjectName(QStringLiteral("password"));
    password_->setMaxLength(72);
    password_->setEchoMode(QLineEdit::Password);
    password_->setPlaceholderText(QStringLiteral("输入密码"));
    remember_ = new QCheckBox(QStringLiteral("记住密码并自动登录"), login_popup_);
    fields->addRow(QStringLiteral("服务地址"), server_);
    fields->addRow(QStringLiteral("账号"), user_);
    fields->addRow(QStringLiteral("密码"), password_);
    fields->addRow(QString{}, remember_);
    layout->addLayout(fields);

    login_popup_status_ = new QLabel(login_popup_);
    login_popup_status_->setObjectName(QStringLiteral("muted"));
    login_popup_status_->setWordWrap(true);
    login_popup_status_->setTextFormat(Qt::PlainText);
    login_popup_status_->hide();
    layout->addWidget(login_popup_status_);

    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    login_ = new QPushButton(QStringLiteral("登录"), login_popup_);
    login_->setObjectName(QStringLiteral("primary"));
    register_ = new QPushButton(QStringLiteral("注册并登录"), login_popup_);
    buttons->addWidget(login_, 1);
    buttons->addWidget(register_, 1);
    layout->addLayout(buttons);

    connect(login_, &QPushButton::clicked, this, [this] { signIn(false); });
    connect(register_, &QPushButton::clicked, this, [this] { signIn(true); });
    connect(password_, &QLineEdit::returnPressed, this, [this] { signIn(false); });
    connect(user_, &QLineEdit::returnPressed, password_, qOverload<>(&QLineEdit::setFocus));
    connect(server_, &QLineEdit::editingFinished, this, &AccountWindow::loadCredentials);
    connect(server_, &QLineEdit::textEdited, this, [this] {
        if (remember_->isChecked()) password_->clear();
        remember_->setChecked(false);
        loaded_server_.clear();
    });
    connect(user_, &QLineEdit::textEdited, this, [this] {
        if (remember_->isChecked()) password_->clear();
        remember_->setChecked(false);
    });
    connect(remember_, &QCheckBox::clicked, this, [this](bool checked) {
        if (checked) return;
        QSettings().setValue(QStringLiteral("autoLogin"), false);
        if (!SecretStore::deleteAccount(server_->text().trimmed())) {
            if (login_popup_status_) {
                login_popup_status_->setText(QStringLiteral("无法删除已保存的凭据。"));
                login_popup_status_->show();
            }
        }
    });
}

void AccountWindow::makeTray() {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) return;
    QApplication::setQuitOnLastWindowClosed(false);
    tray_ = new QSystemTrayIcon(windowIcon(), this);
    auto* menu = new QMenu(this);
    menu->addAction(QStringLiteral("打开 P2P Remote"), this, &AccountWindow::restore);
    tray_host_enable_ = menu->addAction(QStringLiteral("允许远程控制本机"), this, [this] {
        if (host_enable_switch_ && host_enable_switch_->isEnabled()) host_enable_switch_->toggle();
    });
    tray_lan_allow_ = menu->addAction(QStringLiteral("允许局域网直连"), this, [this] {
        if (lan_allow_switch_ && lan_allow_switch_->isEnabled()) lan_allow_switch_->toggle();
    });
    menu->addAction(QStringLiteral("局域网直连…"), this, [this] {
        restore();
        openLanConnectDialog();
    });
    menu->addAction(QStringLiteral("设置…"), this, &AccountWindow::openSettings);
    menu->addSeparator();
    menu->addAction(QStringLiteral("退出程序"), this, &AccountWindow::quit);
    tray_->setContextMenu(menu);
    tray_->setToolTip(QStringLiteral("P2P Remote"));
    connect(tray_, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) restore();
    });
    tray_->show();
}

void AccountWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    applyWin32FramelessChrome(this);
    if (title_bar_) title_bar_->syncMaximizeState();
}

void AccountWindow::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange && title_bar_) {
        title_bar_->syncMaximizeState();
    }
}

void AccountWindow::closeEvent(QCloseEvent* event) {
    if (tray_ && !quitting_ && AppSettings::instance().data().close_to_tray) {
        event->ignore();
        hide();
    } else {
        closeSessions();
        event->accept();
        if (!quitting_) QApplication::quit();
    }
}

bool AccountWindow::nativeEvent(const QByteArray& type, void* message, qintptr* result) {
    if (handleWin32FramelessChrome(this, message, result)) return true;
#if defined(Q_OS_WIN)
    const auto* msg = static_cast<MSG*>(message);
    if (SingleInstance::isActivationMessage(msg->message)) {
        if (!quitting_) restore();
        *result = quitting_ ? 0 : 1;
        return true;
    }
    if (msg->message == WM_DISPLAYCHANGE) {
        QMetaObject::invokeMethod(this, [this] {
            refreshScreens();
        }, Qt::QueuedConnection);
    }
#endif
    return QWidget::nativeEvent(type, message, result);
}

void AccountWindow::openSettings() {
    if (!settings_dialog_) {
        settings_dialog_ = new SettingsDialog(this, updater_, [this](const QString& id,
            p2premote::PluginRegistration state, SettingsDialog::RegistrationResult done) {
            const auto save = [id, state] {
                return AppSettings::setPluginRegistration(id, state) ? QString{} : QStringLiteral("保存插件状态失败。");
            };
            if (id != QStringLiteral("port-forward")) {
                done(save());
                return;
            }
            if (port_forward_update_pending_) {
                done(QStringLiteral("端口转发设置正在更新。"));
                return;
            }
            const auto service = HostServiceAdapter::query();
            if (!service && service_info_.installed) {
                done(QStringLiteral("无法读取被控服务状态，请重试。"));
                return;
            }
            if (!service || !service->installed) {
                done(save());
                return;
            }
            port_forward_update_pending_ = true;
            const bool enabled = state == p2premote::PluginRegistration::installed;
            const bool previous = AppSettings::portForwardEnabled();
            HostServiceAdapter::configure(this, HostConfigUpdate::port_forward, enabled, {},
                [this, previous, save, done](QString error) {
                    if (error.isEmpty()) {
                        error = save();
                        if (!error.isEmpty()) {
                            HostServiceAdapter::configure(this, HostConfigUpdate::port_forward, previous, {},
                                [this, error, done](QString rollback) {
                                    port_forward_update_pending_ = false;
                                    done(rollback.isEmpty() ? error : error + QStringLiteral(" 服务设置回退失败：") + rollback);
                                });
                            return;
                        }
                    }
                    port_forward_update_pending_ = false;
                    done(error);
                });
        });
        settings_dialog_->setAttribute(Qt::WA_DeleteOnClose);
    }
    settings_dialog_->show();
    settings_dialog_->raise();
    settings_dialog_->activateWindow();
}

bool AccountWindow::isRemoteSessionBusy() const {
    if (device_sessions_.busy()) return true;
#if defined(Q_OS_LINUX)
    if (virtual_desktop_process_ && virtual_desktop_process_->state() != QProcess::NotRunning) return true;
#endif
    if (service_info_.running &&
        ((service_info_.desktop_control && service_info_.state == P2P_STREAMING) ||
         (service_info_.lan_desktop_control && service_info_.lan_state == P2P_STREAMING))) {
        return true;
    }
    return false;
}

void AccountWindow::initUpdater(QWidget* banner_parent, QVBoxLayout* right_layout) {
    updater_ = new UpdateClient(this);
    updater_->setBusyChecker([this] { return isRemoteSessionBusy(); });
    updater_->setServiceInstalledChecker([this] { return service_info_.installed; });

    update_banner_ = new QFrame(banner_parent);
    update_banner_->setObjectName(QStringLiteral("settingsCard"));
    auto* bl = new QHBoxLayout(update_banner_);
    bl->setContentsMargins(14, 10, 14, 10);
    bl->setSpacing(10);

    auto* left_col = new QVBoxLayout;
    left_col->setContentsMargins(0, 0, 0, 0);
    left_col->setSpacing(4);
    update_banner_text_ = new QLabel(update_banner_);
    update_banner_text_->setTextFormat(Qt::PlainText);
    update_banner_text_->setWordWrap(true);
    left_col->addWidget(update_banner_text_);

    update_progress_ = new QProgressBar(update_banner_);
    update_progress_->setRange(0, 100);
    update_progress_->setFixedHeight(6);
    update_progress_->setTextVisible(false);
    update_progress_->hide();
    left_col->addWidget(update_progress_);
    bl->addLayout(left_col, 1);

    update_notes_btn_ = new QPushButton(QStringLiteral("更新说明"), update_banner_);
    update_notes_btn_->setProperty("variant", QStringLiteral("subtle"));
    connect(update_notes_btn_, &QPushButton::clicked, this, [this] {
        if (!updater_ || !updater_->available()) return;
        const auto& m = *updater_->available();
        const QString notes = m.notes.empty()
            ? QStringLiteral("该版本未提供更新说明。")
            : QString::fromStdString(m.notes);
        QMessageBox::information(this,
            QStringLiteral("P2P Remote v%1 更新说明").arg(QString::fromStdString(m.version)),
            notes);
    });
    bl->addWidget(update_notes_btn_);

    update_primary_btn_ = new QPushButton(QStringLiteral("下载更新"), update_banner_);
    update_primary_btn_->setObjectName(QStringLiteral("primary"));
    connect(update_primary_btn_, &QPushButton::clicked, this, [this] {
        if (!updater_) return;
        if (updater_->state() == UpdateState::ReadyToInstall) {
            updater_->installUpdate();
        } else if (updater_->state() == UpdateState::Available) {
            updater_->downloadUpdate();
        } else {
            updater_->checkForUpdates(true);
        }
    });
    bl->addWidget(update_primary_btn_);

    update_skip_btn_ = new QPushButton(QStringLiteral("跳过"), update_banner_);
    update_skip_btn_->setProperty("variant", QStringLiteral("subtle"));
    connect(update_skip_btn_, &QPushButton::clicked, this, [this] {
        if (updater_) updater_->skipAvailableVersion();
    });
    bl->addWidget(update_skip_btn_);

    update_close_btn_ = new QPushButton(QStringLiteral("×"), update_banner_);
    update_close_btn_->setProperty("variant", QStringLiteral("subtle"));
    update_close_btn_->setFixedWidth(28);
    connect(update_close_btn_, &QPushButton::clicked, this, [this] {
        if (updater_) updater_->dismissBanner();
        if (update_banner_) update_banner_->hide();
    });
    bl->addWidget(update_close_btn_);

    update_banner_->hide();
    right_layout->addWidget(update_banner_);

    connect(updater_, &UpdateClient::stateChanged, this, &AccountWindow::refreshUpdateBanner);
    connect(updater_, &UpdateClient::progressChanged, this, [this](qint64 done, qint64 total) {
        if (!update_progress_ || !update_banner_text_ || total <= 0) return;
        const int pct = static_cast<int>((done * 100) / total);
        update_progress_->setValue(std::clamp(pct, 0, 100));
        if (updater_ && updater_->available()) {
            update_banner_text_->setText(QStringLiteral("正在下载 v%1（%2%）…")
                .arg(QString::fromStdString(updater_->available()->version)).arg(pct));
        }
    });
    connect(updater_, &UpdateClient::relaunchRequested, this, [this] {
        quit();
    });

    const auto& cfg = AppSettings::instance().data();
    updater_->applySettings(cfg.auto_check_updates, cfg.auto_download_updates, cfg.update_mirror_url);
    updater_->startPeriodicChecks();
}

void AccountWindow::refreshUpdateBanner() {
    if (!updater_ || !update_banner_) return;
    const auto st = updater_->state();
    const bool show = (st == UpdateState::Available || st == UpdateState::Downloading ||
                       st == UpdateState::Verifying || st == UpdateState::ReadyToInstall ||
                       st == UpdateState::Installing || st == UpdateState::Error);
    if (!show) {
        update_banner_->hide();
        return;
    }

    update_banner_text_->setText(updater_->statusMessage());
    update_progress_->setVisible(st == UpdateState::Downloading);
    update_notes_btn_->setVisible(updater_->available().has_value() && !updater_->available()->notes.empty());
    update_skip_btn_->setVisible(st == UpdateState::Available || st == UpdateState::ReadyToInstall);
    update_close_btn_->setVisible(st != UpdateState::Installing);

    if (st == UpdateState::Available) {
        update_primary_btn_->setText(QStringLiteral("下载更新"));
        update_primary_btn_->setEnabled(true);
        update_primary_btn_->show();
    } else if (st == UpdateState::ReadyToInstall) {
        update_primary_btn_->setText(QStringLiteral("立即重启更新"));
        update_primary_btn_->setEnabled(true);
        update_primary_btn_->show();
    } else if (st == UpdateState::Downloading || st == UpdateState::Verifying || st == UpdateState::Installing) {
        update_primary_btn_->setText(st == UpdateState::Downloading ? QStringLiteral("下载中…") : QStringLiteral("处理中…"));
        update_primary_btn_->setEnabled(false);
        update_primary_btn_->show();
    } else {
        update_primary_btn_->setText(QStringLiteral("重试"));
        update_primary_btn_->setEnabled(true);
        update_primary_btn_->show();
    }
    update_banner_->show();
}

void AccountWindow::restore() {
    if (isMinimized()) setWindowState(windowState() & ~Qt::WindowMinimized);
    show();
    raise();
    activateWindow();
}

void AccountWindow::quit() {
    quitting_ = true;
    close();
    QApplication::quit();
}

void AccountWindow::setStatus(const QString& text, bool persistent) {
    if (!status_) return;
    status_->setText(text);
    const bool show = !text.trimmed().isEmpty();
    status_->setVisible(show);
    if (show && !persistent) status_clear_timer_.start();
    else status_clear_timer_.stop();
}

void AccountWindow::setHostServiceError(const QString& text, bool persistent) {
    EventLog::instance().append(EventLevel::error, {}, QStringLiteral("被控服务"), text);
    setStatus(text, persistent);
}

void AccountWindow::showLoginPopup() {
    if (!login_popup_ || !account_btn_) return;
    if (login_popup_status_ && request_ == Request::none) login_popup_status_->hide();
    login_popup_->adjustSize();
    const QPoint bottom_right = account_btn_->mapToGlobal(QPoint(account_btn_->width(), account_btn_->height() + 4));
    QPoint pos(bottom_right.x() - login_popup_->width(), bottom_right.y());
    if (const auto* scr = screen()) {
        const QRect avail = scr->availableGeometry();
        pos.setX(std::clamp(pos.x(), avail.left() + 8, std::max(avail.left() + 8, avail.right() - login_popup_->width() - 8)));
        pos.setY(std::clamp(pos.y(), avail.top() + 8, std::max(avail.top() + 8, avail.bottom() - login_popup_->height() - 8)));
    }
    account_btn_->setProperty("menuOpen", true);
    account_btn_->style()->unpolish(account_btn_);
    account_btn_->style()->polish(account_btn_);
    login_popup_->move(pos);
    login_popup_->show();
    login_popup_->raise();
    login_popup_->activateWindow();
    (user_->text().isEmpty() ? user_ : password_)->setFocus();
}

void AccountWindow::showAccountMenu() {
    auto* menu = new QMenu(account_btn_);
    menu->setObjectName(QStringLiteral("remoteMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);

    const bool has_local = p2p_account_device_id_v2(account_.get()) != nullptr;
    if (!has_local) {
        menu->addAction(QStringLiteral("添加本机到云端设备"), this, &AccountWindow::addLocalDevice);
    }
    if (!menu->isEmpty()) menu->addSeparator();
    menu->addAction(QStringLiteral("退出账号"), this, &AccountWindow::signOut);

    account_btn_->setProperty("menuOpen", true);
    account_btn_->style()->unpolish(account_btn_);
    account_btn_->style()->polish(account_btn_);
    connect(menu, &QMenu::aboutToHide, this, [this] {
        if (account_btn_) {
            account_btn_->setProperty("menuOpen", false);
            account_btn_->style()->unpolish(account_btn_);
            account_btn_->style()->polish(account_btn_);
        }
    });

    const int x = account_btn_->width() - menu->sizeHint().width();
    menu->popup(account_btn_->mapToGlobal(QPoint(x, account_btn_->height() + 4)));
}

void AccountWindow::updateLocalPage() {
    const bool host_enabled = service_info_.installed;
    const bool ready = host_enabled
#if defined(Q_OS_LINUX)
        && !service_info_.needs_cleanup
#endif
        ;
    const bool service_lan_active = ready && service_info_.running && service_info_.lan_enabled;
    const bool service_cloud_active = ready && service_info_.running && service_info_.cloud_enabled
#if defined(Q_OS_LINUX)
        && service_info_.cloud_online
#endif
        ;
    const bool lan_controlled = service_lan_active && service_info_.lan_desktop_control && service_info_.lan_state == P2P_STREAMING;
    const bool cloud_controlled = service_cloud_active && service_info_.desktop_control && service_info_.state == P2P_STREAMING;
    const bool any_controlled = lan_controlled || cloud_controlled;
#if defined(Q_OS_LINUX)
    const bool lan_checked = host_enabled && (service_info_.lan_enabled || service_info_.enabled);
    const bool lan_active = ready && lan_checked;
    const bool service_available = HostServiceAdapter::available() || service_info_.installed;
    const bool master_enabled = service_available && !service_operation_pending_;
    const bool service_controls_enabled = master_enabled && !service_info_.needs_cleanup;
#else
    const bool lan_checked = service_lan_active;
    const bool lan_active = service_lan_active;
    const bool service_available = HostServiceAdapter::available() || service_info_.installed;
    const bool master_enabled = service_available;
    const bool service_controls_enabled = master_enabled;
    if (upgrade_service_) upgrade_service_->setVisible(host_enabled && service_info_.needs_upgrade);
#endif

    if (local_host_card_) {
        setStyledProperty(local_host_card_, "active", host_enabled);
    }
    if (host_enable_switch_) {
        host_enable_switch_->setEnabled(master_enabled);
        if (host_enable_switch_->isChecked() != host_enabled) {
            const QSignalBlocker b(host_enable_switch_);
            host_enable_switch_->setChecked(host_enabled);
        }
    }
    if (lan_allow_switch_) {
        lan_allow_switch_->setEnabled(host_enabled && service_controls_enabled);
        if (lan_allow_switch_->isChecked() != lan_checked) {
            const QSignalBlocker b(lan_allow_switch_);
            lan_allow_switch_->setChecked(lan_checked);
        }
    }
#if defined(Q_OS_WIN)
    if (lan_browser_switch_) {
        lan_browser_switch_->setEnabled(host_enabled && lan_active && service_controls_enabled);
        if (lan_browser_switch_->isChecked() != service_info_.lan_browser_enabled) {
            const QSignalBlocker blocker(lan_browser_switch_);
            lan_browser_switch_->setChecked(service_info_.lan_browser_enabled);
        }
        lan_browser_copy_->setEnabled(service_info_.lan_browser_port != 0);
    }
#endif
    if (unattended_check_) {
        unattended_check_->setEnabled(host_enabled && service_controls_enabled);
        if (unattended_check_->isChecked() != service_info_.unattended) {
            const QSignalBlocker b(unattended_check_);
            unattended_check_->setChecked(service_info_.unattended);
        }
    }
#if defined(Q_OS_LINUX)
    if (hardware_encoding_switch_) {
        hardware_encoding_switch_->setEnabled(host_enabled && service_controls_enabled);
        if (hardware_encoding_switch_->isChecked() != service_info_.hardware_encoding) {
            const QSignalBlocker blocker(hardware_encoding_switch_);
            hardware_encoding_switch_->setChecked(service_info_.hardware_encoding);
        }
    }
#endif
    if (tray_host_enable_) {
        tray_host_enable_->setEnabled(master_enabled);
        tray_host_enable_->setText(host_enabled ? QStringLiteral("关闭本机被控") : QStringLiteral("允许远程控制本机"));
    }
    if (tray_lan_allow_) {
        tray_lan_allow_->setVisible(host_enabled);
        tray_lan_allow_->setEnabled(host_enabled && service_controls_enabled);
        tray_lan_allow_->setText(lan_checked ? QStringLiteral("关闭局域网直连") : QStringLiteral("允许局域网直连"));
    }

    if (local_status_pill_) {
        const auto status = any_controlled ? QStringLiteral("busy")
            : (ready ? QStringLiteral("online") : QStringLiteral("offline"));
#if defined(Q_OS_LINUX)
        if (service_info_.needs_cleanup) {
            local_status_pill_->setText(QStringLiteral("● 接收已暂停"));
        } else
#endif
        if (any_controlled) {
            local_status_pill_->setText(QStringLiteral("● 正在被控"));
        } else if (host_enabled && lan_active && service_cloud_active) {
            local_status_pill_->setText(QStringLiteral("● 局域网与云端就绪"));
        } else if (host_enabled && lan_active) {
            local_status_pill_->setText(QStringLiteral("● 局域网可连接"));
        } else if (host_enabled && service_cloud_active) {
            local_status_pill_->setText(QStringLiteral("● 云端在线"));
        } else if (host_enabled) {
            local_status_pill_->setText(QStringLiteral("● 已开启被控（待机）"));
        } else {
            local_status_pill_->setText(QStringLiteral("● 未开启被控"));
        }
        if (setStyledProperty(local_status_pill_, "state", status) && local_nav_btn_) {
            local_nav_btn_->setIcon(makeSidebarDeviceIcon(status));
        }
    }

    if (local_host_desc_) {
#if defined(Q_OS_WIN)
        if (!service_available) {
            local_host_desc_->setText(QStringLiteral("未找到 p2premote_service.exe，请重新解压完整客户端后开启"));
        } else if (service_info_.needs_upgrade) {
            local_host_desc_->setText(QStringLiteral("请更新被控服务以匹配当前客户端，并保留已有通道设置。"));
        } else if (any_controlled) {
            local_host_desc_->setText(QStringLiteral("[系统服务] 远程主控已接入（SYSTEM 权限，支持锁屏、UAC 与虚拟机控制）"));
        } else if (host_enabled) {
            local_host_desc_->setText(service_info_.unattended
                ? QStringLiteral("[系统服务] 无人值守模式已开启（退出软件或开机登录界面仍可被控）；关闭开关将移除服务")
                : QStringLiteral("[系统服务] 已开启被控（退出软件后自动休眠断网，不留后台监听）；关闭开关将移除服务"));
        } else {
            local_host_desc_->setText(QStringLiteral("开启后将安装并启动被控系统服务，关闭后将停止并移除服务"));
        }
#else
        if (service_info_.needs_cleanup) {
            local_host_desc_->setText(QStringLiteral("上次服务操作未完成，接收已暂停。请关闭总开关重试卸载。"));
        } else if (service_operation_pending_) {
            local_host_desc_->setText(QStringLiteral("正在更新系统服务，请完成管理员授权"));
        } else if (!service_available) {
            local_host_desc_->setText(QStringLiteral("未找到 Linux 被控服务程序或系统授权工具（pkexec）"));
        } else if (any_controlled) {
            local_host_desc_->setText(QStringLiteral("[系统服务] 远程主控已接入，正在控制本机"));
        } else if (host_enabled) {
            local_host_desc_->setText(service_info_.unattended
                ? QStringLiteral("[系统服务] 无人值守模式已开启（退出软件或开机登录界面仍可被控）；关闭开关将移除服务")
                : QStringLiteral("[系统服务] 已开启被控（退出软件后自动休眠断网，不留后台监听）；关闭开关将移除服务"));
        } else {
            local_host_desc_->setText(QStringLiteral("开启后将安装并启动被控系统服务，关闭后将停止并移除服务"));
        }
#endif
    }

    if (host_active_area_) host_active_area_->setVisible(host_enabled);
    if (host_off_hint_) host_off_hint_->setVisible(!host_enabled);

    if (local_lan_desc_) {
#if defined(Q_OS_WIN)
        if (lan_controlled) {
            local_lan_desc_->setText(QStringLiteral("远程主控正通过局域网直连控制本机"));
        } else if (lan_active) {
            local_lan_desc_->setText(QStringLiteral("同网段设备已可发现此电脑，使用下方 IP 与连接验证码即可直连"));
        } else {
            local_lan_desc_->setText(QStringLiteral("开启后，同网段设备可通过本机 IP 与连接验证码直接控制此电脑"));
        }
#else
        if (!service_info_.lan_status.isEmpty()) {
            local_lan_desc_->setText(service_info_.lan_status);
        } else {
            local_lan_desc_->setText(QStringLiteral("开启后，同网段设备可通过本机 IP 与连接验证码直接控制此电脑"));
        }
#endif
    }

    if (lan_info_area_) lan_info_area_->setVisible(host_enabled && lan_active);
    if (lan_off_hint_) lan_off_hint_->setVisible(host_enabled && !lan_active);

    if (host_enabled && lan_active) {
        const bool has_access_code = !lan_host_code_.isEmpty();
        if (local_code_value_) {
            local_code_value_->setText(!has_access_code ? QStringLiteral("未保存") : lan_code_visible_
                ? lan_host_code_
                : QString(std::max<qsizetype>(6, lan_host_code_.size()), QChar(0x2022)));
        }
        if (lan_toggle_code_btn_) {
            lan_toggle_code_btn_->setEnabled(has_access_code);
            lan_toggle_code_btn_->setText(lan_code_visible_ ? QStringLiteral("隐藏验证码") : QStringLiteral("显示验证码"));
        }
        if (lan_copy_btn_) lan_copy_btn_->setEnabled(has_access_code);
#if defined(Q_OS_LINUX)
        if (lan_edit_btn_) lan_edit_btn_->setEnabled(service_controls_enabled);
#endif
        if (screens_) {
            screens_->setVisible(screens_->count() > 1);
            screens_->setEnabled(!any_controlled);
        }
    }

    updateLocalAddresses();
#if defined(Q_OS_WIN)
    if (local_summary_display_ && screens_) {
        if (screens_->count() == 0) {
            local_summary_display_->setText(QStringLiteral("未检测到显示器"));
        } else if (screens_->count() == 1) {
            local_summary_display_->setText(screens_->currentText());
        } else {
            local_summary_display_->setText(QStringLiteral("%1（共 %2 台）")
                .arg(screens_->currentText()).arg(screens_->count()));
        }
    }
#else
    const auto* screen = QGuiApplication::primaryScreen();
    if (screen) {
        const auto size = screen->size();
        local_summary_display_->setText(QStringLiteral("%1 × %2").arg(size.width()).arg(size.height()));
    }
    const bool signed_in = p2p_account_signed_in(account_.get());
    local_summary_account_->setText(signed_in ? QStringLiteral("已登录") : QStringLiteral("未登录"));
    cloud_guest_hint_->setVisible(!signed_in);
#endif

    if (local_nav_btn_) local_nav_btn_->setChecked(viewing_local_);
}

void AccountWindow::updateLocalAddresses() {
    const auto ips = winText(p2p_lan_local_addresses());
    const auto first_ip = ips.section(QStringLiteral(","), 0, 0).trimmed();
    const auto address = first_ip.isEmpty() ? QStringLiteral("未检测到局域网") : first_ip;
    local_summary_ip_->setText(address);
    const bool lan_active = service_info_.installed && service_info_.running && service_info_.lan_enabled;
    if (lan_active && local_ip_value_ && local_ip_extra_) {
        const auto other_ips = ips.section(QStringLiteral(","), 1).trimmed();
        const auto port = service_info_.lan_port ? service_info_.lan_port : lan_host_port_;
        local_ip_value_->setText(!first_ip.isEmpty() && port != P2P_LAN_DEFAULT_PORT
            ? QStringLiteral("%1:%2").arg(address).arg(port) : address);
        local_ip_extra_->setText(other_ips.isEmpty()
            ? QStringLiteral("同网段设备可自动发现或手动输入此地址")
            : QStringLiteral("其他地址：%1").arg(other_ips));
    }
}

void AccountWindow::updateDetailView() {
    if (viewing_local_ || !selected_.valid()) {
        if (right_stack_ && right_stack_->currentWidget() != local_page_) {
            right_stack_->setCurrentWidget(local_page_);
        }
        return;
    }

    detail_name_->setText(selected_.name);
    const bool online = selected_.state == QStringLiteral("online");
    const bool busy = selected_.state == QStringLiteral("busy");
    if (online) {
        detail_status_pill_->setText(QStringLiteral("● 在线"));
        detail_status_pill_->setProperty("state", QStringLiteral("online"));
    } else if (busy) {
        detail_status_pill_->setText(QStringLiteral("● 控制中"));
        detail_status_pill_->setProperty("state", QStringLiteral("busy"));
    } else {
        detail_status_pill_->setText(QStringLiteral("● 离线"));
        detail_status_pill_->setProperty("state", QStringLiteral("offline"));
    }
    detail_status_pill_->style()->unpolish(detail_status_pill_);
    detail_status_pill_->style()->polish(detail_status_pill_);

    const bool can_connect = canConnectSelectedDevice();
    QString subtitle = selected_.platform;
    if (selected_.is_self) subtitle += QStringLiteral(" · 本机云端设备");
    else if (online) subtitle += QStringLiteral(" · 云端在线");
    else if (busy) subtitle += QStringLiteral(" · 设备正在被控制");
    else subtitle += QStringLiteral(" · 设备离线");
    hero_widget_->setContent(subtitle,
        selected_.is_self ? QStringLiteral("当前为本机") : QStringLiteral("连接设备"),
        can_connect, online || busy);
    file_transfer_btn_->setEnabled(can_connect && file_transfer_enabled_);
    port_forward_btn_->setEnabled(!selected_.is_self && port_forward_enabled_);
    remove_device_btn_->setEnabled(request_ == Request::none);
}

void AccountWindow::updateControls() {
    if (!account_) return;
    const auto* local = p2p_account_device_id_v2(account_.get());
    const bool signed_in = p2p_account_signed_in(account_.get()) != 0;
    const bool busy = request_ != Request::none;
    const bool changing_account = busy && request_ != Request::devices;

    if (account_btn_) {
        account_btn_->setText(signed_in && active_credentials_
            ? QStringLiteral("%1 ▾").arg(active_credentials_->user)
            : QStringLiteral("登录账号 ▾"));
    }
    if (cloud_refresh_btn_) {
        cloud_refresh_btn_->setVisible(signed_in);
        cloud_refresh_btn_->setEnabled(!changing_account && !add_device_after_refresh_);
    }
    if (login_popup_) login_popup_->setEnabled(!busy);
    if (busy && !account_event_.isActive()) account_event_.start();
    if (!busy) account_event_.stop();

#if defined(Q_OS_WIN)
    const bool host_enabled = service_info_.installed;
    const bool service_cloud_active = host_enabled && service_info_.running && service_info_.cloud_enabled;
    if (cloud_host_section_) cloud_host_section_->setVisible(signed_in);
    if (cloud_guest_hint_) cloud_guest_hint_->setVisible(!signed_in);
    if (add_device_) {
        add_device_->setText(local ? QStringLiteral("启用云端接收") : QStringLiteral("添加到云端"));
        add_device_->setVisible(!local || (host_enabled && !service_info_.cloud_enabled));
        add_device_->setEnabled(signed_in && !changing_account && !add_device_after_refresh_);
    }
    if (cloud_host_status_) {
        if (service_cloud_active) {
            cloud_host_status_->setText(service_info_.status.isEmpty()
                ? QStringLiteral("[系统服务] 云端被控已上线") : service_info_.status);
        } else if (local && host_enabled) {
            cloud_host_status_->setText(QStringLiteral("本机已添加到云端，可启用云端接收。"));
        } else if (local) {
            cloud_host_status_->setText(QStringLiteral("本机已添加到云端设备 · 开启「允许远程控制本机」后将自动上线"));
        } else {
            cloud_host_status_->setText(QStringLiteral("尚未将本机添加到云端设备"));
        }
    }
    if (privilege_status_) {
        privilege_status_->setText(host_enabled
            ? (service_info_.running ? QStringLiteral("SYSTEM 系统服务（运行中）") : QStringLiteral("SYSTEM 系统服务（启动中）"))
            : QStringLiteral("未安装被控服务"));
    }
#else
    const bool host_enabled = service_info_.installed;
    const bool receiving = host_enabled && !service_info_.needs_cleanup && service_info_.cloud_enabled;
    cloud_host_section_->setVisible(signed_in || receiving);
    add_device_->setText(local ? QStringLiteral("启用云端接收") : QStringLiteral("添加到云端"));
    add_device_->setVisible(signed_in && (!local || (host_enabled && !service_info_.cloud_enabled)));
    add_device_->setEnabled(signed_in && !changing_account && !add_device_after_refresh_ && !service_info_.needs_cleanup);
    if (receiving) {
        cloud_host_status_->setText(service_info_.status.isEmpty()
            ? QStringLiteral("正在连接云端服务器…") : service_info_.status);
    } else if (!local) {
        cloud_host_status_->setText(QStringLiteral("尚未将本机添加到云端设备"));
    } else if (host_enabled) {
        cloud_host_status_->setText(QStringLiteral("本机已添加到云端，可启用云端接收。"));
    } else {
        cloud_host_status_->setText(QStringLiteral("本机已添加到云端设备 · 开启「允许远程控制本机」后将自动上线"));
    }
    updateVirtualDesktopCloud();
#endif

    updateLocalPage();
    updateDetailView();
}

void AccountWindow::setHostServiceEnabled(bool enabled) {
    if (!enabled) {
        const bool lan_controlled = service_info_.running && service_info_.lan_enabled
            && service_info_.lan_desktop_control && service_info_.lan_state == P2P_STREAMING;
        const bool cloud_controlled = service_info_.running && service_info_.cloud_enabled
            && service_info_.desktop_control && service_info_.state == P2P_STREAMING;
        if (lan_controlled || cloud_controlled) {
            const auto reply = QMessageBox::question(this, QStringLiteral("关闭本机被控"),
                QStringLiteral("当前有远程主控正在连接本机，关闭后将立即断开连接并停止移除被控服务，是否继续？"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (reply != QMessageBox::Yes) {
                updateLocalPage();
                return;
            }
        }
    }

#if defined(Q_OS_WIN)
    QString error;
    if (!enabled) {
        setStatus(QStringLiteral("正在停止并移除被控系统服务（请在弹出的 UAC 窗口确认）…"));
        if (!HostServiceAdapter::configureSync(HostConfigUpdate::install, false, {}, &error)) {
            setHostServiceError(error);
            updateControls();
            return;
        }
        refreshServiceStatus();
        setStatus(QStringLiteral("已停止并移除被控系统服务。"));
        updateControls();
        return;
    }

    const bool has_cloud = active_credentials_ && p2p_account_device_id_v2(account_.get()) != nullptr;
    if (!installOrUpdateHostService(HostConfigUpdate::install, false, has_cloud, &error)) {
        setHostServiceError(error);
        updateControls();
        return;
    }
    setStatus(has_cloud
        ? QStringLiteral("已安装并启动被控系统服务，云端被控已自动启用。")
        : QStringLiteral("已安装并启动被控系统服务。"));
#else
    if (service_operation_pending_) {
        updateLocalPage();
        return;
    }
    HostServiceConfig config;
    bool has_cloud = false;
    if (enabled) {
        const auto* device = p2p_account_device_id_v2(account_.get());
        const auto* installation = p2p_account_installation_id_v2(account_.get());
        if (active_credentials_ && device && installation) {
            has_cloud = true;
            config.server = active_credentials_->server;
            config.user = active_credentials_->user;
            config.password = active_credentials_->password;
            config.installation_id = QString::fromUtf8(installation);
            config.device_id = QString::fromUtf8(device);
            config.relay_only = options_.relay_only;
        }
        config.lan_enabled = false;
        config.lan_port = lan_host_port_ ? lan_host_port_ : static_cast<std::uint16_t>(P2P_LAN_DEFAULT_PORT);
        config.unattended = false;
    }
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateControls();
    setStatus(enabled ? QStringLiteral("正在安装并启动被控系统服务…") : QStringLiteral("正在停止并移除被控系统服务…"));
    HostServiceAdapter::configure(this, HostConfigUpdate::install, enabled, config, [this, enabled, has_cloud](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            if (!enabled) {
                service_info_ = {};
                setStatus(QStringLiteral("已停止并移除被控系统服务。"));
            } else {
                service_info_.installed = true;
                service_info_.cloud_installed = true;
                service_info_.lan_enabled = false;
                service_info_.enabled = false;
                service_info_.cloud_enabled = has_cloud;
                service_info_.cloud_online = false;
                setStatus(has_cloud
                    ? QStringLiteral("已安装并启动被控系统服务，云端被控已自动启用。")
                    : QStringLiteral("已安装并启动被控系统服务。"));
            }
        } else {
            setHostServiceError(error);
        }
        updateControls();
        refreshServiceStatus();
    });
#endif
}

void AccountWindow::setUnattendedEnabled(bool enabled) {
    if (!service_info_.installed) {
        updateLocalPage();
        return;
    }
    if (service_operation_pending_) {
        updateLocalPage();
        return;
    }
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateControls();
    HostServiceAdapter::configure(this, HostConfigUpdate::unattended, enabled, {}, [this, enabled](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            service_info_.unattended = enabled;
            setStatus(enabled
                ? QStringLiteral("已开启无人值守模式（退出软件或开机登录界面仍允许被控）。")
                : QStringLiteral("已关闭无人值守模式（退出软件后被控服务将自动休眠断网）。"));
        } else {
            setHostServiceError(error);
        }
        updateControls();
        refreshServiceStatus();
    });
}

#if defined(Q_OS_LINUX)
void AccountWindow::setHardwareEncodingEnabled(bool enabled) {
    if (!service_info_.installed || service_info_.needs_cleanup || service_operation_pending_) {
        updateLocalPage();
        return;
    }
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateControls();
    HostServiceAdapter::configure(this, HostConfigUpdate::hardware_encoding, enabled, {}, [this, enabled](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            service_info_.hardware_encoding = enabled;
            setStatus(QStringLiteral("编码设置已保存，将在下一次被控连接时生效。"));
        } else {
            setHostServiceError(error);
        }
        updateControls();
        refreshServiceStatus();
    });
}
#endif

void AccountWindow::startClientAliveBeacon() {
#if defined(Q_OS_WIN)
    const auto window = reinterpret_cast<HWND>(winId());
    SetPropW(window, p2premote::service::kClientWindow, window);
#else
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const auto n = snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "p2premote-client-%u", geteuid());
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), offsetof(sockaddr_un, sun_path) + 1 + n) ||
        ::listen(fd, 8)) {
        ::close(fd);
        return;
    }
    client_alive_fd_ = fd;
    client_notifier_ = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(client_notifier_, &QSocketNotifier::activated, this, [this, fd] {
        const int peer = ::accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (peer < 0) return;
        ucred cred{};
        socklen_t len = sizeof(cred);
        if (getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &cred, &len) || cred.uid != 0) {
            ::close(peer);
            return;
        }
        auto* lease = new QLocalSocket(client_notifier_);
        if (!lease->setSocketDescriptor(peer)) {
            ::close(peer);
            delete lease;
            return;
        }
        connect(lease, &QLocalSocket::disconnected, lease, &QObject::deleteLater);
    });
#endif
}

void AccountWindow::stopClientAliveBeacon() {
#if defined(Q_OS_WIN)
    RemovePropW(reinterpret_cast<HWND>(winId()), p2premote::service::kClientWindow);
#else
    if (client_alive_fd_ >= 0) {
        delete std::exchange(client_notifier_, nullptr);
        ::close(client_alive_fd_);
        client_alive_fd_ = -1;
    }
#endif
}

#if defined(Q_OS_WIN)
void AccountWindow::setLanAllowEnabled(bool enabled) {
    if (!service_info_.installed) {
        updateLocalPage();
        return;
    }
    QString error;
    if (!installOrUpdateHostService(HostConfigUpdate::lan, enabled, false, &error)) {
        setHostServiceError(error);
        updateControls();
        return;
    }
    setStatus(enabled ? QStringLiteral("已开启局域网直连。") : QStringLiteral("已关闭局域网直连。"));
}

void AccountWindow::startLanHostFromCli(const QString& code, std::uint16_t port) {
    lan_host_port_ = port ? port : P2P_LAN_DEFAULT_PORT;
    if (!code.isEmpty()) {
        lan_host_code_ = code;
        SecretStore::saveLan(QStringLiteral("HostAccessCode"), code);
    }
    const bool has_cloud = active_credentials_ && p2p_account_device_id_v2(account_.get()) != nullptr;
    QString error;
    if (!installOrUpdateHostService(service_info_.installed ? HostConfigUpdate::lan : HostConfigUpdate::install,
            true, has_cloud, &error)) {
        setHostServiceError(error);
    }
}
#endif

void AccountWindow::connectLanFromCli(const QString& target, const QString& code) {
    QString host = target.trimmed();
    std::uint16_t port = P2P_LAN_DEFAULT_PORT;
    const int colon = host.lastIndexOf(QLatin1Char(':'));
    if (colon > 0 && host.indexOf(QLatin1Char(':')) == colon) {
        bool ok = false;
        const int parsed = host.mid(colon + 1).toInt(&ok);
        if (ok && parsed > 0 && parsed <= 65535) {
            port = static_cast<std::uint16_t>(parsed);
            host = host.left(colon).trimmed();
        }
    }
    if (host.isEmpty() || code.size() < 6 || code.size() > 32) return;
    LanConnectOptions lan{host.toStdWString(), port, code.toStdWString()};
    showDesktop(device_sessions_.local(lan, host, options_));
}

#if defined(Q_OS_LINUX)
QWidget* AccountWindow::makeVirtualDesktopCard(QWidget* parent) {
    auto* card = new QFrame(parent);
    card->setObjectName(QStringLiteral("accountCard"));
    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(22, 18, 22, 18);
    layout->setSpacing(10);
    auto* row = new QHBoxLayout;
    auto* title = new QLabel(QStringLiteral("独立桌面"), card);
    title->setObjectName(QStringLiteral("cardTitle"));
    row->addWidget(title, 1);
    virtual_desktop_button_ = new QPushButton(QStringLiteral("开启独立桌面"), card);
    virtual_desktop_button_->setObjectName(QStringLiteral("virtualDesktopButton"));
    row->addWidget(virtual_desktop_button_);
    layout->addLayout(row);
    virtual_desktop_status_ = new QLabel(QStringLiteral("开启后可通过局域网连接，也可启用云端接收。退出客户端时关闭桌面。"), card);
    virtual_desktop_status_->setObjectName(QStringLiteral("virtualDesktopStatus"));
    virtual_desktop_status_->setTextFormat(Qt::PlainText);
    virtual_desktop_status_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    virtual_desktop_status_->setWordWrap(true);
    layout->addWidget(virtual_desktop_status_);

    auto* cloud_row = new QHBoxLayout;
    virtual_desktop_cloud_status_ = new QLabel(card);
    virtual_desktop_cloud_status_->setObjectName(QStringLiteral("virtualDesktopCloudStatus"));
    virtual_desktop_cloud_status_->setTextFormat(Qt::PlainText);
    virtual_desktop_cloud_status_->setWordWrap(true);
    cloud_row->addWidget(virtual_desktop_cloud_status_, 1);
    virtual_desktop_cloud_button_ = new QPushButton(card);
    virtual_desktop_cloud_button_->setObjectName(QStringLiteral("virtualDesktopCloudButton"));
    cloud_row->addWidget(virtual_desktop_cloud_button_);
    layout->addLayout(cloud_row);
    updateVirtualDesktopCloud();
    virtual_desktop_registration_timer_.setInterval(50);
    connect(&virtual_desktop_registration_timer_, &QTimer::timeout, this, &AccountWindow::completeVirtualDesktopRegistration);
    connect(virtual_desktop_cloud_button_, &QPushButton::clicked, this, &AccountWindow::toggleVirtualDesktopCloud);

    auto* process = virtual_desktop_process_ = new QProcess(this);
    process->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    const auto parent_pid = getpid();
    process->setChildProcessModifier([parent_pid] {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0 || getppid() != parent_pid) _exit(127);
    });
    virtual_desktop_stop_timer_.setSingleShot(true);
    connect(&virtual_desktop_stop_timer_, &QTimer::timeout, process, &QProcess::kill);
    connect(virtual_desktop_button_, &QPushButton::clicked, this, &AccountWindow::toggleVirtualDesktop);
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
        constexpr QByteArrayView prefix("P2PREMOTE_VIRTUAL_DESKTOP_READY ");
        constexpr QByteArrayView cloud_prefix("P2PREMOTE_VIRTUAL_DESKTOP_CLOUD ");
        while (process->canReadLine()) {
            const auto line = process->readLine().trimmed();
            if (line.startsWith(cloud_prefix) && !virtual_desktop_device_id_.isEmpty()) {
                const auto space = line.indexOf(' ', cloud_prefix.size());
                if (space < 0 || line.sliced(cloud_prefix.size(), space - cloud_prefix.size()).toULongLong()
                    != virtual_desktop_cloud_generation_) continue;
                const auto state = line.sliced(space + 1);
                if (state == "removed" || state == "credentials" || state == "error") {
                    stopVirtualDesktopCloud();
                }
                if (virtual_desktop_cloud_state_ != state) {
                    virtual_desktop_cloud_state_ = state;
                    updateVirtualDesktopCloud();
                }
                continue;
            }
            if (!line.startsWith(prefix) || virtual_desktop_stop_timer_.isActive()) continue;
            const auto profile = line.sliced(prefix.size());
            auto desktop = QStringLiteral("独立桌面");
            if (profile == "ubuntu") desktop = QStringLiteral("Ubuntu GNOME");
            else if (profile == "ukui") desktop = QStringLiteral("UKUI");
            else if (profile == "xfce") desktop = QStringLiteral("XFCE");
            else if (profile == "plasma") desktop = QStringLiteral("KDE Plasma");
            const auto ip = winText(p2p_lan_local_addresses()).section(u',', 0, 0).trimmed();
            const auto address = ip.isEmpty() ? QStringLiteral("未检测到局域网 IP")
                                             : QStringLiteral("%1:%2").arg(ip).arg(virtual_desktop_port);
            virtual_desktop_status_->setText(QStringLiteral("%1 · %2\n连接验证码 %3")
                .arg(desktop, address, virtual_desktop_code_));
            virtual_desktop_button_->setText(QStringLiteral("关闭独立桌面"));
            virtual_desktop_button_->setEnabled(true);
            virtual_desktop_ready_ = true;
            updateVirtualDesktopCloud();
        }
    });
    connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        const bool requested = virtual_desktop_stop_timer_.isActive();
        virtual_desktop_stop_timer_.stop();
        virtual_desktop_ready_ = false;
        stopVirtualDesktopCloud();
        virtual_desktop_code_.clear();
        virtual_desktop_button_->setText(QStringLiteral("开启独立桌面"));
        virtual_desktop_button_->setEnabled(true);
        virtual_desktop_status_->setText(requested || (code == 0 && status == QProcess::NormalExit)
            ? QStringLiteral("独立桌面已关闭。")
            : QStringLiteral("独立桌面启动失败或异常退出。请检查桌面依赖和局域网端口 %1。").arg(virtual_desktop_port));
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        virtual_desktop_code_.clear();
        virtual_desktop_button_->setEnabled(true);
        virtual_desktop_status_->setText(QStringLiteral("无法启动独立桌面：%1").arg(process->errorString()));
    });
    return card;
}

void AccountWindow::toggleVirtualDesktop() {
    auto* process = virtual_desktop_process_;
    if (process->state() != QProcess::NotRunning) {
        virtual_desktop_ready_ = false;
        stopVirtualDesktopCloud();
        virtual_desktop_button_->setEnabled(false);
        virtual_desktop_status_->setText(QStringLiteral("正在关闭独立桌面…"));
        virtual_desktop_stop_timer_.start(virtual_desktop_stop_ms);
        process->terminate();
        return;
    }

    const QDir application_dir(QCoreApplication::applicationDirPath());
    QString executable;
    for (const auto& candidate : {application_dir.filePath(QStringLiteral("p2premote_linux_host")),
            application_dir.filePath(QStringLiteral("../p2premote_linux_host")),
            QString::fromUtf8(P2PREMOTE_LINUX_HOST_EXECUTABLE)}) {
        if (!QFileInfo(candidate).isExecutable()) continue;
        executable = candidate;
        break;
    }
    if (executable.isEmpty()) {
        virtual_desktop_status_->setText(QStringLiteral("未找到 Linux 被控程序。"));
        return;
    }

    virtual_desktop_code_ = generateDefaultAccessCode();
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("P2PREMOTE_ACCESS_CODE"), virtual_desktop_code_);
    process->setProcessEnvironment(environment);
    virtual_desktop_button_->setEnabled(false);
    virtual_desktop_status_->setText(QStringLiteral("正在开启独立桌面…"));
    process->start(executable, {QStringLiteral("--backend=virtual"), QStringLiteral("--virtual-desktop-control"),
        QStringLiteral("--port"),
        QString::number(virtual_desktop_port), QStringLiteral("--fps"), QStringLiteral("30"),
        QStringLiteral("--name"), localComputerName() + QStringLiteral(" · 独立桌面")});
}

void AccountWindow::stopVirtualDesktop() {
    virtual_desktop_ready_ = false;
    stopVirtualDesktopCloud();
    auto* process = virtual_desktop_process_;
    if (!process || process->state() == QProcess::NotRunning) return;
    process->terminate();
    if (!process->waitForFinished(virtual_desktop_stop_ms)) {
        process->kill();
        process->waitForFinished(500);
    }
}

void AccountWindow::toggleVirtualDesktopCloud() {
    if (!virtual_desktop_ready_) return;
    if (virtual_desktop_account_ || !virtual_desktop_device_id_.isEmpty()) {
        stopVirtualDesktopCloud();
        return;
    }
    if (!active_credentials_ || !p2p_account_signed_in(account_.get())) {
        showLoginPopup();
        return;
    }
    const auto& credentials = *active_credentials_;
    virtual_desktop_cloud_error_.clear();
    virtual_desktop_account_.reset(p2p_account_create());
    const auto result = loginVirtualDesktop(virtual_desktop_account_.get(), credentials.server, credentials.user,
        QString::fromStdWString(credentials.password), p2p_account_installation_id_v2(account_.get()),
        localComputerName().left(24) + QStringLiteral(" · 独立桌面"));
    if (result == P2P_OK) {
        virtual_desktop_cloud_state_ = "registering";
        virtual_desktop_registration_timer_.start();
    } else {
        stopVirtualDesktopCloud();
        virtual_desktop_cloud_error_ = QString::fromUtf8(p2p_last_error_utf8());
    }
    updateVirtualDesktopCloud();
}

void AccountWindow::completeVirtualDesktopRegistration() {
    auto* desktop_account = virtual_desktop_account_.get();
    auto result = p2p_account_poll_events(desktop_account);
    if (result == P2P_PENDING) return;
    if (result == P2P_OK && !p2p_account_device_id_v2(desktop_account)) {
        result = p2p_account_add_local_device(desktop_account);
        if (result == P2P_OK) return;
    }
    if (result != P2P_OK || !active_credentials_ || !virtual_desktop_ready_) {
        const auto error = QString::fromUtf8(p2p_last_error_utf8());
        stopVirtualDesktopCloud();
        virtual_desktop_cloud_error_ = error;
        updateVirtualDesktopCloud();
        return;
    }

    virtual_desktop_device_id_ = QString::fromUtf8(p2p_account_device_id_v2(desktop_account));
    const auto installation = QString::fromUtf8(p2p_account_installation_id_v2(desktop_account));
    virtual_desktop_registration_timer_.stop();
    virtual_desktop_account_.reset();
    const auto& credentials = *active_credentials_;
    const QJsonObject config{{"server", credentials.server}, {"user", credentials.user},
        {"password", QString::fromStdWString(credentials.password)}, {"installationId", installation},
        {"deviceId", virtual_desktop_device_id_}, {"relayOnly", options_.relay_only},
        {"activation", QString::number(++virtual_desktop_cloud_generation_)}};
    auto command = QJsonDocument(config).toJson(QJsonDocument::Compact) + '\n';
    const bool sent = virtual_desktop_process_->write(command) == command.size();
    SecretStore::eraseTemporary(command);
    if (sent) {
        virtual_desktop_cloud_state_ = "login";
        refresh();
    } else {
        stopVirtualDesktopCloud();
        virtual_desktop_cloud_state_ = "error";
    }
    updateVirtualDesktopCloud();
}

void AccountWindow::stopVirtualDesktopCloud() {
    virtual_desktop_registration_timer_.stop();
    virtual_desktop_account_.reset();
    if (!virtual_desktop_device_id_.isEmpty() && virtual_desktop_process_->state() == QProcess::Running) {
        virtual_desktop_process_->write("{}\n");
    }
    virtual_desktop_device_id_.clear();
    virtual_desktop_cloud_state_.clear();
    virtual_desktop_cloud_error_.clear();
    updateVirtualDesktopCloud();
}

void AccountWindow::updateVirtualDesktopCloud() {
    if (!virtual_desktop_cloud_button_) return;
    virtual_desktop_cloud_button_->setVisible(virtual_desktop_ready_);
    virtual_desktop_cloud_status_->setVisible(virtual_desktop_ready_);
    if (!virtual_desktop_ready_) return;
    const bool signed_in = active_credentials_ && p2p_account_signed_in(account_.get());
    if (virtual_desktop_account_) {
        virtual_desktop_cloud_button_->setText(QStringLiteral("取消启用"));
    } else if (!virtual_desktop_device_id_.isEmpty()) {
        virtual_desktop_cloud_button_->setText(QStringLiteral("关闭云端接收"));
    } else {
        virtual_desktop_cloud_button_->setText(signed_in ? QStringLiteral("启用云端接收") : QStringLiteral("登录后启用云端接收"));
    }

    const auto& state = virtual_desktop_cloud_state_;
    QString text;
    if (!virtual_desktop_cloud_error_.isEmpty()) text = virtual_desktop_cloud_error_;
    else if (state == "registering") text = QStringLiteral("正在绑定独立桌面…");
    else if (state == "login") text = QStringLiteral("正在启用云端接收…");
    else if (state == "waiting") text = QStringLiteral("云端已上线 · 可从「我的设备」连接");
    else if (state == "reconnecting") text = QStringLiteral("正在重连云端…");
    else if (state == "negotiating" || state == "display" || state == "streaming" || state == "viewing") {
        text = QStringLiteral("云端会话进行中");
    } else if (state == "removed") text = QStringLiteral("独立桌面已从账号移除");
    else if (state == "credentials") text = QStringLiteral("账号凭据已失效，请重新登录");
    else if (state == "error") text = QStringLiteral("启用云端接收失败");
    else text = QStringLiteral("云端接收已关闭");
    virtual_desktop_cloud_status_->setText(text);
}

void AccountWindow::setLanAllowEnabled(bool enabled) {
    if (!service_info_.installed) {
        updateLocalPage();
        return;
    }
    changeLinuxHostService(enabled, lan_host_code_);
}

void AccountWindow::changeLinuxHostService(bool enabled, QString code) {
    if (service_operation_pending_) return;
    if (enabled && (code.toUtf8().size() < 6 || code.toUtf8().size() > 32)) code = generateDefaultAccessCode();
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateLocalPage();
    HostServiceConfig config;
    config.lan_port = lan_host_port_;
    config.lan_access_code = code.toStdWString();
    HostServiceAdapter::configure(this, HostConfigUpdate::lan, enabled, config, [this, enabled, code](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            service_info_.enabled = enabled;
            if (enabled) {
                lan_host_code_ = code;
                SecretStore::saveLan(QStringLiteral("HostAccessCode"), lan_host_code_);
            } else {
                service_info_.running = service_info_.cloud_enabled;
                service_info_.lan_enabled = false;
                service_info_.lan_status.clear();
            }
            setStatus(enabled ? QStringLiteral("已开启局域网直连。") : QStringLiteral("已关闭局域网直连。"));
        } else {
            setHostServiceError(error);
        }
        updateLocalPage();
        refreshServiceStatus();
    });
}
#endif

void AccountWindow::editLanAccessCode() {
    FramelessDialog dialog(QStringLiteral("修改连接验证码"), false, this);
    dialog.resize(380, 190);
    auto* form = new QFormLayout;
    form->setSpacing(12);
    auto* edit = new QLineEdit(lan_host_code_, &dialog);
    edit->setMaxLength(32);
    edit->setPlaceholderText(QStringLiteral("6–32 位字母或数字"));
    form->addRow(QStringLiteral("连接验证码"), edit);
    dialog.contentLayout()->addLayout(form);

    auto* hint = new QLabel(
#if defined(Q_OS_WIN)
        QStringLiteral("修改后将立即生效，主控端需使用新验证码连接本机。"),
#else
        QStringLiteral("保存后会重启被控服务，并断开当前远程连接。"),
#endif
        &dialog);
    hint->setObjectName(QStringLiteral("muted"));
    hint->setWordWrap(true);
    dialog.contentLayout()->addWidget(hint);

    auto* btns = new QHBoxLayout;
    btns->addStretch(1);
    auto* cancel = new QPushButton(QStringLiteral("取消"), &dialog);
    auto* ok = new QPushButton(QStringLiteral("保存"), &dialog);
    ok->setObjectName(QStringLiteral("primary"));
    btns->addWidget(cancel);
    btns->addWidget(ok);
    dialog.contentLayout()->addLayout(btns);

    QString next_code;
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(ok, &QPushButton::clicked, &dialog, [&] {
        const auto next = edit->text().trimmed();
#if defined(Q_OS_WIN)
        const auto length = next.size();
#else
        const auto length = next.toUtf8().size();
#endif
        if (length < 6 || length > 32 || next.contains(u'\r') || next.contains(u'\n') || next.contains(QChar::Null)) {
            QMessageBox::warning(&dialog, QStringLiteral("连接验证码"), QStringLiteral("连接验证码长度需为 6 至 32 位。"));
            return;
        }
        next_code = next;
        dialog.accept();
    });
    connect(edit, &QLineEdit::returnPressed, ok, &QPushButton::click);
    edit->selectAll();
    edit->setFocus();

    if (dialog.exec() == QDialog::Accepted) {
#if defined(Q_OS_WIN)
        lan_host_code_ = next_code;
        SecretStore::saveLan(QStringLiteral("HostAccessCode"), lan_host_code_);
        if (service_info_.installed && service_info_.lan_enabled) {
            QString error;
            if (!installOrUpdateHostService(HostConfigUpdate::lan, true, false, &error)) {
                setStatus(error, true);
            } else {
                setStatus(QStringLiteral("连接验证码已更新并同步至系统服务。"));
            }
        } else {
            setStatus(QStringLiteral("连接验证码已更新。"));
        }
        updateLocalPage();
#else
        changeLinuxHostService(true, std::move(next_code));
#endif
    }
}

void AccountWindow::copyLanConnectionInfo() {
    const auto ips = winText(p2p_lan_local_addresses());
    const auto first = ips.section(QStringLiteral(","), 0, 0).trimmed();
    QString text;
    const auto port = service_info_.running ? service_info_.lan_port : lan_host_port_;
    const auto target = port == P2P_LAN_DEFAULT_PORT ? first : QStringLiteral("%1:%2").arg(first).arg(port);
    if (!first.isEmpty()) text = QStringLiteral("IP: %1  验证码: %2").arg(target, lan_host_code_);
    else text = lan_host_code_;
    if (auto* cb = QApplication::clipboard()) cb->setText(text);
    setStatus(QStringLiteral("已复制本机局域网连接信息。"));
}

void AccountWindow::openLanConnectDialog() {
    FramelessDialog dialog(QStringLiteral("局域网直连"), false, this);
    dialog.resize(450, 420);

    std::unique_ptr<p2p_lan_scanner, decltype(&p2p_lan_scanner_destroy)> scanner(
        p2p_lan_scanner_create(), p2p_lan_scanner_destroy);
    if (scanner) p2p_lan_scanner_probe(scanner.get());

    // Section 1: Auto-discovered LAN hosts inside the dialog
    auto* scan_hdr = new QHBoxLayout;
    auto* scan_title = new QLabel(QStringLiteral("局域网在线设备（自动发现）"), &dialog);
    scan_title->setObjectName(QStringLiteral("sectionTitle"));
    scan_hdr->addWidget(scan_title, 1);
    auto* rescan_btn = new QPushButton(QStringLiteral("↻ 重新扫描"), &dialog);
    rescan_btn->setObjectName(QStringLiteral("miniGhostBtn"));
    rescan_btn->setFocusPolicy(Qt::NoFocus);
    scan_hdr->addWidget(rescan_btn);
    dialog.contentLayout()->addLayout(scan_hdr);

    auto* peer_card = new QFrame(&dialog);
    peer_card->setObjectName(QStringLiteral("accountCard"));
    auto* peer_card_layout = new QVBoxLayout(peer_card);
    peer_card_layout->setContentsMargins(6, 6, 6, 6);
    peer_card_layout->setSpacing(0);

    auto* peer_list = new QListWidget(peer_card);
    peer_list->setObjectName(QStringLiteral("sidebarList"));
    peer_list->setIconSize(QSize(28, 18));
    peer_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    peer_list->setMinimumHeight(130);
    peer_list->setMaximumHeight(160);
    peer_card_layout->addWidget(peer_list);
    dialog.contentLayout()->addWidget(peer_card);

    auto* divider = new QFrame(&dialog);
    divider->setObjectName(QStringLiteral("divider"));
    dialog.contentLayout()->addWidget(divider);

    // Section 2: Direct connection parameters
    const QString initial_host = QSettings().value(QStringLiteral("lan/lastTarget")).toString();
    const QString initial_code = !initial_host.isEmpty()
        ? SecretStore::readLan(QStringLiteral("Peer/") + initial_host) : QString{};

    auto* form = new QFormLayout;
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(10);

    auto* host_edit = new QLineEdit(initial_host, &dialog);
    host_edit->setPlaceholderText(QStringLiteral("点击上方设备或输入 IP（如 192.168.0.32）"));
    host_edit->setMaxLength(128);
    form->addRow(QStringLiteral("目标 IP 地址"), host_edit);

    auto* code_row = new QHBoxLayout;
    code_row->setSpacing(8);
    auto* code_edit = new QLineEdit(initial_code, &dialog);
    code_edit->setPlaceholderText(QStringLiteral("输入远端连接验证码"));
    code_edit->setMaxLength(32);
    code_edit->setEchoMode(QLineEdit::Password);
    code_row->addWidget(code_edit, 1);
    auto* show_cb = new QCheckBox(QStringLiteral("显示"), &dialog);
    connect(show_cb, &QCheckBox::toggled, &dialog, [code_edit](bool checked) {
        code_edit->setEchoMode(checked ? QLineEdit::Normal : QLineEdit::Password);
    });
    code_row->addWidget(show_cb);
    form->addRow(QStringLiteral("连接验证码"), code_row);

    auto* remember_cb = new QCheckBox(QStringLiteral("记住此设备的连接验证码"), &dialog);
    remember_cb->setChecked(true);
    form->addRow(QString{}, remember_cb);

    dialog.contentLayout()->addLayout(form);

    auto* btns = new QHBoxLayout;
    btns->addStretch(1);
    auto* cancel = new QPushButton(QStringLiteral("取消"), &dialog);
    auto* go = new QPushButton(QStringLiteral("立即连接"), &dialog);
    go->setObjectName(QStringLiteral("primary"));
    btns->addWidget(cancel);
    btns->addWidget(go);
    dialog.contentLayout()->addLayout(btns);

    QString chosen_name;
    QString chosen_addr;
    std::uint16_t chosen_port{};
    int scan_ticks{};
    QStringList last_peer_sig;
    int last_empty_state = -1;
    auto populatePeers = [&] {
        if (!scanner) return;
        const auto count = p2p_lan_scanner_read(scanner.get());
        if (count == 0) {
            const int empty_state = scan_ticks < 2 ? 0 : 1;
            if (last_empty_state == empty_state) return;
            last_empty_state = empty_state;
            last_peer_sig.clear();
            const QSignalBlocker b(peer_list);
            peer_list->clear();
            const auto placeholder = empty_state == 0
                ? QStringLiteral("正在搜索同网段在线设备…")
                : QStringLiteral("暂未发现同网段在线设备，可点击「重新扫描」或在下方输入 IP");
            auto* empty = new QListWidgetItem(placeholder, peer_list);
            empty->setFlags(Qt::NoItemFlags);
            return;
        }
        struct PeerRow {
            QString name, addr, state, status_txt;
            int port;
        };
        QVector<PeerRow> rows;
        rows.reserve(static_cast<qsizetype>(count));
        QStringList sig;
        sig.reserve(static_cast<qsizetype>(count));
        for (size_t i = 0; i < count; ++i) {
            p2p_lan_peer_v1 peer{};
            if (p2p_lan_scanner_peer(scanner.get(), i, &peer) != P2P_OK) continue;
            const auto name = winText(peer.name);
            const auto addr = winText(peer.address);
            const auto state = peer.busy ? QStringLiteral("busy") : QStringLiteral("online");
            const auto status_txt = peer.busy ? QStringLiteral("控制中") : QStringLiteral("在线");
            rows.push_back({name, addr, state, status_txt, static_cast<int>(peer.port)});
            sig.push_back(QStringLiteral("%1|%2|%3|%4").arg(addr, name).arg(peer.port).arg(peer.busy ? 1 : 0));
        }
        if (last_empty_state == 2 && sig == last_peer_sig) return;
        last_empty_state = 2;
        last_peer_sig = sig;

        const auto prev_addr = peer_list->currentItem() ? peer_list->currentItem()->data(Qt::UserRole).toString() : QString{};
        const QSignalBlocker b(peer_list);
        peer_list->clear();
        for (const auto& row : rows) {
            auto* item = new QListWidgetItem(makeSidebarDeviceIcon(row.state, true),
                QStringLiteral("%1   ·   %2   (%3)").arg(row.name, row.addr, row.status_txt), peer_list);
            item->setData(Qt::UserRole, row.addr);
            item->setData(device_name_role, row.name);
            item->setData(lan_port_role, row.port);
            if (row.addr == prev_addr) peer_list->setCurrentItem(item);
        }
    };

    QTimer scan_timer(&dialog);
    scan_timer.setInterval(800);
    connect(&scan_timer, &QTimer::timeout, &dialog, [&] {
        ++scan_ticks;
        populatePeers();
    });
    connect(rescan_btn, &QPushButton::clicked, &dialog, [&] {
        scan_ticks = 0;
        if (scanner) p2p_lan_scanner_probe(scanner.get());
        populatePeers();
    });
    populatePeers();
    scan_timer.start();

    connect(peer_list, &QListWidget::itemClicked, &dialog, [&](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return;
        const auto addr = item->data(Qt::UserRole).toString();
        chosen_addr = addr;
        chosen_name = item->data(device_name_role).toString();
        chosen_port = static_cast<std::uint16_t>(item->data(lan_port_role).toInt());
        host_edit->setText(addr);
        const auto saved = SecretStore::readLan(QStringLiteral("Peer/") + addr);
        if (!saved.isEmpty()) code_edit->setText(saved);
        else code_edit->clear();
        code_edit->setFocus();
    });
    connect(peer_list, &QListWidget::itemDoubleClicked, &dialog, [&](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return;
        const auto addr = item->data(Qt::UserRole).toString();
        chosen_addr = addr;
        chosen_name = item->data(device_name_role).toString();
        chosen_port = static_cast<std::uint16_t>(item->data(lan_port_role).toInt());
        host_edit->setText(addr);
        const auto saved = SecretStore::readLan(QStringLiteral("Peer/") + addr);
        if (!saved.isEmpty()) {
            code_edit->setText(saved);
            go->click();
        } else {
            code_edit->clear();
            code_edit->setFocus();
        }
    });

    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(host_edit, &QLineEdit::returnPressed, code_edit, qOverload<>(&QLineEdit::setFocus));

    LanConnectOptions result;
    QString display_name;
    connect(go, &QPushButton::clicked, &dialog, [&] {
        const auto raw = host_edit->text().trimmed();
        const auto code = code_edit->text();
        if (raw.isEmpty()) {
            QMessageBox::warning(&dialog, QStringLiteral("局域网直连"), QStringLiteral("请输入目标设备的 IP 地址。"));
            host_edit->setFocus();
            return;
        }
        if (code.size() < 6 || code.size() > 32) {
            QMessageBox::warning(&dialog, QStringLiteral("局域网直连"), QStringLiteral("请输入 6 至 32 位连接验证码。"));
            code_edit->setFocus();
            return;
        }
        QString host = raw;
        std::uint16_t port = (host == chosen_addr && chosen_port) ? chosen_port : P2P_LAN_DEFAULT_PORT;
        const int colon = raw.lastIndexOf(QLatin1Char(':'));
        if (colon > 0 && raw.indexOf(QLatin1Char(':')) == colon) {
            bool ok = false;
            const int parsed = raw.mid(colon + 1).toInt(&ok);
            if (!ok || parsed <= 0 || parsed > 65535) {
                QMessageBox::warning(&dialog, QStringLiteral("局域网直连"), QStringLiteral("地址格式无效。"));
                host_edit->setFocus();
                return;
            }
            host = raw.left(colon).trimmed();
            port = static_cast<std::uint16_t>(parsed);
        }
        QSettings().setValue(QStringLiteral("lan/lastTarget"), host);
        if (remember_cb->isChecked()) SecretStore::saveLan(QStringLiteral("Peer/") + host, code);
        else SecretStore::deleteLan(QStringLiteral("Peer/") + host);

        result = {host.toStdWString(), port, code.toStdWString()};
        display_name = (!chosen_name.isEmpty() && host == chosen_addr) ? chosen_name : host;
        dialog.accept();
    });
    connect(code_edit, &QLineEdit::returnPressed, go, &QPushButton::click);

    if (initial_host.isEmpty()) host_edit->setFocus();
    else code_edit->setFocus();

    if (dialog.exec() == QDialog::Accepted) {
        showDesktop(device_sessions_.local(result, display_name, options_));
    }
}

bool AccountWindow::canConnectSelectedDevice() const {
    return selected_.valid() && !selected_.is_self && (selected_.state == QStringLiteral("online")
        || device_sessions_.activeCloud(selected_.id));
}

void AccountWindow::connectSelectedDevice(DeviceAction action) {
    if (!selected_.valid() || selected_.is_self) return;
    if (action != DeviceAction::port_forward && !canConnectSelectedDevice()) return;
    auto* session = device_sessions_.cloud(account_.get(), selected_.id, selected_.name, options_);
    if (action == DeviceAction::desktop) {
        showDesktop(session);
    } else {
        session->openTool(action);
    }
}

void AccountWindow::showDesktop(DeviceSession* session) {
    if (!viewer_) {
        viewer_ = new RemoteWindow;
        connect(viewer_, &RemoteWindow::addTabRequested, this, &AccountWindow::restore);
        connect(viewer_, &RemoteWindow::closing, this, [this] { viewer_.clear(); });
    }
    viewer_->showSession(session);
}

void AccountWindow::loadCredentials() {
    const auto server = server_->text().trimmed();
    if (server.isEmpty() || server == loaded_server_) return;
    loaded_server_ = server;
    if (auto saved = SecretStore::readAccount(server)) {
        user_->setText(saved->user);
        password_->setText(QString::fromStdWString(saved->password));
        remember_->setChecked(true);
    }
}

void AccountWindow::signIn(bool create) {
    if (request_ != Request::none || p2p_account_signed_in(account_.get())) return;
    pending_.emplace(server_->text().trimmed(), user_->text(), password_->text().toStdWString(), remember_->isChecked());
    const auto endpoint = pending_->server.toUtf8();
    const auto user = pending_->user.toUtf8();
    auto secret = password_->text().toUtf8();
    const auto result = p2p_account_login_utf8(account_.get(), endpoint.constData(), user.constData(), secret.constData(),
        create, options_.relay_only);
    SecretStore::eraseTemporary(secret);
    if (result != P2P_OK) {
        const auto err = QString::fromUtf8(p2p_last_error_utf8());
        if (login_popup_status_ && login_popup_ && login_popup_->isVisible()) {
            login_popup_status_->setText(err);
            login_popup_status_->show();
            login_popup_->adjustSize();
        } else {
            setStatus(err, true);
        }
        pending_.reset();
        return;
    }
    password_->clear();
    request_ = Request::login;
    const auto msg = create ? QStringLiteral("正在注册账号…") : QStringLiteral("正在登录…");
    if (login_popup_status_ && login_popup_ && login_popup_->isVisible()) {
        login_popup_status_->setText(msg);
        login_popup_status_->show();
        login_popup_->adjustSize();
    } else {
        setStatus(msg);
    }
    updateControls();
}

void AccountWindow::refresh() {
#if defined(Q_OS_WIN)
    refreshServiceStatus();
#endif
    if (request_ != Request::none || !p2p_account_signed_in(account_.get())) return;
    if (p2p_account_refresh(account_.get()) != P2P_OK) {
        setStatus(QString::fromUtf8(p2p_last_error_utf8()));
        return;
    }
    request_ = Request::devices;
    updateControls();
}

void AccountWindow::addLocalDevice() {
    if (!p2p_account_signed_in(account_.get()) || p2p_account_device_id_v2(account_.get())) return;
    if (request_ == Request::devices) {
        if (!add_device_after_refresh_) {
            add_device_after_refresh_ = true;
            setStatus(QStringLiteral("正在添加本机…"));
            updateControls();
        }
        return;
    }
    if (request_ != Request::none) return;
    if (p2p_account_add_local_device(account_.get()) != P2P_OK) {
        setStatus(QString::fromUtf8(p2p_last_error_utf8()));
        return;
    }
    request_ = Request::add_device;
    setStatus(QStringLiteral("正在添加本机…"));
    updateControls();
}

void AccountWindow::removeSelectedDevice() {
    if (request_ != Request::none || !p2p_account_signed_in(account_.get()) || !selected_.valid()) return;
    const auto id = selected_.id.toUtf8();
    const auto name = selected_.name;
    QMessageBox confirm(QMessageBox::Question, QStringLiteral("移除设备"),
        QStringLiteral("确定移除「%1」？它将停止接收当前账号的远程连接，现有会话也会结束。").arg(name),
        QMessageBox::Yes | QMessageBox::No, this);
    confirm.setTextFormat(Qt::PlainText);
    confirm.setDefaultButton(QMessageBox::No);
    refresh_.stop();
    const bool accepted = confirm.exec() == QMessageBox::Yes;
    refresh_.start();
    if (!accepted) return;
    if (p2p_account_remove_device_v2(account_.get(), id.constData()) != P2P_OK) {
        setStatus(QString::fromUtf8(p2p_last_error_utf8()));
        return;
    }
    request_ = Request::remove_device;
    setStatus(QStringLiteral("正在移除设备…"));
    updateControls();
}

void AccountWindow::completeRequest() {
    const auto registered_device = QString::fromUtf8(p2p_account_device_id_v2(account_.get()));
    const auto result = p2p_account_poll_events(account_.get());
    if (result == P2P_PENDING) return;
    const auto request = std::exchange(request_, Request::none);
    if (result == P2P_OK) {
        if (request == Request::login) {
            const bool saved = pending_->remember && SecretStore::saveAccount(*pending_);
            QSettings settings;
            settings.setValue(QStringLiteral("lastServer"), pending_->server);
            settings.setValue(QStringLiteral("autoLogin"), saved);
            if (pending_->remember && !saved) {
                setStatus(QStringLiteral("已登录，无法保存账号凭据。"));
            } else {
                setStatus(QString{});
            }
            active_credentials_.emplace(pending_->server, pending_->user, pending_->password, pending_->remember);
            pending_.reset();
            if (login_popup_status_) login_popup_status_->hide();
            if (login_popup_) login_popup_->hide();
#if defined(Q_OS_WIN)
            refreshServiceStatus();
#endif
            right_stack_->setCurrentWidget(viewing_local_ || !selected_.valid() ? local_page_ : detail_page_);
            refresh_.start();
            refresh();
        } else if (request == Request::devices || request == Request::add_device || request == Request::remove_device) {
            const auto current_local = QString::fromUtf8(p2p_account_device_id_v2(account_.get()));
            if (!registered_device.isEmpty() && current_local.isEmpty()) {
                if (service_info_.installed && service_info_.cloud_enabled) {
                    syncCloudHostIfEnabled(false, [this](bool ok) {
                        if (ok) setStatus(QStringLiteral("本机已从账号移除，云端被控已停止。"));
                    });
                } else {
                    setStatus(QStringLiteral("本机已从账号移除。"));
                }
                selected_ = {};
            } else if (request == Request::add_device) {
                if (service_info_.installed) {
                    syncCloudHostIfEnabled(true, [this](bool ok) {
                        if (ok) setStatus(QStringLiteral("已添加本机到云端设备，云端被控已启用。"));
                    });
                } else {
                    setStatus(QStringLiteral("已添加本机到云端设备。开启「允许远程控制本机」后即可通过云端控制。"));
                }
            } else if (request == Request::remove_device) {
                selected_ = {};
                setStatus(QStringLiteral("已移除设备。"));
            }
            fillDevices();
            if (request != Request::devices) refresh();
        } else {
            setStatus(QStringLiteral("已退出账号。"));
        }
    } else {
        const auto error = QString::fromUtf8(p2p_last_error_utf8());
        if (result == P2P_LOGIN_EXPIRED) {
#if defined(Q_OS_LINUX)
            stopVirtualDesktopCloud();
#endif
            closeCloudSessions();
            refresh_.stop();
            if (service_info_.installed && service_info_.cloud_enabled) {
                syncCloudHostIfEnabled(false);
            }
            active_credentials_.reset();
            selected_ = {};
            fillDevices();
        }
        pending_.reset();
        if (request == Request::login && login_popup_ && login_popup_->isVisible() && login_popup_status_) {
            login_popup_status_->setText(error);
            login_popup_status_->show();
            login_popup_->adjustSize();
        } else {
            setStatus(error, true);
        }
    }
    if (request == Request::devices && std::exchange(add_device_after_refresh_, false)) {
        addLocalDevice();
    }
    updateControls();
}

void AccountWindow::signOut() {
    if (!p2p_account_signed_in(account_.get())) return;
#if defined(Q_OS_LINUX)
    if (service_operation_pending_) return;
#endif
    if (service_info_.installed && (service_info_.cloud_enabled
#if defined(Q_OS_WIN)
        || !service_info_.pipe_connected || service_info_.needs_upgrade
#endif
    )) {
        syncCloudHostIfEnabled(false, [this](bool stopped) { if (stopped) finishSignOut(); });
        return;
    }
    finishSignOut();
}

void AccountWindow::closeCloudSessions() {
    if (viewer_) viewer_->closeCloudTabs();
    device_sessions_.clearCloud();
}

void AccountWindow::finishSignOut() {
#if defined(Q_OS_LINUX)
    stopVirtualDesktopCloud();
#endif
    closeCloudSessions();
    refresh_.stop();
    p2p_account_cancel(account_.get());
    request_ = Request::none;
    add_device_after_refresh_ = false;
    active_credentials_.reset();
    QSettings().setValue(QStringLiteral("autoLogin"), false);
    if (p2p_account_logout(account_.get()) != P2P_OK) {
        setStatus(QString::fromUtf8(p2p_last_error_utf8()), true);
    } else {
        request_ = Request::logout;
        setStatus(QStringLiteral("正在退出账号…"));
    }
    selected_ = {};
    fillDevices();
    loaded_server_.clear();
    loadCredentials();
    updateControls();
}

void AccountWindow::fillDevices() {
    if (!cloud_list_) return;
    const QSignalBlocker block(cloud_list_);
    cloud_list_->clear();

    if (!p2p_account_signed_in(account_.get())) {
        auto* hint = new QListWidgetItem(QStringLiteral("登录后可查看云端设备"), cloud_list_);
        hint->setFlags(Qt::NoItemFlags);
        viewing_local_ = true;
        selected_ = {};
        if (local_nav_btn_) local_nav_btn_->setChecked(true);
        right_stack_->setCurrentWidget(local_page_);
        return;
    }

    const auto local = QString::fromUtf8(p2p_account_device_id_v2(account_.get()));
    const auto count = p2p_account_device_count(account_.get());
    if (count == 0) {
        auto* empty = new QListWidgetItem(QStringLiteral("暂无已绑定设备"), cloud_list_);
        empty->setFlags(Qt::NoItemFlags);
        viewing_local_ = true;
        selected_ = {};
        if (local_nav_btn_) local_nav_btn_->setChecked(true);
        right_stack_->setCurrentWidget(local_page_);
        return;
    }

    QListWidgetItem* to_select{};
    for (size_t i = 0; i < count; ++i) {
        p2p_device_v2 device{};
        if (p2p_account_device_v2(account_.get(), i, &device) != P2P_OK) continue;
        const auto id = QString::fromUtf8(device.id);
        const auto state = QString::fromUtf8(device.state);
        const auto name = QString::fromUtf8(device.name);
        const auto platform = QString::fromUtf8(device.platform);
        const bool is_self = id == local
            || (service_info_.running && service_info_.cloud_enabled && id == service_info_.device_id);
        const auto label = is_self ? QStringLiteral("%1 (本机)").arg(name) : name;

        auto* item = new QListWidgetItem(makeSidebarDeviceIcon(state, false), label, cloud_list_);
        item->setData(Qt::UserRole, id);
        item->setData(device_state_role, state);
        item->setData(device_name_role, name);
        item->setData(device_platform_role, platform);
        if (!viewing_local_ && selected_.valid() && selected_.id == id) {
            to_select = item;
            selected_.name = name;
            selected_.state = state;
            selected_.platform = platform;
            selected_.is_self = is_self;
        }
    }

    if (to_select) {
        cloud_list_->setCurrentItem(to_select);
        if (local_nav_btn_) local_nav_btn_->setChecked(false);
        right_stack_->setCurrentWidget(detail_page_);
        updateDetailView();
    } else {
        viewing_local_ = true;
        selected_ = {};
        cloud_list_->clearSelection();
        cloud_list_->setCurrentRow(-1);
        if (local_nav_btn_) local_nav_btn_->setChecked(true);
        right_stack_->setCurrentWidget(local_page_);
    }
}

#if defined(Q_OS_WIN)
void AccountWindow::refreshScreens() {
    const auto previous = screens_->currentData();
    std::vector<Monitor> monitors;
    if (!EnumDisplayMonitors(nullptr, nullptr, enumMonitors, reinterpret_cast<LPARAM>(&monitors))) return;
    screens_->clear();
    int primary{};
    for (const auto& monitor : monitors) {
        if (monitor.primary) primary = screens_->count();
        const auto label = QStringLiteral("显示器 %1 · %2 × %3").arg(screens_->count() + 1)
            .arg(monitor.size.width()).arg(monitor.size.height());
        const auto screen_data = QVariant::fromValue(static_cast<qulonglong>(reinterpret_cast<quintptr>(monitor.handle)));
        screens_->addItem(label, screen_data);
    }
    const auto match = screens_->findData(previous);
    screens_->setCurrentIndex(match >= 0 ? match : primary);
    updateControls();
}

void AccountWindow::refreshServiceStatus() {
    auto status = HostServiceAdapter::query().value_or(HostServiceInfo{});
    if (status.running != service_info_.running || status.installed != service_info_.installed) {
        ++service_status_generation_;
        service_status_age_.invalidate();
        service_info_ = status;
        updateControls();
    } else {
        updateLocalAddresses();
    }
    if (!status.running || service_status_pending_) return;
    service_status_pending_ = true;
    const auto generation = service_status_generation_;
    service_status_thread_ = std::jthread([this, generation, status = std::move(status)]() mutable {
        auto info = HostServiceAdapter::queryWorker(std::move(status));
        QMetaObject::invokeMethod(this, [this, generation, info = std::move(info)]() mutable {
            service_status_pending_ = false;
            if (generation != service_status_generation_) return;
            if (info.pipe_connected) {
                service_status_age_.start();
            } else if (service_status_age_.isValid() && !service_status_age_.hasExpired(service_status_grace_ms)) {
                return;
            }
            const bool status_changed = service_info_.status != info.status
                || service_info_.lan_status != info.lan_status
                || service_info_.cloud_enabled != info.cloud_enabled
                || service_info_.lan_enabled != info.lan_enabled
                || service_info_.state != info.state
                || service_info_.desktop_control != info.desktop_control
                || service_info_.lan_state != info.lan_state
                || service_info_.lan_desktop_control != info.lan_desktop_control
                || service_info_.needs_upgrade != info.needs_upgrade
                || service_info_.unattended != info.unattended
                || service_info_.device_id != info.device_id;
            service_info_ = std::move(info);
            if (status_changed) updateControls();
        }, Qt::QueuedConnection);
    });
}

bool AccountWindow::installOrUpdateHostService(HostConfigUpdate update, bool enable_lan, bool enable_cloud, QString* error) {
    HostServiceConfig config;
    config.monitor_index = std::max(0, screens_ ? screens_->currentIndex() : 0);

    const auto* device_id = p2p_account_device_id_v2(account_.get());
    const bool has_cloud = enable_cloud && active_credentials_ && device_id;
    if (update == HostConfigUpdate::cloud && !has_cloud) {
        if (error) *error = QStringLiteral("请先登录并将本机添加到云端。");
        return false;
    }
    if (has_cloud) {
        config.server = active_credentials_->server;
        config.user = active_credentials_->user;
        config.password = active_credentials_->password;
        config.installation_id = QString::fromUtf8(p2p_account_installation_id_v2(account_.get()));
        config.device_id = QString::fromUtf8(device_id);
        config.relay_only = options_.relay_only;
    }

    if (enable_lan) {
        if (lan_host_code_.size() < 6 || lan_host_code_.size() > 32) {
            lan_host_code_ = generateDefaultAccessCode();
            SecretStore::saveLan(QStringLiteral("HostAccessCode"), lan_host_code_);
        }
        config.lan_enabled = true;
        config.lan_port = lan_host_port_ ? lan_host_port_ : static_cast<std::uint16_t>(P2P_LAN_DEFAULT_PORT);
        config.lan_access_code = lan_host_code_.toStdWString();
    }

    setStatus(QStringLiteral("正在更新被控系统服务（请在弹出的 UAC 窗口确认）…"));

    if (!HostServiceAdapter::configureSync(update, true, config, error)) {
        refreshServiceStatus();
        updateControls();
        return false;
    }
    refreshServiceStatus();
    updateControls();
    refresh();
    return true;
}

void AccountWindow::syncCloudHostIfEnabled(bool enable_cloud, std::function<void(bool)> completed) {
    if (!service_info_.installed) {
        if (completed) completed(true);
        return;
    }
    QString error;
    const bool ok = enable_cloud ? installOrUpdateHostService(HostConfigUpdate::cloud, false, true, &error)
                                 : HostServiceAdapter::configureSync(HostConfigUpdate::cloud, false, {}, &error);
    if (ok && !enable_cloud) {
        ++service_status_generation_;
        service_info_.cloud_enabled = false;
        refreshServiceStatus();
        updateControls();
    }
    if (!ok && !error.isEmpty()) setHostServiceError(error);
    if (completed) completed(ok);
}
#else
void AccountWindow::syncCloudHostIfEnabled(bool enable_cloud, std::function<void(bool)> completed) {
    if (!service_info_.installed) {
        if (completed) completed(true);
        return;
    }
    changeLinuxCloudReceiving(enable_cloud, std::move(completed));
}

void AccountWindow::changeLinuxCloudReceiving(bool enabled, std::function<void(bool)> completed) {
    if (service_operation_pending_) {
        if (completed) completed(false);
        return;
    }
    std::optional<HostServiceConfig> config;
    if (enabled) {
        const auto* device = p2p_account_device_id_v2(account_.get());
        const auto* installation = p2p_account_installation_id_v2(account_.get());
        if (!active_credentials_ || !device || !installation || !service_info_.cloud_installed) {
            setStatus(QStringLiteral("请先添加本机并安装云端被控服务。"));
            if (completed) completed(false);
            return;
        }
        config.emplace();
        config->server = active_credentials_->server;
        config->user = active_credentials_->user;
        config->password = active_credentials_->password;
        config->installation_id = QString::fromUtf8(installation);
        config->device_id = QString::fromUtf8(device);
        config->relay_only = options_.relay_only;
    }
    const auto device = config ? config->device_id : QString{};
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateControls();
    HostServiceAdapter::configure(this, HostConfigUpdate::cloud, enabled, config.value_or(HostServiceConfig{}), [this, enabled, device, completed = std::move(completed)](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            service_info_.cloud_enabled = enabled;
            service_info_.cloud_online = false;
            service_info_.device_id = device;
            service_info_.status = enabled ? QStringLiteral("正在连接云端服务器…") : QString{};
            setStatus(enabled ? QStringLiteral("已启用开机云端接收") : QStringLiteral("已停止云端接收"));
        } else {
            setHostServiceError(error);
        }
        updateControls();
        refreshServiceStatus();
        if (completed) completed(error.isEmpty());
    });
}

void AccountWindow::refreshServiceStatus() {
    if (service_status_pending_ || service_operation_pending_) return;
    const auto generation = service_status_generation_;
    service_status_pending_ = true;
    service_status_thread_ = std::jthread([this, generation] {
        const auto info = HostServiceAdapter::query();
        QMetaObject::invokeMethod(this, [this, generation, info = std::move(info)] {
            service_status_pending_ = false;
            if (generation != service_status_generation_) {
                refreshServiceStatus();
                return;
            }
            if (!info || *info == service_info_) {
                updateLocalAddresses();
                return;
            }
            if (info->lan_enabled) lan_host_port_ = info->lan_port;
            const bool online_changed = service_info_.cloud_online != info->cloud_online;
            service_info_ = *info;
            updateControls();
            if (online_changed) refresh();
        }, Qt::QueuedConnection);
    });
}
#endif

void AccountWindow::closeSessions() {
    refresh_.stop();
    status_clear_timer_.stop();
#if defined(Q_OS_LINUX)
    stopVirtualDesktop();
#endif
    delete viewer_.data();
    device_sessions_.clear();
    stopClientAliveBeacon();
}
