#pragma once

#include "stream_driver.h"
#include "video_surface_adapter.h"

#include <QElapsedTimer>
#include <QPointer>
#include <QString>
#include <functional>
#include <map>
#include <optional>

class FramelessDialog;
class ToolConnectionProgress;
class PluginDialogManager;
class PortForwardDialog;
class QWidget;

enum class DeviceAction { desktop, file_transfer, port_forward };

class DeviceSession final : public QObject {
    Q_OBJECT
public:
    DeviceSession(QString name, const LanConnectOptions& lan, const LaunchOptions& options, QWidget* owner);
    ~DeviceSession() override;

    const QString name;
    const QString& error() const { return error_; }
    StreamDriver* driver() const { return driver_.get(); }
    bool active() const;
    bool stopping() const { return stopping_; }
    void start();
    void stop();
    QWidget* attachDesktop(QWidget* parent);
    void detachDesktop();
    VideoSurfaceAdapter* surface() const { return surface_.get(); }
    void openTool(DeviceAction action);
    bool hasPortForwardWindow() const;
    bool needsConnection() const;
    bool updateConnectionCode(const QString& code);
    void saveOnConnection(std::function<void(const QString&)> save);

signals:
    void fullscreenRequested();
    void usageChanged();
    void toolError(const QString& message);

private:
    bool canRetryCode(const QString& status) const;
    void showConnectionCodeDialog(const QString& reason);
    void cancelCodeRetry();
    void cancelCodeRetryIfUnused();
    void dispatchFileTransfer();
    void showFileProgress();
    void finishFileRequest();
    void startForTool();
    void openPortForward();
    QWidget* owner_;
    // The native target and callback context must outlive the stream.
    std::unique_ptr<QWidget> container_;
    std::unique_ptr<VideoSurfaceAdapter> surface_;
    std::unique_ptr<StreamDriver> driver_;
    std::unique_ptr<PluginDialogManager> dialogs_;
    QPointer<PortForwardDialog> port_forward_;
    QPointer<FramelessDialog> code_dialog_;
    QString connection_code_;
    std::function<void(const QString&)> save_on_connection_;
    int state_{P2P_IDLE};
    bool stopping_{}, driver_failed_{}, retrying_code_{};
    QString error_;
    struct ToolRequest { QElapsedTimer wait; bool invoked{}; };
    std::optional<ToolRequest> file_request_;
    std::unique_ptr<FramelessDialog> file_wait_;
    ToolConnectionProgress* file_progress_{};
};

// All access happens on the Qt UI thread.
class DeviceSessions final : public QObject {
    Q_OBJECT
public:
    explicit DeviceSessions(QWidget* owner);
    DeviceSession* local(const LanConnectOptions& lan, const QString& name, const LaunchOptions& options);
    bool busy() const;
    void clear();

signals:
    void toolError(const QString& message);

private:
    QWidget* owner_;
    std::map<QString, std::unique_ptr<DeviceSession>> sessions_;
};
