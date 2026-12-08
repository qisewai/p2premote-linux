#include "cloud_host.h"
#include <utility>
#include "cloud_connection.h"
#include "host_session.h"
#include "service_support.h"
#include <p2premote/lan_device.h>
#include "update/update_archive.h"
#include "backend_factory.h"
#include "virtual_desktop.h"
#include <p2premote/machine_auth.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxyFactory>
#include <QNetworkReply>
#include <QProcess>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTimer>
#include <QWebSocket>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

constexpr qsizetype max_packet_bytes = 256 * 1024;
constexpr qsizetype max_signal_bytes = 64 * 1024;
volatile std::sig_atomic_t stopping = 0;

struct CloudConfig {
    QUrl origin;
    QString user, password, installation, device, activation;
    bool relay_only{};
    std::string machine_code;
    std::int64_t machine_code_expires_at{};
};

std::optional<CloudConfig> ParseConfig(std::string_view data) {
    const auto json = QJsonDocument::fromJson(QByteArray(data.data(), data.size())).object();
    CloudConfig cfg{QUrl(json.value("server").toString(), QUrl::StrictMode), json.value("user").toString(),
        json.value("password").toString(), json.value("installationId").toString(),
        json.value("deviceId").toString(), json.value("activation").toString(), json.value("relayOnly").toBool(), {}, 0};
    static const QRegularExpression account_name(QStringLiteral("\\A[A-Za-z0-9._-]{3,32}\\z"));
    const auto password_size = cfg.password.toUtf8().size();
    if (!isCloudOrigin(cfg.origin) || !account_name.match(cfg.user).hasMatch() ||
        password_size < 8 || password_size > 72 || !validIdentifier(cfg.installation, 43) ||
        !validIdentifier(cfg.device, 24)) return std::nullopt;
    return cfg;
}

std::optional<CloudConfig> ParseMachineConfig(std::string_view data) {
    const auto json = QJsonDocument::fromJson(QByteArray(data.data(), data.size())).object();
    CloudConfig cfg;
    cfg.origin = QUrl(json.value("server").toString(), QUrl::StrictMode);
    cfg.machine_code = json.value("accessCode").toString().toStdString();
    cfg.machine_code_expires_at = json.value("codeExpiresAt").toInteger();
    if (cfg.machine_code_expires_at < 0 || cfg.machine_code_expires_at > 4'102'444'800) return std::nullopt;
    cfg.relay_only = json.value("relayOnly").toBool();
    if (!isCloudOrigin(cfg.origin) || !ValidMachineCode(cfg.machine_code)) return std::nullopt;
    return cfg;
}

TurnMode TravelMode(const QJsonArray& servers, bool relay_only) {
    bool udp{}, tcp{};
    for (const auto& entry : servers) {
        const auto value = entry.toObject().value("urls");
        for (const auto& url_value : value.isString() ? QJsonArray{value} : value.toArray()) {
            const auto url = url_value.toString();
            if (!url.startsWith("turn:")) continue;
            if (url.endsWith("transport=tcp")) tcp = true;
            else udp = true;
        }
    }
    if (relay_only) return udp ? TurnForceUdp : TurnForceTcp;
    return udp || tcp ? TurnAutoUdpTcp : TurnDisabled;
}

QJsonObject IceConfiguration(const QJsonArray& entries) {
    const auto expires = QDateTime::currentSecsSinceEpoch() + 600;
    QJsonArray servers;
    for (const auto& entry : entries) {
        auto server = entry.toObject();
        if (server.value("urls").isString()) server["urls"] = QJsonArray{server.value("urls")};
        if (server.contains("username")) server["expires_at"] = expires;
        servers.append(server);
    }
    return {{"version", 1}, {"id", QString::number(expires)}, {"expires_at", expires}, {"servers", servers}};
}

bool EncryptedControl(const QString& sdp, bool browser) {
    bool encrypted{}, fingerprint{}, control{}, sctp{};
    for (const auto& line : sdp.split(u'\n')) {
        const auto field = line.trimmed();
        encrypted |= field == "a=x-minirtc-audio-data-srtp:1";
        fingerprint |= field.startsWith("a=fingerprint:sha-256 ");
        control |= field.startsWith("a=ssrc:") && field.endsWith(" name:control-v3");
        sctp |= field.startsWith("m=application ") && !field.startsWith("m=application 0 ") &&
            field.contains("DTLS/SCTP");
    }
    return fingerprint && (browser ? sctp : encrypted && control);
}

class CloudHost final : public QObject {
public:
    using CreateMediaDesktop = std::function<std::unique_ptr<DesktopSession>()>;
    using PublishState = std::function<void(std::string_view)>;

    CloudHost(CloudConfig config, HostConfig media, CreateMediaDesktop create_desktop = {}, PublishState publish = {})
        : config_(std::move(config)), device_(config_.device.toStdString()), media_config_(std::move(media)),
          create_desktop_(std::move(create_desktop)), publish_(std::move(publish)) {
        retry_.setSingleShot(true);
        deadline_.setSingleShot(true);
        connect(&retry_, &QTimer::timeout, this, [this] {
            if (state_ != State::retry) return;
            if (token_.isEmpty()) login();
            else listen();
        });
        connect(&deadline_, &QTimer::timeout, this, [this] {
            if (state_ == State::standby) return;
            if (state_ == State::session) endRoom();
            else reconnect(true);
        });
        ping_timer_.setInterval(15000);
        connect(&ping_timer_, &QTimer::timeout, this, [this] {
            if (socket_.state() == QAbstractSocket::ConnectedState) socket_.ping();
        });
        socket_.setMaxAllowedIncomingMessageSize(max_packet_bytes);
        socket_.setMaxAllowedIncomingFrameSize(max_packet_bytes);
        connect(&socket_, &QWebSocket::connected, this, [this] {
            if (state_ != State::opening) return;
            const auto kind = machine_auth_ ? "listen_machine_web" : "listen_internet";
            const auto identity = machine_auth_ ? QString::fromStdString(machine_auth_->PublicKey()) : QString{};
            if (!cloudPeerMatches(socket_.requestUrl(), socket_.sslConfiguration().peerCertificate()) ||
                !send(kind, identity)) {
                reconnect(true);
                return;
            }
            ping_timer_.start();
        });
        connect(&socket_, &QWebSocket::textMessageReceived, this, [this](const QString& text) {
            const auto message = QJsonDocument::fromJson(text.toUtf8());
            if (!message.isObject()) reconnect(true);
            else handle(message.object());
        });
        connect(&socket_, &QWebSocket::disconnected, this, [this] {
            if (state_ != State::retry && state_ != State::locked && state_ != State::standby) {
                reconnect(state_ == State::opening);
            }
        });
        connect(&socket_, &QWebSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
            if (state_ != State::retry && state_ != State::locked && state_ != State::standby) {
                reconnect(state_ == State::opening);
            }
        });
    }

    void start(bool active) {
        if (active) {
            if (!publish_) Publish("login");
            login();
        } else {
            state_ = State::standby;
            Publish("standby");
        }
    }

    void setActive(bool active) {
        if (!active && state_ != State::standby) {
            state_ = State::standby;
            retry_.stop();
            deadline_.stop();
            ping_timer_.stop();
            if (auto* reply = std::exchange(login_reply_, nullptr)) reply->abort();
            token_.clear();
            ice_ = {};
            resetMedia();
            socket_.abort();
            Publish("standby");
        } else if (active && state_ == State::standby) {
            retry_ms_ = 500;
            login();
        }
    }

    bool inSession() const noexcept { return state_ == State::session; }

    std::string_view OnlineMachineNumber() const {
        return machine_auth_ && (state_ == State::waiting || state_ == State::session) &&
            socket_.state() == QAbstractSocket::ConnectedState ? std::string_view(device_) : std::string_view{};
    }

    void stopForeground() {
        if (inSession() && send("stop", {})) socket_.flush();
        setActive(false);
    }

    void refreshDesktop(BackendPreference backend, bool changed) {
        media_config_.backend = backend;
        if (!media_ || (!changed && !media_->DesktopRevoked())) return;
        if (inSession()) endRoom();
        resetMedia();
    }

private:
    enum class State { retry, login, opening, waiting, session, locked, standby };

    void resetMedia() {
        ++media_binding_;
        media_.reset();
    }

    bool currentMedia(std::uint64_t binding, std::uint64_t generation) const {
        return state_ == State::session && media_ && binding == media_binding_ && generation == media_->PeerGeneration();
    }

    bool ensureMedia() {
        refreshDesktop(media_config_.backend, false);
        if (media_) return true;
        const auto binding = ++media_binding_;
        LinuxHostSession::CloudCallbacks callbacks;
        callbacks.send_signal = [this, binding](std::string payload, std::uint64_t generation) {
            QMetaObject::invokeMethod(this, [this, binding, payload = std::move(payload), generation] {
                if (!currentMedia(binding, generation)) return;
                const auto body = QByteArray::fromStdString(payload);
                const auto type = QJsonDocument::fromJson(body).object().value("type").toString();
                if (type == "offer" || type == "new_candidate" || type == "new_candidate_mid") {
                    if (!send("minirtc", QString::fromUtf8(body))) reconnect(false);
                }
            }, Qt::QueuedConnection);
        };
        callbacks.disconnected = [this, binding](std::uint64_t generation) {
            QMetaObject::invokeMethod(this, [this, binding, generation] {
                if (currentMedia(binding, generation)) endRoom();
            }, Qt::QueuedConnection);
        };
        callbacks.status = [this, binding](std::string_view status, std::uint64_t generation) {
            QMetaObject::invokeMethod(this, [this, binding, status, generation] {
                if (!currentMedia(binding, generation)) return;
                deadline_.stop();
                Publish(status);
            }, Qt::QueuedConnection);
        };
        auto desktop = create_desktop_ ? create_desktop_()
                                       : CreateDesktopSession(media_config_.backend, media_config_.fps, true);
        media_ = std::make_unique<LinuxHostSession>(media_config_, std::move(desktop), std::move(callbacks));
        if (!media_->Valid()) resetMedia();
        return media_ != nullptr;
    }

    void Publish(std::string_view status) {
        if (publish_) publish_(status);
        else {
            const bool machine = !config_.machine_code.empty();
            NotifyCloudState(status, machine ? OnlineMachineNumber() : std::string_view(device_), false, machine);
        }
    }

    void login() {
        if (!config_.machine_code.empty()) {
            listen();
            return;
        }
        state_ = State::login;
        Publish("login");
        auto url = config_.origin;
        url.setPath("/api/v2/login");
        auto request = cloudRequest(url);
        request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json; charset=utf-8");
        const auto hostname = QSysInfo::machineHostName().left(64);
        const QJsonObject payload{{"username", config_.user}, {"password", config_.password},
            {"installationId", config_.installation}, {"serviceDeviceId", config_.device},
            {"deviceName", hostname.isEmpty() ? QStringLiteral("Linux") : hostname}, {"platform", "Linux x64"}};
        auto* reply = network_.post(request, QJsonDocument(payload).toJson(QJsonDocument::Compact));
        login_reply_ = reply;
        reply->setReadBufferSize(max_signal_bytes + 1);
        connect(reply, &QNetworkReply::readyRead, reply, [reply] {
            if (reply->bytesAvailable() > max_signal_bytes) reply->abort();
        });
        connect(reply, &QNetworkReply::encrypted, reply, [reply] {
            if (!cloudPeerMatches(reply->url(), reply->sslConfiguration().peerCertificate())) reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            reply->deleteLater();
            if (reply != login_reply_ || state_ != State::login) return;
            login_reply_ = nullptr;
            const auto code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const auto body = reply->readAll();
            const auto error = reply->error();
            if (code == 401 || code == 403) {
                state_ = State::locked;
                Publish(code == 403 ? "removed" : "credentials");
                return;
            }
            if (error != QNetworkReply::NoError || code != 200 || body.size() > max_signal_bytes) {
                reconnect(true);
                return;
            }
            const auto result = QJsonDocument::fromJson(body).object();
            const auto token = result.value("accessToken").toString();
            const auto ice = result.value("iceServers").toArray();
            if (!validIdentifier(token, 43) || result.value("currentDeviceId").toString() != config_.device ||
                (!ice.isEmpty() && !parseIceServers(ice)) || (ice.isEmpty() && config_.relay_only)) {
                reconnect(true);
                return;
            }
            token_ = token.toLatin1();
            ice_ = ice;
            listen();
        });
    }

    void listen() {
        state_ = State::opening;
        auto url = config_.origin;
        if (!config_.machine_code.empty()) {
            try {
                if (!machine_auth_) machine_auth_ = std::make_unique<MachineHostAuth>("/var/lib/p2premote/machine-identity");
            } catch (...) {
                state_ = State::locked;
                Publish("error");
                return;
            }
            url = machineSignalUrl(url);
            machine_challenge_seen_ = machine_verified_ = false;
            ice_ = {};
            Publish("login");
        } else {
            url.setScheme(url.scheme() == "https" ? "wss" : "ws");
            url.setPath("/signal");
        }
        const auto request = cloudRequest(url, token_);
        if (url.scheme() == "wss") socket_.setSslConfiguration(request.sslConfiguration());
        deadline_.start(12000);
        socket_.open(request);
    }

    bool send(const QString& type, const QString& payload) {
        const auto json = QJsonDocument(QJsonObject{{"type", type}, {"payload", payload}})
            .toJson(QJsonDocument::Compact);
        return socket_.state() == QAbstractSocket::ConnectedState && json.size() <= max_packet_bytes &&
            socket_.bytesToWrite() <= max_packet_bytes && socket_.sendTextMessage(QString::fromUtf8(json)) == json.size();
    }

    void endRoom() {
        send("stop", {});
        reconnect(false);
    }

    void reconnect(bool new_token) {
        if (state_ == State::standby || state_ == State::retry || state_ == State::locked) return;
        state_ = State::retry;
        deadline_.stop();
        ping_timer_.stop();
        if (media_) media_->StopCloudPeer();
        socket_.abort();
        if (new_token) token_.clear();
        Publish("reconnecting");
        retry_.start(retry_ms_);
        retry_ms_ = std::min(retry_ms_ * 2, 30000);
    }

    void handle(const QJsonObject& message) {
        const auto type = message.value("type").toString();
        if (machine_auth_) {
            const auto payload = message.value("payload").toString().toStdString();
            if (type == "machine_identity_challenge" && state_ == State::opening && !machine_challenge_seen_) {
                try {
                    const auto proof = machine_auth_->SignChallenge(payload);
                    if (!proof.empty() && send("machine_identity_proof", QString::fromStdString(proof))) {
                        machine_challenge_seen_ = true;
                        return;
                    }
                } catch (...) {}
                reconnect(true);
                return;
            }
            if (type == "machine_verify" && state_ == State::waiting) {
                const auto nonce = payload.substr(0, payload.find('\n'));
                if (!ValidMachineNonce(nonce)) { reconnect(true); return; }
                machine_verified_ = machine_auth_->Verify(device_, payload, config_.machine_code, config_.machine_code_expires_at);
                if (!send(machine_verified_ ? "machine_allow" : "machine_deny", QString::fromStdString(nonce))) reconnect(true);
                return;
            }
            if (type == "machine_ice" && state_ == State::waiting && machine_verified_) {
                ice_ = QJsonDocument::fromJson(QByteArray::fromStdString(payload)).array();
                if (!parseIceServers(ice_) || (config_.relay_only && TravelMode(ice_, false) == TurnDisabled)) reconnect(true);
                return;
            }
            if (type == "ready" && state_ == State::opening) {
                if (!machine_challenge_seen_ || !ValidMachineNumber(payload)) { reconnect(true); return; }
                device_ = payload;
            }
            if ((type == "request" || type == "request_browser") && (!machine_verified_ || ice_.isEmpty())) {
                reconnect(true);
                return;
            }
        }
        if (type == "error" || type == "ended") {
            reconnect(type == "error" && !message.value("retryable").toBool());
            return;
        }
        if (type == "ready" && state_ == State::opening) {
            state_ = State::waiting;
            deadline_.stop();
            retry_ms_ = 500;
            Publish("waiting");
            return;
        }
        if (type == "request_diagnostics" && state_ == State::waiting) {
            if (!send("reject", {})) reconnect(false);
            return;
        }
        if ((type == "request" || (machine_auth_ && type == "request_browser")) && state_ == State::waiting) {
            browser_ = type == "request_browser";
            const bool control = ensureMedia() && media_->SupportsControl();
            if (!media_ || !media_->StartCloudPeer(TravelMode(ice_, config_.relay_only), control, browser_)) {
                endRoom();
                return;
            }
            state_ = State::session;
            Publish("negotiating");
            deadline_.start(25000);
            if (!send("accept", control ? "control" : "view")) reconnect(false);
            return;
        }
        if (type != "minirtc" || state_ != State::session) {
            reconnect(false);
            return;
        }
        const auto payload = message.value("payload").toString().toUtf8();
        if (payload.isEmpty() || payload.size() > max_signal_bytes) {
            endRoom();
            return;
        }
        auto signal = QJsonDocument::fromJson(payload).object();
        const auto kind = signal.value("type").toString();
        if (kind == "user_join_transmission") signal.insert("ice", IceConfiguration(ice_));
        if ((kind == "answer" && !EncryptedControl(signal.value("sdp").toString(), browser_)) ||
            (kind != "user_join_transmission" && kind != "answer" && kind != "new_candidate" && kind != "new_candidate_mid") ||
            !media_->ReceiveCloudSignal(QJsonDocument(signal).toJson(QJsonDocument::Compact).toStdString())) {
            endRoom();
        }
    }

    CloudConfig config_;
    std::unique_ptr<MachineHostAuth> machine_auth_;
    bool machine_challenge_seen_{};
    bool machine_verified_{};
    bool browser_{};
    std::string device_;
    HostConfig media_config_;
    CreateMediaDesktop create_desktop_;
    PublishState publish_;
    QByteArray token_;
    QJsonArray ice_;
    QNetworkAccessManager network_;
    QNetworkReply* login_reply_{};
    QWebSocket socket_;
    QTimer retry_, deadline_, ping_timer_;
    int retry_ms_{500};
    State state_{State::retry};
    std::uint64_t media_binding_{};
    std::unique_ptr<LinuxHostSession> media_;
};

#ifndef P2PREMOTE_VERSION
#define P2PREMOTE_VERSION "0.2.0"
#endif
#ifndef P2PREMOTE_UPDATE_FEED_URL
#define P2PREMOTE_UPDATE_FEED_URL ""
#endif
#ifndef P2PREMOTE_UPDATE_PUBLIC_KEY
#define P2PREMOTE_UPDATE_PUBLIC_KEY ""
#endif

// Unattended periodic auto-updater for headless Linux hosts (idle-only, zero-trust Ed25519).
class UnattendedHostUpdater final : public QObject {
public:
    explicit UnattendedHostUpdater(std::function<bool()> is_busy, QObject* parent = nullptr)
        : QObject(parent), is_busy_(std::move(is_busy)) {
        const std::string key = P2PREMOTE_UPDATE_PUBLIC_KEY;
        const std::string feed = P2PREMOTE_UPDATE_FEED_URL;
        if (key.empty() || feed.empty() || !p2premote::update::ParsePublicKeyBase64(key)) return;
        QNetworkProxyFactory::setUseSystemConfiguration(true);
        timer_.setInterval(4 * 60 * 60 * 1000);
        connect(&timer_, &QTimer::timeout, this, &UnattendedHostUpdater::checkNow);
        QTimer::singleShot(30 * 1000, this, [this] {
            checkNow();
            timer_.start();
        });
    }

private:
    void checkNow() {
        if (busy_ || (!pending_install_.isEmpty() && QFile::exists(pending_install_)) ||
            !IsUnattendedModeEnabled() || (is_busy_ && is_busy_())) return;
        const QUrl url(QString::fromUtf8(P2PREMOTE_UPDATE_FEED_URL));
        if (!url.isValid() || (url.scheme() != QStringLiteral("https") &&
            !(url.scheme() == QStringLiteral("http") && QHostAddress(url.host()).isLoopback()))) {
            return;
        }
        busy_ = true;
        QNetworkRequest req(url);
        req.setTransferTimeout(30000);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        req.setRawHeader("User-Agent", "p2premote-updater");
        req.setRawHeader("Cache-Control", "no-cache");
        auto* reply = network_.get(req);
        connect(reply, &QNetworkReply::readyRead, reply, [reply] {
            if (reply->bytesAvailable() > static_cast<qint64>(p2premote::update::kMaxManifestBytes)) reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            reply->deleteLater();
            const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray body = reply->readAll();
            if (reply->error() != QNetworkReply::NoError || code != 200 ||
                body.size() > static_cast<qsizetype>(p2premote::update::kMaxManifestBytes)) {
                busy_ = false;
                return;
            }
            const auto parsed = p2premote::update::ParseUpdateManifest(
                std::string_view(body.constData(), static_cast<std::size_t>(body.size())));
            if (!parsed || !p2premote::update::VerifyUpdateManifest(*parsed, "linux-x64", P2PREMOTE_UPDATE_PUBLIC_KEY) ||
                p2premote::update::CompareVersions(parsed->version, P2PREMOTE_VERSION) <= 0) {
                busy_ = false;
                return;
            }
            downloadAndApply(*parsed);
        });
    }

    void downloadAndApply(p2premote::update::UpdateManifest manifest) {
        const QUrl url(QString::fromStdString(manifest.url));
        if (!url.isValid() || (url.scheme() != QStringLiteral("https") &&
            !(url.scheme() == QStringLiteral("http") && QHostAddress(url.host()).isLoopback()))) {
            busy_ = false;
            return;
        }
        QNetworkRequest req(url);
        req.setTransferTimeout(60000);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        req.setRawHeader("User-Agent", "p2premote-updater");
        auto work = std::make_shared<QTemporaryDir>(QStringLiteral("/tmp/p2premote-auto-XXXXXX"));
        if (!work->isValid()) {
            busy_ = false;
            return;
        }
        const auto archive_path = std::filesystem::path(work->filePath(QStringLiteral("update.tar.gz")).toStdString());
        const auto manifest_path = std::filesystem::path(work->filePath(QStringLiteral("manifest.json")).toStdString());
        auto file = std::make_shared<QFile>(QString::fromUtf8(archive_path.c_str()));
        if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            busy_ = false;
            return;
        }
        auto* reply = network_.get(req);
        auto written = std::make_shared<std::int64_t>(0);
        connect(reply, &QNetworkReply::readyRead, this, [reply, file, written, limit = manifest.size] {
            const QByteArray chunk = reply->readAll();
            *written += chunk.size();
            if (*written > limit || file->write(chunk) != chunk.size()) {
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply, file, work, manifest, archive_path, manifest_path] {
            reply->deleteLater();
            file->flush();
            file->close();
            const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            busy_ = false;
            if (reply->error() != QNetworkReply::NoError || code != 200 ||
                !IsUnattendedModeEnabled() || (is_busy_ && is_busy_())) {
                return;
            }
            if (!p2premote::update::VerifyArchiveFile(archive_path, manifest.size, manifest.signature,
                                                      P2PREMOTE_UPDATE_PUBLIC_KEY)) {
                return;
            }
            {
                std::ofstream mf(manifest_path, std::ios::binary | std::ios::trunc);
                if (!mf || !(mf << p2premote::update::SerializeUpdateManifest(manifest))) {
                    return;
                }
            }
            // The transient systemd service survives stopping the host's cgroup.
            std::error_code ec;
            const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
            if (ec || self != "/usr/local/libexec/p2premote/p2premote_linux_host") return;
            QProcess runner;
            runner.start(QStringLiteral("/usr/bin/systemd-run"),
                         {QStringLiteral("--quiet"), QStringLiteral("--collect"), QStringLiteral("--service-type=exec"),
                          QString::fromStdString(self.string()), QStringLiteral("--apply-downloaded-update"), work->path()});
            if (runner.waitForFinished(10000) && runner.exitStatus() == QProcess::NormalExit && runner.exitCode() == 0) {
                work->setAutoRemove(false);
                pending_install_ = work->path();
            }
        });
    }

    QNetworkAccessManager network_;
    QTimer timer_;
    std::function<bool()> is_busy_;
    QString pending_install_;
    bool busy_{false};
};

} // namespace

bool ValidCloudHostConfig(std::string_view data) { return ParseConfig(data).has_value(); }
bool ValidMachineHostConfig(std::string_view data) { return ParseMachineConfig(data).has_value(); }

int RunVirtualDesktop(int argc, char** argv, HostConfig config, std::string_view profile, bool controlled) {
    std::signal(SIGINT, [](int) { stopping = 1; });
    std::signal(SIGTERM, [](int) { stopping = 1; });
    QCoreApplication app(argc, argv);
    config.backend = SelectVirtualBackend(config.backend, profile);
    const auto availability = VirtualDesktopAvailability(config.backend, profile);
    if (availability != "ready") {
        std::cerr << "[host] Independent desktop: " << availability << '\n';
        return 1;
    }
    auto desktop = CreateVirtualDesktop(config.backend);
    if (!desktop || !desktop->Start(profile)) return 1;
    LinuxHostSession lan(config, desktop->CreateSession());
    if (!lan.Valid() || !desktop->Running()) return 1;

    std::unique_ptr<CloudHost> cloud;
    const auto publish = [](quint64 activation, std::string_view state) {
        const auto status = "P2PREMOTE_VIRTUAL_DESKTOP_CLOUD " + std::to_string(activation) + " " + std::string(state) + '\n';
        [[maybe_unused]] const auto written = write(STDOUT_FILENO, status.data(), status.size());
    };
    const auto stop_cloud = [&] {
        if (cloud) cloud->stopForeground();
        cloud.reset();
    };
    QByteArray commands;
    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    input.setEnabled(controlled);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
        char buffer[4096]{};
        const auto size = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (size < 0 && errno == EINTR) return;
        if (size <= 0) {
            input.setEnabled(false);
            app.exit(size == 0 ? 0 : 1);
            return;
        }
        commands.append(buffer, size);
        for (auto end = commands.indexOf('\n'); end >= 0; end = commands.indexOf('\n')) {
            const auto line = commands.left(end);
            commands.remove(0, end + 1);
            stop_cloud();
            if (line == "{}") continue;
            if (auto cloud_config = ParseConfig(std::string_view(line.constData(), line.size()))) {
                const auto activation = cloud_config->activation.toULongLong();
                auto media = config;
                media.access_code.clear();
                // Both listeners share one desktop and one control lease.
                cloud = std::make_unique<CloudHost>(std::move(*cloud_config), std::move(media),
                    [&desktop] { return desktop->CreateSession(); },
                    [publish, activation](std::string_view state) { publish(activation, state); });
                cloud->start(true);
            } else {
                const auto command = QJsonDocument::fromJson(line).object();
                publish(command.value("activation").toString().toULongLong(), "error");
            }
        }
        if (commands.size() >= static_cast<qsizetype>(sizeof(buffer))) {
            commands.clear();
            stop_cloud();
            input.setEnabled(false);
        }
    });

    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &app, [&] {
        if (stopping) app.quit();
        else if (!desktop->Running()) {
            std::cerr << "[host] Independent desktop ended\n";
            app.exit(1);
        }
    });
    poll.start(250);
    std::cout << "P2PREMOTE_VIRTUAL_DESKTOP_READY " << desktop->Profile() << '\n' << std::flush;
    const auto result = app.exec();
    stop_cloud();
    return result;
}

int RunSystemService(int argc, char** argv, HostConfig lan_base) {
    lan_base.system_service = true;
    if (const char* logs = std::getenv("LOGS_DIRECTORY"); logs && *logs) {
        lan_base.log_dir = logs;
    } else {
        char temp_logs[] = "/tmp/p2premote-minirtc.XXXXXX";
        if (mkdtemp(temp_logs)) lan_base.log_dir = temp_logs;
        else {
            std::cerr << "[host] Could not create a private MiniRTC log directory\n";
            return 1;
        }
    }

    HostConfig lan_cfg = lan_base;
    if (!LoadServiceConfig(lan_cfg)) {
        std::cerr << "[host] Could not read the protected P2P Remote LAN configuration\n";
        return 1;
    }
    const bool lan_configured = !lan_cfg.access_code.empty();

    std::optional<std::string> saved_machine;
    std::optional<std::string> saved_cloud;
    if (!LoadMachineServiceConfig(saved_machine) || (!saved_machine && !LoadCloudServiceConfig(saved_cloud))) {
        std::cerr << "[host] Could not read the protected P2P Remote cloud configuration\n";
        return 1;
    }
    std::optional<CloudConfig> cloud_cfg;
    if (saved_machine || saved_cloud) {
        cloud_cfg = saved_machine ? ParseMachineConfig(*saved_machine) : ParseConfig(*saved_cloud);
        if (!cloud_cfg) {
            std::cerr << "[host] Invalid cloud service configuration\n";
            return 1;
        }
    }

    HostConfig shared_code;
    bool code_saved{};
    if (!LoadConnectionCode(shared_code, code_saved)) {
        std::cerr << "[host] Could not read the protected connection code\n";
        return 1;
    }
    if (!code_saved) {
        if (ValidMachineCode(lan_cfg.access_code)) {
            shared_code.access_code = lan_cfg.access_code;
            shared_code.lan_code_expires_at = lan_cfg.lan_code_expires_at;
        } else if (saved_machine) {
            shared_code.access_code = cloud_cfg->machine_code;
            shared_code.lan_code_expires_at = cloud_cfg->machine_code_expires_at;
        }
        if (!shared_code.access_code.empty() && !PersistMigratedConnectionCode(shared_code)) {
            if (!LoadConnectionCode(shared_code, code_saved) || !code_saved) {
                std::cerr << "[host] Could not persist the shared connection code\n";
                return 1;
            }
        }
    }
    if (!shared_code.access_code.empty()) {
        lan_cfg.access_code = lan_configured ? shared_code.access_code : std::string{};
        lan_cfg.lan_code_expires_at = shared_code.lan_code_expires_at;
        if (saved_machine) {
            cloud_cfg->machine_code = shared_code.access_code;
            cloud_cfg->machine_code_expires_at = shared_code.lan_code_expires_at;
        }
    }
    if (lan_configured) {
        try {
            lan_cfg.lan_host_id = LoadLanHostId("/var/lib/p2premote/lan-host");
            SetLanStatusIdentity(lan_cfg.lan_host_id);
        } catch (const std::exception& error) {
            std::cerr << "[host] " << error.what() << '\n';
            return 1;
        }
    }

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, [](int) { stopping = 1; });
    std::signal(SIGTERM, [](int) { stopping = 1; });

    QCoreApplication app(argc, argv);

    auto desktop = SelectDesktop(lan_base.backend);
    std::unique_ptr<LinuxHostSession> lan_session;
    auto next_lan_start = std::chrono::steady_clock::now();
    auto start_lan = [&]() -> std::string_view {
        next_lan_start = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        lan_cfg.backend = desktop.backend;
        auto capture = CreateDesktopSession(lan_cfg.backend, lan_cfg.fps, true);
        if (!capture) return "waiting_backend";
        auto next = std::make_unique<LinuxHostSession>(lan_cfg, std::move(capture));
        if (!next->Valid()) return "error";
        lan_session = std::move(next);
        return "waiting";
    };

    std::unique_ptr<CloudHost> cloud_service;
    if (cloud_cfg) {
        HostConfig media = lan_base;
        media.backend = desktop.backend;
        media.access_code.clear();
        cloud_service = std::make_unique<CloudHost>(std::move(*cloud_cfg), std::move(media));
    }

    const auto should_run = []() noexcept { return HostReceptionAllowed(); };
    const bool initial_active = should_run();

    if (lan_configured) {
        if (initial_active) {
            const auto status = start_lan();
            if (status == "error" && !cloud_service) {
                std::cerr << "[host] Failed to initialize Linux LAN host session\n";
                return 1;
            }
            NotifyHostState(status, lan_cfg.port, false);
        } else {
            NotifyHostState("standby", lan_cfg.port, false);
        }
    } else {
        NotifyHostState("off", 0, false);
    }

    if (cloud_service) {
        cloud_service->start(initial_active);
    } else {
        NotifyCloudState("off", "-", false);
    }
    NotifyServiceReady();

    std::cout << "[host] P2P Remote Linux Host service running (lan="
              << (lan_configured ? "enabled" : "off")
              << ", cloud=" << (cloud_service ? "enabled" : "off") << ")\n" << std::flush;

    UnattendedHostUpdater unattended_updater([&] {
        return (lan_session && lan_session->PeerActive()) || (cloud_service && cloud_service->inSession());
    });

    QTimer poll_timer;
    QObject::connect(&poll_timer, &QTimer::timeout, &app, [&] {
        if (stopping) {
            lan_session.reset();
            cloud_service.reset();
            app.quit();
            return;
        }
        const bool active = should_run();
        bool changed{};
        if (active) {
            auto selected = SelectDesktop(lan_base.backend);
            changed = selected != desktop;
            if (changed) {
                desktop = std::move(selected);
                std::cout << "[host] Active desktop backend: " << BackendName(desktop.backend) << '\n' << std::flush;
            }
        }
        if (lan_configured) {
            if (active && (changed || (lan_session && lan_session->DesktopRevoked()))) {
                lan_session.reset();
                next_lan_start = std::chrono::steady_clock::now();
            }
            if (active && !lan_session && std::chrono::steady_clock::now() >= next_lan_start) {
                NotifyHostState(start_lan(), lan_cfg.port, false);
            } else if (!active && lan_session) {
                lan_session.reset();
                next_lan_start = std::chrono::steady_clock::now();
                NotifyHostState("standby", lan_cfg.port, false);
            }
        }
        if (cloud_service) {
            if (active) cloud_service->refreshDesktop(desktop.backend, changed);
            cloud_service->setActive(active);
            if (lan_session) lan_session->SetLanMachineNumber(cloud_service->OnlineMachineNumber());
        }
    });
    poll_timer.start(250);
    return app.exec();
}

} // namespace p2premote::linux_host
