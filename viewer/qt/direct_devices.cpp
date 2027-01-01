#include "direct_devices.h"

#include <p2premote/core_api.h>
#include <p2premote/lan_device.h>

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkDatagram>
#include <QStandardPaths>

#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shlobj.h>
#endif

namespace {
using State = DirectDevice::State;

QString tailscaleExecutable() {
#ifdef Q_OS_WIN
    PWSTR root{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &root))) return {};
    const auto path = QString::fromWCharArray(root) + "/Tailscale/tailscale.exe";
    CoTaskMemFree(root);
    return QFileInfo::exists(path) ? path : QString{};
#else
    return QStandardPaths::findExecutable("tailscale");
#endif
}

QHostAddress nodeAddress(const QJsonObject& node) {
    for (const auto& ip : node.value("TailscaleIPs").toArray()) {
        const QHostAddress addr(ip.toString());
        if (addr.protocol() == QAbstractSocket::IPv4Protocol &&
            addr.isInSubnet(QHostAddress(0x64400000u), 10)) return addr;
    }
    return {};
}
} // namespace

TailnetSnapshot TailnetSnapshot::parse(const QByteArray& json) {
    const auto status = QJsonDocument::fromJson(json).object();
    if (status.value("BackendState") != "Running") return {};
    const auto self = status.value("Self").toObject();
    TailnetSnapshot result;
    result.local = nodeAddress(self);
    if (result.local.isNull()) return {};
    const auto peers = status.value("Peer").toObject();
    for (const auto& value : peers) {
        const auto node = value.toObject();
        DirectDevice device;
        device.node = node.value("ID").toString();
        const auto ip = nodeAddress(node);
        if (device.node.isEmpty() || device.node == self.value("ID").toString() || ip == result.local) continue;
        device.name = node.value("HostName").toString().simplified().left(128);
        if (device.name.isEmpty()) device.name = node.value("DNSName").toString().section('.', 0, 0).simplified().left(128);
        device.os = node.value("OS").toString().simplified().left(32);
        if (!device.os.isEmpty()) device.os[0] = device.os.at(0).toUpper();
        if (!ip.isNull()) device.address = ip.toString();
        if (device.name.isEmpty()) device.name = device.address.isEmpty() ? device.node : device.address;
        device.port = P2P_LAN_DEFAULT_PORT;
        device.state = node.value("Online").toBool() ? State::unconfirmed : State::offline;
        result.peers.insert(device.node, device);
    }
    return result;
}

bool TailnetSnapshot::receive(const QHostAddress& sender, quint16 port, const QByteArray& data) {
    if (port != P2P_LAN_DISCOVERY_PORT || sender.isNull() || data.size() > 512) return false;
    const auto beacon = QJsonDocument::fromJson(data).object();
    const auto id = beacon.value("id").toString();
    const int endpoint = beacon.value("port").toInt();
    if (beacon.value("p2p_lan_host").toInt() != 1 || !p2premote::ValidLanHostId(id.toStdString()) ||
        endpoint < 1 || endpoint > 65535) return false;
    const auto address = sender.toString();
    for (auto& device : peers) {
        if (device.address != address || device.state != State::unconfirmed) continue;
        device.id = id;
        device.port = static_cast<quint16>(endpoint);
        device.state = beacon.value("busy").toBool() ? State::busy : State::available;
        return true;
    }
    return false;
}

DirectDevices mergeDirectDevices(const QMap<QString, DirectFavorite>& favorites,
                                 const DirectDevices& lan, const DirectDevices& tailnet) {
    DirectDevices result = lan;
    QMap<QString, QString> savedNodes;
    for (auto it = favorites.cbegin(); it != favorites.cend(); ++it) {
        if (!it->node.isEmpty()) savedNodes.insert(it->node, it.key());
    }
    for (auto peer : tailnet) {
        // Only a previously authenticated association may supply a missing host ID.
        // Never look up credentials by a peer's name or IP address.
        if (peer.id.isEmpty()) peer.id = savedNodes.value(peer.node);
        if (!result.contains(peer.key())) result.insert(peer.key(), peer);
    }
    for (auto it = favorites.cbegin(); it != favorites.cend(); ++it) {
        auto& row = result[it.key()];
        if (row.id.isEmpty()) {
            row.id = it.key();
            row.address = it->address;
            row.port = it->port;
            row.state = State::lastKnown;
        } else if (row.state == State::offline || row.state == State::unconfirmed) {
            if (row.address.isEmpty() || (row.state == State::offline && row.address != it->address)) {
                row.address = it->address;
                row.state = State::lastKnown;
                row.node.clear();
                row.os.clear();
            }
            row.port = it->port;
        }
        row.name = it->name;
        row.favorite = true;
    }
    return result;
}

TailnetDiscovery::TailnetDiscovery(QObject* parent) : QObject(parent) {
    process_.setStandardInputFile(QProcess::nullDevice());
    process_.setStandardErrorFile(QProcess::nullDevice());
#ifdef Q_OS_WIN
    process_.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    deadline_.setSingleShot(true);
    connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit) {
        const auto output = process_.readAllStandardOutput();
        probe(!code && exit == QProcess::NormalExit ? output : QByteArray{});
    });
    connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) probe({});
    });
    connect(&deadline_, &QTimer::timeout, this, [this] {
        if (process_.state() != QProcess::NotRunning) process_.kill();
        else publish();
    });
    connect(&socket_, &QUdpSocket::readyRead, this, [this] {
        while (socket_.hasPendingDatagrams()) {
            const auto packet = socket_.receiveDatagram(513);
            pending_.receive(packet.senderAddress(), packet.senderPort(), packet.data());
        }
    });
    connect(&interval_, &QTimer::timeout, this, &TailnetDiscovery::refresh);
    interval_.start(15000);
}

TailnetDiscovery::~TailnetDiscovery() {
    process_.disconnect(this);
    if (process_.state() != QProcess::NotRunning) {
        process_.kill();
        process_.waitForFinished(1000);
    }
}

void TailnetDiscovery::refresh() {
    if (process_.state() != QProcess::NotRunning || deadline_.isActive()) return;
    const auto executable = tailscaleExecutable();
    if (executable.isEmpty()) return probe({});
    deadline_.start(4000);
    process_.start(executable, {"status", "--json"});
}

void TailnetDiscovery::probe(const QByteArray& status) {
    deadline_.stop();
    pending_ = TailnetSnapshot::parse(status);
    if (pending_.local.isNull() || !socket_.bind(pending_.local, 0)) return publish();
    // Unicast the existing discovery message only to online nodes in this tailnet.
    bool waiting = false;
    for (const auto& peer : std::as_const(pending_.peers)) {
        if (peer.state != State::unconfirmed || peer.address.isEmpty()) continue;
        waiting |= socket_.writeDatagram(R"({"p2p_lan_discover":1})", QHostAddress(peer.address),
                                          P2P_LAN_DISCOVERY_PORT) > 0;
    }
    if (waiting) deadline_.start(1800);
    else publish();
}

void TailnetDiscovery::publish() {
    socket_.close();
    const bool running = !pending_.local.isNull();
    if (running == running_ && peers_ == pending_.peers) return;
    running_ = running;
    peers_ = std::move(pending_.peers);
    emit changed();
}
