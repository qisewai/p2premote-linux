#include "clipboard_session.h"
#include "clipboard_relay.h"
#include "plugin_host.h"
#include "plugin_platform.h"
#include <p2premote/plugin_protocol.h>

#include <QApplication>
#include <QClipboard>
#include <QFile>
#include <QMimeData>
#include <QSocketNotifier>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <array>
#include <future>
#include <iostream>
#include <sys/socket.h>
#include <sys/wait.h>

namespace {
using namespace p2premote;
using namespace std::chrono_literals;

QByteArray contents(char seed) {
    QByteArray data(380123, seed);
    for (qsizetype i = 0; i < data.size(); ++i) data[i] ^= char(i % 251);
    return data;
}

bool copyFile(const QString& path, char seed) {
    QFile file(path);
    const auto bytes = contents(seed);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.flush()) return false;
    file.close();
    auto* mime = new QMimeData;
    mime->setUrls({QUrl::fromLocalFile(path)});
    QApplication::clipboard()->setMimeData(mime);
    return true;
}

// File-manager reads run outside the GUI thread, just like an external paste.
std::future<QByteArray> pasteFile() {
    const auto* mime = QApplication::clipboard()->mimeData();
    if (!mime || !mime->hasFormat("application/x-p2premote-files") || mime->urls().isEmpty()) return {};
    return std::async(std::launch::async, [path = mime->urls().first().toLocalFile()] {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    });
}

int exercise(bool host, int fd, int argc, char** argv, const QString& temp, int round, std::array<int, 2> helpers = {}) {
    std::atomic<int> epoch{1};
    QApplication app(argc, argv);
    auto* clipboard = QApplication::clipboard();
    const auto viewerText = [](int n) { return QStringLiteral("来自主控的文字 %1").arg(n); };
    const auto hostText = [](int n) { return QStringLiteral("来自被控的文字 %1").arg(n); };
    int stage = 0;
    std::future<QByteArray> paste;
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        if (stage == 0 && clipboard->text() == (host ? viewerText(round) : hostText(round))) {
            if (host) clipboard->setText(hostText(round));
            else if (!copyFile(temp + "/from viewer.bin", 'V' + round)) { app.exit(1); return; }
            ++stage;
        } else if (stage == 1) {
            paste = pasteFile();
            if (paste.valid()) ++stage;
        } else if (stage == 2 && paste.wait_for(0ms) == std::future_status::ready) {
            if (paste.get() != contents((host ? 'V' : 'H') + round)) { app.exit(1); return; }
            if (host && !copyFile(temp + "/来自被控.bin", 'H' + round)) { app.exit(1); return; }
            ++stage;
            if (!host && round == 2) app.quit();
            if (!host && round == 1) {
                epoch = 0; // Lock; the relay must close the old helper.
                ++round;
                stage = 0;
                QTimer::singleShot(250, &app, [&] { epoch = 2; });
            }
        }
    });
    timer.start(15);
    QTimer::singleShot(12000, &app, [&] {
        std::cerr << (host ? "host" : "viewer") << " timeout at stage " << stage << '\n';
        app.exit(1);
    });
    if (host) {
        const auto rc = linux_host::RunHostClipboardSession(app, fd);
        return rc || stage != 3;
    }

    clipboard->setText(viewerText(1));
    initializePluginClipboard();
    std::unique_ptr<linux_host::ClipboardBridge> bridge;
    PluginHost viewer(false, [&](std::string_view packet) {
        bridge->Receive(packet);
        return true;
    }, {}, {}, {}, false, {}, false, true);
    bridge = linux_host::CreateClipboardBridge([&]() -> std::optional<linux_host::DesktopTarget> {
        const auto n = epoch.load();
        if (!n) return {};
        return linux_host::DesktopTarget{linux_host::DisplayServer::x11, 1000, "login", 2,
            temp.toStdString(), static_cast<std::uint64_t>(n), true};
    }, [&](const linux_host::DesktopTarget& target, std::string_view frame) {
        if (target.epoch != static_cast<unsigned>(epoch.load())) return false;
        viewer.Receive(frame);
        const auto packet = DecodePluginPacket(frame);
        if (target.epoch == 2 && packet->id == "clipboard-sync" && packet->type == "ready") {
            QMetaObject::invokeMethod(&app, [&] { clipboard->setText(viewerText(2)); }, Qt::QueuedConnection);
        }
        return true;
    }, [&](const linux_host::DesktopTarget& target) { return std::exchange(helpers.at(target.epoch - 1), -1); });
    viewer.SetConnected(true);
    const int rc = app.exec();
    viewer.Stop();
    bridge.reset();
    for (int helper : helpers) if (helper >= 0) close(helper);
    return rc || stage != 3;
}
}

int main(int argc, char** argv) {
    QTemporaryDir tmp;
    if (!tmp.isValid()) return 1;
    qputenv("XDG_RUNTIME_DIR", tmp.path().toUtf8());
    qputenv("XDG_DATA_HOME", tmp.path().toUtf8());
    std::array<int, 2> helpers{-1, -1};
    std::array<pid_t, 2> children{};
    for (int i = 0; i < 2; ++i) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair)) return 1;
        children[i] = fork();
        if (children[i] < 0) return 1;
        if (!children[i]) {
            for (int helper : helpers) if (helper >= 0) close(helper);
            close(pair[0]);
            _exit(exercise(true, pair[1], argc, argv, tmp.path(), i + 1));
        }
        close(pair[1]);
        helpers[i] = pair[0];
    }
    int rc = exercise(false, -1, argc, argv, tmp.path(), 1, helpers);
    for (auto child : children) {
        int status{};
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) rc = 1;
    }
    return rc;
}
