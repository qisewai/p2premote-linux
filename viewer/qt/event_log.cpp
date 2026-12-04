#include "event_log.h"
#include "app_theme.h"
#include "frameless_chrome.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QFileDialog>
#include <QHeaderView>
#include <QHideEvent>
#include <QCheckBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QTextStream>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <utility>

QString eventLevelName(EventLevel level) {
    switch (level) {
    case EventLevel::info: return QStringLiteral("信息");
    case EventLevel::warning: return QStringLiteral("警告");
    case EventLevel::error: return QStringLiteral("错误");
    }
    return {};
}

EventLog& EventLog::instance() {
    static EventLog log;
    return log;
}

int EventLog::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : static_cast<int>(entries_.size());
}

int EventLog::columnCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : 5;
}

QVariant EventLog::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole || section < 0 || section >= columnCount()) return {};
    static const std::array names{QStringLiteral("时间"), QStringLiteral("级别"), QStringLiteral("设备"),
        QStringLiteral("模块"), QStringLiteral("内容")};
    return names[section];
}

QVariant EventLog::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= rowCount()) return {};
    const auto& item = entry(index.row());
    if (role == Qt::ForegroundRole && index.column() == 1 && item.level != EventLevel::info) {
        const auto& theme = AppTheme::current();
        return QColor(item.level == EventLevel::error ? theme.danger
            : theme.is_dark ? QStringLiteral("#e5ad55") : QStringLiteral("#935c04"));
    }
    if (role == Qt::ToolTipRole && index.column() == 4) {
        return QStringLiteral("<qt>%1</qt>").arg(item.message.toHtmlEscaped());
    }
    if (role != Qt::DisplayRole) return {};
    switch (index.column()) {
    case 0: return item.time.toString(QStringLiteral("HH:mm:ss.zzz"));
    case 1: return eventLevelName(item.level);
    case 2: return item.device.isEmpty() ? QStringLiteral("本机") : item.device;
    case 3: return item.source;
    case 4: return item.message;
    }
    return {};
}

void EventLog::append(EventLevel level, const QString& device, const QString& source, const QString& message,
    const QString& detail) {
    if (message.trimmed().isEmpty()) return;
    const int old_count = unread_errors_;
    if (entries_.size() == 500) {
        beginRemoveRows({}, 0, 0);
        unread_errors_ -= entries_.front().unread;
        entries_.pop_front();
        endRemoveRows();
    }
    const bool unread = !viewing_ && level == EventLevel::error;
    const int row = rowCount();
    beginInsertRows({}, row, row);
    entries_.push_back({QDateTime::currentDateTime(), level, device, source, message, detail, unread});
    unread_errors_ += unread;
    endInsertRows();
    if (unread_errors_ != old_count) emit unreadErrorsChanged();
}

void EventLog::setViewing(bool viewing) {
    viewing_ = viewing;
    if (!viewing || unread_errors_ == 0) return;
    for (auto& item : entries_) item.unread = false;
    unread_errors_ = 0;
    emit unreadErrorsChanged();
}

void EventLog::clear() {
    beginResetModel();
    entries_.clear();
    const int old_count = unread_errors_;
    unread_errors_ = 0;
    endResetModel();
    if (old_count) emit unreadErrorsChanged();
}

namespace {

class LogFilter final : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    void setCriteria(int level, const QString& device, const QString& query) {
        level_ = level;
        device_ = device;
        query_ = query.trimmed();
        invalidate();
    }

protected:
    bool filterAcceptsRow(int row, const QModelIndex&) const override {
        const auto& item = EventLog::instance().entry(row);
        return (level_ < 0 || static_cast<int>(item.level) == level_)
            && (device_.isNull() || item.device == device_)
            && (query_.isEmpty() || item.message.contains(query_, Qt::CaseInsensitive)
                || item.detail.contains(query_, Qt::CaseInsensitive) || item.source.contains(query_, Qt::CaseInsensitive)
                || item.device.contains(query_, Qt::CaseInsensitive));
    }

private:
    int level_{-1};
    QString device_, query_;
};

QString formatEvent(const LogEvent& item) {
    QString text = QStringLiteral("%1  [%2]  %3 / %4\n%5").arg(
        item.time.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")), eventLevelName(item.level),
        item.device.isEmpty() ? QStringLiteral("本机") : item.device, item.source, item.message);
    if (!item.detail.isEmpty()) text += QLatin1Char('\n') + item.detail;
    return text;
}

class EventLogDialog final : public FramelessDialog {
public:
    EventLogDialog() : FramelessDialog(QStringLiteral("运行日志")) {
        setObjectName(QStringLiteral("eventLogDialog"));
        resize(820, 480);
        auto* root = contentLayout();
        root->setContentsMargins(16, 12, 16, 12);
        auto* view = contentWidget();
        auto* filters = new QHBoxLayout;
        level_ = new QComboBox(view);
        devices_ = new QComboBox(view);
        search_ = new QLineEdit(view);
        level_->setAccessibleName(QStringLiteral("日志级别"));
        devices_->setAccessibleName(QStringLiteral("设备"));
        search_->setPlaceholderText(QStringLiteral("搜索日志…"));
        search_->setClearButtonEnabled(true);
        filters->addWidget(level_);
        filters->addWidget(devices_);
        filters->addWidget(search_, 1);
        root->addLayout(filters);

        filter_ = new LogFilter(this);
        filter_->setSourceModel(&EventLog::instance());
        table_ = new QTableView(view);
        table_->setModel(filter_);
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setSelectionMode(QAbstractItemView::SingleSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setAlternatingRowColors(true);
        table_->setWordWrap(false);
        table_->verticalHeader()->hide();
        auto* header = table_->horizontalHeader();
        header->setStretchLastSection(true);
        table_->setColumnWidth(0, 110);
        table_->setColumnWidth(1, 62);
        table_->setColumnWidth(2, 120);
        table_->setColumnWidth(3, 115);
        root->addWidget(table_, 1);

        detail_ = new QPlainTextEdit(view);
        detail_->setReadOnly(true);
        detail_->setPlaceholderText(QStringLiteral("选择一条日志查看详情"));
        detail_->setMaximumHeight(104);
        root->addWidget(detail_);

        auto* buttons = new QHBoxLayout;
        follow_ = new QCheckBox(QStringLiteral("自动滚动"), view);
        follow_->setChecked(true);
        copy_ = new QPushButton(QStringLiteral("复制此条"), view);
        export_ = new QPushButton(QStringLiteral("导出…"), view);
        clear_ = new QPushButton(QStringLiteral("清空"), view);
        buttons->addWidget(follow_);
        buttons->addStretch();
        buttons->addWidget(copy_);
        buttons->addWidget(export_);
        buttons->addWidget(clear_);
        root->addLayout(buttons);

        connect(level_, &QComboBox::currentIndexChanged, this, &EventLogDialog::applyFilters);
        connect(devices_, &QComboBox::currentIndexChanged, this, &EventLogDialog::applyFilters);
        connect(search_, &QLineEdit::textChanged, this, &EventLogDialog::applyFilters);
        connect(follow_, &QCheckBox::toggled, this, &EventLogDialog::scrollToLatest);
        connect(table_->selectionModel(), &QItemSelectionModel::selectionChanged, this, &EventLogDialog::updateDetails);
        connect(copy_, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(detail_->toPlainText()); });
        connect(export_, &QPushButton::clicked, this, &EventLogDialog::exportVisible);
        connect(clear_, &QPushButton::clicked, this, [this] {
            if (QMessageBox::question(this, QStringLiteral("清空日志"), QStringLiteral("清空本次运行的所有日志？"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes) EventLog::instance().clear();
        });
        const auto refresh = [this] {
            if (!isVisible()) return;
            if (updateFilters()) applyFilters();
            else {
                export_->setEnabled(filter_->rowCount() > 0);
                clear_->setEnabled(EventLog::instance().rowCount() > 0);
                scrollToLatest();
            }
        };
        auto& log = EventLog::instance();
        connect(&log, &QAbstractItemModel::rowsInserted, this, refresh);
        connect(&log, &QAbstractItemModel::modelReset, this, refresh);
        updateFilters();
        updateDetails();
    }

protected:
    void showEvent(QShowEvent* event) override {
        FramelessDialog::showEvent(event);
        EventLog::instance().setViewing(true);
        if (updateFilters()) applyFilters();
        else {
            updateDetails();
            scrollToLatest();
        }
    }

    void hideEvent(QHideEvent* event) override {
        EventLog::instance().setViewing(false);
        FramelessDialog::hideEvent(event);
    }

private:
    void applyFilters() {
        const auto device = devices_->currentIndex() > 0 ? devices_->currentData().toString() : QString{};
        filter_->setCriteria(level_->currentIndex() - 1, device, search_->text());
        updateDetails();
        scrollToLatest();
    }

    bool updateFilters() {
        auto& log = EventLog::instance();
        std::array<int, 3> counts{};
        QStringList devices;
        for (int row = 0; row < log.rowCount(); ++row) {
            const auto& item = log.entry(row);
            ++counts[static_cast<std::size_t>(item.level)];
            if (!devices.contains(item.device)) devices.push_back(item.device);
        }
        QSignalBlocker block_level(level_), block_devices(devices_);
        if (!level_->count()) {
            for (int i = 0; i < 4; ++i) level_->addItem(QString{});
        }
        level_->setItemText(0, QStringLiteral("全部级别 (%1)").arg(log.rowCount()));
        for (int i = 0; i < 3; ++i) {
            level_->setItemText(i + 1, QStringLiteral("%1 (%2)").arg(eventLevelName(static_cast<EventLevel>(i))).arg(counts[i]));
        }
        if (devices != device_names_ || devices_->count() == 0) {
            const auto selected = devices_->currentData();
            devices_->clear();
            devices_->addItem(QStringLiteral("全部设备"));
            for (const auto& device : devices) {
                devices_->addItem(device.isEmpty() ? QStringLiteral("本机") : device, device.isEmpty() ? QStringLiteral("") : device);
            }
            devices_->setCurrentIndex(std::max(0, devices_->findData(selected)));
            device_names_ = std::move(devices);
            return devices_->currentData() != selected;
        }
        return false;
    }

    void updateDetails() {
        const auto selected = table_->selectionModel()->selectedRows();
        const auto row = selected.isEmpty() ? QModelIndex{} : filter_->mapToSource(selected.front());
        detail_->setPlainText(row.isValid() ? formatEvent(EventLog::instance().entry(row.row())) : QString{});
        copy_->setEnabled(row.isValid());
        export_->setEnabled(filter_->rowCount() > 0);
        clear_->setEnabled(EventLog::instance().rowCount() > 0);
    }

    void scrollToLatest() {
        if (follow_->isChecked()) table_->scrollToBottom();
    }

    void exportVisible() {
        const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出运行日志"),
            QStringLiteral("p2premote-events.txt"), QStringLiteral("文本文件 (*.txt)"));
        if (path.isEmpty()) return;
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream out(&file);
            for (int row = 0; row < filter_->rowCount(); ++row) {
                const int source = filter_->mapToSource(filter_->index(row, 0)).row();
                out << formatEvent(EventLog::instance().entry(source)) << "\n\n";
            }
            out.flush();
            if (out.status() == QTextStream::Ok && file.commit()) return;
        }
        QMessageBox::warning(this, QStringLiteral("无法导出日志"), file.errorString());
    }

    QComboBox *level_{}, *devices_{};
    QLineEdit* search_{};
    QCheckBox* follow_{};
    QTableView* table_{};
    LogFilter* filter_{};
    QPlainTextEdit* detail_{};
    QPushButton *copy_{}, *export_{}, *clear_{};
    QStringList device_names_;
};

} // namespace

void showEventLog() {
    static QPointer<EventLogDialog> dialog;
    if (!dialog) {
        dialog = new EventLogDialog;
        QObject::connect(qApp, &QApplication::aboutToQuit, dialog, &QObject::deleteLater);
    }
    if (dialog->isMinimized()) dialog->setWindowState(dialog->windowState() & ~Qt::WindowMinimized);
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}
