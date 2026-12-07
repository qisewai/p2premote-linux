#include "device_session.h"
#include "app_settings.h"
#include "event_log.h"
#include "plugin_dialog.h"
#include "port_forward_dialog.h"
#include "tool_connection_progress.h"
#include <QPushButton>
#include <QHash>

#include <QVBoxLayout>
#include <QWidget>
#include <utility>
#include <algorithm>

namespace {

QString pluginSource(const QString& id) {
    static const QHash<QString, QString> names{
        {QStringLiteral("file-clipboard"), QStringLiteral("文件剪贴板")},
        {QStringLiteral("file-transfer"), QStringLiteral("文件传输")},
        {QStringLiteral("keyboard-sync"), QStringLiteral("键盘同步")},
        {QStringLiteral("adaptive-quality"), QStringLiteral("智能画质")},
        {QStringLiteral("shortcut-macros"), QStringLiteral("快捷输入")},
    };
    return names.value(id, id);
}

} // namespace

DeviceSession::DeviceSession(const QString& device, QString title, p2p_account* account, const LanConnectOptions* address,
    const MachineConnectOptions* machine, const LaunchOptions& options, QWidget* owner)
    : name(std::move(title)), account_bound(!address), owner_(owner),
      container_(std::make_unique<QWidget>()) {
#if defined(Q_OS_WIN)
    container_->setAttribute(Qt::WA_NativeWindow);
#endif
    surface_ = createVideoSurfaceAdapter([this] { emit fullscreenRequested(); }, container_.get());
    auto* layout = new QVBoxLayout(container_.get());
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(surface_->widget());
    const auto target = surface_->target();
    if (address) driver_ = std::make_unique<StreamDriver>(*address, target, options, container_.get(), this);
    else if (machine) driver_ = std::make_unique<StreamDriver>(account, *machine, target, options, this);
    else driver_ = std::make_unique<StreamDriver>(account, false, device, target, options, this);
    if (!driver_->handle()) {
        error_ = QString::fromUtf8(p2p_last_error_utf8());
        EventLog::instance().append(EventLevel::error, name, QStringLiteral("连接会话"), error_);
    }
    dialogs_ = std::make_unique<PluginDialogManager>(owner, this);
    dialogs_->setRemoteDeviceName(this->name);
    connect(dialogs_.get(), &PluginDialogManager::portForwardRequested, this, &DeviceSession::openPortForward);
    connect(dialogs_.get(), &PluginDialogManager::fileTransferPresented, this, [this] {
        if (file_request_ && file_request_->invoked) finishFileRequest();
    });
    connect(dialogs_.get(), &PluginDialogManager::fileTransferUnavailable, this, [this](const QString& message) {
        if (file_request_) finishFileRequest();
        emit toolError(message);
    });
    connect(dialogs_.get(), &PluginDialogManager::dialogsChanged, this, &DeviceSession::usageChanged);
    connect(this, &DeviceSession::toolError, this, [this](const QString& message) {
        EventLog::instance().append(EventLevel::error, name, QStringLiteral("文件传输"), message);
    });
    connect(driver_.get(), &StreamDriver::noticeReceived, this,
        [this](int level, bool, const QString& source, const QString& message, const QString& detail) {
            EventLog::instance().append(static_cast<EventLevel>(level), name, pluginSource(source), message, detail);
        });
    connect(driver_.get(), &StreamDriver::failed, this, [this](const QString& message) {
        driver_failed_ = true;
        EventLog::instance().append(EventLevel::error, name, QStringLiteral("连接会话"), message);
        if (!file_request_) return;
        finishFileRequest();
        emit toolError(message);
    });
    connect(driver_.get(), &StreamDriver::uiCommandsReady, this, [this] {
        if (file_request_) dispatchFileTransfer();
        dialogs_->poll(driver_->handle());
    });
    connect(driver_.get(), &StreamDriver::changed, this, [this](const p2p_stream_snapshot_v2& snapshot) {
        if (state_ != snapshot.state) {
            const auto source = QStringLiteral("连接会话");
            const auto status = QString::fromUtf8(snapshot.status);
            if (snapshot.state == P2P_STREAMING) {
                EventLog::instance().append(EventLevel::info, name, source, QStringLiteral("会话已连接"), status);
            } else if (snapshot.state == P2P_RECONNECTING) {
                EventLog::instance().append(EventLevel::warning, name, source, QStringLiteral("正在重新连接"), status);
            } else if (snapshot.state == P2P_STOPPED && !driver_failed_) {
                EventLog::instance().append(stopping_ ? EventLevel::info : EventLevel::error,
                    name, source, status.isEmpty() ? QStringLiteral("会话已断开") : status);
            }
        }
        state_ = snapshot.state;
        driver_failed_ = false;
        if (!active()) {
            if (file_request_) {
                finishFileRequest();
                emit toolError(QString::fromUtf8(snapshot.status));
            }
            dialogs_->closeAll();
        } else if (file_request_) {
            if (state_ == P2P_RECONNECTING) *file_request_ = {};
            if (file_progress_) file_progress_->setStage(state_, QStringLiteral("正在打开文件传输…"));
            dispatchFileTransfer();
        }
        if (!container_->parentWidget()) emit usageChanged();
    });
    connect(&AppSettings::instance(), &AppSettings::pluginRegistrationChanged, this,
        [this](const QString& plugin, bool enabled) {
            if (!enabled && plugin == QStringLiteral("port-forward") && port_forward_) port_forward_->close();
        });
}

DeviceSession::~DeviceSession() {
    if (port_forward_) delete port_forward_.data();
}

bool DeviceSession::active() const { return state_ != P2P_IDLE && state_ != P2P_STOPPED; }

void DeviceSession::start() {
    if (!active() && driver_->handle()) driver_->update(p2p_stream_start(driver_->handle(), nullptr, 60));
}

void DeviceSession::updateMachineCode(const QString& code) {
    if (active() || !driver_->handle()) return;
    auto utf8 = code.toUtf8();
    const auto result = p2p_stream_set_machine_code(driver_->handle(), utf8.constData());
    utf8.fill('\0');
    if (result != P2P_OK) driver_->update(result);
}

void DeviceSession::stop() {
    if (driver_->handle()) {
        stopping_ = true;
        driver_->update(p2p_stream_stop_v2(driver_->handle(), nullptr));
        stopping_ = false;
    }
}

QWidget* DeviceSession::attachDesktop(QWidget* parent) {
    container_->setParent(parent);
    return container_.get();
}

void DeviceSession::detachDesktop() {
    surface_->setFirstFrameCallback({});
    surface_->hideOverlays();
    container_->hide();
    container_->setParent(nullptr);
    driver_->resize(false);
    if (driver_->handle()) {
        const p2p_audio_options_v1 muted{};
        p2p_stream_set_audio(driver_->handle(), &muted);
    }
    emit usageChanged();
}

bool DeviceSession::hasPortForwardWindow() const {
    return !port_forward_.isNull();
}

bool DeviceSession::needsConnection() const {
    return container_->parentWidget() || file_request_ || dialogs_->hasDialogs()
        || (port_forward_ && port_forward_->startingRule())
        || (active() && p2p_stream_tunnel_read(driver_->handle()) > 0);
}

void DeviceSession::startForTool() {
    if (active() || !driver_->handle()) return;
    if (!container_->parentWidget()) {
        const p2p_audio_options_v1 muted{};
        p2p_stream_set_audio(driver_->handle(), &muted);
        driver_->resize(false);
    }
    start();
}

void DeviceSession::openTool(DeviceAction action) {
    if (action == DeviceAction::port_forward) {
        openPortForward();
        emit usageChanged();
        return;
    }
    if (action != DeviceAction::file_transfer) return;
    if (!driver_->handle()) {
        emit toolError(error_);
        emit usageChanged();
        return;
    }
    if (!file_request_) file_request_.emplace();
    if (state_ == P2P_STREAMING) dispatchFileTransfer();
    if (file_request_) showFileProgress();
    startForTool();
}

void DeviceSession::showFileProgress() {
    if (!file_wait_) {
        file_wait_ = std::make_unique<FramelessDialog>(QStringLiteral("文件传输 · %1").arg(name), false, owner_);
        file_wait_->setMinimumWidth(320);
        file_progress_ = new ToolConnectionProgress(file_wait_->contentWidget());
        file_wait_->contentLayout()->addWidget(file_progress_);
        auto* cancel = new QPushButton(QStringLiteral("取消"), file_wait_->contentWidget());
        file_wait_->contentLayout()->addWidget(cancel, 0, Qt::AlignRight);
        connect(cancel, &QPushButton::clicked, file_wait_.get(), &QDialog::reject);
        connect(file_wait_.get(), &QDialog::rejected, this, &DeviceSession::finishFileRequest);
    }
    file_progress_->setStage(state_, QStringLiteral("正在打开文件传输…"));
    file_wait_->show();
    file_wait_->raise();
    file_wait_->activateWindow();
}

void DeviceSession::finishFileRequest() {
    file_request_.reset();
    if (file_wait_) file_wait_->hide();
    emit usageChanged();
}

void DeviceSession::dispatchFileTransfer() {
    if (!file_request_ || state_ != P2P_STREAMING) return;
    if (!file_request_->wait.isValid()) file_request_->wait.start();
    if (!file_request_->invoked) {
        const auto count = p2p_stream_read_menu(driver_->handle());
        for (size_t i = 0; i < count; ++i) {
            p2p_menu_item item{};
            if (p2p_stream_menu_item(driver_->handle(), i, &item) == P2P_OK &&
                QByteArrayView(item.plugin_id) == "file-transfer" && QByteArrayView(item.menu) == "tools") {
                if (p2p_stream_invoke_menu(driver_->handle(), item.id) == P2P_OK) {
                    file_request_->invoked = true;
                }
                break;
            }
        }
    }
    if (file_request_->wait.hasExpired(5000)) {
        finishFileRequest();
        emit toolError(QStringLiteral("本机文件传输插件未能打开窗口"));
    }
}

void DeviceSession::openPortForward() {
    if (!AppSettings::portForwardEnabled()) return;
    if (!port_forward_) {
        port_forward_ = new PortForwardDialog(driver_.get(), name, owner_);
        connect(port_forward_, &PortForwardDialog::connectionRequested, this, &DeviceSession::startForTool);
        connect(port_forward_, &PortForwardDialog::usageChanged, this, &DeviceSession::usageChanged);
        connect(port_forward_, &QObject::destroyed, this, &DeviceSession::usageChanged);
    }
    port_forward_->refresh();
    if (port_forward_->isMinimized()) port_forward_->showNormal();
    else port_forward_->show();
    port_forward_->raise();
    port_forward_->activateWindow();
}

DeviceSessions::DeviceSessions(QWidget* owner) : owner_(owner) {}

DeviceSession* DeviceSessions::cloud(p2p_account* account, const QString& id, const QString& name,
    const LaunchOptions& options) {
    return acquire(id, name, account, nullptr, nullptr, options);
}

DeviceSession* DeviceSessions::local(const LanConnectOptions& lan, const QString& name, const LaunchOptions& options) {
    const auto endpoint = QStringLiteral("%1:%2").arg(QString::fromStdWString(lan.host)).arg(lan.port);
    return acquire(endpoint + u'/' + lan.expected_id, name.isEmpty() ? endpoint : name, nullptr, &lan, nullptr, options);
}

DeviceSession* DeviceSessions::machine(p2p_account* account, const MachineConnectOptions& machine,
    const LaunchOptions& options, const QString& name) {
    return acquire(machine.server + u'/' + machine.number, name.isEmpty() ? machine.number : name, account, nullptr, &machine, options);
}

DeviceSession* DeviceSessions::acquire(const QString& device, const QString& name, p2p_account* account,
    const LanConnectOptions* lan, const MachineConnectOptions* machine, const LaunchOptions& options) {
    const auto key = (lan ? QStringLiteral("lan:") : machine ? QStringLiteral("machine:") : QStringLiteral("cloud:")) + device;
    auto& slot = sessions_[key];
    if (!slot) {
        slot = std::make_unique<DeviceSession>(device, name, account, lan, machine, options, owner_);
        auto* session = slot.get();
        connect(session, &DeviceSession::toolError, this, [this, name = session->name](const QString& error) {
            emit toolError(QStringLiteral("%1 · %2").arg(name, error));
        });
        connect(session, &DeviceSession::usageChanged, this, [this, key, session = QPointer(session)] {
            if (!session || session->needsConnection()) return;
            if (!session->hasPortForwardWindow()) sessions_.erase(key);
            else if (session->active()) session->stop();
        }, Qt::QueuedConnection);
    } else if (lan && !slot->active() && slot->driver()->handle()) {
        auto code = QString::fromStdWString(lan->access_code).toUtf8();
        p2p_stream_set_lan_code(slot->driver()->handle(), code.constData());
        code.fill('\0');
    } else if (machine) {
        slot->updateMachineCode(machine->code);
    }
    return slot.get();
}

bool DeviceSessions::activeCloud(const QString& id) const {
    const auto it = sessions_.find(QStringLiteral("cloud:") + id);
    return it != sessions_.end() && it->second->active();
}
bool DeviceSessions::activeMachine(const QString& server, const QString& number) const {
    const auto it = sessions_.find(QStringLiteral("machine:") + server + u'/' + number);
    return it != sessions_.end() && it->second->active();
}
bool DeviceSessions::busy() const {
    return std::ranges::any_of(sessions_, [](const auto& entry) { return entry.second->needsConnection(); });
}
void DeviceSessions::clearCloud() { std::erase_if(sessions_, [](const auto& item) { return item.second->account_bound; }); }
void DeviceSessions::clear() { sessions_.clear(); }
