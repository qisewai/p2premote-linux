#pragma once

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QQueue>
#include <QStringList>
#include <QTimer>

#include <thread>

class FramelessDialog;
class QLabel;
class QListWidget;
class QMessageBox;
class QWidget;

class LanTrustUi final : public QObject {
public:
    explicit LanTrustUi(QWidget* window);
    ~LanTrustUi() override;

    void setWatching(bool watching);
    void showDevices();

private:
    void refresh();
    void send(QByteArray command);
    void request(QByteArray command);
    void updateList(const QByteArray& response);
    void updateDevices();
    void showApproval(const QStringList& pairing);

    QWidget* window_{};
    QTimer timer_;
    QQueue<QByteArray> commands_;
    bool pending_{};
    QStringList devices_;
    QString pairing_token_;
    QPointer<FramelessDialog> manager_;
    QListWidget* device_list_{};
    QLabel* status_{};
    QPointer<QMessageBox> approval_;
    std::jthread worker_;
};
