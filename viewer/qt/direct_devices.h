#pragma once

#include <QMap>
#include <QProcess>
#include <QTimer>
#include <QUdpSocket>

struct DirectFavorite {
    QString name, address;
    quint16 port{};
    qint64 last_connected{};
    QString node;
};

struct DirectDevice {
    enum class State { available, busy, unconfirmed, offline, lastKnown };
    QString id, name, address, number, node, os;
    quint16 port{};
    State state{State::offline};
    bool favorite{};

    bool operator==(const DirectDevice&) const = default;
    bool canConnect() const { return !address.isEmpty() && port && state != State::offline; }
    QString key() const { return id.isEmpty() ? "ts:" + node : id; }
};

using DirectDevices = QMap<QString, DirectDevice>;

struct TailnetSnapshot {
    QHostAddress local;
    DirectDevices peers; // keyed by Tailscale node ID, never by display name
    static TailnetSnapshot parse(const QByteArray& json);
    bool receive(const QHostAddress& sender, quint16 port, const QByteArray& data);
};

DirectDevices mergeDirectDevices(const QMap<QString, DirectFavorite>& favorites,
                                 const DirectDevices& lan, const DirectDevices& tailnet);

class TailnetDiscovery final : public QObject {
    Q_OBJECT
public:
    explicit TailnetDiscovery(QObject* parent = nullptr);
    ~TailnetDiscovery() override;
    void refresh();
    const DirectDevices& peers() const { return peers_; }
    bool running() const { return running_; }

signals:
    void changed();

private:
    void probe(const QByteArray& status);
    void publish();

    QProcess process_;
    QUdpSocket socket_;
    QTimer deadline_, interval_;
    TailnetSnapshot pending_;
    DirectDevices peers_;
    bool running_{};
};
