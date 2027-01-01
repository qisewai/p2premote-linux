#include "account_window.h"
#include <QJsonArray>
#include <p2premote/machine_auth.h>
#include "app_settings.h"
#include "app_theme.h"
#include "event_log.h"
#include "frameless_chrome.h"
#include "settings_dialog.h"
#include "single_instance.h"
#include "update_client.h"

#include <p2premote/session_policy.h>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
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
#include <QRegularExpression>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QNetworkInterface>
#include <QSet>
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

const auto machine_host_secret = QStringLiteral("machine-host-access-code");
const auto local_code_secret = QStringLiteral("local-host-connection-code");
const auto lan_host_legacy_secret = QStringLiteral("lan-host-access-code");
const auto lan_favorites_key = QStringLiteral("lan/favorites");

QString lanFavoriteSecret(const QString& id) { return QStringLiteral("lan-favorite:") + id; }
QString lanNumber(const QString& id) {
    char number[10]{};
    return p2p_lan_device_number(id.toLatin1().constData(), number) == P2P_OK ? QString::fromLatin1(number) : QString{};
}

QString formatNineDigits(const QString& digits) {
    if (digits.size() != 9) return digits;
    return QStringLiteral("%1 %2 %3").arg(digits.left(3), digits.mid(3, 3), digits.right(3));
}

bool validMachineCode(const QString& value) {
    static const QRegularExpression expression(QStringLiteral("\\A[!-~]{8,64}\\z"));
    return expression.match(value).hasMatch();
}

QString randomMachineCode() {
    return QString::number(QRandomGenerator::system()->generate64(), 16).rightJustified(16, u'0');
}

constexpr int service_poll_interval_ms = 1500;
#if defined(Q_OS_WIN)
constexpr int service_status_grace_ms = 2 * service_poll_interval_ms;
#endif
constexpr int device_state_role = Qt::UserRole + 1;
constexpr int device_name_role = Qt::UserRole + 2;
constexpr int lan_port_role = Qt::UserRole + 3;
constexpr int device_platform_role = Qt::UserRole + 4;
constexpr int lan_id_role = Qt::UserRole + 5;
constexpr int lan_number_role = Qt::UserRole + 7;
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

#if defined(Q_OS_LINUX)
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
#endif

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

    if (state == QStringLiteral("unconfirmed")) dot_color = QColor(0xe7, 0xa0, 0x30);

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
        setMinimumHeight(252);
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(24, 24, 24, 24);
        layout->setSpacing(10);
        layout->addStretch(2);
        layout->addSpacing(58); // room for painted center icon

        subtitle_ = new QLabel(this);
        subtitle_->setTextFormat(Qt::PlainText);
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
        if (subtitle_->text() == subtitle && action_->text() == button_text &&
            action_->isEnabled() == button_enabled && online_style_ == online_style) return;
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
    startClientAliveBeacon();
    setWindowTitle(QStringLiteral("P2P Remote"));
    resize(960, 640);
    setMinimumSize(820, 540);


    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    auto* shell = new QFrame(this);
    shell->setObjectName(QStringLiteral("framelessShell"));
    auto* shell_layout = new QVBoxLayout(shell);
    shell_layout->setContentsMargins(1, 1, 1, 1);
    shell_layout->setSpacing(0);

    title_bar_ = new TitleBar(this, QStringLiteral("P2P Remote"), true, true, shell);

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

    status_ = new QLabel(right_pane);
    status_->setObjectName(QStringLiteral("status"));
    status_->setWordWrap(true);
    status_->setTextFormat(Qt::PlainText);
    status_->hide();
    right_layout->addWidget(status_);

    split->addWidget(right_pane, 1);
    shell_layout->addWidget(workspace, 1);
    outer->addWidget(shell);

    status_clear_timer_.setSingleShot(true);
    status_clear_timer_.setInterval(5000);
    connect(&status_clear_timer_, &QTimer::timeout, this, [this] {
        if (status_) status_->hide();
    });

    connect(&AppSettings::instance(), &AppSettings::changed, this, [this](const AppSettingsData& next) {
        if (updater_) {
            updater_->applySettings(next.auto_check_updates, next.auto_download_updates, next.update_mirror_url);
        }
        renderDevices(true);
        if (local_nav_btn_ && local_status_pill_) {
            local_nav_btn_->setIcon(makeSidebarDeviceIcon(local_status_pill_->property("state").toString()));
        }
        if (host_enable_switch_) host_enable_switch_->update();
#if defined(Q_OS_LINUX)
        if (hardware_encoding_switch_) hardware_encoding_switch_->update();
        if (lan_allow_switch_) lan_allow_switch_->update();
#endif
        if (hero_widget_) hero_widget_->update();
    });

    for (const auto& plugin : AppSettings::builtInFeatures()) {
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
    updateControls();
}

AccountWindow::~AccountWindow() {
    service_refresh_.stop();
    if (service_status_thread_.joinable()) service_status_thread_.join();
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

    local_nav_btn_ = new QPushButton(QStringLiteral("本机"), nav_body);
    local_nav_btn_->setObjectName(QStringLiteral("sidebarNavItem"));
    local_nav_btn_->setCheckable(true);
    local_nav_btn_->setChecked(true);
    local_nav_btn_->setFocusPolicy(Qt::NoFocus);
    local_nav_btn_->setIconSize(QSize(28, 18));
    local_nav_btn_->setIcon(makeSidebarDeviceIcon(QStringLiteral("offline"), false));
    local_nav_btn_->setToolTip(localComputerName());
    connect(local_nav_btn_, &QPushButton::clicked, this, &AccountWindow::showLocalPage);
    nav->addWidget(local_nav_btn_);

    auto* nav_div = new QFrame(nav_body);
    nav_div->setObjectName(QStringLiteral("divider"));
    nav->addSpacing(2);
    nav->addWidget(nav_div);
    nav->addSpacing(2);

    // Favorites and discovered devices share one scrollable sidebar.
    auto* lan_hdr = new QHBoxLayout;
    lan_hdr->setContentsMargins(0, 0, 0, 0);
    lan_hdr->setSpacing(2);
    auto* direct_lbl = new QLabel(QStringLiteral("设备"), nav_body);
    direct_lbl->setObjectName(QStringLiteral("sidebarSection"));
    lan_hdr->addWidget(direct_lbl, 1);
    lan_add_btn_ = new QPushButton(QStringLiteral("＋"), nav_body);
    lan_add_btn_->setObjectName(QStringLiteral("sidebarIconBtn"));
    lan_add_btn_->setToolTip(QStringLiteral("局域网 / Tailscale 直连或发现同网段设备"));
    lan_add_btn_->setFocusPolicy(Qt::NoFocus);
    connect(lan_add_btn_, &QPushButton::clicked, this, &AccountWindow::openLanConnectDialog);
    lan_hdr->addWidget(lan_add_btn_);
    lan_refresh_btn_ = new QPushButton(QStringLiteral("↻"), nav_body);
    lan_refresh_btn_->setObjectName(QStringLiteral("sidebarIconBtn"));
    lan_refresh_btn_->setToolTip(QStringLiteral("刷新局域网和 Tailscale 设备"));
    lan_refresh_btn_->setFocusPolicy(Qt::NoFocus);
    connect(lan_refresh_btn_, &QPushButton::clicked, this, [this] {
        if (lan_scanner_) p2p_lan_scanner_probe(lan_scanner_.get());
        tailnet_.refresh();
        refreshLanDevices();
    });
    lan_hdr->addWidget(lan_refresh_btn_);
    nav->addLayout(lan_hdr);

    devices_list_ = new QListWidget(nav_body);
    devices_list_->setObjectName(QStringLiteral("sidebarList"));
    devices_list_->setIconSize(QSize(28, 18));
    devices_list_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    devices_list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    nav->addWidget(devices_list_, 1);
    connect(devices_list_, &QListWidget::currentItemChanged, this, [this](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return;
        selectDevice(item->data(Qt::UserRole).toString());
    });
    connect(devices_list_, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return;
        connectDevice(item->data(Qt::UserRole).toString(), DeviceAction::desktop);
    });
    connect(&lan_discovery_timer_, &QTimer::timeout, this, &AccountWindow::refreshLanDevices);
    connect(&tailnet_, &TailnetDiscovery::changed, this, [this] { renderDevices(); });
    readLanFavorites();
    QTimer::singleShot(0, &tailnet_, &TailnetDiscovery::refresh);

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

    auto* quick_lan_btn = new QPushButton(QStringLiteral("＋  局域网 / Tailscale 直连"), page);
    quick_lan_btn->setCursor(Qt::PointingHandCursor);
    quick_lan_btn->setFocusPolicy(Qt::NoFocus);
    quick_lan_btn->setMinimumHeight(32);
    connect(quick_lan_btn, &QPushButton::clicked, this, &AccountWindow::openLanConnectDialog);
    hdr->addWidget(quick_lan_btn);

    layout->addLayout(hdr);

    // Card 1: 允许远程控制本机 (master service switch) + 允许局域网 / Tailscale 直连 (sub-switch when enabled)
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

    host_div_ = new QFrame(local_host_card_);
    host_div_->setObjectName(QStringLiteral("divider"));
    host_vbox->addWidget(host_div_);

    host_active_area_ = new QWidget(local_host_card_);
    auto* lan_vbox = new QVBoxLayout(host_active_area_);
    lan_vbox->setContentsMargins(0, 0, 0, 0);
    lan_vbox->setSpacing(14);

#if defined(Q_OS_LINUX)
    auto* lan_hdr = new QHBoxLayout;
    lan_hdr->setSpacing(16);
    auto* lan_title_col = new QVBoxLayout;
    lan_title_col->setContentsMargins(0, 0, 0, 0);
    lan_title_col->setSpacing(4);
    auto* lan_title = new QLabel(QStringLiteral("允许局域网 / Tailscale 直连"), host_active_area_);
    lan_title->setObjectName(QStringLiteral("summaryValue"));
    lan_title_col->addWidget(lan_title);
    local_lan_desc_ = new QLabel(
        QStringLiteral("开启后，同网段设备可凭局域网验证码连接"), host_active_area_);
    local_lan_desc_->setObjectName(QStringLiteral("muted"));
    local_lan_desc_->setWordWrap(true);
    lan_title_col->addWidget(local_lan_desc_);
    lan_hdr->addLayout(lan_title_col, 1);

    lan_allow_switch_ = new ToggleSwitch(host_active_area_);
    lan_allow_switch_->setToolTip(QStringLiteral("允许同网段设备请求连接本机"));
    connect(lan_allow_switch_, &QAbstractButton::toggled, this, &AccountWindow::setLanAllowEnabled);
    lan_hdr->addWidget(lan_allow_switch_, 0, Qt::AlignVCenter);
    lan_vbox->addLayout(lan_hdr);
#endif

    auto* code_tile = new QFrame(host_active_area_);
    code_tile->setObjectName(QStringLiteral("metricTile"));
    auto* code_vbox = new QVBoxLayout(code_tile);
    code_vbox->setContentsMargins(16, 14, 16, 14);
    code_vbox->setSpacing(6);
    auto* code_header = new QHBoxLayout;
    code_header->setSpacing(6);
    auto* code_caption = new QLabel(QStringLiteral("连接码"), code_tile);
    code_caption->setObjectName(QStringLiteral("metricLabel"));
    code_header->addWidget(code_caption, 1);
    code_vbox->addLayout(code_header);
    local_code_value_ = new QLineEdit(code_tile);
    local_code_value_->setObjectName(QStringLiteral("codeDisplay"));
    local_code_value_->setAccessibleName(code_caption->text());
    local_code_value_->setReadOnly(true);
    code_vbox->addWidget(local_code_value_);
    local_code_sub_ = new QLabel(code_tile);
    local_code_sub_->setObjectName(QStringLiteral("muted"));
    local_code_sub_->setTextFormat(Qt::PlainText);
    local_code_sub_->setWordWrap(true);
    code_vbox->addWidget(local_code_sub_);

    local_code_copy_btn_ = new QPushButton(QStringLiteral("复制"), code_tile);
    local_code_copy_btn_->setObjectName(QStringLiteral("miniGhostBtn"));
    local_code_copy_btn_->setAccessibleName(QStringLiteral("复制连接码"));
    local_code_copy_btn_->setFocusPolicy(Qt::NoFocus);
    connect(local_code_copy_btn_, &QPushButton::clicked, this, [this] {
        const auto code = localConnectionCode();
        if (code.isEmpty() || p2premote::LanCodeExpired(localCodeExpiry())) {
            updateLocalPage();
            return;
        }
        if (auto* cb = QApplication::clipboard()) cb->setText(code);
        setStatus(QStringLiteral("已复制本机连接码。"));
    });
    code_header->addWidget(local_code_copy_btn_);

    local_code_edit_btn_ = new QPushButton(QStringLiteral("设置"), code_tile);
    local_code_edit_btn_->setObjectName(QStringLiteral("miniGhostBtn"));
    local_code_edit_btn_->setAccessibleName(QStringLiteral("设置连接码"));
    local_code_edit_btn_->setFocusPolicy(Qt::NoFocus);
    connect(local_code_edit_btn_, &QPushButton::clicked, this, &AccountWindow::configureLanCode);
    code_header->addWidget(local_code_edit_btn_);
#if defined(Q_OS_WIN)
    tailscale_copy_ = new QPushButton(QStringLiteral("复制 Tailscale 链接"), code_tile);
    tailscale_copy_->setObjectName(QStringLiteral("miniGhostBtn"));
    tailscale_copy_->setFocusPolicy(Qt::NoFocus);
    tailscale_copy_->hide();
    connect(tailscale_copy_, &QPushButton::clicked, this, [this] {
        if (service_info_.tailscale_authority.isEmpty()) return;
        const auto url = QStringLiteral("https://") + service_info_.tailscale_authority + '/';
        QApplication::clipboard()->setText(url);
        setStatus(QStringLiteral("已复制 Tailscale 网页地址，连接时仍需输入连接码。"));
    });
    code_header->addWidget(tailscale_copy_);
#endif
    lan_vbox->addWidget(code_tile);

#if defined(Q_OS_WIN)
    screens_ = new QComboBox(host_active_area_);
    screens_->setAccessibleName(QStringLiteral("共享显示器"));
    screens_->setMinimumWidth(168);
    connect(screens_, qOverload<int>(&QComboBox::activated), this, [this](int) {
        if (service_info_.installed) {
            QString error;
            if (!installOrUpdateHostService(HostConfigUpdate::monitor, false, &error)) {
                setHostServiceError(error, false);
            } else {
                setStatus(QStringLiteral("系统服务已切换共享显示器。"));
            }
        }
        updateLocalPage();
    });
    lan_vbox->addWidget(screens_, 0, Qt::AlignLeft);
#endif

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

    layout->addWidget(local_host_card_);
#if defined(Q_OS_LINUX)
    layout->addWidget(makeVirtualDesktopCard(page));
#endif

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

    detail_kind_tag_ = new QLabel(page);
    detail_kind_tag_->setObjectName(QStringLiteral("selfTag"));
    detail_kind_tag_->setTextFormat(Qt::PlainText);
    hdr->addWidget(detail_kind_tag_);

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
    edit_device_btn_ = makeStripBtn(QStringLiteral("编辑"));
    remove_device_btn_ = makeStripBtn(QStringLiteral("删除收藏"));

    auto makeSep = [&] {
        auto* s = new QFrame(strip);
        s->setObjectName(QStringLiteral("titleSeparator"));
        return s;
    };
    strip_row->addWidget(file_transfer_btn_, 1);
    strip_row->addWidget(makeSep());
    strip_row->addWidget(port_forward_btn_, 1);
    edit_device_sep_ = makeSep();
    strip_row->addWidget(edit_device_sep_);
    strip_row->addWidget(edit_device_btn_, 1);
    remove_device_sep_ = makeSep();
    strip_row->addWidget(remove_device_sep_);
    strip_row->addWidget(remove_device_btn_, 1);
    connect(edit_device_btn_, &QPushButton::clicked, this, &AccountWindow::editSelectedDevice);
    hero_vbox->addWidget(strip);

    layout->addWidget(hero_container);

    connect(file_transfer_btn_, &QPushButton::clicked, this, [this] {
        connectSelectedDevice(DeviceAction::file_transfer);
    });
    connect(port_forward_btn_, &QPushButton::clicked, this, [this] {
        connectSelectedDevice(DeviceAction::port_forward);
    });
    connect(remove_device_btn_, &QPushButton::clicked, this, &AccountWindow::removeSelectedDevice);

    layout->addStretch(1);
    return page;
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
#if defined(Q_OS_LINUX)
    tray_lan_allow_ = menu->addAction(QStringLiteral("允许局域网 / Tailscale 直连"), this, [this] {
        if (lan_allow_switch_ && lan_allow_switch_->isEnabled()) lan_allow_switch_->toggle();
    });
#endif
    menu->addAction(QStringLiteral("局域网 / Tailscale 直连…"), this, [this] {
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
                return AppSettings::setPluginRegistration(id, state) ? QString{} : QStringLiteral("保存功能状态失败。");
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

void AccountWindow::updateLocalPage() {
    const bool host_enabled = service_info_.installed;
    const bool ready = host_enabled
#if defined(Q_OS_LINUX)
        && !service_info_.needs_cleanup
#endif
        ;
    const bool service_lan_active = ready && service_info_.running && service_info_.lan_enabled;
    const bool lan_controlled = service_lan_active && service_info_.lan_desktop_control && service_info_.lan_state == P2P_STREAMING;
    const bool any_controlled = lan_controlled;
#if defined(Q_OS_LINUX)
    const bool lan_checked = host_enabled && (service_info_.lan_enabled || service_info_.enabled);
    const bool service_available = HostServiceAdapter::available() || service_info_.installed;
    const bool master_enabled = service_available && !service_operation_pending_;
    const bool service_controls_enabled = master_enabled && !service_info_.needs_cleanup;
#else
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
#if defined(Q_OS_LINUX)
    if (lan_allow_switch_) {
        lan_allow_switch_->setEnabled(host_enabled && service_controls_enabled);
        if (lan_allow_switch_->isChecked() != lan_checked) {
            const QSignalBlocker b(lan_allow_switch_);
            lan_allow_switch_->setChecked(lan_checked);
        }
    }
#endif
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
#if defined(Q_OS_LINUX)
    if (tray_lan_allow_) {
        tray_lan_allow_->setVisible(host_enabled);
        tray_lan_allow_->setEnabled(host_enabled && service_controls_enabled);
        tray_lan_allow_->setText(lan_checked ? QStringLiteral("关闭局域网 / Tailscale 直连") : QStringLiteral("允许局域网 / Tailscale 直连"));
    }
#endif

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
        } else if (host_enabled && service_lan_active) {
            local_status_pill_->setText(QStringLiteral("● 局域网可连接"));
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
            local_host_desc_->setText(QStringLiteral("远程主控已接入，退出软件后断开连接"));
        } else if (host_enabled) {
            local_host_desc_->setText(QStringLiteral("软件运行时支持锁屏控制，退出程序后停止接收远程连接"));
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
            local_host_desc_->setText(QStringLiteral("退出软件后停止接收远程连接"));
        } else {
            local_host_desc_->setText(QStringLiteral("开启后将安装并启动被控系统服务，关闭后将停止并移除服务"));
        }
#endif
    }

    if (host_div_) host_div_->setVisible(host_enabled);
    if (host_active_area_) host_active_area_->setVisible(host_enabled);
#if defined(Q_OS_WIN)
    if (tailscale_copy_) {
        const auto& authority = service_info_.tailscale_authority;
        tailscale_copy_->setVisible(service_lan_active && !authority.isEmpty());
        tailscale_copy_->setToolTip(authority.isEmpty() ? QString{} : QStringLiteral("https://") + authority + '/');
    }
#endif

    if (local_code_value_) {
        const auto code = localConnectionCode();
        const auto expiry = localCodeExpiry();
        const bool has_code = !code.isEmpty();
        const bool expired = has_code && expiry > 0 && p2premote::LanCodeExpired(expiry);
        const QString display = expired ? QString{} : code;
        const auto placeholder = expired || (ready && !has_code && !service_info_.needs_upgrade)
            ? QStringLiteral("正在生成连接码…") : QStringLiteral("未设置");
        if (local_code_value_->placeholderText() != placeholder) local_code_value_->setPlaceholderText(placeholder);
        if (local_code_value_->text() != display) {
            local_code_value_->setText(display);
            local_code_value_->setCursorPosition(0);
        }
        if (local_code_copy_btn_) local_code_copy_btn_->setEnabled(has_code && !expired);
        if (local_code_edit_btn_) {
            local_code_edit_btn_->setEnabled(host_enabled && service_controls_enabled && !service_info_.needs_upgrade &&
                !service_operation_pending_);
        }
        if (local_code_sub_) {
            const auto sub = QStringLiteral("局域网与 Tailscale 共用");
            if (local_code_sub_->text() != sub) local_code_sub_->setText(sub);
        }
    }
#if defined(Q_OS_LINUX)
    if (local_lan_desc_) {
        if (!service_info_.lan_status.isEmpty()) {
            local_lan_desc_->setText(service_info_.lan_status);
        } else if (lan_checked && !service_info_.lan_enabled) {
            local_lan_desc_->setText(QStringLiteral("设置局域网验证码后即可接收连接"));
        } else {
            local_lan_desc_->setText(QStringLiteral("开启后，同网段设备可凭局域网验证码连接"));
        }
    }
#endif

    if (screens_) {
        screens_->setVisible(screens_->count() > 1);
        screens_->setEnabled(service_controls_enabled && !any_controlled);
    }

    if (local_nav_btn_) local_nav_btn_->setChecked(viewing_local_);
}

void AccountWindow::updateDetailView() {
    if (viewing_local_) {
        if (right_stack_ && right_stack_->currentWidget() != local_page_) right_stack_->setCurrentWidget(local_page_);
        return;
    }
    using State = DirectDevice::State;
    const bool online = selected_.state == State::available;
    const bool busy = selected_.state == State::busy;
    const bool confirmed = online || busy;
    const bool fallback = selected_.state == State::lastKnown;
    const bool unconfirmed = selected_.state == State::unconfirmed;
    const bool can_connect = canConnectSelectedDevice();
    const auto kind = selected_.node.isEmpty() ? QStringLiteral("局域网") : QStringLiteral("Tailscale");
    if (detail_name_->text() != selected_.name) detail_name_->setText(selected_.name);
    const auto tag = fallback ? QStringLiteral("直连收藏") : kind;
    if (detail_kind_tag_->text() != tag) detail_kind_tag_->setText(tag);
    const QString status = online ? "● 可连接" : busy ? "● 控制中" : unconfirmed ? "● 节点在线"
                                                        : fallback ? "● 未发现" : "● 离线";
    if (detail_status_pill_->text() != status) detail_status_pill_->setText(status);
    setStyledProperty(detail_status_pill_, "state", online ? QStringLiteral("online")
        : busy ? QStringLiteral("busy") : QStringLiteral("offline"));

    QStringList info;
    if (!selected_.os.isEmpty()) info.append(selected_.os);
    if (!selected_.number.isEmpty()) info.append("局域网号 " + formatNineDigits(selected_.number));
    if (!selected_.address.isEmpty()) info.append(selected_.address + ":" + QString::number(selected_.port));
    QString subtitle = info.join(" · ");
    if (fallback) subtitle += "\n未发现设备，仍可尝试上次连接的地址";
    else if (!can_connect && unconfirmed) subtitle += "\n此节点没有可用的 Tailscale IPv4 地址";
    else if (unconfirmed) subtitle += "\n未收到远控服务的回复，请确认对方已开启 P2P Remote";
    else if (busy) subtitle += "\n正在被控制";
    hero_widget_->setContent(subtitle, !can_connect ? "暂不可连接" : confirmed ? "连接设备" : "尝试直连",
                             can_connect, confirmed);
    file_transfer_btn_->setEnabled(can_connect && file_transfer_enabled_);
    port_forward_btn_->setEnabled(can_connect && port_forward_enabled_);
    edit_device_btn_->setVisible(selected_.favorite);
    edit_device_sep_->setVisible(selected_.favorite);
    remove_device_btn_->setVisible(selected_.favorite);
    remove_device_sep_->setVisible(selected_.favorite);
}

void AccountWindow::updateControls() {
    updateLocalPage();
    updateDetailView();
}

void AccountWindow::setHostServiceEnabled(bool enabled) {
    if (!enabled) {
        const bool lan_controlled = service_info_.running && service_info_.lan_enabled
            && service_info_.lan_desktop_control && service_info_.lan_state == P2P_STREAMING;
        if (lan_controlled) {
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

    if (!installOrUpdateHostService(HostConfigUpdate::install, true, &error)) {
        setHostServiceError(error);
        updateControls();
        return;
    }
    setStatus(QStringLiteral("已安装并启动被控系统服务。"));
#else
    if (service_operation_pending_) {
        updateLocalPage();
        return;
    }
    HostServiceConfig config;
    if (enabled) {
        config.lan_enabled = false;
        config.lan_port = lan_host_port_ ? lan_host_port_ : static_cast<std::uint16_t>(P2P_LAN_DEFAULT_PORT);
    }
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateControls();
    setStatus(enabled ? QStringLiteral("正在安装并启动被控系统服务…") : QStringLiteral("正在停止并移除被控系统服务…"));
    HostServiceAdapter::configure(this, HostConfigUpdate::install, enabled, config, [this, enabled](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            if (!enabled) {
                service_info_ = {};
                setStatus(QStringLiteral("已停止并移除被控系统服务。"));
            } else {
                service_info_.installed = true;
                service_info_.lan_enabled = false;
                service_info_.enabled = false;
                setStatus(QStringLiteral("已安装并启动被控系统服务。"));
            }
        } else {
            setHostServiceError(error);
        }
        updateControls();
        refreshServiceStatus();
    });
#endif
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
        lease->setReadBufferSize(96);
        const auto read_code = [this, lease] {
            while (lease->canReadLine()) {
                const auto line = lease->readLine();
                const auto separator = line.indexOf(' ');
                bool parsed{};
                const auto expiry = line.first(std::max<qsizetype>(0, separator)).toLongLong(&parsed);
                const auto code = line.mid(separator + 1).chopped(1);
                if (!parsed || expiry < 0 || expiry > 4'102'444'800 || !validMachineCode(QString::fromLatin1(code))) {
                    lease->abort();
                    return;
                }
                const auto value = QString::fromLatin1(code);
                if (service_connection_code_ == value && service_connection_code_expiry_ == expiry) continue;
                service_connection_code_ = value;
                service_connection_code_expiry_ = expiry;
                updateLocalPage();
            }
            if (lease->bytesAvailable() >= lease->readBufferSize()) lease->abort();
        };
        connect(lease, &QLocalSocket::readyRead, lease, read_code);
        read_code();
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
void AccountWindow::startLanHostFromCli(std::uint16_t port) {
    lan_host_port_ = port ? port : P2P_LAN_DEFAULT_PORT;
    QString error;
    if (!installOrUpdateHostService(service_info_.installed ? HostConfigUpdate::lan : HostConfigUpdate::install,
            true, &error)) {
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
    if (host.isEmpty() || (!code.isEmpty() && (code.size() < 6 || code.size() > 64))) return;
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
    virtual_desktop_status_ = new QLabel(QStringLiteral("开启后可通过局域网或 Tailscale 连接。退出客户端时关闭桌面。"), card);
    virtual_desktop_status_->setObjectName(QStringLiteral("virtualDesktopStatus"));
    virtual_desktop_status_->setTextFormat(Qt::PlainText);
    virtual_desktop_status_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    virtual_desktop_status_->setWordWrap(true);
    layout->addWidget(virtual_desktop_status_);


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
        while (process->canReadLine()) {
            const auto line = process->readLine().trimmed();
            if (!line.startsWith(prefix) || virtual_desktop_stop_timer_.isActive()) continue;
            const auto profile = line.sliced(prefix.size());
            auto desktop = QStringLiteral("独立桌面");
            if (profile == "ubuntu") desktop = QStringLiteral("Ubuntu GNOME");
            else if (profile == "ukui") desktop = QStringLiteral("UKUI");
            else if (profile == "xfce") desktop = QStringLiteral("XFCE");
            else if (profile == "plasma") desktop = QStringLiteral("KDE Plasma");
            virtual_desktop_status_->setText(QStringLiteral("%1\n连接码 %2").arg(desktop, virtual_desktop_code_));
            virtual_desktop_button_->setText(QStringLiteral("关闭独立桌面"));
            virtual_desktop_button_->setEnabled(true);
            virtual_desktop_ready_ = true;
        }
    });
    connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        const bool requested = virtual_desktop_stop_timer_.isActive();
        virtual_desktop_stop_timer_.stop();
        virtual_desktop_ready_ = false;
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
    auto* process = virtual_desktop_process_;
    if (!process || process->state() == QProcess::NotRunning) return;
    process->terminate();
    if (!process->waitForFinished(virtual_desktop_stop_ms)) {
        process->kill();
        process->waitForFinished(500);
    }
}

void AccountWindow::setLanAllowEnabled(bool enabled) {
    if (!service_info_.installed) {
        updateLocalPage();
        return;
    }
    changeLinuxHostService(enabled);
}

void AccountWindow::changeLinuxHostService(bool enabled, QString code) {
    if (service_operation_pending_) return;
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateLocalPage();
    HostServiceConfig config;
    config.lan_port = lan_host_port_;
    auto expiry = localCodeExpiry();
    if (enabled && code.isEmpty()) code = localConnectionCode();
    if (enabled && !validMachineCode(code)) {
        code = randomMachineCode();
        expiry = QDateTime::currentSecsSinceEpoch() + 24 * 60 * 60;
    }
    config.connection_code = code;
    config.connection_code_expires_at = expiry;
    HostServiceAdapter::configure(this, HostConfigUpdate::lan, enabled, config, [this, enabled, code, expiry](const QString& error) {
        service_operation_pending_ = false;
        if (error.isEmpty()) {
            if (enabled) QSettings().setValue(QStringLiteral("local/codeExpiresAt"), expiry);
            if (enabled && !SecretStore::saveLan(local_code_secret, code)) {
                QMessageBox::information(this, QStringLiteral("本机连接码"),
                    QStringLiteral("系统凭据库无法保存此验证码，请先记录。\n\n%1").arg(code));
            }
            service_info_.enabled = enabled;
            if (!enabled) {
                service_info_.running = false;
                service_info_.lan_enabled = false;
                service_info_.lan_status.clear();
            }
            setStatus(enabled ? QStringLiteral("已开启局域网 / Tailscale 直连。") : QStringLiteral("已关闭局域网 / Tailscale 直连。"));
        } else {
            setHostServiceError(error);
        }
        updateLocalPage();
        refreshServiceStatus();
    });
}
#endif

QString AccountWindow::localConnectionCode() const {
#if defined(Q_OS_WIN)
    return service_info_.lan_access_code;
#else
    if (!service_connection_code_.isEmpty()) return service_connection_code_;
    const auto unified = SecretStore::readLan(local_code_secret);
    if (!unified.isEmpty()) return unified;
    const auto lan = SecretStore::readLan(lan_host_legacy_secret);
    if (validMachineCode(lan)) return lan;
    const auto machine = SecretStore::readLan(machine_host_secret);
    return machine.isEmpty() ? lan : machine;
#endif
}

qint64 AccountWindow::localCodeExpiry() const {
#if defined(Q_OS_WIN)
    return service_info_.connection_code_expires_at;
#else
    if (!service_connection_code_.isEmpty()) return service_connection_code_expiry_;
    QSettings settings;
    if (settings.contains(QStringLiteral("local/codeExpiresAt"))) {
        return settings.value(QStringLiteral("local/codeExpiresAt")).toLongLong();
    }
    return validMachineCode(SecretStore::readLan(lan_host_legacy_secret)) ? 0
        : settings.value(QStringLiteral("machine/codeExpiresAt")).toLongLong();
#endif
}

void AccountWindow::configureLanCode() {
    if (!service_info_.installed || service_operation_pending_) return;
    const auto previous = localConnectionCode();
    const auto previous_expiry = localCodeExpiry();
    const bool fixed = previous_expiry == 0 && validMachineCode(previous);
    FramelessDialog dialog(QStringLiteral("本机连接码"), false, this);
    auto* form = new QFormLayout;
    auto* mode = new QComboBox(&dialog);
    mode->addItems({QStringLiteral("临时连接码（24 小时）"), QStringLiteral("固定连接码")});
    mode->setCurrentIndex(fixed ? 1 : 0);
    auto* code = new QLineEdit(validMachineCode(previous) && !p2premote::LanCodeExpired(previous_expiry)
        ? previous : randomMachineCode(), &dialog);
    code->setMaxLength(64);
    code->setReadOnly(!fixed);
    auto* regenerate = new QPushButton(QStringLiteral("生成新码"), &dialog);
    regenerate->setEnabled(!fixed);
    auto* code_row = new QHBoxLayout;
    code_row->addWidget(code, 1);
    code_row->addWidget(regenerate);
    connect(mode, &QComboBox::currentIndexChanged, &dialog, [code, regenerate](int index) {
        code->setReadOnly(index == 0);
        regenerate->setEnabled(index == 0);
        if (index == 0) code->setText(randomMachineCode());
    });
    connect(regenerate, &QPushButton::clicked, &dialog, [code] { code->setText(randomMachineCode()); });
    form->addRow(QStringLiteral("有效期"), mode);
    form->addRow(QStringLiteral("连接码"), code_row);
    dialog.contentLayout()->addLayout(form);
    auto* save = new QPushButton(QStringLiteral("保存"), &dialog);
    save->setObjectName(QStringLiteral("primary"));
    dialog.contentLayout()->addWidget(save, 0, Qt::AlignRight);
    connect(save, &QPushButton::clicked, &dialog, [&] {
        if (validMachineCode(code->text())) dialog.accept();
        else QMessageBox::warning(&dialog, QStringLiteral("本机连接码"), QStringLiteral("请输入 8 至 64 位英文字母、数字或符号。"));
    });
    if (dialog.exec() != QDialog::Accepted) return;
    HostServiceConfig config;
    config.connection_code = code->text();
    const auto now = QDateTime::currentSecsSinceEpoch();
    config.connection_code_expires_at = mode->currentIndex() == 1 ? 0 :
        config.connection_code == previous && previous_expiry > now ? previous_expiry : now + 24 * 60 * 60;
    if (config.connection_code == previous && config.connection_code_expires_at == previous_expiry) return;
    service_operation_pending_ = true;
    ++service_status_generation_;
    updateControls();
    HostServiceAdapter::configure(this, HostConfigUpdate::connection_code, true, config,
        [this, secret = config.connection_code, expiry = config.connection_code_expires_at](const QString& error) {
            service_operation_pending_ = false;
            if (!error.isEmpty()) {
                setHostServiceError(error);
            } else {
#if defined(Q_OS_LINUX)
                service_connection_code_ = secret;
                service_connection_code_expiry_ = expiry;
#endif
                setStatus(QStringLiteral("已保存本机连接码。"));
            }
            refreshServiceStatus();
            updateControls();
        });
}

void AccountWindow::readLanFavorites() {
    const auto encoded = QSettings().value(lan_favorites_key).toByteArray();
    const auto rows = QJsonDocument::fromJson(encoded).array();
    for (const auto& row : rows) {
        const auto record = row.toObject();
        const auto id = record.value("id").toString();
        const auto port = record.value("port").toInt();
        const auto address = record.value("address").toString().left(128);
        if (!p2premote::ValidLanHostId(id.toStdString()) || address.isEmpty() || port <= 0 || port > 65535) continue;
        lan_favorites_.insert(id, {record.value("name").toString().left(128), address,
            static_cast<std::uint16_t>(port), record.value("lastConnected").toInteger(), record.value("node").toString()});
    }
    refreshLanDevices();
    renderDevices();
}

void AccountWindow::writeLanFavorites() {
    QJsonArray rows;
    for (auto it = lan_favorites_.cbegin(); it != lan_favorites_.cend(); ++it) {
        rows.append(QJsonObject{{"id", it.key()}, {"name", it->name}, {"address", it->address},
            {"port", static_cast<int>(it->port)}, {"lastConnected", it->last_connected}, {"node", it->node}});
    }
    QSettings().setValue(lan_favorites_key, QJsonDocument(rows).toJson(QJsonDocument::Compact));
    refreshLanDevices();
    renderDevices();
}

void AccountWindow::refreshLanDevices() {
    if (!lan_scanner_) {
        lan_scanner_.reset(p2p_lan_scanner_create(), p2p_lan_scanner_destroy);
        if (!lan_scanner_) return;
        lan_discovery_timer_.start(1200);
        p2p_lan_scanner_probe(lan_scanner_.get());
    }
    DirectDevices available;
    const auto count = p2p_lan_scanner_read(lan_scanner_.get());
    QSet<QString> local;
    if (count) {
        for (const auto& address : QNetworkInterface::allAddresses()) local.insert(address.toString());
    }
    for (size_t index = 0; index < count; ++index) {
        p2p_lan_peer_v1 peer{};
        if (p2p_lan_scanner_peer(lan_scanner_.get(), index, &peer) != P2P_OK) continue;
        DirectDevice device;
        device.id = winText(peer.id);
        device.address = winText(peer.address);
        const QHostAddress address(device.address);
        if (!p2premote::ValidLanHostId(device.id.toStdString()) || address.isNull() || address.isLoopback() ||
            local.contains(device.address) || !peer.port) continue;
        device.name = winText(peer.name).simplified().left(128);
        if (device.name.isEmpty()) device.name = device.address;
        device.number = QString::fromLatin1(p2p_lan_scanner_peer_number(lan_scanner_.get(), index));
        device.port = peer.port;
        device.state = peer.busy ? DirectDevice::State::busy : DirectDevice::State::available;
        available.insert(device.id, device);
    }
    if (lan_locations_ == available) return;
    lan_locations_ = std::move(available);
    renderDevices();
}

void AccountWindow::showLocalPage() {
    viewing_local_ = true;
    selected_ = {};
    if (local_nav_btn_) local_nav_btn_->setChecked(true);
    if (devices_list_) {
        const QSignalBlocker block(devices_list_);
        devices_list_->clearSelection();
        devices_list_->setCurrentRow(-1);
    }
    if (right_stack_ && local_page_) right_stack_->setCurrentWidget(local_page_);
    updateLocalPage();
}

void AccountWindow::renderDevices(bool force) {
    auto next = mergeDirectDevices(lan_favorites_, lan_locations_, tailnet_.peers());
    if (!force && next == devices_ && tailnet_visible_ == tailnet_.running() && devices_list_->count()) return;
    devices_ = std::move(next);
    tailnet_visible_ = tailnet_.running();
    using State = DirectDevice::State;
    QList<DirectDevice> favorites, lan, tailnet;
    for (const auto& device : std::as_const(devices_)) {
        if (device.favorite) favorites.append(device);
        else if (device.node.isEmpty()) lan.append(device);
        else tailnet.append(device);
    }
    QString key = selected_.key();
    if (!viewing_local_ && !devices_.contains(key) && !selected_.node.isEmpty()) {
        for (const auto& device : std::as_const(devices_)) {
            if (device.node == selected_.node) key = device.key();
        }
    }

    auto* list = devices_list_;
    const int scroll = list->verticalScrollBar()->value();
    const QSignalBlocker block(list);
    list->clear();
    const auto group = [&](const QString& title, QList<DirectDevice>& rows, const QString& empty) {
        auto* header = new QListWidgetItem(title + "  ·  " + QString::number(rows.size()), list);
        header->setFlags(Qt::NoItemFlags);
        auto font = list->font();
        font.setBold(true);
        header->setFont(font);
        if (rows.isEmpty()) {
            auto* hint = new QListWidgetItem(empty, list);
            hint->setFlags(Qt::NoItemFlags);
            return;
        }
        std::sort(rows.begin(), rows.end(), [](const DirectDevice& a, const DirectDevice& b) {
            if (a.state != b.state) return a.state < b.state;
            return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
        });
        for (const auto& device : std::as_const(rows)) {
            const bool ready = device.state == State::available;
            const bool busy = device.state == State::busy;
            const bool pending = device.state == State::unconfirmed;
            const auto state = ready ? "online" : busy ? "busy" : pending ? "unconfirmed" : "offline";
            const QString status = ready ? "可连接" : busy ? "控制中" : pending ? "节点在线"
                : device.state == State::offline ? "离线" : "未发现";
            QString text = device.name;
            if (!device.node.isEmpty()) {
                text += "\n" + (device.os.isEmpty() ? QStringLiteral("Tailscale") : device.os) + " · " + status;
            }
            auto* item = new QListWidgetItem(makeSidebarDeviceIcon(state, true), text, list);
            item->setData(Qt::UserRole, device.key());
            item->setToolTip((device.name + " · " + device.address + " · " + status).toHtmlEscaped());
            if (!viewing_local_ && key == device.key()) list->setCurrentItem(item);
        }
    };
    group("直连收藏", favorites, "连接后可收藏设备");
    if (tailnet_visible_) group("Tailscale 设备", tailnet, "暂无其他节点");
    group("局域网设备", lan, "未发现其他设备");
    list->verticalScrollBar()->setValue(scroll);
    if (!viewing_local_) {
        if (devices_.contains(key)) selectDevice(key);
        else showLocalPage();
    }
}

void AccountWindow::selectDevice(const QString& key) {
    const auto it = devices_.constFind(key);
    if (it == devices_.cend()) return;
    selected_ = *it;
    if (selected_.number.isEmpty() && !selected_.id.isEmpty()) selected_.number = lanNumber(selected_.id);
    viewing_local_ = false;
    local_nav_btn_->setChecked(false);
    right_stack_->setCurrentWidget(detail_page_);
    updateDetailView();
}

void AccountWindow::editSelectedDevice() {
    if (selected_.favorite) editLanFavorite();
}

void AccountWindow::editLanFavorite() {
    auto record = lan_favorites_.find(selected_.id);
    if (!selected_.favorite || record == lan_favorites_.end()) return;
    const auto key = lanFavoriteSecret(selected_.id);
    const auto existing_code = SecretStore::readLan(key);

    FramelessDialog dialog(QStringLiteral("编辑直连收藏"), false, this);
    dialog.resize(400, 220);
    auto* form = new QFormLayout;
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(10);

    auto* name_edit = new QLineEdit(record->name, &dialog);
    name_edit->setMaxLength(128);
    form->addRow(QStringLiteral("设备备注"), name_edit);

    auto* code_edit = new QLineEdit(existing_code, &dialog);
    code_edit->setMaxLength(64);
    code_edit->setEchoMode(QLineEdit::Password);
    code_edit->setPlaceholderText(QStringLiteral("留空则连接时再输入"));
    form->addRow(QStringLiteral("连接码"), code_edit);

    dialog.contentLayout()->addLayout(form);

    auto* btns = new QHBoxLayout;
    btns->addStretch(1);
    auto* cancel = new QPushButton(QStringLiteral("取消"), &dialog);
    auto* save = new QPushButton(QStringLiteral("保存"), &dialog);
    save->setObjectName(QStringLiteral("primary"));
    btns->addWidget(cancel);
    btns->addWidget(save);
    dialog.contentLayout()->addLayout(btns);

    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(save, &QPushButton::clicked, &dialog, [&] {
        const auto title = name_edit->text().trimmed();
        const auto code = code_edit->text();
        if (title.isEmpty()) {
            QMessageBox::warning(&dialog, QStringLiteral("编辑直连收藏"), QStringLiteral("请输入设备备注。"));
            name_edit->setFocus();
            return;
        }
        if (!code.isEmpty() && !p2premote::ValidLanAccessCode(code.toStdString())) {
            QMessageBox::warning(&dialog, QStringLiteral("编辑直连收藏"), QStringLiteral("连接码需为 6 至 64 位，或留空。"));
            code_edit->setFocus();
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted) return;

    record->name = name_edit->text().trimmed().left(128);
    const auto next_code = code_edit->text();
    if (next_code != existing_code) {
        const bool ok = next_code.isEmpty()
            ? (existing_code.isEmpty() || SecretStore::deleteLan(key))
            : SecretStore::saveLan(key, next_code);
        if (!ok) setStatus(QStringLiteral("备注已更新，系统凭据库未能保存连接码。"), true);
    }
    writeLanFavorites();
}

void AccountWindow::connectDevice(const QString& key, DeviceAction action) {
    const auto device = devices_.value(key);
    if (!device.canConnect()) return;
    auto code = device.favorite ? SecretStore::readLan(lanFavoriteSecret(device.id)) : QString{};
    bool remember = !code.isEmpty();
    if (code.isEmpty()) {
        FramelessDialog dialog(QStringLiteral("设备连接码"), false, this);
        auto* form = new QFormLayout;
        auto* input = new QLineEdit(&dialog);
        input->setMaxLength(64);
        input->setEchoMode(QLineEdit::Password);
        auto* remember_box = new QCheckBox(device.favorite ? "记住连接码" : "连接成功后收藏并记住连接码", &dialog);
        remember_box->setChecked(true);
        auto* label = new QLabel(device.name, &dialog);
        label->setTextFormat(Qt::PlainText);
        form->addRow(label, input);
        input->setPlaceholderText("输入被控端的连接码");
        form->addRow(remember_box);
        dialog.contentLayout()->addLayout(form);
        auto* connect_btn = new QPushButton(QStringLiteral("连接"), &dialog);
        dialog.contentLayout()->addWidget(connect_btn);
        connect(connect_btn, &QPushButton::clicked, &dialog, [&] {
            if (p2premote::ValidLanAccessCode(input->text().toStdString())) dialog.accept();
            else input->setFocus();
        });
        connect(input, &QLineEdit::returnPressed, connect_btn, &QPushButton::click);
        if (dialog.exec() != QDialog::Accepted) return;
        code = input->text();
        remember = remember_box->isChecked();
    }
    // A nested code dialog may have allowed a refresh. Never retarget an entered code.
    const auto current = devices_.value(key);
    if (!current.canConnect() || current.id != device.id || current.address != device.address ||
        current.port != device.port || current.node != device.node) {
        setStatus("设备地址或状态已改变，请重新选择设备。", true);
        return;
    }
    startLanConnection({device.address.toStdWString(), device.port, code.toStdWString(), device.id},
                       device.name, action, device.favorite || remember, remember, device.favorite, device.node);
}

void AccountWindow::startLanConnection(const LanConnectOptions& target, const QString& name, DeviceAction action,
    bool save, bool remember_code, bool existing_favorite, QString node) {
    auto* session = device_sessions_.local(target, name, options_);
    auto* driver = session->driver();
    if (save && driver->handle()) {
        const bool already_connected = p2p_stream_state(driver->handle()) == P2P_STREAMING;
        session->saveOnConnection([this, driver, host = QString::fromStdWString(target.host), port = target.port,
            name, remember_code, existing_favorite, already_connected, node](const QString& code) {
            const auto id = QString::fromLatin1(p2p_stream_lan_device_id(driver->handle()));
            if (!p2premote::ValidLanHostId(id.toStdString())) {
                setStatus(QStringLiteral("被控端升级后即可收藏此设备。"), true);
                return;
            }
            if (existing_favorite && !lan_favorites_.contains(id)) return;
            auto& entry = lan_favorites_[id];
            if (entry.name.isEmpty()) {
                entry.name = QString::fromUtf8(p2p_stream_lan_device_name(driver->handle())).left(128);
                if (entry.name.isEmpty()) entry.name = name;
            }
            if (!node.isEmpty()) entry.node = node;
            entry.address = host;
            entry.port = port;
            entry.last_connected = QDateTime::currentSecsSinceEpoch();
            const auto key = lanFavoriteSecret(id);
            const bool saved = already_connected || (remember_code
                ? SecretStore::saveLan(key, code)
                : SecretStore::readLan(key).isEmpty() || SecretStore::deleteLan(key));
            writeLanFavorites();
            if (!saved) setStatus(QStringLiteral("收藏已保存，系统凭据库未能更新连接码。"), true);
        });
    }
    if (action == DeviceAction::desktop) showDesktop(session);
    else session->openTool(action);
}

void AccountWindow::openLanConnectDialog() {
    FramelessDialog dialog(QStringLiteral("局域网 / Tailscale 直连"), false, this);
    dialog.resize(450, 420);

    auto scanner = lan_scanner_;
    if (!scanner) scanner.reset(p2p_lan_scanner_create(), p2p_lan_scanner_destroy);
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

    auto* form = new QFormLayout;
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(10);

    auto* host_edit = new QLineEdit(initial_host, &dialog);
    host_edit->setPlaceholderText(QStringLiteral("选择设备、输入局域网号或 IP／域名"));
    host_edit->setMaxLength(128);
    form->addRow(QStringLiteral("目标地址"), host_edit);

    auto* code_edit = new QLineEdit(&dialog);
    code_edit->setPlaceholderText(QStringLiteral("输入被控端的连接码"));
    code_edit->setMaxLength(64);
    code_edit->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("连接码"), code_edit);
    auto* favorite = new QCheckBox(QStringLiteral("连接成功后收藏设备"), &dialog);
    auto* remember_lan = new QCheckBox(QStringLiteral("记住连接码"), &dialog);
    remember_lan->setChecked(true);
    remember_lan->setEnabled(false);
    connect(favorite, &QCheckBox::toggled, remember_lan, &QCheckBox::setEnabled);
    form->addRow(favorite);
    form->addRow(remember_lan);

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
    QString chosen_addr, chosen_id;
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
            QString name, addr, state, status_txt, id, number;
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
            const auto id = winText(peer.id);
            const auto number = QString::fromLatin1(p2p_lan_scanner_peer_number(scanner.get(), i));
            rows.push_back({name, addr, state, status_txt, id, number, static_cast<int>(peer.port)});
            sig.push_back(QStringLiteral("%1|%2|%3|%4|%5|%6").arg(addr, name, id, number).arg(peer.port).arg(peer.busy ? 1 : 0));
        }
        if (last_empty_state == 2 && sig == last_peer_sig) return;
        last_empty_state = 2;
        last_peer_sig = sig;

        const auto prev_addr = peer_list->currentItem() ? peer_list->currentItem()->data(Qt::UserRole).toString() : QString{};
        const QSignalBlocker b(peer_list);
        peer_list->clear();
        for (const auto& row : rows) {
            auto* item = new QListWidgetItem(makeSidebarDeviceIcon(row.state, true),
                QStringLiteral("%1   ·   %2   (%3)   %4").arg(row.name, row.addr, row.status_txt, row.number), peer_list);
            item->setData(lan_id_role, row.id);
            item->setData(lan_number_role, row.number);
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

    const auto select = [&](QListWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsSelectable)) return false;
        const auto addr = item->data(Qt::UserRole).toString();
        chosen_addr = addr;
        chosen_id = item->data(lan_id_role).toString();
        chosen_name = item->data(device_name_role).toString();
        chosen_port = static_cast<std::uint16_t>(item->data(lan_port_role).toInt());
        host_edit->setText(addr);
        return true;
    };
    connect(peer_list, &QListWidget::itemClicked, &dialog, [&](QListWidgetItem* item) {
        if (select(item)) code_edit->setFocus();
    });
    connect(peer_list, &QListWidget::itemActivated, &dialog, [&](QListWidgetItem* item) {
        if (select(item)) go->click();
    });

    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(host_edit, &QLineEdit::returnPressed, &dialog, [code_edit] { code_edit->setFocus(); });
    connect(code_edit, &QLineEdit::returnPressed, go, &QPushButton::click);

    LanConnectOptions result;
    QString display_name;
    const auto endpoint = [&]() -> std::optional<std::pair<QString, std::uint16_t>> {
        const auto raw = host_edit->text().trimmed();
        if (raw.isEmpty()) {
            QMessageBox::warning(&dialog, QStringLiteral("局域网 / Tailscale 直连"), QStringLiteral("请输入目标设备地址。"));
            host_edit->setFocus();
            return std::nullopt;
        }
        QString host = raw;
        std::uint16_t port = (host == chosen_addr && chosen_port) ? chosen_port : P2P_LAN_DEFAULT_PORT;
        const int colon = raw.lastIndexOf(QLatin1Char(':'));
        if (colon > 0 && raw.indexOf(QLatin1Char(':')) == colon) {
            bool ok = false;
            const int parsed = raw.mid(colon + 1).toInt(&ok);
            if (!ok || parsed <= 0 || parsed > 65535) {
                QMessageBox::warning(&dialog, QStringLiteral("局域网 / Tailscale 直连"), QStringLiteral("地址格式无效。"));
                host_edit->setFocus();
                return std::nullopt;
            }
            host = raw.left(colon).trimmed();
            port = static_cast<std::uint16_t>(parsed);
        }
        return std::pair{host, port};
    };
    connect(go, &QPushButton::clicked, &dialog, [&] {
        const auto input = host_edit->text().simplified().remove(u' ');
        if (p2premote::ValidMachineNumber(input.toStdString())) {
            QListWidgetItem* match{};
            for (int i = 0; i < peer_list->count(); ++i) {
                auto* item = peer_list->item(i);
                if (item->data(lan_number_role).toString() != input) continue;
                if (match) {
                    QMessageBox::information(&dialog, QStringLiteral("局域网号重复"), QStringLiteral("请在列表中按设备名和 IP 选择设备。"));
                    return;
                }
                match = item;
            }
            if (!match) {
                QMessageBox::information(&dialog, QStringLiteral("未发现设备"), QStringLiteral("请重新扫描，或输入被控端的 IP 地址。"));
                return;
            }
            select(match);
        }
        const auto target = endpoint();
        if (!target) return;
        const auto& [host, port] = *target;
        const auto code = code_edit->text();
        if (!p2premote::ValidLanAccessCode(code.toStdString())) {
            QMessageBox::warning(&dialog, QStringLiteral("局域网 / Tailscale 直连"), QStringLiteral("请输入 6 至 64 位连接码。"));
            code_edit->setFocus();
            return;
        }
        QSettings().setValue(QStringLiteral("lan/lastTarget"), port == P2P_LAN_DEFAULT_PORT
            ? host : QStringLiteral("%1:%2").arg(host).arg(port));

        const auto expected = host == chosen_addr && port == chosen_port && p2premote::ValidLanHostId(chosen_id.toStdString())
            ? chosen_id : QString{};
        result = {host.toStdWString(), port, code.toStdWString(), expected};
        display_name = (!chosen_name.isEmpty() && host == chosen_addr) ? chosen_name : host;
        dialog.accept();
    });
    connect(code_edit, &QLineEdit::returnPressed, go, &QPushButton::click);

    host_edit->setFocus();

    if (dialog.exec() == QDialog::Accepted) {
        startLanConnection(result, display_name, DeviceAction::desktop, favorite->isChecked(), remember_lan->isChecked(), false);
    }
}

bool AccountWindow::canConnectSelectedDevice() const {
    return !viewing_local_ && selected_.canConnect();
}

void AccountWindow::connectSelectedDevice(DeviceAction action) {
    if (canConnectSelectedDevice()) connectDevice(selected_.key(), action);
}

void AccountWindow::showDesktop(DeviceSession* session) {
    if (!viewer_) {
        viewer_ = new RemoteWindow;
        connect(viewer_, &RemoteWindow::addTabRequested, this, &AccountWindow::restore);
        connect(viewer_, &RemoteWindow::closing, this, [this] { viewer_.clear(); });
    }
    viewer_->showSession(session);
}

void AccountWindow::removeSelectedDevice() {
    if (selected_.favorite) {
        const auto id = selected_.id;
        const auto name = selected_.name;
        QMessageBox confirm(QMessageBox::Question, QStringLiteral("删除直连收藏"),
            QStringLiteral("确定删除直连收藏「%1」？同时会清除已记住的连接码。").arg(name),
            QMessageBox::Yes | QMessageBox::No, this);
        confirm.setTextFormat(Qt::PlainText);
        confirm.setDefaultButton(QMessageBox::No);
        if (confirm.exec() != QMessageBox::Yes) return;
        const auto key = lanFavoriteSecret(id);
        if (!SecretStore::readLan(key).isEmpty() && !SecretStore::deleteLan(key)) {
            setStatus(QStringLiteral("无法从系统凭据库删除此设备的连接码。"), true);
            return;
        }
        lan_favorites_.remove(id);
        showLocalPage();
        writeLanFavorites();
        return;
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
    if (!status.running) tailscale_.setBackendPort(0);
    if (status.running != service_info_.running || status.installed != service_info_.installed) {
        ++service_status_generation_;
        service_status_age_.invalidate();
        service_info_ = status;
        updateControls();
    }
    if (!status.running || service_status_pending_) return;
    service_status_pending_ = true;
    const auto generation = service_status_generation_;
    service_status_thread_ = std::jthread([this, generation, status = std::move(status), authority = tailscale_.authority()]() mutable {
        auto info = HostServiceAdapter::queryWorker(std::move(status), authority);
        QMetaObject::invokeMethod(this, [this, generation, info = std::move(info)]() mutable {
            service_status_pending_ = false;
            if (generation != service_status_generation_) return;
            if (info.pipe_connected) {
                service_status_age_.start();
            } else if (service_status_age_.isValid() && !service_status_age_.hasExpired(service_status_grace_ms)) {
                return;
            }
            tailscale_.setBackendPort(info.lan_enabled && !info.needs_upgrade && !info.lan_access_code.isEmpty()
                ? info.lan_browser_port : 0);
            if (info.tailscale_authority != tailscale_.authority()) info.tailscale_authority.clear();
            const bool status_changed = service_info_.status != info.status
                || service_info_.lan_status != info.lan_status
                || service_info_.tailscale_authority != info.tailscale_authority
                || service_info_.cloud_enabled != info.cloud_enabled
                || service_info_.lan_enabled != info.lan_enabled
                || service_info_.state != info.state
                || service_info_.desktop_control != info.desktop_control
                || service_info_.lan_state != info.lan_state
                || service_info_.lan_desktop_control != info.lan_desktop_control
                || service_info_.needs_upgrade != info.needs_upgrade
                || service_info_.device_id != info.device_id
                || service_info_.lan_access_code != info.lan_access_code
                || service_info_.connection_code_expires_at != info.connection_code_expires_at
                || service_info_.machine_enabled != info.machine_enabled
                || service_info_.machine_number != info.machine_number;
            service_info_ = std::move(info);
            if (status_changed) updateControls();
        }, Qt::QueuedConnection);
    });
}

bool AccountWindow::installOrUpdateHostService(HostConfigUpdate update, bool enable_lan, QString* error) {
    HostServiceConfig config;
    config.monitor_index = std::max(0, screens_ ? screens_->currentIndex() : 0);

    if (enable_lan) {
        config.lan_enabled = true;
        config.lan_access_code = service_info_.lan_access_code;
        config.lan_port = lan_host_port_ ? lan_host_port_ : static_cast<std::uint16_t>(P2P_LAN_DEFAULT_PORT);
    }

    setStatus(QStringLiteral("正在更新被控系统服务（请在弹出的 UAC 窗口确认）…"));

    if (!HostServiceAdapter::configureSync(update, true, config, error)) {
        refreshServiceStatus();
        updateControls();
        return false;
    }
    refreshServiceStatus();
    updateControls();
    return true;
}

#else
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
            if (!info || *info == service_info_) return;
            if (info->lan_enabled) lan_host_port_ = info->lan_port;
            service_info_ = *info;
            updateControls();
        }, Qt::QueuedConnection);
    });
}
#endif

void AccountWindow::closeSessions() {
    status_clear_timer_.stop();
#if defined(Q_OS_LINUX)
    stopVirtualDesktop();
#endif
    delete viewer_.data();
    device_sessions_.clear();
    stopClientAliveBeacon();
}
