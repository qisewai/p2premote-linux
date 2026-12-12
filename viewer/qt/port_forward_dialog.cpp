#include "port_forward_dialog.h"
#include "app_theme.h"
#include "event_log.h"
#include "stream_driver.h"
#include "tool_connection_progress.h"

#include <p2premote/core_api.h>

#include <QAbstractItemView>
#include <QApplication>
#include <QClipboard>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyle>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <utility>

namespace {

QString formatEndpoint(const QString& address, std::uint16_t port) {
    return (address.contains(u':') ? QStringLiteral("[%1]:%2") : QStringLiteral("%1:%2")).arg(address).arg(port);
}

QString formatByteCount(std::uint64_t bytes) {
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024ULL * 1024) return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 1);
    if (bytes < 1024ULL * 1024 * 1024) {
        return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 2);
    }
    return QStringLiteral("%1 GB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
}

QString formatRuleStatus(const auto& row) {
    if (!row.last_error.isEmpty()) return row.last_error;
    if (!row.listening) return QStringLiteral("未监听");
    if (row.active_connections > 0) return QStringLiteral("监听中 · %1 活跃连接").arg(row.active_connections);
    return QStringLiteral("监听中 · 0 连接");
}

} // namespace

PortForwardDialog::PortForwardDialog(StreamDriver* driver, const QString& device_name, QWidget* parent)
    : FramelessDialog(
          QStringLiteral("端口转发 · %1").arg(device_name.isEmpty() ? QStringLiteral("远程主机") : device_name),
          false, parent),
      driver_(driver), device_name_(device_name) {
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("settingsDialog"));
    setMinimumSize(600, 320);
    resize(700, 420);

    auto* root = contentLayout();
    root->setContentsMargins(16, 12, 16, 16);
    root->setSpacing(12);

    auto* status_row = new QHBoxLayout;
    status_row->setSpacing(10);
    status_pill_ = new QLabel(contentWidget());
    status_pill_->setObjectName(QStringLiteral("statusPill"));
    status_row->addWidget(status_pill_);

    status_row->addStretch(1);
    new_rule_btn_ = new QPushButton(QStringLiteral("新增转发"), contentWidget());
    new_rule_btn_->setObjectName(QStringLiteral("primary"));
    new_rule_btn_->setCursor(Qt::PointingHandCursor);
    connect(new_rule_btn_, &QPushButton::clicked, this, &PortForwardDialog::openRuleEditor);
    status_row->addWidget(new_rule_btn_);
    root->addLayout(status_row);

    tree_ = new QTreeWidget(contentWidget());
    tree_->setColumnCount(5);
    tree_->setHeaderLabels({
        QStringLiteral("备注"),
        QStringLiteral("本机监听"),
        QStringLiteral("目标地址"),
        QStringLiteral("状态 / 连接"),
        QStringLiteral("流量（发 / 收）"),
    });
    tree_->setRootIsDecorated(false);
    tree_->setAlternatingRowColors(false);
    tree_->setSelectionMode(QAbstractItemView::SingleSelection);
    tree_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tree_->setUniformRowHeights(true);
    auto* header = tree_->header();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(3, QHeaderView::Stretch);
    header->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    connect(tree_, &QTreeWidget::itemSelectionChanged, this, &PortForwardDialog::updateActionButtons);
    root->addWidget(tree_, 1);

    feedback_label_ = new QLabel(contentWidget());
    feedback_label_->setWordWrap(true);
    feedback_label_->hide();
    root->addWidget(feedback_label_);

    auto* footer = new QHBoxLayout;
    footer->setSpacing(8);

    copy_addr_btn_ = new QPushButton(QStringLiteral("复制监听地址"), contentWidget());
    remove_btn_ = new QPushButton(QStringLiteral("停止转发"), contentWidget());
    auto* close_btn = new QPushButton(QStringLiteral("关闭"), contentWidget());

    copy_addr_btn_->setCursor(Qt::PointingHandCursor);
    remove_btn_->setCursor(Qt::PointingHandCursor);
    close_btn->setCursor(Qt::PointingHandCursor);

    connect(copy_addr_btn_, &QPushButton::clicked, this, &PortForwardDialog::copySelectedAddress);
    connect(remove_btn_, &QPushButton::clicked, this, &PortForwardDialog::removeSelectedRule);
    connect(close_btn, &QPushButton::clicked, this, &QDialog::close);

    footer->addWidget(copy_addr_btn_);
    footer->addWidget(remove_btn_);
    footer->addStretch(1);
    footer->addWidget(close_btn);
    root->addLayout(footer);

    createRuleEditor();
    poll_timer_.setInterval(1000);
    connect(&poll_timer_, &QTimer::timeout, this, &PortForwardDialog::refresh);
    if (driver_) {
        connect(driver_, &StreamDriver::failed, this, [this](const QString& message) {
            if (!startingRule()) return;
            finishWaiting();
            showEditorError(message);
        });
        connect(driver_, &StreamDriver::changed, this, [this](const p2p_stream_snapshot_v2& snapshot) {
            connection_status_ = QString::fromUtf8(snapshot.status);
            refresh();
        });
    }

    refresh();
}

void PortForwardDialog::createRuleEditor() {
    editor_ = new FramelessDialog(QStringLiteral("新增端口转发"), false, this);
    editor_->setObjectName(QStringLiteral("settingsDialog"));
    editor_->setMinimumWidth(480);
    auto* fields = editor_->contentWidget();
    auto* form = new QGridLayout;
    form->setColumnStretch(1, 1);
    form->setHorizontalSpacing(8);
    listen_address_edit_ = new QLineEdit(QStringLiteral("127.0.0.1"), fields);
    listen_address_edit_->setToolTip(QStringLiteral("指定本机接口 IP。0.0.0.0 监听所有 IPv4 接口，:: 监听所有 IPv6 接口。"));
    target_address_edit_ = new QLineEdit(QStringLiteral("127.0.0.1"), fields);
    target_address_edit_->setToolTip(QStringLiteral("填写被控端可访问的目标 IPv4 或 IPv6 地址"));
    local_port_spin_ = new QSpinBox(fields);
    local_port_spin_->setRange(0, 65535);
    local_port_spin_->setSpecialValueText(QStringLiteral("自动"));
    local_port_spin_->setToolTip(QStringLiteral("填 0 表示自动分配监听端口"));
    remote_port_spin_ = new QSpinBox(fields);
    remote_port_spin_->setRange(0, 65535);
    remote_port_spin_->setSpecialValueText(QStringLiteral("选择端口"));
    label_edit_ = new QLineEdit(fields);
    label_edit_->setPlaceholderText(QStringLiteral("可选"));
    label_edit_->setMaxLength(64);

    add_btn_ = new QPushButton(QStringLiteral("启动转发"), fields);
    add_btn_->setObjectName(QStringLiteral("primary"));
    add_btn_->setCursor(Qt::PointingHandCursor);
    connect(add_btn_, &QPushButton::clicked, this, &PortForwardDialog::startRule);
    add_btn_->setDefault(true);
    connect(remote_port_spin_, &QSpinBox::valueChanged, this, &PortForwardDialog::updateActionButtons);
    connect(listen_address_edit_, &QLineEdit::textChanged, this, &PortForwardDialog::updateActionButtons);
    connect(target_address_edit_, &QLineEdit::textChanged, this, &PortForwardDialog::updateActionButtons);
    form->addWidget(new QLabel(QStringLiteral("本地监听 IP"), fields), 0, 0);
    form->addWidget(listen_address_edit_, 0, 1);
    form->addWidget(new QLabel(QStringLiteral("监听端口"), fields), 0, 2);
    form->addWidget(local_port_spin_, 0, 3);
    form->addWidget(new QLabel(QStringLiteral("目标 IP"), fields), 1, 0);
    form->addWidget(target_address_edit_, 1, 1);
    form->addWidget(new QLabel(QStringLiteral("目标端口"), fields), 1, 2);
    form->addWidget(remote_port_spin_, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("备注"), fields), 2, 0);
    form->addWidget(label_edit_, 2, 1, 1, 3);
    editor_->contentLayout()->addLayout(form);

    progress_ = new ToolConnectionProgress(fields);
    progress_->hide();
    editor_->contentLayout()->addWidget(progress_);
    connect(editor_, &QDialog::rejected, this, &PortForwardDialog::finishWaiting);

    editor_error_ = new QLabel(fields);
    editor_error_->setTextFormat(Qt::PlainText);
    editor_error_->setWordWrap(true);
    editor_error_->setTextFormat(Qt::PlainText);
    editor_error_->hide();
    editor_->contentLayout()->addWidget(editor_error_);

    auto* actions = new QHBoxLayout;
    auto* cancel = new QPushButton(QStringLiteral("取消"), fields);
    connect(cancel, &QPushButton::clicked, editor_, &QDialog::reject);
    actions->addStretch();
    actions->addWidget(cancel);
    actions->addWidget(add_btn_);
    editor_->contentLayout()->addLayout(actions);
}

void PortForwardDialog::openRuleEditor() {
    listen_address_edit_->setText(QStringLiteral("127.0.0.1"));
    target_address_edit_->setText(QStringLiteral("127.0.0.1"));
    local_port_spin_->setValue(0);
    remote_port_spin_->setValue(0);
    label_edit_->clear();
    editor_error_->hide();
    editor_->adjustSize();
    editor_->open();
    listen_address_edit_->setFocus();
    listen_address_edit_->selectAll();
}

void PortForwardDialog::showEvent(QShowEvent* event) {
    FramelessDialog::showEvent(event);
    refresh();
    poll_timer_.start();
}

void PortForwardDialog::hideEvent(QHideEvent* event) {
    poll_timer_.stop();
    if (editor_->isVisible()) editor_->reject();
    FramelessDialog::hideEvent(event);
}

void PortForwardDialog::showFeedback(const QString& text, bool error) {
    if (text.isEmpty()) {
        feedback_label_->clear();
        feedback_label_->setVisible(false);
        return;
    }
    if (error) EventLog::instance().append(EventLevel::error, device_name_, QStringLiteral("端口转发"), text);
    const auto& palette = AppTheme::current();
    feedback_label_->setStyleSheet(QStringLiteral("color: %1;").arg(error ? palette.danger : palette.text_secondary));
    feedback_label_->setText(text);
    feedback_label_->setVisible(true);
}

void PortForwardDialog::showEditorError(const QString& error) {
    EventLog::instance().append(EventLevel::error, device_name_, QStringLiteral("端口转发"), error);
    editor_error_->setStyleSheet(QStringLiteral("color: %1;").arg(AppTheme::current().danger));
    editor_error_->setText(error);
    editor_error_->show();
}

void PortForwardDialog::finishWaiting() {
    if (!startingRule()) return;
    waiting_for_code_ = false;
    connecting_.invalidate();
    waiting_for_tunnel_.invalidate();
    progress_->hide();
    updateActionButtons();
    emit usageChanged();
}

void PortForwardDialog::waitForConnectionCode(bool waiting) {
    if (!startingRule()) return;
    waiting_for_code_ = waiting;
    if (waiting) progress_->setStage(P2P_WAITING, QStringLiteral("等待重新输入连接码…"));
    else connecting_.restart();
}

void PortForwardDialog::startRule() {
    if (startingRule()) return;
    if (!QHostAddress().setAddress(listen_address_edit_->text().trimmed()) ||
        !QHostAddress().setAddress(target_address_edit_->text().trimmed())) {
        showEditorError(QStringLiteral("请输入有效的监听 IP 和目标 IP。"));
        return;
    }
    if (!driver_ || !driver_->handle()) {
        showEditorError(QStringLiteral("无法创建会话，请重新打开端口转发后再试。"));
        return;
    }
    editor_error_->hide();
    if (p2p_stream_tunnel_supported(driver_->handle())) {
        addRule();
        return;
    }
    connecting_.start();
    progress_->setStage(p2p_stream_state(driver_->handle()), QStringLiteral("正在准备转发通道…"));
    progress_->show();
    updateActionButtons();
    emit connectionRequested();
    refresh();
}

void PortForwardDialog::addRule() {
    auto* stream = driver_->handle();
    std::uint16_t assigned = 0;
    const auto listen_address = listen_address_edit_->text().trimmed();
    const auto target_address = target_address_edit_->text().trimmed();
    const auto remote_port = static_cast<std::uint16_t>(remote_port_spin_->value());
    const auto id = p2p_stream_tunnel_add_at(stream, listen_address.toUtf8().constData(),
        static_cast<std::uint16_t>(local_port_spin_->value()), target_address.toUtf8().constData(),
        remote_port, label_edit_->text().trimmed().toUtf8().constData(), &assigned);
    if (id == 0) {
        const QString err = QString::fromUtf8(p2p_last_error_utf8());
        finishWaiting();
        showEditorError(err.isEmpty() ? QStringLiteral("添加端口转发失败") : err);
        return;
    }
    finishWaiting();
    pending_select_id_ = id;
    editor_->accept();
    showFeedback(QStringLiteral("已开启转发：%1 → %2").arg(formatEndpoint(listen_address, assigned),
        formatEndpoint(target_address, remote_port)), false);
    refresh();
}

void PortForwardDialog::removeSelectedRule() {
    p2p_stream* stream = driver_ ? driver_->handle() : nullptr;
    const auto selected = selectedRule();
    if (!stream || !selected) return;
    if (p2p_stream_tunnel_remove(stream, selected->id) != P2P_OK) {
        const QString err = QString::fromUtf8(p2p_last_error_utf8());
        showFeedback(err.isEmpty() ? QStringLiteral("移除转发规则失败") : err, true);
        return;
    }
    emit usageChanged();
    showFeedback(QStringLiteral("已停止转发 %1").arg(formatEndpoint(selected->listen_address, selected->local_port)), false);
    refresh();
}

void PortForwardDialog::copySelectedAddress() {
    const auto selected = selectedRule();
    if (!selected) return;
    const auto address = formatEndpoint(selected->listen_address, selected->local_port);
    QApplication::clipboard()->setText(address);
    showFeedback(QStringLiteral("已复制监听地址：%1").arg(address), false);
}

std::optional<PortForwardDialog::RuleRow> PortForwardDialog::selectedRule() const {
    const auto items = tree_->selectedItems();
    if (items.isEmpty()) return std::nullopt;
    const std::uint32_t id = items.first()->data(0, Qt::UserRole).toUInt();
    for (const auto& rule : cached_rules_) {
        if (rule.id == id) return rule;
    }
    return std::nullopt;
}

void PortForwardDialog::updateActionButtons() {
    const bool has_selection = selectedRule().has_value();
    const bool stream_ready = driver_ && driver_->handle() != nullptr;
    const bool editable = !startingRule();
    listen_address_edit_->setEnabled(editable);
    target_address_edit_->setEnabled(editable);
    local_port_spin_->setEnabled(editable);
    remote_port_spin_->setEnabled(editable);
    label_edit_->setEnabled(editable);
    add_btn_->setEnabled(editable && remote_port_spin_->value() > 0
        && !listen_address_edit_->text().trimmed().isEmpty() && !target_address_edit_->text().trimmed().isEmpty());
    copy_addr_btn_->setEnabled(has_selection);
    remove_btn_->setEnabled(has_selection && stream_ready);
}

void PortForwardDialog::refresh() {
    p2p_stream* stream = driver_ ? driver_->handle() : nullptr;
    const bool stream_ready = stream != nullptr;
    const bool supported = stream_ready && p2p_stream_tunnel_supported(stream) != 0;

    const auto state = stream ? p2p_stream_state(stream) : P2P_IDLE;
    const bool disconnected = state == P2P_IDLE || state == P2P_STOPPED;
    const QString pill = supported ? QStringLiteral("转发通道已就绪")
        : disconnected ? QStringLiteral("未连接") : QStringLiteral("转发通道未就绪");
    const QString tone = supported ? QStringLiteral("online")
        : disconnected ? QStringLiteral("offline") : QStringLiteral("busy");
    if (status_pill_->text() != pill) {
        status_pill_->setText(pill);
        status_pill_->setProperty("state", tone);
        status_pill_->style()->unpolish(status_pill_);
        status_pill_->style()->polish(status_pill_);
    }

    if (startingRule() && !waiting_for_code_) {
        if (supported) {
            addRule();
            return;
        }
        progress_->setStage(state, QStringLiteral("正在准备转发通道…"));
        if (state == P2P_STREAMING) {
            if (!waiting_for_tunnel_.isValid()) waiting_for_tunnel_.start();
        } else {
            waiting_for_tunnel_.invalidate();
        }
        QString error;
        if (state == P2P_STOPPED)
            error = connection_status_.isEmpty() ? QStringLiteral("设备连接已断开") : connection_status_;
        else if (waiting_for_tunnel_.isValid() && waiting_for_tunnel_.hasExpired(5000))
            error = QStringLiteral("转发通道未就绪，请检查对端是否支持并启用了端口转发。");
        else if (connecting_.hasExpired(60000))
            error = QStringLiteral("连接设备超时，请检查设备状态后重试。");
        if (!error.isEmpty()) {
            finishWaiting();
            showEditorError(error);
        }
    }

    std::vector<RuleRow> rows;
    if (stream_ready) {
        const std::size_t count = p2p_stream_tunnel_read(stream);
        rows.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            p2p_tunnel_rule_v2 raw{};
            if (p2p_stream_tunnel_item(stream, i, &raw) != P2P_OK) continue;
            const char* listen_address{};
            const char* target_address{};
            if (p2p_stream_tunnel_addresses(stream, i, &listen_address, &target_address) != P2P_OK) continue;
            RuleRow row;
            row.listen_address = QString::fromUtf8(listen_address);
            row.target_address = QString::fromUtf8(target_address);
            row.id = raw.id;
            row.local_port = raw.local_port;
            row.remote_port = raw.remote_port;
            row.active_connections = raw.active_connections;
            row.bytes_sent = raw.bytes_sent;
            row.bytes_received = raw.bytes_received;
            row.listening = raw.listening != 0;
            row.label = raw.label ? QString::fromUtf8(raw.label) : QString{};
            row.last_error = raw.last_error ? QString::fromUtf8(raw.last_error) : QString{};
            rows.push_back(std::move(row));
        }
    }

    if (rows == cached_rules_) {
        updateActionButtons();
        return;
    }
    for (const auto& row : rows) {
        if (row.last_error.isEmpty()) continue;
        const auto previous = std::ranges::find(cached_rules_, row.id, &RuleRow::id);
        if (previous == cached_rules_.end() || previous->last_error != row.last_error) {
            EventLog::instance().append(EventLevel::error, device_name_, QStringLiteral("端口转发"), row.last_error);
        }
    }

    std::uint32_t target_select_id = pending_select_id_;
    pending_select_id_ = 0;
    if (target_select_id == 0) {
        if (const auto selected = selectedRule()) target_select_id = selected->id;
    }

    cached_rules_ = std::move(rows);

    const QSignalBlocker blocker(tree_);
    tree_->setUpdatesEnabled(false);
    tree_->clear();
    QTreeWidgetItem* item_to_select = nullptr;
    for (const auto& row : cached_rules_) {
        auto* item = new QTreeWidgetItem(tree_);
        item->setData(0, Qt::UserRole, row.id);
        item->setText(0, row.label);
        item->setText(1, formatEndpoint(row.listen_address, row.local_port));
        item->setText(2, formatEndpoint(row.target_address, row.remote_port));
        item->setText(3, formatRuleStatus(row));
        item->setText(4, QStringLiteral("%1 / %2")
                             .arg(formatByteCount(row.bytes_sent), formatByteCount(row.bytes_received)));
        if (!row.last_error.isEmpty()) {
            item->setForeground(3, QColor(AppTheme::current().danger));
        }
        if (row.id == target_select_id) item_to_select = item;
    }
    if (!item_to_select && tree_->topLevelItemCount() > 0) {
        item_to_select = tree_->topLevelItem(0);
    }
    if (item_to_select) tree_->setCurrentItem(item_to_select);
    tree_->setUpdatesEnabled(true);

    updateActionButtons();
}
