#pragma once

#include <QAbstractTableModel>
#include <QDateTime>

#include <deque>

enum class EventLevel { info, warning, error };
QString eventLevelName(EventLevel level);

struct LogEvent {
    QDateTime time;
    EventLevel level;
    QString device, source, message, detail;
    bool unread{};
};

class EventLog final : public QAbstractTableModel {
    Q_OBJECT

public:
    static EventLog& instance();
    void append(EventLevel level, const QString& device, const QString& source, const QString& message,
        const QString& detail = {});
    const LogEvent& entry(int row) const { return entries_[row]; }
    int unreadErrors() const { return unread_errors_; }
    void setViewing(bool viewing);
    void clear();

    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;

signals:
    void unreadErrorsChanged();

private:
    std::deque<LogEvent> entries_;
    int unread_errors_{};
    bool viewing_{};
};

void showEventLog();
