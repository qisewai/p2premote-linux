#include "stream_driver.h"
#include "credentials.h"

#include <QMessageBox>
#include <QPushButton>
#include <QString>
#if defined(Q_OS_WIN)
#include <windows.h>
#endif

namespace {

#if defined(Q_OS_WIN)
void setWait(QWinEventNotifier& notifier, HANDLE source) {
    const auto old = notifier.handle();
    if ((!old && !source) || (old && source && CompareObjectHandles(old, source))) return;
    HANDLE copy{};
    if (source) DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, 0, FALSE,
        DUPLICATE_SAME_ACCESS);
    notifier.setHandle(copy);
    if (old) CloseHandle(old);
    if (copy) notifier.setEnabled(true);
}
#endif

void runWhile(QTimer& timer, bool running) {
    if (running && !timer.isActive()) timer.start();
    else if (!running) timer.stop();
}

} // namespace

StreamDriver::StreamDriver(p2p_account* account, bool host, const QString& device, const p2p_render_target_v2& target,
    const LaunchOptions& options, QObject* parent, bool diagnostics) : QObject(parent) {
    const auto ice_trace = QString::fromStdWString(options.ice_trace).toUtf8();
    const auto latency_trace = QString::fromStdWString(options.latency_trace).toUtf8();
    const auto remote = device.toUtf8();
    const p2p_connection_options_v2 settings{ice_trace.constData(), latency_trace.constData(), options.stun.c_str(),
        options.stun_only, host, diagnostics};
    stream_.reset(p2p_stream_create_v2(account, host, remote.constData(), &target, &settings));
    initTimersAndWaits();
}

StreamDriver::StreamDriver(const LanConnectOptions& lan, const p2p_render_target_v2& target,
    const LaunchOptions& options, QWidget* pairing_surface, QObject* parent)
    : QObject(parent), pairing_surface_(pairing_surface) {
    const auto ice_trace = QString::fromStdWString(options.ice_trace).toUtf8();
    const auto latency_trace = QString::fromStdWString(options.latency_trace).toUtf8();
    const auto address = QString::fromStdWString(lan.host).toUtf8();
    const auto code = QString::fromStdWString(lan.access_code).toUtf8();
    const p2p_lan_options_v2 settings{address.constData(), lan.port, code.constData(), 0,
        ice_trace.constData(), latency_trace.constData()};
    stream_.reset(p2p_stream_create_lan_v2(0, &target, &settings));
    if (stream_ && !lan.expected_id.isEmpty() &&
        p2p_stream_expect_lan_device(stream_.get(), lan.expected_id.toLatin1().constData()) != P2P_OK) stream_.reset();
    initTimersAndWaits();
}

void StreamDriver::initTimersAndWaits() {
    if (!stream_) return;

#if defined(Q_OS_WIN)
    for (uint32_t kind = 0; kind < waits_.size(); ++kind) {
        connect(&waits_[kind], &QWinEventNotifier::activated, this, [this, kind] { dispatch(kind); });
    }
#else
    cursor_.setInterval(50);
    connect(&cursor_, &QTimer::timeout, this, [this] {
        p2p_stream_events_v2 events{};
        if (const auto result = p2p_stream_poll_events(handle(), &events); result != P2P_OK) {
            update(result);
            return;
        }
        if (!hasVideo()) {
            publishIfChanged();
        } else if (events.state != state_ || (events.input_ready != 0) != input_ready_) {
            publish();
        }
        publishPluginEvents();
    });
#endif
    tick_.setInterval(1000);
#if defined(Q_OS_WIN)
    cursor_.setInterval(33);
    heartbeat_.setInterval(150);
    connect(&tick_, &QTimer::timeout, this, [this] { update(p2p_stream_tick(handle())); });
    connect(&cursor_, &QTimer::timeout, this, [this] { p2p_stream_poll_cursor(handle()); });
    connect(&heartbeat_, &QTimer::timeout, this, [this] { p2p_stream_heartbeat(handle()); });
#else
    connect(&tick_, &QTimer::timeout, this, [this] {
        if (state_ != P2P_IDLE && state_ != P2P_STOPPED) update(p2p_stream_tick(handle()));
    });
#endif
    tick_.start();
}

StreamDriver::StreamDriver(p2p_account* account, const MachineConnectOptions& machine, const p2p_render_target_v2& target,
    const LaunchOptions& options, QObject* parent) : QObject(parent) {
    const auto ice_trace = QString::fromStdWString(options.ice_trace).toUtf8();
    const auto latency_trace = QString::fromStdWString(options.latency_trace).toUtf8();
    const auto server = machine.server.toUtf8();
    const auto number = machine.number.toUtf8();
    auto code = machine.code.toUtf8();
    const p2p_machine_options_v1 access{server.constData(), number.constData(), code.constData(), options.relay_only, 0};
    const p2p_connection_options_v2 settings{ice_trace.constData(), latency_trace.constData(), options.stun.c_str(),
        options.stun_only, 0, 0};
    stream_.reset(p2p_stream_create_machine_viewer(account, &target, &access, &settings));
    SecretStore::eraseTemporary(code);
    initTimersAndWaits();
}

StreamDriver::~StreamDriver() {
    if (lan_pairing_) delete lan_pairing_.data();
#if defined(Q_OS_WIN)
    for (auto& notifier : waits_) setWait(notifier, nullptr);
#endif
}

void StreamDriver::update(int result) {
    if (result != P2P_OK) {
        const auto error = QString::fromUtf8(p2p_last_error_utf8());
        const auto reason = error.toUtf8();
        p2p_stream_stop_v2(handle(), reason.constData());
        emit failed(error);
    }
    syncWaits();
    publish();
    publishPluginEvents();
}

void StreamDriver::resize(bool drawable) {
    if (handle()) {
        const auto result = p2p_stream_resize(handle(), drawable);
        if (result != P2P_OK) update(result);
        else syncWaits();
    }
}

#if defined(Q_OS_WIN)
void StreamDriver::dispatch(uint32_t kind) {
    const auto source = p2p_stream_wait_handle(handle(), kind);
    const auto watched = waits_[kind].handle();
    const bool matched = source && watched && CompareObjectHandles(source, watched);
    // QWinEventNotifier already consumed DXGI's frame-latency semaphore credit when waking on P2P_WAIT_PRESENT;
    // dispatch even if PresentReadyFrame() already presented so the semaphore credit is always returned.
    if (matched || (kind == P2P_WAIT_PRESENT && watched)) {
        const auto result = p2p_stream_dispatch(handle(), kind);
        if (result != P2P_OK) {
            update(result);
            return;
        }
        if (p2p_stream_state(handle()) != state_ || (p2p_stream_input_ready(handle()) != 0) != input_ready_) {
            publish();
        } else if (!hasVideo() && (kind == P2P_WAIT_PRESENT || kind == P2P_WAIT_SESSION)) {
            publishIfChanged();
        }
        if (kind == P2P_WAIT_SESSION) publishPluginEvents();
    }
    syncWaits();
}
#endif

void StreamDriver::syncWaits() {
#if defined(Q_OS_WIN)
    for (uint32_t kind = 0; kind < waits_.size(); ++kind) {
        setWait(waits_[kind], p2p_stream_wait_handle(handle(), kind));
    }
#endif
}

void StreamDriver::publish() {
    publishSnapshot(true);
}

void StreamDriver::publishIfChanged() {
    publishSnapshot(false);
}

void StreamDriver::publishPluginEvents() {
    if (!handle()) return;
    updateLanPairing();
    p2p_stream_notice_v1 notice{};
    while (p2p_stream_poll_notice(handle(), &notice) == P2P_OK) {
        emit noticeReceived(notice.level, notice.toast != 0, QString::fromUtf8(notice.source),
            QString::fromUtf8(notice.text), QString::fromUtf8(notice.detail));
    }
    emit uiCommandsReady();
}

void StreamDriver::updateLanPairing() {
    const auto code = QString::fromUtf8(p2p_stream_lan_pairing_code(handle()));
    if (code.isEmpty()) {
        if (lan_pairing_) lan_pairing_->close();
        return;
    }
    if (lan_pairing_) return;
    auto* box = new QMessageBox(QMessageBox::Question, QStringLiteral("确认被控端设备"),
        QStringLiteral("配对数字是 %1。请核对被控端弹窗中的数字。")
            .arg(code), QMessageBox::NoButton, pairing_surface_ ? pairing_surface_->window() : nullptr);
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    auto* confirm = box->addButton(QStringLiteral("数字一致"), QMessageBox::AcceptRole);
    auto* cancel = box->addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
    box->setDefaultButton(cancel);
    lan_pairing_ = box;
    connect(box, &QMessageBox::finished, this, [this, box, confirm, code] {
        lan_pairing_.clear();
        if (code == QString::fromUtf8(p2p_stream_lan_pairing_code(handle()))) {
            p2p_stream_confirm_lan_host(handle(), box->clickedButton() == confirm);
        }
    });
    box->open();
}

void StreamDriver::publishSnapshot(bool force) {
    if (!handle()) return;
    p2p_stream_snapshot_v2 snapshot{};
    if (p2p_stream_snapshot_v2_read(handle(), &snapshot) != P2P_OK) {
        emit failed(QString::fromUtf8(p2p_last_error_utf8()));
        return;
    }
    const bool input_ready = snapshot.input_ready != 0;
    const auto status = snapshot.status ? QString::fromUtf8(snapshot.status) : QString{};
    if (!force && snapshot.state == state_ && input_ready == input_ready_
        && snapshot.width == width_ && snapshot.height == height_
        && status == status_) {
        return;
    }
    state_ = snapshot.state;
    input_ready_ = input_ready;
    width_ = snapshot.width;
    height_ = snapshot.height;
    status_ = status;
#if defined(Q_OS_WIN)
    runWhile(cursor_, input_ready_);
    runWhile(heartbeat_, input_ready_);
#else
    runWhile(cursor_, state_ != P2P_IDLE && state_ != P2P_STOPPED);
#endif
    emit changed(snapshot);
}
