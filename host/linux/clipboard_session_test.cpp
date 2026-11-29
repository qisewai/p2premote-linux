#include "clipboard_session.h"
#include "plugin_host.h"
#include "plugin_platform.h"
#include "plugin_staging.h"
#include "user_plugin_host_test.h"
#include <p2premote/plugin_protocol.h>
#include <p2premote/plugin_registration.h>
#include <p2premote/user_bridge_protocol.h>

#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QSocketNotifier>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <array>
#include <future>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>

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

int exercise(bool host, int fd, int argc, char** argv, const QString& temp) {
    QApplication app(argc, argv);
    auto* clipboard = QApplication::clipboard();
    const auto viewer_text = QStringLiteral("来自主控的文字");
    const auto host_text = QStringLiteral("来自被控的文字");
    int stage = 0;
    std::future<QByteArray> paste;
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        if (stage == 0 && clipboard->text() == (host ? viewer_text : host_text)) {
            if (host) clipboard->setText(host_text);
            else if (!copyFile(temp + "/from viewer.bin", 'V')) { app.exit(1); return; }
            ++stage;
        } else if (stage == 1) {
            paste = pasteFile();
            if (paste.valid()) ++stage;
        } else if (stage == 2 && paste.wait_for(0ms) == std::future_status::ready) {
            if (paste.get() != contents(host ? 'V' : 'H')) { app.exit(1); return; }
            if (host && !copyFile(temp + "/来自被控.bin", 'H')) { app.exit(1); return; }
            ++stage;
            if (!host) app.quit();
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

    clipboard->setText(viewer_text);
    initializePluginClipboard();
    PluginHost viewer(false, [fd](std::string_view packet) {
        const auto frame = EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, packet);
        return send(fd, frame.data(), frame.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(frame.size());
    }, {}, {}, {}, false, {}, false, true);
    QSocketNotifier readable(fd, QSocketNotifier::Read);
    QObject::connect(&readable, &QSocketNotifier::activated, [&] {
        std::array<char, user_bridge_frame_limit> buf;
        const auto n = recv(fd, buf.data(), buf.size(), MSG_TRUNC);
        if (n <= 0 || size_t(n) > buf.size()) { app.exit(1); return; }
        const auto frame = DecodeUserBridgeFrame({buf.data(), size_t(n)});
        if (!frame) { app.exit(1); return; }
        if (frame->tag == UserBridgeTag::plugin_frame) viewer.Receive(frame->body);
    });
    const auto unlocked = EncodeUserBridgeLock(true);
    if (send(fd, unlocked.data(), unlocked.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(unlocked.size())) return 1;
    viewer.SetConnected(true);
    const int rc = app.exec();
    viewer.Stop();
    return rc || stage != 3;
}

class TransferPeer {
public:
    explicit TransferPeer(int fd) : fd_(fd) {}
    bool Write(std::string_view frame) {
        pollfd ready{fd_, POLLOUT, 0};
        return poll(&ready, 1, 1500) > 0 &&
            send(fd_, frame.data(), frame.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(frame.size());
    }
    bool Send(PluginPacket packet) {
        const auto frame = EncodePluginPacket(packet);
        return frame && Write(EncodeUserBridgeFrame(UserBridgeTag::plugin_frame, *frame));
    }
    bool Wait(std::string_view id, std::string_view type) {
        const auto deadline = std::chrono::steady_clock::now() + 1500ms;
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd ready{fd_, POLLIN, 0};
            if (poll(&ready, 1, 50) <= 0) continue;
            std::array<char, user_bridge_frame_limit> bytes;
            const auto size = recv(fd_, bytes.data(), bytes.size(), MSG_TRUNC);
            if (size <= 0 || static_cast<std::size_t>(size) > bytes.size()) return false;
            const auto frame = DecodeUserBridgeFrame({bytes.data(), static_cast<std::size_t>(size)});
            if (!frame) return false;
            if (frame->tag == UserBridgeTag::agent_ready) {
                registered = frame->body;
                if (id == "@agent" && type == registered) return true;
            } else if (const auto packet = DecodePluginPacket(frame->body)) {
                if (packet->id == "clipboard-sync" && packet->type == "ready") ++clipboard_ready;
                if (packet->id == id && packet->type == type) return true;
                if (packet->type == "up_err") std::cerr << packet->payload << '\n';
            }
        }
        std::cerr << "Timed out waiting for " << id << '/' << type << '\n';
        return false;
    }
    std::string registered;
    unsigned clipboard_ready{};

private:
    int fd_;
};

bool beginUnfinishedUpload(TransferPeer& peer, const QString& temp) {
    const auto json = QJsonDocument(QJsonObject{{"id", 2}, {"dir", temp}, {"name", "interrupted.bin"},
        {"size", 128 * 1024}}).toJson(QJsonDocument::Compact);
    if (!peer.Send({"file-transfer", "up_open", {json.constData(), static_cast<std::size_t>(json.size())}}) ||
        !peer.Wait("file-transfer", "up_ok")) return false;
    std::string partial(8 + 1024, '\0');
    partial[0] = 2;
    return peer.Send({"file-transfer", "up_data", partial}) && peer.Wait("file-transfer", "up_ack");
}

bool transferWhileLocked(int fd, const QString& temp) {
    TransferPeer peer(fd);
    constexpr auto id = "file-transfer";
    if (!peer.Write(EncodeUserBridgeLock(true)) || !peer.Wait(id, "ready") ||
        !UserBridgeReadyContains(peer.registered, id) || !UserBridgeReadyContains(peer.registered, "clipboard-sync") ||
        !peer.Send({"clipboard-sync", "hello", ""}) || !peer.Wait("clipboard-sync", "ready")) return false;

    const auto initial_plugins = peer.registered;
    const auto temp_dir = std::filesystem::path(temp.toStdString());
    const auto registration = PluginRegistrationFile(temp_dir / "P2PRemote/plugin-config", id);
    std::filesystem::create_directories(registration.parent_path());
    auto clipboard_only = initial_plugins;
    clipboard_only.erase(clipboard_only.find(",file-transfer"), std::string_view(",file-transfer").size());
    std::ofstream(registration) << "disabled";
    if (!peer.Wait("@agent", clipboard_only)) return false;
    std::filesystem::remove(registration);
    if (!peer.Wait("@agent", initial_plugins) || !peer.Wait(id, "ready")) return false;

    const auto have_mount = [&] {
        for (const auto& entry : std::filesystem::directory_iterator(temp_dir)) {
            if (entry.path().filename().string().starts_with("p2premote-clipboard-")) return true;
        }
        return false;
    };
    const auto wait_for_mount = [&](bool expected) {
        const auto until = std::chrono::steady_clock::now() + 1500ms;
        while (std::chrono::steady_clock::now() < until) {
            if (have_mount() == expected) return true;
            std::this_thread::sleep_for(10ms);
        }
        return false;
    };
    const auto publish_clipboard = [&](int offer) {
        const auto payload = "{\"id\":" + std::to_string(offer) + ",\"files\":[[\"sample.txt\",5,false]]}";
        return peer.Send({"file-clipboard", "offer", payload}) && wait_for_mount(true);
    };
    if (!peer.Send({"file-clipboard", "hello", "2"}) || !peer.Wait("file-clipboard", "ready") || !publish_clipboard(1)) return false;

    constexpr int chunk_size = 48 * 1024;
    constexpr int chunk_count = 64;
    QByteArray data;
    data.reserve(chunk_size * chunk_count);
    const auto send_open = [&](int job, const QString& name) {
        const auto json = QJsonDocument(QJsonObject{{"id", job}, {"dir", temp}, {"name", name},
            {"size", chunk_size * chunk_count}}).toJson(QJsonDocument::Compact);
        return peer.Send({id, "up_open", {json.constData(), static_cast<std::size_t>(json.size())}}) && peer.Wait(id, "up_ok");
    };
    if (!send_open(1, QStringLiteral("completed.bin"))) return false;
    for (int seq = 0; seq < chunk_count; ++seq) {
        if (seq == chunk_count / 2 &&
            (!peer.Write(EncodeUserBridgeLock(false)) || !peer.Send({"clipboard-sync", "hello", ""}) ||
                !wait_for_mount(false))) return false;
        std::string payload(8 + chunk_size, '\0');
        payload[0] = 1;
        payload[4] = static_cast<char>(seq);
        for (int i = 0; i < chunk_size; ++i) payload[8 + i] = static_cast<char>((i * 73 + seq) & 0xff);
        data.append(payload.data() + 8, chunk_size);
        if (!peer.Send({id, "up_data", payload}) || ((seq + 1) % 8 == 0 && !peer.Wait(id, "up_ack"))) return false;
    }
    const auto hash = QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex().toStdString();
    if (!peer.Send({id, "up_end", "{\"id\":1,\"sha256\":\"" + hash + "\"}"}) ||
        !peer.Wait(id, "up_done") || peer.clipboard_ready != 1) return false;
    QFile file(temp + "/completed.bin");
    if (!file.open(QIODevice::ReadOnly) || file.readAll() != data) return false;
    if (!peer.Write(EncodeUserBridgeLock(true)) || !peer.Send({"clipboard-sync", "hello", ""}) ||
        !peer.Wait("clipboard-sync", "ready") || !peer.Send({"file-clipboard", "hello", "2"}) ||
        !peer.Wait("file-clipboard", "ready") || !publish_clipboard(2)) return false;
    return beginUnfinishedUpload(peer, temp);
}
}

int main(int argc, char** argv) {
    QTemporaryDir tmp;
    if (!tmp.isValid()) return 1;
    qputenv("XDG_RUNTIME_DIR", tmp.path().toUtf8());
    qputenv("XDG_DATA_HOME", tmp.path().toUtf8());
    if (argc == 3 && std::string_view(argv[1]) == "--unavailable") {
        try {
            QApplication app(argc, argv);
            TestFileTransferUnavailable(argv[2], std::filesystem::path(tmp.path().toStdString()) / "config");
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    int pair[2];
    const auto mode = argc >= 2 ? std::string_view(argv[1]) : std::string_view{};
    const bool force = mode == "--kill-transfer";
    const bool terminate = mode == "--terminate-transfer";
    const bool transfer = force || terminate || mode == "--lock-transfer";
    QTemporaryDir alternate(force && argc == 3 ? QString::fromLocal8Bit(argv[2]) + "/p2premote-test-XXXXXX"
                                                : tmp.path() + "/destination-XXXXXX");
    if (!alternate.isValid()) return 1;
    const auto destination = force ? alternate.path() : tmp.path();
    const auto any_temp = [&](auto predicate) {
        return std::ranges::any_of(std::filesystem::directory_iterator(destination.toStdString()), predicate);
    };
    const auto is_named_stage = [](const auto& entry) {
        return entry.path().filename().string().starts_with(".p2ptmp.");
    };
    const int probe = force ? open(destination.toUtf8().constData(), O_WRONLY | O_TMPFILE | O_CLOEXEC, 0600) : -1;
    const bool named_stage = force && probe < 0;
    if (probe >= 0) close(probe);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair)) return 1;
    int staging[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, staging)) return 1;
    const auto child = fork();
    if (child < 0) return 1;
    if (!child) {
        close(pair[0]);
        close(staging[0]);
        SetPluginStagingSocket(staging[1]);
        if (transfer) {
            QApplication app(argc, argv);
            _exit(linux_host::RunHostClipboardSession(app, pair[1]));
        }
        _exit(exercise(true, pair[1], argc, argv, tmp.path()));
    }
    close(pair[1]);
    close(staging[1]);
    std::jthread supervisor([&] {
        PluginStagingSupervisor files(staging[0]);
        pollfd ready{files.Socket(), POLLIN, 0};
        while (poll(&ready, 1, 5000) > 0 && (ready.revents & POLLIN) && files.Receive()) {}
    });
    int rc{};
    std::string mounted_clipboard;
    const auto is_mounted = [](std::string_view path) {
        const auto target = " " + std::string(path) + " ";
        std::ifstream mounts("/proc/self/mountinfo");
        std::string line;
        while (std::getline(mounts, line)) {
            if (line.find(target) != std::string::npos) return true;
        }
        return false;
    };
    if (force) {
        TransferPeer peer(pair[0]);
        rc = !(peer.Write(EncodeUserBridgeLock(true)) && peer.Wait("file-transfer", "ready") &&
            beginUnfinishedUpload(peer, destination) && any_temp(is_named_stage) == named_stage &&
            peer.Send({"file-clipboard", "hello", "2"}) && peer.Wait("file-clipboard", "ready") &&
            peer.Send({"file-clipboard", "offer", R"({"id":1,"files":[["sample.txt",5,false]]})"}));
        if (!rc) {
            const auto until = std::chrono::steady_clock::now() + 1500ms;
            while (mounted_clipboard.empty() && std::chrono::steady_clock::now() < until) {
                for (const auto& entry : std::filesystem::directory_iterator(tmp.path().toStdString())) {
                    if (entry.path().filename().string().starts_with("p2premote-clipboard-") &&
                        is_mounted(entry.path().native())) mounted_clipboard = entry.path().native();
                }
                if (mounted_clipboard.empty()) std::this_thread::sleep_for(10ms);
            }
            rc = mounted_clipboard.empty();
        }
    } else {
        rc = transfer ? !transferWhileLocked(pair[0], tmp.path()) : exercise(false, pair[0], argc, argv, tmp.path());
    }
    const bool signal_agent = (force || terminate) && !rc;
    if (signal_agent) {
        if (kill(child, force ? SIGKILL : SIGTERM)) return 1;
    } else {
        close(pair[0]);
    }
    int status{};
    if (waitpid(child, &status, 0) != child) return 1;
    if (signal_agent) close(pair[0]);
    supervisor.join();
    const bool expected_exit = force ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL
                                     : WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (rc || !expected_exit) return 1;
    if (force) {
        cleanupExitedPluginClipboard(child);
        if (is_mounted(mounted_clipboard) || std::filesystem::exists(mounted_clipboard)) return 1;
    }
    if (transfer) {
        for (const auto& entry : std::filesystem::directory_iterator(destination.toStdString())) {
            const auto name = entry.path().filename().string();
            if (name == "interrupted.bin" || name.starts_with(".p2ptmp.") ||
                name.starts_with("p2premote-clipboard-")) return 1;
        }
    }
}
