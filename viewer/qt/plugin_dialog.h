#pragma once

#include <p2premote/core_api.h>

#include <QObject>
#include <QPointer>
#include <QString>

#include <cstdint>
#include <functional>
#include <unordered_map>

class FramelessDialog;
class QWidget;

class PluginDialogManager final : public QObject {
    Q_OBJECT

public:
    explicit PluginDialogManager(QWidget* parent_window, QObject* parent = nullptr);
    ~PluginDialogManager() override;

    void setRemoteDeviceName(const QString& name) { remote_device_name_ = name; }
    void poll(p2p_stream* stream);
    void closeAll();
    bool hasDialogs() const { return !dialogs_.empty(); }

signals:
    void portForwardRequested();
    void dialogsChanged();
    void fileTransferPresented();
    void fileTransferUnavailable(const QString& message);

private:
    struct ManagedDialog {
        QPointer<FramelessDialog> dialog;
        std::function<void(const QJsonObject&)> apply_patch;
        std::function<void()> close_programmatically;
        bool is_file_transfer{};
    };

    void applyCommand(const p2p_ui_command& command);
    void sendEvent(p2p_stream* stream, uint32_t dialog_id, const QString& control,
        const QString& event, const QByteArray& payload_json);

    QWidget* parent_window_{};
    p2p_stream* current_stream_{};
    QString remote_device_name_;
    std::unordered_map<uint32_t, ManagedDialog> dialogs_;
};
