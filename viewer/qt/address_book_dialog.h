#pragma once

#include "frameless_chrome.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QVector>

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>

class QLabel;
class QListWidget;
class QPushButton;

class AddressBookDialog final : public FramelessDialog {
public:
    struct Entry {
        QString number;
        QString name;
        QString code;
        QString state;
    };

    using Request = std::function<bool(unsigned, const QByteArray&)>;
    using Connect = std::function<void(const QString&, const QString&, const QString&)>;
    using Changed = std::function<void()>;
    enum class SaveMode { edit, preserve_name, update_code };

    AddressBookDialog(QString user, QByteArray secret, Request request, Connect connect, Changed on_changed, QWidget* parent);
    ~AddressBookDialog() override;
    void complete(const QByteArray& response, const QString& error);
    bool unlocked() const { return !key_.isEmpty(); }
    bool empty() const { return entries_.isEmpty(); }
    bool busy() const { return pending_ != Pending::none; }
    QString statusText() const;
    QVector<Entry> entries() const;
    std::optional<Entry> find(const QString& number) const;
    void load();
    void refreshStatuses();
    void saveDevice(const QString& number, const QString& name, const QString& code, SaveMode mode = SaveMode::edit);
    void addDevice();
    void editDevice(const QString& number);
    void removeDevice(const QString& number);
    void importLegacyBook();

private:
    enum class Pending { none, load, import_legacy, save, status };
    bool request(Pending next, unsigned operation, const QJsonObject& body = {});
    void read(const QJsonObject& response);
    void importLegacy(const QJsonObject& response);
    void write(QJsonArray entries);
    void updateControls();
    void render();
    void edit(bool existing, const QString& target_number = {});
    int indexOf(const QString& number) const;
    int selectedIndex() const;
    void notifyChanged();

    QString user_;
    QByteArray secret_, key_, salt_, legacy_secret_;
    struct SavedDevice { QString number, name, code; SaveMode mode; };
    std::deque<SavedDevice> deferred_;
    Request request_;
    Connect connect_;
    Changed on_changed_;
    Pending pending_{Pending::none};
    qint64 revision_{};
    QJsonArray entries_, pending_entries_;
    QJsonObject states_;
    QLabel* status_{};
    QListWidget* devices_{};
    QWidget* entries_area_{};
    QPushButton* add_{};
    QPushButton* import_{};
    QPushButton* connect_button_{};
    QPushButton* edit_{};
    QPushButton* remove_{};
};
