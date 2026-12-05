#include "lan_trust_ui.h"

#include "frameless_chrome.h"
#include <p2premote/lan_trust.h>

#include <QDateTime>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

#if defined(Q_OS_WIN)
#include "../../host/service_protocol.h"
#else
#include <QLocalSocket>
#include <sys/socket.h>
#endif

namespace {

constexpr int local_timeout_ms = 500;

QByteArray SendCommand(QByteArray command) {
    command.append('\n');
    QByteArray response;
#if defined(Q_OS_WIN)
    using namespace p2premote::service;
    const std::string address(p2premote::lan_control_pipe);
    const auto path = L"\\\\.\\pipe\\" + std::wstring(address.begin(), address.end());
    const auto deadline = GetTickCount64() + local_timeout_ms;
    if (!WaitNamedPipeW(path.c_str(), local_timeout_ms)) return {};
    const auto opened = CreateFileW(path.c_str(), kPipeClientAccess | READ_CONTROL, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (opened == INVALID_HANDLE_VALUE) return {};
    const winrt::handle pipe(opened);
    if (!SystemOwnedObject(pipe.get())) return {};
    const winrt::handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    const auto size = static_cast<DWORD>(command.size());
    DWORD count{};
    if (!event || !TransferPipeBytes(pipe.get(), event.get(), true, command.data(), size, count, deadline) ||
        count != size) return {};
    char bytes[2048];
    while (response.size() < 65536 &&
           TransferPipeBytes(pipe.get(), event.get(), false, bytes, sizeof(bytes), count, deadline) && count) {
        response.append(bytes, static_cast<qsizetype>(count));
        if (response.endsWith("\n\n")) return response;
    }
#else
    QLocalSocket pipe;
    pipe.connectToServer(QString::fromLatin1(p2premote::lan_control_socket));
    if (!pipe.waitForConnected(local_timeout_ms)) return {};
    ucred server{};
    socklen_t size = sizeof(server);
    if (getsockopt(static_cast<int>(pipe.socketDescriptor()), SOL_SOCKET, SO_PEERCRED, &server, &size) != 0 ||
        server.uid != 0 || pipe.write(command) != command.size()) return {};
    pipe.flush();
    if (pipe.bytesToWrite() && !pipe.waitForBytesWritten(local_timeout_ms)) return {};
    while (response.size() < 65536) {
        if (!pipe.bytesAvailable() && !pipe.waitForReadyRead(local_timeout_ms)) break;
        response += pipe.readAll();
        if (response.endsWith("\n\n")) return response;
    }
#endif
    return {};
}

QString DeviceType(const QString& kind) {
    return kind == QStringLiteral("web") ? QStringLiteral("网页") : QStringLiteral("客户端");
}

} // namespace

LanTrustUi::LanTrustUi(QWidget* window) : QObject(window), window_(window) {
    timer_.setInterval(600);
    connect(&timer_, &QTimer::timeout, this, [this] { refresh(); });
}

LanTrustUi::~LanTrustUi() {
    timer_.stop();
    if (worker_.joinable()) worker_.join();
    if (approval_) delete approval_.data();
    if (manager_) delete manager_.data();
}

void LanTrustUi::setWatching(bool watching) {
    if (timer_.isActive() == watching) return;
    if (watching) {
        timer_.start();
        refresh();
    } else {
        timer_.stop();
        commands_.clear();
        updateList("ok\n\n");
        if (status_) status_->setText(QStringLiteral("局域网接收已关闭。"));
    }
}

void LanTrustUi::refresh() {
    if (!pending_ && timer_.isActive()) request("list");
}

void LanTrustUi::send(QByteArray command) {
    if (pending_) commands_.enqueue(std::move(command));
    else request(std::move(command));
}

void LanTrustUi::request(QByteArray command) {
    pending_ = true;
    worker_ = std::jthread([this, command = std::move(command)] {
        auto response = SendCommand(command);
        QMetaObject::invokeMethod(this, [this, command, response = std::move(response)] {
            pending_ = false;
            if (command == "list") {
                if (timer_.isActive()) updateList(response);
            } else if (!response.startsWith("ok\n")) {
                auto* box = new QMessageBox(QMessageBox::Warning, QStringLiteral("局域网设备信任"),
                    QStringLiteral("操作未生效，连接请求可能已超时或本机桌面已锁定。"), QMessageBox::Ok,
                    manager_ ? static_cast<QWidget*>(manager_.data()) : window_);
                box->setAttribute(Qt::WA_DeleteOnClose);
                box->open();
            }
            if (!commands_.isEmpty()) request(commands_.dequeue());
            else if (command != "list") refresh();
        }, Qt::QueuedConnection);
    });
}

void LanTrustUi::updateList(const QByteArray& response) {
    const auto available = response.startsWith("ok\n");
    QStringList devices;
    QStringList pairing;
    if (available) {
        for (const auto& line : QString::fromUtf8(response).split(u'\n')) {
            if (line.startsWith(QStringLiteral("peer\t"))) devices.push_back(line);
            else if (line.startsWith(QStringLiteral("pair\t"))) pairing = line.split(u'\t');
        }
    }
    if (devices != devices_) {
        devices_ = std::move(devices);
        updateDevices();
    }
    if (status_) {
        const auto message = !available ? QStringLiteral("暂时无法读取列表。请确认被控服务已更新，并在已解锁的桌面操作。")
            : devices_.isEmpty() ? QStringLiteral("还没有已信任的设备。") : QString{};
        if (status_->text() != message) status_->setText(message);
    }
    if (available && pairing.size() >= 7) showApproval(pairing);
    else if (available && approval_) {
        disconnect(approval_.data(), nullptr, this, nullptr);
        approval_->close();
        approval_.clear();
    }
}

void LanTrustUi::showApproval(const QStringList& pairing) {
    if (pairing[1] == pairing_token_) return;
    if (approval_) {
        disconnect(approval_.data(), nullptr, this, nullptr);
        approval_->close();
        approval_.clear();
    }
    pairing_token_ = pairing[1];
    const auto flags = pairing.mid(7);
    const bool takeover = flags.contains(QStringLiteral("takeover"));
    const bool browser = pairing[4] == QStringLiteral("web");
    const auto message = takeover
        ? QStringLiteral("%1（%2，%3）请求接管本机。允许后会断开当前主控。\n请和新主控端核对配对数字 %4。")
        : QStringLiteral("%1（%2，%3）请求控制本机。\n请和主控端核对配对数字 %4，确认后再允许连接。");
    auto* box = new QMessageBox(QMessageBox::Question,
        takeover ? QStringLiteral("局域网接管请求") : QStringLiteral("局域网连接请求"),
        message.arg(pairing[5], DeviceType(pairing[4]), pairing[6], pairing[2]), QMessageBox::NoButton, window_);
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    QPushButton* remember{};
    if (!browser || flags.contains(QStringLiteral("trust"))) {
        remember = box->addButton(browser ? QStringLiteral("允许并信任此浏览器") : QStringLiteral("允许并信任"),
            QMessageBox::AcceptRole);
        if (browser) box->setInformativeText(QStringLiteral("信任后，此浏览器主动连接时可直接接管。"));
    }
    auto* once = box->addButton(QStringLiteral("仅本次允许"), QMessageBox::ActionRole);
    auto* deny = box->addButton(QStringLiteral("拒绝"), QMessageBox::RejectRole);
    box->setDefaultButton(deny);
    box->setEscapeButton(deny);
    approval_ = box;
    connect(box, &QMessageBox::finished, this, [this, box, remember, once, token = pairing[1].toLatin1()] {
        const auto* clicked = box->clickedButton();
        send("decide " + token + (remember && clicked == remember ? " remember" : clicked == once ? " once" : " deny"));
        approval_.clear();
    });
    box->show();
    box->raise();
    box->activateWindow();
}

void LanTrustUi::showDevices() {
    if (manager_) {
        manager_->show();
        manager_->raise();
        return;
    }
    auto* dialog = new FramelessDialog(QStringLiteral("已信任设备"), false, window_);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->resize(540, 330);
    manager_ = dialog;
    device_list_ = new QListWidget(dialog);
    dialog->contentLayout()->addWidget(device_list_, 1);
    status_ = new QLabel(QStringLiteral("正在读取设备列表…"), dialog);
    status_->setObjectName(QStringLiteral("muted"));
    status_->setWordWrap(true);
    dialog->contentLayout()->addWidget(status_);
    auto* actions = new QHBoxLayout;
    actions->addStretch();
    auto* remove = new QPushButton(QStringLiteral("解除信任"), dialog);
    auto* close = new QPushButton(QStringLiteral("关闭"), dialog);
    actions->addWidget(remove);
    actions->addWidget(close);
    dialog->contentLayout()->addLayout(actions);
    remove->setEnabled(false);
    connect(device_list_, &QListWidget::currentItemChanged, dialog,
        [remove](const QListWidgetItem* item) { remove->setEnabled(item != nullptr); });
    connect(remove, &QPushButton::clicked, dialog, [this] {
        if (const auto* item = device_list_->currentItem()) send("revoke " + item->data(Qt::UserRole).toByteArray());
    });
    connect(close, &QPushButton::clicked, dialog, &QDialog::close);
    connect(dialog, &QObject::destroyed, this, [this] { device_list_ = nullptr; status_ = nullptr; });
    updateDevices();
    refresh();
    dialog->show();
}

void LanTrustUi::updateDevices() {
    if (!device_list_) return;
    const auto selected = device_list_->currentItem() ? device_list_->currentItem()->data(Qt::UserRole) : QVariant{};
    device_list_->clear();
    for (const auto& row : devices_) {
        const auto fields = row.split(u'\t');
        if (fields.size() != 7) continue;
        auto* item = new QListWidgetItem(QStringLiteral("%1（%2） · %3").arg(fields[3], DeviceType(fields[2]), fields[4]),
            device_list_);
        item->setData(Qt::UserRole, fields[1].toLatin1());
        const auto added = QDateTime::fromSecsSinceEpoch(fields[5].toLongLong());
        const auto seen = QDateTime::fromSecsSinceEpoch(fields[6].toLongLong());
        item->setToolTip(QStringLiteral("信任时间 %1\n最近连接 %2").arg(QLocale().toString(added, QLocale::ShortFormat),
            QLocale().toString(seen, QLocale::ShortFormat)));
        if (selected == item->data(Qt::UserRole)) device_list_->setCurrentItem(item);
    }
}
