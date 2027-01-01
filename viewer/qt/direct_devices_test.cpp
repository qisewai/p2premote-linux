#include "direct_devices.h"
#include <p2premote/core_api.h>

#include <QCoreApplication>
#include <cstdio>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "Check failed at line %d: %s\n", __LINE__, #condition); return 1; \
} } while (false)

using State = DirectDevice::State;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().contains("--live")) {
        TailnetDiscovery discovery;
        QObject::connect(&discovery, &TailnetDiscovery::changed, &app, [&] {
            int online{}, confirmed{};
            for (const auto& peer : discovery.peers()) {
                if (peer.state != State::offline) ++online;
                if (!peer.id.isEmpty()) ++confirmed;
            }
            std::printf("Tailscale peers: %lld, online: %d, service replies: %d\n",
                static_cast<long long>(discovery.peers().size()), online, confirmed);
            app.exit(discovery.running() ? 0 : 1);
        });
        QTimer::singleShot(7000, &app, [&] { app.exit(2); });
        QTimer::singleShot(0, &discovery, &TailnetDiscovery::refresh);
        return app.exec();
    }
    const QByteArray status = R"({
        "BackendState":"Running","Self":{"ID":"self","TailscaleIPs":["100.64.0.1"]},
        "Peer":{
            "a":{"ID":"self","TailscaleIPs":["100.64.0.1"],"Online":true},
            "b":{"ID":"pc","HostName":"Work","OS":"windows","TailscaleIPs":["fd7a::1","100.64.0.2"],"Online":true},
            "c":{"ID":"phone","DNSName":"phone.example.","OS":"android","TailscaleIPs":["100.64.0.3"]},
            "d":{"ID":"other","HostName":"Work","TailscaleIPs":["192.168.1.1"],"Online":true}
        }
    })";
    CHECK(TailnetSnapshot::parse("invalid").peers.isEmpty());
    CHECK(TailnetSnapshot::parse(QByteArray(status).replace("Running", "Stopped")).peers.isEmpty());
    auto snapshot = TailnetSnapshot::parse(status);
    CHECK(snapshot.peers.size() == 3 && snapshot.peers["pc"].address == "100.64.0.2");
    CHECK(snapshot.peers["pc"].os == "Windows" && snapshot.peers["pc"].state == State::unconfirmed);
    CHECK(snapshot.peers["phone"].name == "phone" && !snapshot.peers["phone"].canConnect());
    CHECK(!snapshot.peers["other"].canConnect());
    const auto id = QString(32, 'a');
    const QHostAddress ip("100.64.0.2");
    const auto port = P2P_LAN_DISCOVERY_PORT;
    const QByteArray beacon = R"({"p2p_lan_host":1,"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","busy":true,"port":28765})";
    CHECK(!snapshot.receive(QHostAddress("100.64.0.3"), port, beacon));
    CHECK(!snapshot.receive(QHostAddress("100.64.0.4"), port, beacon));
    CHECK(!snapshot.receive(ip, port + 1, beacon));
    CHECK(!snapshot.receive(ip, port, QByteArray(beacon).replace("28765", "65536")));
    CHECK(!snapshot.receive(ip, port, QByteArray(beacon).replace("aaa", "z")));
    CHECK(snapshot.receive(ip, port, beacon));
    CHECK(snapshot.peers["pc"].state == State::busy && snapshot.peers["pc"].port == 28765);
    CHECK(!snapshot.receive(ip, port, beacon));

    QMap<QString, DirectFavorite> saved;
    saved.insert(id, {"Office", "100.64.0.2", 28765, 0, "pc"});
    auto merged = mergeDirectDevices(saved, {}, snapshot.peers);
    CHECK(merged.size() == 3 && merged[id].favorite && merged[id].name == "Office" && merged[id].node == "pc");
    CHECK(merged == mergeDirectDevices(saved, {}, snapshot.peers));
    auto local = merged[id];
    local.address = "192.168.1.3";
    local.state = State::available;
    local.node.clear();
    local.favorite = false;
    merged = mergeDirectDevices(saved, {{id, local}}, snapshot.peers);
    CHECK(merged.size() == 3 && merged[id].address == local.address && merged[id].favorite);
    CHECK(mergeDirectDevices({}, {{id, local}}, snapshot.peers).size() == 3);
    const auto changed = TailnetSnapshot::parse(QByteArray(status).replace("100.64.0.2", "100.64.0.8"));
    merged = mergeDirectDevices(saved, {}, changed.peers);
    CHECK(merged[id].address == "100.64.0.8" && merged[id].port == 28765 && merged[id].id == id);
    const auto disconnected = TailnetSnapshot::parse(QByteArray(status).replace("true", "false"));
    merged = mergeDirectDevices(saved, {}, disconnected.peers);
    CHECK(!merged[id].canConnect() && merged[id].favorite && merged[id].state == State::offline);
    auto available = TailnetSnapshot::parse(status);
    CHECK(available.receive(ip, port, QByteArray(beacon).replace("true", "false")));
    CHECK(available.peers["pc"].state == State::available && available.peers["pc"].canConnect());
    auto replaced = snapshot;
    replaced.peers["pc"].id = QString(32, 'b');
    merged = mergeDirectDevices(saved, {}, replaced.peers);
    CHECK(merged.size() == 4 && !merged[QString(32, 'b')].favorite && merged[id].state == State::lastKnown);
    CHECK(mergeDirectDevices(saved, {}, {}).value(id).canConnect());
    return 0;
}
