#include "device_session.h"
#include "app_settings.h"
#include "event_log.h"
#include "plugin_dialog.h"
#include "port_forward_dialog.h"
#include "tool_connection_progress.h"
#include <p2premote/machine_auth.h>
#include <p2premote/session_policy.h>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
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
      container_(std::make_unique<QWidget>()),
      code_kind_(address ? CodeKind::lan : machine ? CodeKind::machine : CodeKind::none),
      connection_code_(address ? QString::fromStdWString(address->access_code) : machine ? machine->code : QString{}) {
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
        save_on_connection_ = {};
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
        const bool state_changed = state_ != snapshot.state;
        const auto status = QString::fromUtf8(snapshot.status);
        const bool retry_code = state_changed && active() && snapshot.state == P2P_STOPPED && canRetryCode(status);
        if (state_changed) {
            const auto source = QStringLiteral("连接会话");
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
        if (retry_code) {
            retrying_code_ = true;
            if (port_forward_) port_forward_->waitForConnectionCode(true);
            if (file_progress_ && file_request_) {
                file_progress_->setStage(P2P_WAITING, QStringLiteral("等待重新输入连接码…"));
            }
            QTimer::singleShot(0, this, [this, status] { showConnectionCodeDialog(status); });
        }
        if (!active()) {
            if (!retrying_code_) {
                save_on_connection_ = {};
                if (file_request_) {
                    finishFileRequest();
                    emit toolError(status);
                }
            }
            dialogs_->closeAll();
        } else if (file_request_) {
            if (state_ == P2P_RECONNECTING) *file_request_ = {};
            if (file_progress_) file_progress_->setStage(state_, QStringLiteral("正在打开文件传输…"));
            dispatchFileTransfer();
        }
        if (state_ == P2P_STREAMING && save_on_connection_) {
            const auto save = std::exchange(save_on_connection_, {});
            save(connection_code_);
        }
        if (!container_->parentWidget()) emit usageChanged();
    });
    connect(&AppSettings::instance(), &AppSettings::pluginRegistrationChanged, this,
        [this](const QString& plugin, bool enabled) {
            if (!enabled && plugin == QStringLiteral("port-forward") && port_forward_) port_forward_->close();
        });
}

DeviceSession::~DeviceSession() {
    if (code_dialog_) delete code_dialog_.data();
    if (port_forward_) delete port_forward_.data();
}

bool DeviceSession::active() const { return state_ != P2P_IDLE && state_ != P2P_STOPPED; }

void DeviceSession::start() {
    if (!active() && !retrying_code_ && driver_->handle()) {
        driver_->update(p2p_stream_start(driver_->handle(), nullptr, 60));
    }
}

bool DeviceSession::updateConnectionCode(const QString& code) {
    if (active() || retrying_code_ || !driver_->handle() || code_kind_ == CodeKind::none) return false;
    if (code == connection_code_) return true;
    auto utf8 = code.toUtf8();
    const auto result = code_kind_ == CodeKind::lan
        ? p2p_stream_set_lan_code(driver_->handle(), utf8.constData())
        : p2p_stream_set_machine_code(driver_->handle(), utf8.constData());
    utf8.fill('\0');
    if (result == P2P_OK) connection_code_ = code;
    return result == P2P_OK;
}

void DeviceSession::saveOnConnection(std::function<void(const QString&)> save) {
    if (retrying_code_ || !driver_->handle()) return;
    if (state_ == P2P_STREAMING) save(connection_code_);
    else save_on_connection_ = std::move(save);
}

bool DeviceSession::canRetryCode(const QString& status) const {
    if (stopping_ || driver_failed_ || connection_code_.isEmpty()) return false;
    if (code_kind_ == CodeKind::machine) {
        return status == QStringLiteral("机器号或验证码不正确，或设备暂不可连接");
    }
    return code_kind_ == CodeKind::lan &&
        (status == QStringLiteral("被控码错误") || status == QStringLiteral("连接验证码错误") ||
         status == QStringLiteral("连接码错误") || status == QStringLiteral("本机连接码已过期"));
}

void DeviceSession::showConnectionCodeDialog(const QString& reason) {
    cancelCodeRetryIfUnused();
    if (!retrying_code_) return;
    auto* parent = container_->parentWidget() ? container_->window() : owner_;
    if (port_forward_ && port_forward_->startingRule()) parent = port_forward_->connectionPromptParent();
    else if (!container_->parentWidget() && file_wait_ && file_request_) parent = file_wait_.get();

    auto* dialog = new FramelessDialog(QStringLiteral("重新输入连接码"), false, parent);
    code_dialog_ = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setMinimumWidth(360);
    auto* message = new QLabel(dialog);
    message->setTextFormat(Qt::PlainText);
    message->setWordWrap(true);
    message->setText(QStringLiteral("%1\n请输入「%2」当前显示的连接码。").arg(reason, name));
    dialog->contentLayout()->addWidget(message);
    auto* fields = new QFormLayout;
    auto* code = new QLineEdit(dialog);
    code->setEchoMode(QLineEdit::Password);
    code->setMaxLength(64);
    fields->addRow(QStringLiteral("连接码"), code);
    dialog->contentLayout()->addLayout(fields);
    auto* validation = new QLabel(dialog);
    validation->hide();
    dialog->contentLayout()->addWidget(validation);
    auto* actions = new QHBoxLayout;
    actions->addStretch();
    auto* cancel = new QPushButton(QStringLiteral("取消"), dialog);
    auto* retry = new QPushButton(QStringLiteral("重新连接"), dialog);
    retry->setObjectName(QStringLiteral("primary"));
    actions->addWidget(cancel);
    actions->addWidget(retry);
    dialog->contentLayout()->addLayout(actions);
    const auto submit = [this, dialog, code, validation] {
        const auto text = code->text();
        auto utf8 = text.toUtf8();
        const bool valid = code_kind_ == CodeKind::lan
            ? p2premote::ValidLanAccessCode(std::string_view(utf8.constData(), utf8.size()))
            : p2premote::ValidMachineCode(std::string_view(utf8.constData(), utf8.size()));
        utf8.fill('\0');
        if (!valid) {
            validation->setText(code_kind_ == CodeKind::lan
                ? QStringLiteral("请输入 6 至 64 位连接码。") : QStringLiteral("请输入 8 至 64 位连接码。"));
            validation->show();
            code->setFocus();
            return;
        }
        retrying_code_ = false;
        if (!updateConnectionCode(text)) {
            retrying_code_ = true;
            validation->setText(QStringLiteral("未能更新连接码，请重新输入后再试。"));
            validation->show();
            return;
        }
        code->clear();
        dialog->accept();
        if (port_forward_) port_forward_->waitForConnectionCode(false);
        if (container_->parentWidget()) start();
        else startForTool();
    };
    connect(code, &QLineEdit::textChanged, validation, &QWidget::hide);
    connect(code, &QLineEdit::returnPressed, dialog, submit);
    connect(retry, &QPushButton::clicked, dialog, submit);
    connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(dialog, &QDialog::rejected, this, &DeviceSession::cancelCodeRetry);
    code->setFocus();
    dialog->open();
}

void DeviceSession::cancelCodeRetry() {
    if (!std::exchange(retrying_code_, false)) return;
    save_on_connection_ = {};
    if (port_forward_) {
        port_forward_->waitForConnectionCode(false);
        port_forward_->refresh();
    }
    if (file_request_) finishFileRequest();
    emit usageChanged();
}

void DeviceSession::cancelCodeRetryIfUnused() {
    if (!retrying_code_ || container_->parentWidget() || file_request_ ||
        (port_forward_ && port_forward_->startingRule())) return;
    if (code_dialog_) code_dialog_->reject();
    else cancelCodeRetry();
}

void DeviceSession::stop() {
    save_on_connection_ = {};
    if (retrying_code_ && code_dialog_) code_dialog_->reject();
    else cancelCodeRetry();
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
    cancelCodeRetryIfUnused();
    emit usageChanged();
}

bool DeviceSession::hasPortForwardWindow() const {
    return !port_forward_.isNull();
}

bool DeviceSession::needsConnection() const {
    return container_->parentWidget() || retrying_code_ || file_request_ || dialogs_->hasDialogs()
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
    cancelCodeRetryIfUnused();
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
        const auto usage_changed = [this] {
            cancelCodeRetryIfUnused();
            emit usageChanged();
        };
        connect(port_forward_, &PortForwardDialog::usageChanged, this, usage_changed);
        connect(port_forward_, &QObject::destroyed, this, usage_changed);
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
    } else if (lan) {
        slot->updateConnectionCode(QString::fromStdWString(lan->access_code));
    } else if (machine) {
        slot->updateConnectionCode(machine->code);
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
