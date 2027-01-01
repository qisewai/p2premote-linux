#include "plugin_dialog.h"
#include "file_transfer_dialog.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <utility>

PluginDialogManager::PluginDialogManager(QWidget* parent_window, QObject* parent)
    : QObject(parent), parent_window_(parent_window) {}

PluginDialogManager::~PluginDialogManager() {
    closeAll();
}

void PluginDialogManager::poll(p2p_stream* stream) {
    if (!stream) return;
    current_stream_ = stream;
    p2p_ui_command command{};
    while (p2p_stream_poll_ui_command(stream, &command) == P2P_OK) {
        applyCommand(command);
    }
}

void PluginDialogManager::closeAll() {
    current_stream_ = nullptr;
    auto copy = std::move(dialogs_);
    dialogs_.clear();
    for (auto& [id, entry] : copy) {
        if (entry) entry->closeProgrammatically();
    }
}

void PluginDialogManager::applyCommand(const p2p_ui_command& command) {
    const auto kind = QString::fromUtf8(command.kind ? command.kind : "");
    if (kind == QStringLiteral("port_forward")) {
        emit portForwardRequested();
        return;
    }
    if (kind == QStringLiteral("close")) {
        if (const auto it = dialogs_.find(command.dialog_id); it != dialogs_.end()) {
            auto entry = std::move(it->second);
            dialogs_.erase(it);
            if (entry) entry->closeProgrammatically();
        }
        return;
    }

    const auto doc = QJsonDocument::fromJson(QByteArray(command.json ? command.json : "{}"));
    if (!doc.isObject()) return;
    const auto obj = doc.object();

    if (kind == QStringLiteral("open")) {
        if (const auto it = dialogs_.find(command.dialog_id); it != dialogs_.end()) {
            auto old = std::move(it->second);
            dialogs_.erase(it);
            if (old) old->closeProgrammatically();
        }
        auto on_event = [this](uint32_t dialog_id, const QString& control, const QString& event, const QByteArray& payload) {
            if (current_stream_) sendEvent(current_stream_, dialog_id, control, event, payload);
        };
        auto on_closed = [this](uint32_t dialog_id, bool programmatic) {
            dialogs_.erase(dialog_id);
            emit dialogsChanged();
            if (!programmatic && current_stream_) {
                sendEvent(current_stream_, dialog_id, QString{}, QStringLiteral("close"), QByteArrayLiteral("{}"));
            }
        };

        if (!obj.value(QStringLiteral("file_transfer")).toBool()) return;
        auto* dialog = new FileTransferDialog(command.dialog_id, obj, remote_device_name_,
            std::move(on_event), std::move(on_closed), parent_window_);
        dialogs_[command.dialog_id] = dialog;
        emit fileTransferPresented();
        dialog->show();
        dialog->raise();
        dialog->activateWindow();
    } else if (kind == QStringLiteral("update")) {
        if (const auto it = dialogs_.find(command.dialog_id); it != dialogs_.end() && it->second) {
            it->second->applyPatch(obj);
            const auto error = obj.value(QStringLiteral("file_transfer_error")).toString();
            if (!error.isEmpty()) emit fileTransferUnavailable(error);
            if (obj.value(QStringLiteral("activate")).toBool()) emit fileTransferPresented();
        }
    }
}

void PluginDialogManager::sendEvent(p2p_stream* stream, uint32_t dialog_id, const QString& control,
    const QString& event, const QByteArray& payload_json) {
    const auto ctrl_utf8 = control.toUtf8();
    const auto ev_utf8 = event.toUtf8();
    p2p_stream_send_ui_event(stream, dialog_id, ctrl_utf8.constData(), ev_utf8.constData(), payload_json.constData());
}
