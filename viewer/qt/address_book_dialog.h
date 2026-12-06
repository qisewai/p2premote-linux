#pragma once

#include "frameless_chrome.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>

#include <cstdint>
#include <deque>
#include <functional>

class QLabel;
class QListWidget;
class QPushButton;

class AddressBookDialog final : public FramelessDialog {
public:
    using Request = std::function<bool(unsigned, const QByteArray&)>;
    using Connect = std::function<void(const QString&, const QString&)>;

    AddressBookDialog(QString user, QByteArray secret, Request request, Connect connect, QWidget* parent);
    ~AddressBookDialog() override;
    void complete(const QByteArray& response, const QString& error);
    bool unlocked() const { return !key_.isEmpty(); }
    void load();
    void saveDevice(const QString& number, const QString& name, const QString& code, bool preserve_name = false);

private:
    enum class Pending { none, load, import_legacy, save, status };
    bool request(Pending next, unsigned operation, const QJsonObject& body = {});
    void read(const QJsonObject& response);
    void importLegacy(const QJsonObject& response);
    void write(QJsonArray entries);
    void refreshStatuses();
    void updateControls();
    void render();
    void edit(bool existing);
    int selectedIndex() const;

    QString user_;
    QByteArray secret_, key_, salt_, legacy_secret_;
    struct SavedDevice { QString number, name, code; bool preserve_name; };
    std::deque<SavedDevice> deferred_;
    Request request_;
    Connect connect_;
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
