#include "lan_signal_server.h"
#include "linux_key_map.h"
#include "latest_frame_slot.h"
#include "kms_scanout.h"
#include "video_frame_cadence.h"
#include "cursor_packet.h"
#include "desktop_access.h"
#include "clipboard_endpoint.h"
#include "host_session.h"

#include <p2premote/user_bridge_protocol.h>
#include <linux/input-event-codes.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <thread>
#include <vector>

// Stand in for the media transport at its C ABI. The host still runs its
// production callbacks, capture thread, input gates and status publisher.
struct Peer { Params callbacks; };
static Peer mock_peer{};
extern "C" int AddAudioStream(PeerPtr*, const char*) { return 0; }
extern "C" const p2premote::native_minirtc::Api* P2PRemoteMiniRtcApi(unsigned version) {
    using namespace p2premote::native_minirtc;
    static const Api api = [] {
        Api value{};
        value.create = [](const Params* params) { mock_peer.callbacks = *params; return &mock_peer; };
        value.destroy = [](PeerPtr** peer) { *peer = nullptr; };
        value.add_video = [](PeerPtr*, const char*) { return 0; };
        value.add_data = [](PeerPtr*, const char*, bool) { return 0; };
        value.init = [](PeerPtr*, SendSignal, void*) { return 0; };
        value.send_video = [](PeerPtr*, const MiniRtcVideoFrame*, const char*) { return 0; };
        return value;
    }();
    return version == abi_version ? &api : nullptr;
}

namespace {

void Check(bool condition, std::source_location source = std::source_location::current()) {
    if (!condition) {
        std::cerr << source.file_name() << ':' << source.line() << ": check failed\n";
        std::exit(1);
    }
}

void CheckListener() {
    using p2premote::linux_host::LanSignalServer;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto occupied = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    Check(occupied >= 0 && bind(occupied, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    Check(listen(occupied, 1) == 0);
    socklen_t size = sizeof(address);
    Check(getsockname(occupied, reinterpret_cast<sockaddr*>(&address), &size) == 0);

    LanSignalServer server("Loopback test", ntohs(address.sin_port), "test-access-code", {}, 0);
    Check(!server.Start());
    close(occupied);
    Check(server.Start());

    const auto next_client = [&] {
        const auto fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        Check(fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        pollfd ready{fd, POLLIN, 0};
        Check(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
        return fd;
    };
    const auto first = next_client();
    const auto second = next_client();
    close(second);
    close(first);
    server.Stop();
}

enum class RelayEnd { switch_user, agent_exit, logoff };

void CheckUserPluginRelay(RelayEnd ending, bool kms = false) {
    using namespace p2premote;
    using namespace p2premote::linux_host;
    using namespace std::chrono_literals;
    const DesktopTarget user{kms ? DisplayServer::wayland : DisplayServer::x11,
        1234, "test-login", 2, "/run/user/1234", 1, true};
    std::atomic_int state{};
    std::atomic_int attach{-1};
    std::mutex mutex;
    std::condition_variable arrived;
    std::vector<std::string> replies;
    unsigned locks{};
    ClipboardBridge::SetKeyboardLocks set_keyboard_locks;
    if (kms) {
        set_keyboard_locks = [&](bool caps, bool num) {
            const std::lock_guard lock(mutex);
            locks = caps && !num ? locks + 1 : 99;
            arrived.notify_all();
        };
    }
    const auto lookup = [&]() -> std::optional<DesktopTarget> {
        auto current = user;
        switch (state.load()) {
        case 0: return {};
        case 2: current.unlocked = false; break;
        case 3: current.session_id = "different-login"; break;
        }
        return current;
    };
    auto relay = CreateClipboardBridge([] { return true; }, [&] {
            return state.load() == 2 ? DesktopTarget{} : lookup().value_or(DesktopTarget{});
        },
        [&](std::string_view bytes) {
            const std::lock_guard lock(mutex);
            replies.emplace_back(bytes);
            arrived.notify_all();
            return true;
        }, lookup, [&](const DesktopTarget&) { return attach.exchange(-1); }, set_keyboard_locks);
    const auto request = [&](std::string_view id) {
        relay->Receive(*EncodePluginPacket({id, "hello", ""}));
    };
    const auto expect = [&](std::string_view id, UserBridgeError error) {
        const auto frame = EncodeUserBridgeError(id, error);
        std::unique_lock lock(mutex);
        Check(arrived.wait_for(lock, 950ms, [&] { return std::ranges::find(replies, *frame) != replies.end(); }));
    };
    request("file-transfer");
    expect("file-transfer", UserBridgeError::no_user_logged_in);
    state = 1;
    std::this_thread::sleep_for(140ms);
    request("file-transfer");
    expect("file-transfer", UserBridgeError::agent_offline);

    int pair[2]{};
    Check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) == 0);
    attach = pair[0];
    const auto read_agent = [&] {
        pollfd ready{pair[1], POLLIN, 0};
        Check(poll(&ready, 1, 950) == 1);
        std::array<char, user_bridge_frame_limit> bytes;
        const auto n = recv(pair[1], bytes.data(), bytes.size(), MSG_TRUNC);
        Check(n >= 0 && static_cast<std::size_t>(n) <= bytes.size());
        return std::string(bytes.data(), static_cast<std::size_t>(n));
    };
    const auto send_agent = [&](std::string_view bytes) {
        Check(send(pair[1], bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()));
    };
    Check(read_agent() == EncodeUserBridgeLock(true));
    send_agent(EncodeUserBridgeFrame(UserBridgeTag::agent_ready, "file-transfer,clipboard-sync"));
    request("keyboard-sync");
    expect("keyboard-sync", UserBridgeError::plugin_disabled);
    if (kms) {
        send_agent(EncodeUserBridgeFrame(UserBridgeTag::agent_ready, "file-transfer,clipboard-sync,file-clipboard,keyboard-sync"));
        relay->Receive(*EncodePluginPacket({"file-clipboard", "hello", "2"}));
        Check(read_agent() == EncodeUserBridgeFrame(UserBridgeTag::plugin_frame,
            *EncodePluginPacket({"file-clipboard", "hello", "2"})));
        relay->Receive(*EncodePluginPacket({"keyboard-sync", "state", "10-"}));
        std::unique_lock lock(mutex);
        Check(arrived.wait_for(lock, 950ms, [&] { return locks == 1; }));
    }
    state = 2;
    Check(read_agent() == EncodeUserBridgeLock(false));
    request("clipboard-sync");
    expect("clipboard-sync", UserBridgeError::desktop_locked);
    if (kms) {
        request("file-clipboard");
        expect("file-clipboard", UserBridgeError::desktop_locked);
        relay->Receive(*EncodePluginPacket({"keyboard-sync", "state", "01-"}));
    }
    request("file-transfer");
    Check(read_agent() == EncodeUserBridgeFrame(UserBridgeTag::plugin_frame,
        *EncodePluginPacket({"file-transfer", "hello", ""})));
    if (kms) {
        const std::lock_guard lock(mutex);
        Check(locks == 1);
    }
    // The viewer can be waiting for upload acknowledgements. It must learn
    // about the registration change without sending another command.
    send_agent(EncodeUserBridgeFrame(UserBridgeTag::agent_ready, "clipboard-sync"));
    expect("file-transfer", UserBridgeError::plugin_disabled);
    state = 1;
    Check(read_agent() == EncodeUserBridgeLock(true));
    if (ending == RelayEnd::agent_exit) {
        // This session already proved readiness. It needs a terminal error even
        // when the viewer is waiting on transfer data and sends no new request.
        close(pair[1]);
        expect("clipboard-sync", UserBridgeError::agent_offline);
        return;
    }
    if (ending == RelayEnd::logoff) {
        // The socket can close before the login manager reports the logout.
        Check(shutdown(pair[1], SHUT_WR) == 0);
        Check(read_agent().empty());
        state = 0;
        expect("clipboard-sync", UserBridgeError::user_logged_out);
        close(pair[1]);
        const auto offline = EncodeUserBridgeError("clipboard-sync", UserBridgeError::agent_offline);
        const std::lock_guard lock(mutex);
        Check(std::ranges::find(replies, *offline) == replies.end());
        return;
    }
    state = 3;
    expect("file-transfer", UserBridgeError::user_logged_out);
    const auto last_message = read_agent();
    Check(last_message.empty() || (last_message == EncodeUserBridgeLock(false) && read_agent().empty()));
    close(pair[1]);
}

void CheckUserPluginSocket() {
    using namespace p2premote::linux_host;
    const auto uid = geteuid();
    const auto directory = "/run/user/" + std::to_string(uid);
    struct stat runtime{};
    if (!uid || stat(directory.c_str(), &runtime) || runtime.st_uid != uid || (runtime.st_mode & 07777) != 0700) return;
    const auto id = "bridge-test-" + std::to_string(getpid());
    // A locked login can still attach to the socket to transfer files.
    const DesktopTarget desktop{DisplayServer::x11, uid, id, 1, directory, 1, false};
    const auto listener = OpenClipboardEndpoint(desktop, true);
    Check(listener >= 0 && desktop.logged_in() && !desktop.valid());
    const auto path = directory + "/p2premote-agent." + id + ".sock";
    struct stat socket_info{};
    Check(lstat(path.c_str(), &socket_info) == 0 && S_ISSOCK(socket_info.st_mode) &&
        socket_info.st_uid == uid && (socket_info.st_mode & 07777) == 0600);
    const auto peer = OpenClipboardEndpoint(desktop, false);
    Check(peer >= 0 && ClipboardPeer(peer, uid, "/proc/self/exe") && !ClipboardPeer(peer, uid, "/bin/sh"));
    close(peer);
    RemoveClipboardEndpoint(desktop);
    close(listener);
    Check(lstat(path.c_str(), &socket_info) != 0 && errno == ENOENT);
}

void CheckKmsScanout() {
    using namespace p2premote::linux_host::kms;
    const Scanout sampled{.primary = {.id = 31, .framebuffer = 42, .width = 1920, .height = 1080},
        .crtc = 18, .mode = 22, .supported = true};
    auto current = sampled;
    current.primary.framebuffer = 43;
    current.cursor = {.id = 32, .framebuffer = 44, .x = 100, .y = 150};
    Check(sampled.SameOutput(current));
    current.mode++;
    Check(!sampled.SameOutput(current));
    current = sampled;
    current.crtc++;
    Check(!sampled.SameOutput(current));
    current = sampled;
    current.primary.id++;
    Check(!sampled.SameOutput(current));
    current = sampled;
    current.primary.width--;
    Check(!sampled.SameOutput(current));
    current = sampled;
    current.supported = false;
    Check(!sampled.SameOutput(current));
}

void CheckVideoCadence() {
    using namespace p2premote::linux_host;
    using namespace std::chrono_literals;
    VideoFrameCadence cadence{true};
    auto now = VideoFrameCadence::Clock::time_point{};
    std::uint8_t pixels[16]{};
    VideoFrameView frame{2, 2, VideoPixelFormat::bgra32, pixels, 8, nullptr, 0, 0, 0, {}};
    Check(cadence.Next(frame, 2, 2, now) == FrameSubmission::convert);
    // Retry a prepared frame immediately if send_video did not accept it.
    Check(cadence.Next(frame, 2, 2, now) == FrameSubmission::repeat);
    cadence.Submitted();
    Check(cadence.Next(frame, 2, 2, now + 59ms) == FrameSubmission::skip);
    Check(cadence.Next(frame, 2, 2, now + 60ms) == FrameSubmission::repeat);
    const auto first = cadence.TakeRefinement(now + 60ms);
    Check(first && first->attempt == 1 && !first->allow_keyframe &&
        !first->allow_for_high_compression && first->remaining_ms == 190);
    Check(cadence.Next(frame, 2, 2, now + 119ms) == FrameSubmission::skip);
    Check(cadence.Next(frame, 2, 2, now + 120ms) == FrameSubmission::repeat);
    const auto second = cadence.TakeRefinement(now + 120ms);
    Check(second && second->attempt == 2 && second->allow_keyframe &&
        !second->allow_for_high_compression && second->remaining_ms == 130);
    Check(cadence.Next(frame, 2, 2, now + 319ms) == FrameSubmission::skip);
    Check(cadence.Next(frame, 2, 2, now + 320ms) == FrameSubmission::repeat);
    const auto first_retry = cadence.TakeRefinement(now + 320ms);
    Check(first_retry && first_retry->attempt == 3 && first_retry->allow_keyframe &&
        first_retry->remaining_ms == 250);
    Check(cadence.Next(frame, 2, 2, now + 559ms) == FrameSubmission::skip);
    Check(cadence.Next(frame, 2, 2, now + 560ms) == FrameSubmission::repeat);
    const auto last_retry = cadence.TakeRefinement(now + 560ms);
    Check(last_retry && last_retry->attempt == 4 && last_retry->allow_keyframe &&
        last_retry->remaining_ms == 190);
    Check(cadence.Next(frame, 2, 2, now + 600ms) == FrameSubmission::skip);
    Check(cadence.Next(frame, 2, 2, now + 1050ms) == FrameSubmission::repeat);
    Check(cadence.TakeRefinement(now + 1050ms).value().attempt == 5);
    Check(cadence.Next(frame, 2, 2, now + 1650ms) == FrameSubmission::repeat);
    Check(cadence.TakeRefinement(now + 1650ms).value().attempt == 6);
    Check(cadence.Next(frame, 2, 2, now + 2s) == FrameSubmission::skip);
    now += 2s;
    pixels[4] = 255;
    Check(cadence.Next(frame, 2, 2, now + 33ms) == FrameSubmission::convert);
    cadence.Submitted();
    Check(cadence.Next(frame, 4, 4, now + 66ms) == FrameSubmission::convert);
    cadence.Submitted();
    cadence.Reset();
    Check(cadence.Next(frame, 4, 4, now + 67ms) == FrameSubmission::convert);
    cadence.Submitted();
    Check(cadence.Next(frame, 4, 4, now + 68ms) == FrameSubmission::skip);
    // A cursor mode change must reach the viewer even with identical video pixels.
    frame.local_cursor = true;
    Check(cadence.Next(frame, 4, 4, now + 68ms) == FrameSubmission::convert);
    cadence.Submitted();
    Check(cadence.Next(frame, 4, 4, now + 69ms) == FrameSubmission::skip);
    frame.local_cursor = false;
    Check(cadence.Next(frame, 4, 4, now + 69ms) == FrameSubmission::convert);
    cadence.Submitted();
    frame.tracks_changes = true;
    frame.sequence = 1;
    Check(cadence.Next(frame, 4, 4, now + 70ms) == FrameSubmission::convert);
    cadence.Submitted();
    Check(cadence.Next(frame, 4, 4, now + 71ms) == FrameSubmission::skip);
    ++frame.sequence;
    Check(cadence.Next(frame, 4, 4, now + 72ms) == FrameSubmission::convert);
    cadence.Submitted();
    ++frame.desktop_epoch;
    Check(cadence.Next(frame, 4, 4, now + 73ms) == FrameSubmission::convert);

    p2premote::DesktopRefreshCadence isolated_update{true};
    isolated_update.SubmitCapture(now, false);
    Check(!isolated_update.NextWake() && !isolated_update.RepeatDue(now + 900ms));
    isolated_update.SubmitCapture(now + 1s, true);
    Check(isolated_update.TakeRepeat(now + 1060ms).value().attempt == 1);
    const auto second_small = isolated_update.TakeRepeat(now + 1120ms);
    Check(second_small && second_small->attempt == 2 && !second_small->allow_keyframe &&
        second_small->allow_for_high_compression);

    p2premote::DesktopRefreshCadence motion{true};
    motion.SubmitCapture(now, true, true);
    Check(motion.TakeRepeat(now + 60ms).value().attempt == 1);
    motion.SubmitCapture(now + 100ms, true);
    Check(!motion.TakeRepeat(now + 120ms)); // New motion cancels the earlier second attempt.
    motion.SubmitCapture(now + 150ms, false);
    Check(!motion.TakeRepeat(now + 160ms));
    Check(motion.NextWake() == now + 195ms);
    Check(motion.TakeRepeat(now + 195ms).value().attempt == 1);
    const auto second_after_motion = motion.TakeRepeat(now + 255ms);
    Check(second_after_motion && second_after_motion->attempt == 2 && second_after_motion->allow_keyframe);
    motion.SubmitCapture(now + 1s, true, true);
    Check(!motion.TakeRepeat(now + 1250ms));
    Check(motion.NextWake() == now + 1320ms);
    motion.SubmitCapture(now + 1300ms, true);
    Check(!motion.TakeRepeat(now + 1320ms)); // New motion cancels the recovery retry.
    Check(!motion.TakeRepeat(now + 2050ms)); // The whole recovery window expired.
    Check(!motion.NextWake() && !motion.RepeatDue(now + 2s));

    motion.SubmitCapture(now, true, true);
    for (auto delay : {60ms, 120ms, 320ms, 560ms})
        Check(motion.TakeRepeat(now + delay).has_value());
    motion.SubmitCapture(now + 1020ms, true);
    Check(!motion.TakeRepeat(now + 1050ms));
    Check(motion.TakeRepeat(now + 1080ms).value().attempt == 1);

    motion.SubmitCapture(now, true, true);
    for (auto delay : {60ms, 120ms, 320ms})
        Check(motion.TakeRepeat(now + delay).has_value());
    for (auto delay : {545ms, 562ms, 579ms})
        motion.SubmitCapture(now + delay, false);
    Check(!motion.TakeRepeat(now + 600ms));
    Check(motion.TakeRepeat(now + 624ms).value().attempt == 4);

    p2premote::DesktopRefreshCadence delayed{true};
    delayed.SubmitCapture(now, true, true);
    Check(delayed.TakeRepeat(now + 150ms).value().attempt == 1);
    Check(!delayed.TakeRepeat(now + 151ms));
    Check(delayed.TakeRepeat(now + 210ms).value().attempt == 2);

    // Sequence-only KMS updates still need to detect an isolated full-screen change.
    auto tracked_pixels = std::make_shared<std::vector<std::uint8_t>>(96 * 96 * 4);
    VideoFrameView tracked{96, 96, VideoPixelFormat::bgrx32, tracked_pixels->data(),
        96 * 4, nullptr, 0, 1, 0, tracked_pixels, 1, false, true};
    cadence.Reset();
    Check(cadence.Next(tracked, 96, 96, now) == FrameSubmission::convert);
    cadence.Submitted();
    auto updated_pixels = std::make_shared<std::vector<std::uint8_t>>(96 * 96 * 4, 42);
    tracked.plane0 = updated_pixels->data();
    tracked.storage = updated_pixels;
    ++tracked.sequence;
    Check(cadence.Next(tracked, 96, 96, now + 1s) == FrameSubmission::convert);
    cadence.Submitted();
    Check(cadence.Next(tracked, 96, 96, now + 1060ms) == FrameSubmission::repeat);
    Check(cadence.TakeRefinement(now + 1060ms).value().attempt == 1);
    Check(cadence.Next(tracked, 96, 96, now + 1120ms) == FrameSubmission::repeat);
    const auto tracked_second = cadence.TakeRefinement(now + 1120ms);
    Check(tracked_second && tracked_second->allow_keyframe);

    VideoFrameCadence changes_only{false};
    for (int round = 0; round < 2; ++round) {
        changes_only.Reset();
        Check(changes_only.Next(tracked, 96, 96, now) == FrameSubmission::convert);
        changes_only.Submitted();
        for (const auto delay : {40ms, 120ms, 900ms, 2000ms}) {
            Check(changes_only.Next(tracked, 96, 96, now + delay) == FrameSubmission::skip);
            Check(!changes_only.TakeRefinement(now + delay));
        }
        ++tracked.sequence;
        now += 3s;
        Check(changes_only.Next(tracked, 96, 96, now) == FrameSubmission::convert);
        changes_only.Submitted();
    }
}

void CheckFrameFormatsAndActivity() {
    using namespace p2premote::linux_host;
    using namespace std::chrono_literals;
    LatestFrameSlot slot;
    Check(!slot.Wait(1ms));
    const auto pixels = std::make_shared<std::vector<std::uint8_t>>(
        std::initializer_list<std::uint8_t>{1, 2, 99, 99, 3, 4, 99, 99, 5, 6});
    VideoFrameView frame{2, 2, VideoPixelFormat::nv12, pixels->data(), 4,
        pixels->data() + 8, 2, 1, 0, pixels};
    slot.Push(frame);
    frame.sequence++;
    slot.Push(frame);
    Check(slot.Wait(50ms));
    const auto latest = slot.Acquire();
    Check(latest && latest->sequence == 2 && !slot.Wait(1ms));
    slot.Clear();
    Check(slot.Wait(50ms) && !slot.Acquire());
    Check(latest->plane0[4] == 3);

    Nv12FrameBuffer converted;
    Check(converted.Convert(*latest, 2, 2));
    const std::vector<std::uint8_t> expected{1, 2, 3, 4, 5, 6};
    Check(std::ranges::equal(converted.Pixels(), expected));
    Check(converted.Convert(*latest, 4, 4) && converted.Pixels().size() == 24);
    auto invalid = *latest;
    invalid.stride1 = 1;
    Check(!converted.Convert(invalid, 2, 2));
    std::array<std::uint8_t, 16> bgrx{0, 0, 255, 0, 0, 0, 255, 1, 0, 0, 255, 2, 0, 0, 255, 3};
    const VideoFrameView packed{2, 2, VideoPixelFormat::bgrx32, bgrx.data(), 8, nullptr, 0, 0, 0, {}};
    Check(converted.Convert(packed, 4, 4) && converted.Pixels().size() == 24);
    const std::vector<std::uint8_t> scaled(converted.Pixels().begin(), converted.Pixels().end());
    auto bgra = packed;
    bgra.format = VideoPixelFormat::bgra32;
    Check(converted.Convert(bgra, 4, 4) && std::ranges::equal(converted.Pixels(), scaled));
    // Verify limited-range BT.709 color conversion matches Windows D3D11 / viewer shader.
    std::array<std::uint8_t, 16> white_bgra{255, 255, 255, 255, 255, 255, 255, 255,
        255, 255, 255, 255, 255, 255, 255, 255};
    const VideoFrameView white_view{2, 2, VideoPixelFormat::bgra32, white_bgra.data(), 8, nullptr, 0, 0, 0, {}};
    Check(converted.Convert(white_view, 2, 2) && converted.Pixels().size() == 6);
    Check(converted.Pixels()[0] == 235 && converted.Pixels()[4] == 128 && converted.Pixels()[5] == 128);
    std::array<std::uint8_t, 16> green_bgra{0, 255, 0, 255, 0, 255, 0, 255,
        0, 255, 0, 255, 0, 255, 0, 255};
    const VideoFrameView green_view{2, 2, VideoPixelFormat::bgra32, green_bgra.data(), 8, nullptr, 0, 0, 0, {}};
    Check(converted.Convert(green_view, 2, 2) && converted.Pixels().size() == 6);
    Check(std::abs(static_cast<int>(converted.Pixels()[0]) - 173) <= 2);
    Check(std::abs(static_cast<int>(converted.Pixels()[4]) - 42) <= 2);
    Check(std::abs(static_cast<int>(converted.Pixels()[5]) - 26) <= 2);

    VideoFrameCadence cadence;
    const auto now = VideoFrameCadence::Clock::now();
    Check(cadence.Next(*latest, 2, 2, now) == FrameSubmission::convert);
    cadence.Submitted();
    (*pixels)[2] = 42; // Padded bytes do not affect visual cadence.
    Check(cadence.Next(*latest, 2, 2, now) == FrameSubmission::skip);
    (*pixels)[9] = 42; // Chroma is part of NV12 frame identity.
    Check(cadence.Next(*latest, 2, 2, now) == FrameSubmission::convert);
    Check(cadence.Next(packed, 2, 2, now) == FrameSubmission::convert);
    cadence.Submitted();
    bgrx[3] = 255;
    Check(cadence.Next(packed, 2, 2, now) == FrameSubmission::skip);
    bgrx[2] = 120;
    Check(cadence.Next(packed, 2, 2, now) == FrameSubmission::convert);
    Check(WaitingDesktopStatus(DesktopSessionState::waiting_permission) == "permission");
    Check(WaitingDesktopStatus(DesktopSessionState::revoked) == "revoked");

    std::stop_source stopping;
    std::jthread stopper([&] { stopping.request_stop(); });
    Check(!slot.Wait(1s, stopping.get_token()));
    slot.Clear();
    Check(slot.Wait(1ms) && !slot.Wait(1ms));
    Check(!slot.Acquire());
    std::jthread source([&] { slot.Push(frame); });
    Check(slot.Wait(1s));
    const auto pushed = slot.Acquire();
    Check(pushed && pushed->sequence == frame.sequence);
}

class MockInputSink final : public p2premote::linux_host::InputSink {
public:
    bool IsAvailable() const noexcept override { return available; }
    void WakeDisplay() noexcept override { ++wakes; }
    void Apply(const p2premote::InputPacket&) noexcept override { ++packets; }
    void ApplyCommand(const p2premote::InputCommand&) noexcept override { ++commands; }
    void ReleaseAll() noexcept override { ++releases; }
    std::string Describe() const override { return "mock input"; }

    bool available{};
    std::atomic_int wakes{}, packets{}, commands{}, releases{};
};

class MockDesktopSession final : public p2premote::linux_host::DesktopSession {
public:
    using StateType = p2premote::linux_host::DesktopSessionState;
    using Frame = p2premote::linux_host::VideoFrameView;

    bool Start() override { state = StateType::waiting_permission; return true; }
    void Stop() noexcept override { state = StateType::idle; }
    bool WaitForActivity(std::chrono::microseconds timeout, std::stop_token stop) override {
        return frames.Wait(timeout, stop);
    }
    std::optional<Frame> AcquireLatestFrame() override { return frames.Acquire(); }
    bool IsFrameCurrent(const Frame& frame) const override {
        return state == StateType::ready && frame.desktop_epoch == target.epoch;
    }
    std::optional<p2premote::linux_host::CursorUpdate> PollCursor(bool) override { return {}; }
    void MarkFrameSent(const p2premote::linux_host::VideoFrameView&) override {}
    StateType State() const override { return state; }
    p2premote::linux_host::DesktopTarget Target() const override { return target; }
    const p2premote::linux_host::DesktopTarget* BoundLogin() const noexcept override {
        return login ? &*login : nullptr;
    }
    p2premote::linux_host::DesktopCapabilities Capabilities() const override {
        return {true, permit_input, false, !target.session_id.empty()};
    }
    p2premote::linux_host::InputSink* Input() noexcept override { return &input; }
    std::string Describe() const override { return "mock desktop"; }

    std::atomic<StateType> state{};
    p2premote::linux_host::DesktopTarget target;
    std::optional<p2premote::linux_host::DesktopTarget> login;
    p2premote::linux_host::LatestFrameSlot frames;
    std::atomic_bool permit_input{true};
    MockInputSink input;
};

void CheckDesktopAccess() {
    using namespace p2premote;
    using namespace p2premote::linux_host;
    MockDesktopSession desktop;
    DesktopAccess access;
    Check(desktop.Start() && desktop.State() == DesktopSessionState::waiting_permission);
    access.Attach(desktop);
    access.SetPeerControl(true);
    Check(desktop.Capabilities().capture_video && !access.CanInject());
    Check(!access.Matches(desktop.State(), desktop.Target()) && !access.UserTarget());
    desktop.target = {DisplayServer::x11, 1000, "3", 2, "/run/user/1000", 1, true};
    desktop.state = DesktopSessionState::ready;
    Check(access.Activate(desktop.Target()) && access.UserTarget() == desktop.Target());
    access.Apply(InputPacket{InputKind::button_down, 1, 0, 0, 1, 100}, 100);
    Check(desktop.input.packets == 0 && desktop.input.wakes == 0);
    desktop.input.available = true;
    desktop.permit_input = false;
    access.Apply(InputPacket{InputKind::button_down, 1, 0, 0, 1, 101}, 101);
    Check(!access.CanInject() && desktop.input.packets == 0);
    desktop.permit_input = true;
    access.Apply(InputPacket{InputKind::button_down, 1, 0, 0, 1, 101}, 101);
    access.Apply(InputCommand{InputCommandKind::shortcut, {0x1b}, 102}, 102);
    Check(desktop.input.packets == 1 && desktop.input.commands == 1);

    MockDesktopSession::Frame old_frame{};
    old_frame.desktop_epoch = desktop.target.epoch;
    const auto releases = desktop.input.releases.load();
    desktop.target.epoch++;
    Check(!desktop.IsFrameCurrent(old_frame) && access.Recheck(desktop.State(), desktop.Target(), 103));
    Check(desktop.input.releases == releases + 1 && !access.UserTarget());
    Check(access.Activate(desktop.Target()) && desktop.input.wakes == 1);
    access.Apply(InputPacket{InputKind::key_down, 30, 0, 0, 1, 104}, 104);
    Check(!access.Recheck(desktop.State(), desktop.Target(), 855) && desktop.input.releases == releases + 3);

    desktop.state = DesktopSessionState::revoked;
    Check(access.Recheck(desktop.State(), desktop.Target(), 856) && !access.UserTarget());
    desktop.target.session_id.clear(); // Greeter remains controllable, with no user audio or clipboard.
    desktop.state = DesktopSessionState::ready;
    Check(access.Activate(desktop.Target()) && access.CanInject() && !access.UserTarget());

    desktop.target = {DisplayServer::kms_console, 1000, "seat", 2, "/run/user/1000", 4, false};
    desktop.login = DesktopTarget{DisplayServer::wayland, 1000, "wayland-login", 2, "/run/user/1000", 1, true};
    Check(access.Activate(desktop.Target()) && access.ControlEnabled() && !access.UserTarget());
    access.Apply(InputPacket{InputKind::key_down, 30, 0, 0, 1, 857}, 857);
    Check(desktop.input.packets == 3);
    desktop.target.epoch++;
    desktop.target.unlocked = true;
    Check(access.Recheck(desktop.State(), desktop.Target(), 858) && !access.UserTarget());
    Check(access.Activate(desktop.Target()));
    const auto user = access.UserTarget();
    Check(user && user->SameLogin(*desktop.login) && user->unlocked && user->epoch == desktop.target.epoch);
    desktop.target.server = DisplayServer::wayland;
    desktop.target.unlocked = false;
    Check(access.Recheck(desktop.State(), desktop.Target(), 859));
    Check(!access.Activate(desktop.Target()) && !access.UserTarget());
    desktop.Stop();
}

void CheckMockHostSession() {
    using namespace p2premote::linux_host;
    auto backend = std::make_unique<MockDesktopSession>();
    using namespace std::chrono_literals;
    auto* desktop = backend.get();
    desktop->target = {DisplayServer::x11, 1000, "login", 2, "/run/user/1000", 1, true};
    desktop->input.available = true;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::string> states;
    LinuxHostSession::CloudCallbacks callbacks{
        [](std::string, std::uint64_t) {}, [](std::uint64_t) {}, [&](std::string_view state, std::uint64_t) {
            std::lock_guard lock(mutex);
            states.emplace_back(state);
            changed.notify_one();
        }};
    auto expect = [&](const char* state) {
        std::unique_lock lock(mutex);
        Check(changed.wait_for(lock, 2s, [&] { return !states.empty(); }));
        Check(states.front() == state);
        states.erase(states.begin());
    };
    char directory[] = "/tmp/p2premote-host-test-XXXXXX";
    Check(mkdtemp(directory));
    HostConfig config;
    config.log_dir = directory;
    LinuxHostSession host(config, std::move(backend), callbacks);
    Check(host.Valid() && host.SupportsControl() && !host.PeerActive());
    Check(host.StartCloudPeer(TurnDisabled, true));
    const auto& peer = mock_peer.callbacks;
    Check(peer.video_frame_rate == 60);
    peer.on_connection_status(Connected, nullptr, 0, peer.user_data);
    expect("display");
    expect("permission");
    std::array<std::uint8_t, 64 * 64 * 4> pixels{};
    desktop->state = DesktopSessionState::ready;
    desktop->frames.Push({64, 64, VideoPixelFormat::bgra32, pixels.data(), 256, nullptr, 0, 1, 0, {}, 1});
    expect("display");
    expect("streaming");
    const auto down = p2premote::EncodeInput({p2premote::InputKind::button_down, 1, 0, 0, 1, 100});
    const auto click = [&] {
        peer.on_receive_data_buffer(reinterpret_cast<const char*>(down.data()), down.size(), "viewer", 6,
            "control-v3", 10, peer.user_data);
    };
    click();
    Check(desktop->input.packets == 1);
    auto releases = desktop->input.releases.load();
    desktop->permit_input = false;
    expect("viewing");
    click();
    Check(desktop->input.releases > releases && desktop->input.packets == 1);
    releases = desktop->input.releases.load();
    desktop->state = DesktopSessionState::revoked;
    desktop->frames.Clear();
    expect("revoked");
    Check(desktop->input.releases > releases);
    host.StopCloudPeer();
    // A viewer admitted in view-only mode cannot gain control when local permissions return.
    desktop->state = DesktopSessionState::ready;
    desktop->permit_input = true;
    desktop->frames.Push({64, 64, VideoPixelFormat::bgra32, pixels.data(), 256, nullptr, 0, 2, 0, {}, 1});
    Check(host.StartCloudPeer(TurnDisabled, false));
    peer.on_connection_status(Connected, nullptr, 0, peer.user_data);
    expect("display");
    expect("viewing");
    click();
    Check(desktop->input.packets == 1);
    host.StopCloudPeer();
    unlink((config.log_dir + "/console.lock").c_str());
    rmdir(directory);
}

void CheckKmsWake() {
    using namespace p2premote;
    using namespace p2premote::linux_host;
    auto backend = std::make_unique<MockDesktopSession>();
    auto* desktop = backend.get();
    desktop->input.available = true;
    char directory[] = "/tmp/p2premote-kms-test-XXXXXX";
    Check(mkdtemp(directory));
    HostConfig config;
    config.backend = BackendPreference::kms;
    config.log_dir = directory;
    LinuxHostSession host(config, std::move(backend), LinuxHostSession::CloudCallbacks{
        [](std::string, std::uint64_t) {}, [](std::uint64_t) {}, [](std::string_view, std::uint64_t) {}});
    desktop->state = DesktopSessionState::waiting_desktop;
    const auto move = EncodeInput({InputKind::move, 0, 1, 1, 1, 100});
    const auto move_while_waiting = [&] {
        const auto& peer = mock_peer.callbacks;
        peer.on_connection_status(Connected, nullptr, 0, peer.user_data);
        peer.on_receive_data_buffer(reinterpret_cast<const char*>(move.data()), move.size(), "viewer", 6,
            "pointer", 7, peer.user_data);
    };
    Check(host.StartCloudPeer(TurnDisabled, false));
    move_while_waiting();
    Check(desktop->input.wakes == 0 && desktop->input.packets == 0);
    host.StopCloudPeer();
    Check(host.StartCloudPeer(TurnDisabled, true) && desktop->input.wakes == 1);
    move_while_waiting();
    Check(desktop->input.wakes == 2 && desktop->input.packets == 0);
    host.StopCloudPeer();
    unlink((config.log_dir + "/console.lock").c_str());
    rmdir(directory);
}

void CheckAutomaticDesktopSelection() {
    using namespace p2premote::linux_host;
    Check(AutomaticBackend(DisplayServer::x11, true) == BackendPreference::x11);
    Check(AutomaticBackend(DisplayServer::unknown, true) == BackendPreference::x11);
    Check(AutomaticBackend(DisplayServer::wayland, true) == BackendPreference::kms);
    Check(AutomaticBackend(DisplayServer::wayland, false) == BackendPreference::wayland);
    const DesktopSelection before{BackendPreference::kms,
        DesktopTarget{DisplayServer::wayland, 1000, "first", 2, "/run/user/1000", 1, true}};
    auto after = before;
    after.console->unlocked = false;
    Check(before == after);
    after.console->session_id = "next";
    Check(before != after);
    Check(before != DesktopSelection{BackendPreference::x11, {}});
}

} // namespace

int main() {
    using namespace p2premote::linux_host;
    CheckVideoCadence();
    CheckKmsScanout();
    CheckFrameFormatsAndActivity();
    CheckDesktopAccess();
    CheckMockHostSession();
    CheckKmsWake();
    CheckAutomaticDesktopSelection();
    CheckUserPluginRelay(RelayEnd::switch_user);
    CheckUserPluginRelay(RelayEnd::agent_exit);
    CheckUserPluginRelay(RelayEnd::logoff);
    CheckUserPluginRelay(RelayEnd::switch_user, true);
    CheckUserPluginSocket();

    // 1. Verify PS/2 Set 1 scancode mapping (standard + extended keys)
    Check(Ps2ScancodeToLinuxKey(0x01) == KEY_ESC);
    Check(Ps2ScancodeToLinuxKey(0x1c) == KEY_ENTER);
    Check(Ps2ScancodeToLinuxKey(0x1e) == KEY_A);
    Check(Ps2ScancodeToLinuxKey(0x39) == KEY_SPACE);
    Check(Ps2ScancodeToLinuxKey(0x148) == KEY_UP);
    Check(Ps2ScancodeToLinuxKey(0x150) == KEY_DOWN);
    Check(Ps2ScancodeToLinuxKey(0x14b) == KEY_LEFT);
    Check(Ps2ScancodeToLinuxKey(0x14d) == KEY_RIGHT);
    Check(Ps2ScancodeToLinuxKey(0x153) == KEY_DELETE);
    Check(Ps2ScancodeToLinuxKey(0x15b) == KEY_LEFTMETA);
    Check(Ps2ScancodeToLinuxKey(0x11d) == KEY_RIGHTCTRL);
    Check(Ps2ScancodeToLinuxKey(0x138) == KEY_RIGHTALT);
    Check(Ps2ScancodeToLinuxKey(0x00) == 0);

    // 1b. Verify Windows VK -> Linux KEY mapping for shortcut-macros InputCommand
    Check(WindowsVkToLinuxKey(0x11) == KEY_LEFTCTRL);
    Check(WindowsVkToLinuxKey(0x12) == KEY_LEFTALT);
    Check(WindowsVkToLinuxKey(0x10) == KEY_LEFTSHIFT);
    Check(WindowsVkToLinuxKey(0x5B) == KEY_LEFTMETA);
    Check(WindowsVkToLinuxKey(0x09) == KEY_TAB);
    Check(WindowsVkToLinuxKey(0x1B) == KEY_ESC);
    Check(WindowsVkToLinuxKey(0x2E) == KEY_DELETE);
    Check(WindowsVkToLinuxKey(0x4C) == KEY_L);
    Check(WindowsVkToLinuxKey(0x00) == 0);

    // 2. Verify JSON extraction & MiniRTC signaling relay rewriting
    const std::string nested = "{\"type\":\"minirtc\",\"payload\":\"{\\\"type\\\":\\\"join_transmission\\\"}\"}";
    Check(ExtractJsonString(nested, "type") == "minirtc");
    const auto inner = ExtractJsonString(nested, "payload");
    Check(ExtractJsonString(inner, "type") == "join_transmission");

    const auto relayed_join = RelayMiniRtcJson(inner, false);
    Check(ExtractJsonString(relayed_join, "type") == "user_join_transmission");
    Check(ExtractJsonString(relayed_join, "user_id") == "viewer");

    const auto relayed_offer = RelayMiniRtcJson("{\"type\":\"offer\",\"sdp\":\"v=0\\r\\n\"}", true);
    Check(ExtractJsonString(relayed_offer, "type") == "offer");
    Check(ExtractJsonString(relayed_offer, "remote_user_id") == "host");
    Check(ExtractJsonString(relayed_offer, "sdp") == "v=0\r\n");

    // 3. Verify XFixes cursor encoding matches P2P Remote wire format
    std::vector<std::uint8_t> pixels(4 * 4 * 4);
    pixels[0] = 0x11;
    pixels[1] = 0x22;
    pixels[2] = 0x33;
    pixels[3] = 0xff;
    const auto pkt = EncodeRgbaCursorPacket(4, 4, 1, 2, pixels);
    // 9 header + 4*4 mask (stride=4) + 4*4*4 color = 9 + 16 + 64 = 89 bytes
    Check(pkt.size() == 89);
    Check(pkt[0] == 'C');
    Check(static_cast<unsigned char>(pkt[1]) == 4);
    Check(static_cast<unsigned char>(pkt[3]) == 4);
    Check(static_cast<unsigned char>(pkt[5]) == 1);
    Check(static_cast<unsigned char>(pkt[7]) == 2);
    // Pixel (0,0) mask bit must be 0 (opaque), pixel (1,0) mask bit must be 1 (transparent)
    Check((static_cast<unsigned char>(pkt[9]) & 0x80u) == 0);
    Check((static_cast<unsigned char>(pkt[9]) & 0x40u) != 0);
    // Color at (0,0) must be BGRA = 0x33, 0x22, 0x11, 0xff
    Check(static_cast<unsigned char>(pkt[25]) == 0x33);
    Check(static_cast<unsigned char>(pkt[26]) == 0x22);
    Check(static_cast<unsigned char>(pkt[27]) == 0x11);
    Check(static_cast<unsigned char>(pkt[28]) == 0xff);

    CheckListener();
    std::cout << "linux_host_test passed\n";
    return 0;
}
