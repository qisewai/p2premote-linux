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

bool MachineAllowsForwarding() {
    std::error_code error;
    return !std::filesystem::exists("/etc/p2premote/port-forward.disabled", error) && !error;
}
}

std::function<bool()> PortForwardPolicy(bool, bool service) {

    if (service) return MachineAllowsForwarding;
    const auto data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (data.isEmpty()) return [] { return false; };
    const auto root = std::filesystem::path(data.toStdString()) / "P2PRemote/plugin-config";
    return [root] { return ReadPluginRegistration(root, "port-forward") == PluginRegistration::installed; };
}

} // namespace p2premote
