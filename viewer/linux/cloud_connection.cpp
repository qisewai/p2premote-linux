#include "cloud_connection.h"

#include <p2premote/service_identity.h>
#include <QCryptographicHash>
#include <QJsonObject>
#include <QSslConfiguration>
#include <QSslKey>

#include <algorithm>

namespace {

const p2premote::BundledServiceIdentity* bundledServiceIdentity(const QUrl& url) {
    return p2premote::FindBundledServiceIdentity(url.host().toStdWString(), url.port());
}

} // namespace

bool isCloudOrigin(const QUrl& origin) {
    const bool loopback = origin.scheme() == "http" && origin.host() == "127.0.0.1";
    return origin.isValid() && (origin.scheme() == "https" || loopback) && !origin.host().isEmpty() &&
        (origin.path().isEmpty() || origin.path() == "/") && origin.userInfo().isEmpty() &&
        !origin.hasQuery() && !origin.hasFragment();
}

QUrl machineSignalUrl(QUrl origin) {
    if (!isCloudOrigin(origin)) return {};
    origin.setScheme(origin.scheme() == "https" ? "wss" : "ws");
    origin.setPath("/signal/machine");
    return origin;
}

std::optional<CloudConnection> tuneCloudIce(const CloudConnection& original, const std::string& stun, bool stun_only) {
    auto result = original;
    QJsonArray servers;
    bool replaced{}, has_relay{};
    if (result.relay_only && stun_only) return {};
    for (const auto& item : original.ice_servers) {
        auto server = item.toObject();
        const auto value = server.value("urls");
        QJsonArray urls;
        for (const auto& entry : value.isString() ? QJsonArray{value} : value.toArray()) {
            const auto url = entry.toString();
            if (url.startsWith("stun:")) {
                urls.append(stun.empty() ? url : QString::fromStdString(stun));
                replaced = true;
            } else if (!stun_only && (url.startsWith("turn:") || url.startsWith("turns:"))) {
                urls.append(url);
                has_relay = true;
            }
        }
        if (!urls.isEmpty()) {
            server.insert("urls", urls);
            servers.append(server);
        }
    }
    if (!stun.empty() && !replaced) servers.append(QJsonObject{{"urls", QJsonArray{QString::fromStdString(stun)}}});
    if (servers.isEmpty() || (result.relay_only && !has_relay)) return {};
    result.ice_servers = servers;
    return result;
}

bool validIdentifier(QStringView value, qsizetype length) {
    if (value.size() != length) return false;
    return std::ranges::all_of(value, [](QChar c) {
        const auto n = c.unicode();
        return (n >= 'a' && n <= 'z') || (n >= 'A' && n <= 'Z') ||
            (n >= '0' && n <= '9') || n == '_' || n == '-';
    });
}

bool parseIceServers(const QJsonArray& servers) {
    if (servers.isEmpty() || servers.size() > 32) return false;
    for (const auto& entry : servers) {
        const auto server = entry.toObject();
        const auto value = server.value("urls");
        const auto urls = value.isString() ? QJsonArray{value} : value.toArray();
        if (urls.isEmpty() || urls.size() > 32) return false;
        for (const auto& item : urls) {
            const auto url = item.toString();
            const auto prefix = url.section(u':', 0, 0);
            if (url.size() <= prefix.size() + 1 || url.contains(u' ') || url.contains(u'\n') ||
                url.contains(u'\r') || url.contains(u'\t')) return false;
            if (prefix == "turn" || prefix == "turns") {
                if (server.value("username").toString().isEmpty() || server.value("credential").toString().isEmpty()) {
                    return false;
                }
            } else if (prefix != "stun") {
                return false;
            }
        }
    }
    return true;
}

QNetworkRequest cloudRequest(const QUrl& url, const QByteArray& token) {
    QNetworkRequest request(url);
    request.setTransferTimeout(12000);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    if (!token.isEmpty()) request.setRawHeader("Authorization", "Bearer " + token);
    if (url.scheme() == "https" || url.scheme() == "wss") {
        auto tls = QSslConfiguration::defaultConfiguration();
        tls.setProtocol(QSsl::TlsV1_2OrLater);
        if (const auto* identity = bundledServiceIdentity(url)) {
            tls.setCaCertificates(QSslCertificate::fromData(identity->ca_certificate));
        }
        request.setSslConfiguration(tls);
    }
    return request;
}

bool cloudPeerMatches(const QUrl& url, const QSslCertificate& peer) {
    const auto* identity = bundledServiceIdentity(url);
    if (!identity) return true;
    const auto hash = QCryptographicHash::hash(peer.publicKey().toDer(), QCryptographicHash::Sha256).toBase64();
    return "sha256//" + hash == QByteArrayView(identity->public_key_pin.data(), identity->public_key_pin.size());
}
