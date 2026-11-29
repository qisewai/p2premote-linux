#include "port_forward_policy.h"
#include <p2premote/plugin_registration.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

namespace p2premote {
namespace {

bool PackagePresent(bool host) {
    const auto binary = QFile::symLinkTarget(QStringLiteral("/proc/self/exe"));
    auto root = QFileInfo(binary).dir().filePath(QStringLiteral("plugins"));
    if (!QDir(root).exists()) root = QStringLiteral(P2PREMOTE_LINUX_PLUGIN_DIR);
    const QDir dir(root + QStringLiteral("/port-forward"));
    QFile file(dir.filePath(QStringLiteral("plugin.json")));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 16384 ||
        !QFileInfo(dir.filePath(QStringLiteral("main.lua"))).isFile()) return false;
    const auto json = QJsonDocument::fromJson(file.readAll()).object();
    return json["enabled"].toBool() && json["id"].toString() == "port-forward" &&
        json["entry"].toString() == "main.lua" && json["roles"].toArray().contains(host ? "host" : "viewer");
}
bool MachineAllowsForwarding() {
    std::error_code error;
    return !std::filesystem::exists("/etc/p2premote/port-forward.disabled", error) && !error;
}
}

std::function<bool()> PortForwardPolicy(bool host, bool service) {
    if (!PackagePresent(host)) return [] { return false; };
    if (service) return MachineAllowsForwarding;
    const auto data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (data.isEmpty()) return [] { return false; };
    const auto root = std::filesystem::path(data.toStdString()) / "P2PRemote/plugin-config";
    return [root] { return ReadPluginRegistration(root, "port-forward") == PluginRegistration::installed; };
}

} // namespace p2premote
