#include <p2premote/core_api.h>

#include "video_surface.h"

#include <QApplication>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketServer>
#include <QWidget>

#include <cstring>
#include <iostream>
#include <memory>

namespace {
bool check(bool passed, const char* description) {
    if (!passed) std::cerr << description << '\n';
    return passed;
}

bool checkMachineConnection(QWebSocketServer& server, p2p_account* account, const QByteArray& origin) {
    const QString first_nonce(43, 'A');
    const QString nonce = QStringLiteral("XV1dXV1dXV1dXV1dXV1dXV1dXV1dXV1dXV1dXV1dXV0");
    const QString number = QStringLiteral("123456789");
    int joins{};
    bool rejected{}, proved{};
    QObject::connect(&server, &QWebSocketServer::newConnection, &server, [&] {
        auto* socket = server.nextPendingConnection();
        socket->setParent(&server);
        QObject::connect(socket, &QWebSocket::textMessageReceived, socket, [&, socket](const QString& text) {
            const auto message = QJsonDocument::fromJson(text.toUtf8()).object();
            const auto type = message.value("type").toString();
            const auto payload = message.value("payload").toString();
            if (type == "join_machine" && payload == number && socket->requestUrl().path() == "/signal/machine" &&
                socket->request().rawHeader("Authorization") == QByteArray("Bearer ") + QByteArray(43, 'a')) {
                ++joins;
                socket->sendTextMessage(QString::fromUtf8(QJsonDocument(QJsonObject{
                    {"type", "machine_challenge"}, {"payload", joins == 1 ? first_nonce : nonce}}).toJson(QJsonDocument::Compact)));
            } else if (type == "machine_proof" && joins == 1 &&
                payload == first_nonce + "\n9y8ueHgnAkyB1LJ2iWyeDhmkIN54_HsgGYpnWc11iUs") {
                rejected = true;
                socket->sendTextMessage(QStringLiteral(R"({"type":"error","payload":"机器号或验证码不正确，或设备暂不可连接"})"));
            } else if (type == "machine_proof" && joins == 2 &&
                payload == nonce + "\nQ1CqWVcy_I_kBynYszCyz6CZNbvUsHyCi6je62USLzs") {
                proved = true;
                socket->sendTextMessage(QStringLiteral(R"({"type":"accepted","payload":"control"})"));
            }
        });
    });

    const p2p_machine_options_v1 options{origin.constData(), "123456789", "PreviousCode", 0, 0};
    const std::unique_ptr<QWidget> video(createVideoSurface(nullptr));
    const p2p_render_target_v2 renderer{P2P_RENDER_TARGET_QT_VIDEO_SURFACE,
        reinterpret_cast<uintptr_t>(video.get()), nullptr, nullptr};
    const auto destroy = &p2p_stream_destroy;
    const std::unique_ptr<p2p_stream, decltype(destroy)> anonymous(
        p2p_stream_create_machine_v1(0, &renderer, &options, nullptr), destroy);
    if (anonymous) return false;
    const std::unique_ptr<p2p_stream, decltype(destroy)> stream(
        p2p_stream_create_machine_viewer(account, &renderer, &options, nullptr), destroy);
    if (!stream || p2p_stream_start(stream.get(), nullptr, 0) != P2P_OK) return false;

    QEventLoop loop;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (p2p_stream_state(stream.get()) == P2P_STOPPED) loop.quit();
    });
    poll.start(10);
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    loop.exec();
    p2p_stream_snapshot_v2 snapshot{};
    if (!rejected || p2p_stream_state(stream.get()) != P2P_STOPPED ||
        p2p_stream_snapshot_v2_read(stream.get(), &snapshot) != P2P_OK ||
        QString::fromUtf8(snapshot.status) != QStringLiteral("机器号或验证码不正确，或设备暂不可连接") ||
        p2p_stream_set_machine_code(stream.get(), "LoopbackMachineCode") != P2P_OK ||
        p2p_stream_start(stream.get(), nullptr, 0) != P2P_OK) return false;
    loop.exec();
    return joins == 2 && proved && p2p_stream_state(stream.get()) == P2P_STOPPED &&
        p2p_stream_snapshot_v2_read(stream.get(), &snapshot) == P2P_OK &&
        QString::fromUtf8(snapshot.status) == QStringLiteral("公网连接缺少已授权的媒体配置");
}
}

int main(int argc, char** argv) {
    QTemporaryDir config;
    if (!config.isValid()) return 1;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    QCoreApplication::setApplicationName("p2premote-core-test");

    std::unique_ptr<p2p_account, decltype(&p2p_account_destroy)> account(p2p_account_create(), p2p_account_destroy);
    bool passed = check(account && p2p_default_server_utf8()[0], "Could not initialize the C ABI");
    passed &= check(p2p_account_login_utf8(account.get(), "https://localhost", "\xC0\xAF", "test", 0, 0) == P2P_ERROR &&
        *p2p_last_error_utf8() && p2p_account_poll_events(account.get()) == P2P_PENDING,
        "Invalid UTF-8 credentials entered the request queue");

    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost)) return 1;
    QWebSocketServer machine_signaling(QStringLiteral("Machine signaling test"), QWebSocketServer::NonSecureMode);
    bool received_unicode{}, removed{};
    int forced_status = 0;
    const QByteArray device_id(24, 'd');
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto* socket = server.nextPendingConnection();
        auto handler = std::make_shared<QMetaObject::Connection>();
        *handler = QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket, handler] {
            const auto request = socket->peek(socket->bytesAvailable());
            const auto end = request.indexOf("\r\n\r\n");
            if (end < 0) return;
            if (forced_status) {
                socket->write("HTTP/1.1 " + QByteArray::number(forced_status) +
                    " Error\r\nConnection: close\r\nContent-Length: 2\r\n\r\n{}");
                socket->disconnectFromHost();
                return;
            }
            if (request.startsWith("GET /signal/machine ")) {
                QObject::disconnect(*handler);
                machine_signaling.handleConnection(socket);
                return;
            }
            const auto fields = QJsonDocument::fromJson(request.mid(end + 4)).object();
            QByteArray body;
            if (request.startsWith("GET /api/v2/devices ")) {
                body = QJsonDocument(QJsonObject{{"currentDeviceId", QString::fromLatin1(device_id)},
                    {"devices", QJsonArray{QJsonObject{{"id", QString::fromLatin1(device_id)},
                        {"name", QStringLiteral("工作站😀")}, {"platform", "Linux"}, {"state", "online"}}}}}).toJson();
            } else if (request.startsWith("DELETE /api/v2/devices/" + device_id + " ")) {
                removed = true;
                body = "{}";
            } else {
                if (fields.isEmpty()) return;
                received_unicode = request.startsWith("POST /api/v2/login ") &&
                    fields.value("username").toString() == QStringLiteral("测试用户") &&
                    fields.value("password").toString() == QStringLiteral("测试😀");
                body = QByteArray("{\"accessToken\":\"") + QByteArray(43, 'a') +
                    "\",\"currentDeviceId\":\"\",\"iceServers\":[{\"urls\":\"stun:127.0.0.1:3478\"}]}";
            }
            socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        });
    });
    const auto url = QByteArray("http://127.0.0.1:") + QByteArray::number(server.serverPort());
    if (!check(p2p_account_login_utf8(account.get(), url.constData(), "测试用户", "测试😀", 0, 0) == P2P_OK,
            "Could not submit a loopback login")) return 1;
    QEventLoop loop;
    QTimer timer;
    int32_t result = P2P_PENDING;
    QObject::connect(&timer, &QTimer::timeout, &loop, [&] {
        result = p2p_account_poll_events(account.get());
        if (result != P2P_PENDING) loop.quit();
    });
    timer.start(10);
    auto complete = [&] {
        result = P2P_PENDING;
        QTimer deadline;
        deadline.setSingleShot(true);
        QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
        deadline.start(3000);
        loop.exec();
        return result;
    };
    complete();
    passed &= check(result == P2P_OK && received_unicode && p2p_account_signed_in(account.get()) &&
        p2p_account_poll_events(account.get()) == P2P_PENDING, "Loopback credentials or account events did not round-trip");

    p2p_device_v2 device{};
    passed &= check(p2p_account_refresh(account.get()) == P2P_OK && complete() == P2P_OK &&
        p2p_account_device_count(account.get()) == 1 && p2p_account_device_v2(account.get(), 0, &device) == P2P_OK &&
        QByteArray(device.id) == device_id && QString::fromUtf8(device.name) == QStringLiteral("工作站😀") &&
        QByteArray(device.platform) == "Linux" && QByteArray(device.state) == "online" &&
        QByteArray(p2p_account_device_id_v2(account.get())) == device_id &&
        QByteArray(p2p_account_installation_id_v2(account.get())).size() == 43, "UTF-8 device list failed");
    passed &= check(p2p_account_remove_device_v2(account.get(), device_id.constData()) == P2P_OK &&
        complete() == P2P_OK && removed && !p2p_account_device_id_v2(account.get()) &&
        !p2p_account_device_count(account.get()) && p2p_account_device_v2(account.get(), 0, &device) == P2P_ERROR,
        "UTF-8 device removal failed");
    const p2p_lan_options_v2 lan{"127.0.0.1", P2P_LAN_DEFAULT_PORT, "test-code", 0, nullptr, nullptr};
    const p2p_render_target_v2 unsupported{P2P_RENDER_TARGET_WIN32_WINDOW, 1, nullptr, nullptr};
    passed &= check(!p2p_stream_create_lan_v2(0, &unsupported, &lan), "Accepted a renderer from a different platform");
    std::unique_ptr<p2p_stream, decltype(&p2p_stream_destroy)> stream(
        p2p_stream_create_lan_v2(0, nullptr, &lan), p2p_stream_destroy);
    p2p_stream_snapshot_v2 snapshot{};
    p2p_stream_events_v2 events{};
    p2p_stream_notice_v1 notice{};
    passed &= check(p2p_stream_poll_notice(nullptr, &notice) == P2P_ERROR &&
        p2p_stream_poll_notice(stream.get(), &notice) == P2P_PENDING && !notice.text,
        "Notice polling accepted a null stream or returned an idle notice");
    passed &= check(stream && p2p_stream_poll_events(stream.get(), &events) == P2P_OK && events.ready == 0,
        "Idle stream polled an unexpected event");
    passed &= check(stream && p2p_stream_stop_v2(stream.get(), "关闭连接 😀") == P2P_OK &&
        p2p_stream_poll_events(stream.get(), &events) == P2P_OK && (events.ready & P2P_STREAM_EVENT_SESSION) &&
        p2p_stream_snapshot_v2_read(stream.get(), &snapshot) == P2P_OK && !std::strcmp(snapshot.status, "关闭连接 😀"),
        "Stream events or UTF-8 status did not round-trip");

    p2p_tunnel_rule_v2 tunnel_rule{};
    passed &= check(p2p_stream_tunnel_supported(nullptr) == 0 &&
        p2p_stream_tunnel_supported(stream.get()) == 0 &&
        p2p_stream_tunnel_read(stream.get()) == 0 &&
        p2p_stream_tunnel_item(stream.get(), 0, &tunnel_rule) == P2P_ERROR &&
        p2p_stream_tunnel_add(nullptr, 0, 8080, "TCP", nullptr) == 0 &&
        p2p_stream_tunnel_add_at(stream.get(), "0.0.0.0", 0, "::1", 8080, "TCP", nullptr) == 0 &&
        *p2p_last_error_utf8() &&
        p2p_stream_tunnel_remove(stream.get(), 1) == P2P_ERROR,
        "Tunnel C API null/idle stream checks failed");
    passed &= check(checkMachineConnection(machine_signaling, account.get(), url),
        "Machine viewer did not authenticate, prove the code, or reject premature media");
    forced_status = 503;
    passed &= check(p2p_account_refresh(account.get()) == P2P_OK && complete() == P2P_ACCOUNT_UNAVAILABLE &&
        p2p_account_signed_in(account.get()), "Service outage cleared the login");
    forced_status = 401;
    passed &= check(p2p_account_refresh(account.get()) == P2P_OK && complete() == P2P_LOGIN_EXPIRED &&
        !p2p_account_signed_in(account.get()), "Expired session remained signed in");
    passed &= check(p2p_account_login_utf8(account.get(), url.constData(), "user", "password", 0, 0) == P2P_OK &&
        complete() == P2P_ERROR, "Incorrect credentials must not trigger automatic retries");
    return passed ? 0 : 1;
}
