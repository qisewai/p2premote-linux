#pragma once

#include <p2premote/core_api.h>

#include <QString>
#include <QPointer>
#include <QTimer>
#if defined(Q_OS_WIN)
#include <QWinEventNotifier>
#endif

#include <array>
#include <memory>
#include <string>

struct LaunchOptions {
    std::wstring ice_trace;
    std::wstring latency_trace;
    std::string stun;
    bool stun_only{};
    bool relay_only{};
};

class QMessageBox;
class QWidget;

struct LanConnectOptions {
    std::wstring host;
    std::uint16_t port{P2P_LAN_DEFAULT_PORT};
    std::wstring access_code;
    QString expected_id{};
};

struct MachineConnectOptions {
    QString server;
    QString number;
    QString code;
};

class StreamDriver final : public QObject {
    Q_OBJECT

public:
    StreamDriver(p2p_account* account, bool host, const QString& device, const p2p_render_target_v2& target,
        const LaunchOptions& options, QObject* parent, bool diagnostics = false);
    StreamDriver(const LanConnectOptions& lan, const p2p_render_target_v2& target,
        const LaunchOptions& options, QWidget* pairing_surface, QObject* parent);
    StreamDriver(p2p_account* account, const MachineConnectOptions& machine, const p2p_render_target_v2& target,
        const LaunchOptions& options, QObject* parent);
    ~StreamDriver() override;

    p2p_stream* handle() const { return stream_.get(); }
    void update(int result);
    void resize(bool drawable);

signals:
    void changed(const p2p_stream_snapshot_v2& snapshot);
    void uiCommandsReady();
    void noticeReceived(int level, bool toast, const QString& source, const QString& message, const QString& detail);
    void failed(const QString& message);

private:
    void initTimersAndWaits();
    void dispatch(uint32_t kind);
    void syncWaits();
    void publish();
    void publishIfChanged();
    void publishSnapshot(bool force);
    void publishPluginEvents();
    void updateLanPairing();
    bool hasVideo() const noexcept { return state_ == P2P_STREAMING && width_ > 0 && height_ > 0; }

    std::unique_ptr<p2p_stream, decltype(&p2p_stream_destroy)> stream_{nullptr, p2p_stream_destroy};
#if defined(Q_OS_WIN)
    std::array<QWinEventNotifier, 4> waits_;
#endif
    QTimer tick_, cursor_, heartbeat_;
    int state_{P2P_IDLE};
    bool input_ready_{};
    uint32_t width_{};
    uint32_t height_{};
    QString status_;
    QPointer<QWidget> pairing_surface_;
    QPointer<QMessageBox> lan_pairing_;
};
