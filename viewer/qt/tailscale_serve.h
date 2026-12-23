#pragma once

#include <QProcess>
#include <QTimer>
#include <windows.h>
#include <winrt/base.h>

// Foreground Serve belongs to the interactive Tailscale user. Killing this
// process withdraws only our route, including on unexpected client exit.
class TailscaleServe final : public QObject {
public:
    TailscaleServe();
    ~TailscaleServe() override;
    void setBackendPort(quint16 port);
    QString authority() const { return active_; }

private:
    enum class Step { node, routes, serve };
    void start(Step step);
    void finished(int code, QProcess::ExitStatus status);
    void retry();

    quint16 port_{};
    Step step_{Step::node};
    QString cli_, expected_, active_;
    QByteArray output_;
    winrt::handle job_;
    QProcess process_;
    QTimer timer_;
};
