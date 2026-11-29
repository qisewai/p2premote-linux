#include "clipboard_session.h"
#include "clipboard_endpoint.h"
#include "plugin_host.h"
#include "plugin_platform.h"
#include "user_plugin_bridge.h"

#include <QApplication>
#include <QSocketNotifier>
#include <QTimer>
#include <array>
#include <atomic>

namespace p2premote::linux_host {
int RunHostClipboardSession(QApplication& app, int fd) {
    QCoreApplication::setOrganizationName(QStringLiteral("P2PRemote"));
    QCoreApplication::setApplicationName(QStringLiteral("Desktop"));
    app.setQuitOnLastWindowClosed(false);
    initializePluginClipboard(false);
    UserBridgeQueue outgoing;
    std::atomic_bool unlocked{};
    PluginHost plugins(true, [&](std::string_view packet) {
        if (!unlocked.load() && UserSessionPluginNeedsUnlock(DecodePluginPacket(packet)->id)) return false;
        return outgoing.Push(EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, packet));
    }, {}, {}, {}, false, {}, false, false, true, [&] {
        if (!outgoing.Push(EncodeUserBridgeReady(plugins.LoadedPluginIds()))) {
            QMetaObject::invokeMethod(&app, [&app] { app.exit(1); }, Qt::QueuedConnection);
        }
    });
    QTimer writes;
    std::optional<std::string> pending;
    QObject::connect(&writes, &QTimer::timeout, &app, [&] {
        for (unsigned i = 0; i < 32; ++i) {
            if (!pending) pending = outgoing.Pop();
            if (!pending) return;
            if (!unlocked.load() && UserBridgeFrameNeedsUnlock(*pending)) {
                pending.reset();
                continue;
            }
            const auto n = send(fd, pending->data(), pending->size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            if (n != static_cast<ssize_t>(pending->size())) {
                app.quit();
                return;
            }
            pending.reset();
        }
    });
    writes.start(5);
    bool started{};
    QSocketNotifier incoming(fd, QSocketNotifier::Read);
    QObject::connect(&incoming, &QSocketNotifier::activated, &app, [&] {
        std::array<char, user_bridge_frame_limit> buf;
        for (int i = 0; i < 32; ++i) {
            const auto n = recv(fd, buf.data(), buf.size(), MSG_TRUNC);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            const auto frame = n > 0 && static_cast<size_t>(n) <= buf.size()
                ? DecodeUserBridgeFrame({buf.data(), static_cast<size_t>(n)}) : std::nullopt;
            if (!frame || frame->tag == UserBridgeTag::agent_ready ||
                (!started && frame->tag != UserBridgeTag::lock_state)) {
                incoming.setEnabled(false);
                app.quit();
                return;
            }
            if (frame->tag == UserBridgeTag::lock_state) {
                const bool desktop_unlocked = frame->body.front() != 0;
                unlocked = desktop_unlocked;
                if (!desktop_unlocked) {
                    outgoing.DropDesktopFrames();
                    if (pending && UserBridgeFrameNeedsUnlock(*pending)) pending.reset();
                }
                plugins.SetDesktopUnlocked(desktop_unlocked);
                if (!started) {
                    started = true;
                    plugins.SetConnected(true);
                }
            } else {
                plugins.Receive(frame->body);
            }
        }
    });
    const int rc = app.exec();
    plugins.Stop();
    return rc;
}

} // namespace p2premote::linux_host
