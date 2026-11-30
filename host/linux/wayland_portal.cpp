#include "wayland_portal.h"

#include "desktop_target.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <fcntl.h>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <variant>
#include <unistd.h>

namespace p2premote::linux_host {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Message = std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)>;
using Slot = std::unique_ptr<sd_bus_slot, decltype(&sd_bus_slot_unref)>;

constexpr char destination[] = "org.freedesktop.portal.Desktop";
constexpr char object[] = "/org/freedesktop/portal/desktop";
constexpr char remote_desktop[] = "org.freedesktop.portal.RemoteDesktop";
constexpr char screen_cast[] = "org.freedesktop.portal.ScreenCast";
constexpr char request_interface[] = "org.freedesktop.portal.Request";
constexpr char session_interface[] = "org.freedesktop.portal.Session";
constexpr std::uint32_t keyboard = 1;
constexpr std::uint32_t pointer = 2;
constexpr std::uint32_t monitor = 1;
constexpr std::uint32_t embedded_cursor = 2;
constexpr std::uint64_t method_timeout_us = 2'000'000;

struct Option {
    const char* name;
    std::variant<const char*, std::uint32_t> value;
};

std::string Token() {
    static std::atomic_uint serial{};
    return "p2premote_" + std::to_string(getpid()) + "_" + std::to_string(++serial);
}

Message Call(sd_bus* bus, const char* interface, const char* method) {
    sd_bus_message* message{};
    sd_bus_message_new_method_call(bus, &message, destination, object, interface, method);
    return Message(message, sd_bus_message_unref);
}

bool AppendOption(sd_bus_message* message, const Option& option) {
    if (const auto* value = std::get_if<const char*>(&option.value)) {
        return sd_bus_message_append(message, "{sv}", option.name, "s", *value) >= 0;
    }
    return sd_bus_message_append(message, "{sv}", option.name, "u", std::get<std::uint32_t>(option.value)) >= 0;
}

bool Options(sd_bus_message* message, std::initializer_list<Option> options) {
    if (sd_bus_message_open_container(message, 'a', "{sv}") < 0) return false;
    for (const auto& option : options) {
        if (!AppendOption(message, option)) return false;
    }
    return sd_bus_message_close_container(message) >= 0;
}

std::uint32_t Property(sd_bus* bus, const char* interface, const char* name) {
    std::uint32_t value{};
    sd_bus_get_property_trivial(bus, destination, object, interface, name, nullptr, 'u', &value);
    return value;
}

bool StillActive(const DesktopTarget& target) {
    const auto active = ActiveUserDesktop();
    return active && active->valid() && active->SameLogin(target);
}

void CloseObject(sd_bus* bus, const char* path, const char* interface) {
    sd_bus_message* raw{};
    if (sd_bus_message_new_method_call(bus, &raw, destination, path, interface, "Close") < 0) return;
    Message message(raw, sd_bus_message_unref);
    sd_bus_message_set_expect_reply(raw, 0);
    sd_bus_send(bus, raw, nullptr);
    sd_bus_flush(bus);
}

struct Response {
    std::string path;
    Message message{nullptr, sd_bus_message_unref};
};

int OnResponse(sd_bus_message* message, void* userdata, sd_bus_error*) {
    auto& response = *static_cast<Response*>(userdata);
    if (const auto* path = sd_bus_message_get_path(message); path && response.path == path) {
        response.message.reset(sd_bus_message_ref(message));
    }
    return 0;
}

Message Request(sd_bus* bus, const DesktopTarget& target, std::stop_token stop, const bool& closed,
    const char* interface, const char* method, const char* session, bool parent_window,
    std::initializer_list<Option> options) {
    Message empty(nullptr, sd_bus_message_unref);
    const char* unique_name{};
    if (closed || sd_bus_get_unique_name(bus, &unique_name) < 0 || !unique_name || unique_name[0] != ':') {
        return empty;
    }
    std::string sender(unique_name + 1);
    for (auto& ch : sender) if (ch == '.') ch = '_';
    const auto token = Token();
    Response response{std::string(object) + "/request/" + sender + "/" + token};

    // Install the signal match before asking the Portal. A fast response can
    // otherwise arrive before the caller subscribes.
    sd_bus_slot* slot{};
    if (sd_bus_match_signal(bus, &slot, destination, nullptr, request_interface, "Response", OnResponse, &response) < 0) {
        return empty;
    }
    const Slot listener(slot, sd_bus_slot_unref);
    auto message = Call(bus, interface, method);
    if (!message || (session && sd_bus_message_append(message.get(), "o", session) < 0) ||
        (parent_window && sd_bus_message_append(message.get(), "s", "") < 0) ||
        sd_bus_message_open_container(message.get(), 'a', "{sv}") < 0 ||
        !AppendOption(message.get(), {"handle_token", token.c_str()})) return empty;
    for (const auto& option : options) if (!AppendOption(message.get(), option)) return empty;
    if (sd_bus_message_close_container(message.get()) < 0) return empty;
    sd_bus_message* raw_reply{};
    if (sd_bus_call(bus, message.get(), method_timeout_us, nullptr, &raw_reply) < 0) return empty;
    const Message reply(raw_reply, sd_bus_message_unref);
    const char* request_path{};
    if (sd_bus_message_read(reply.get(), "o", &request_path) <= 0 || !request_path) return empty;
    if (response.path != request_path) {
        response.message.reset();
        response.path = request_path;
    }

    const auto deadline = Clock::now() + 2min;
    auto recheck_at = Clock::now();
    while (!response.message && !closed && !stop.stop_requested() && Clock::now() < deadline) {
        const auto now = Clock::now();
        if (now >= recheck_at) {
            if (!StillActive(target)) break;
            recheck_at = now + 200ms;
        }
        const int processed = sd_bus_process(bus, nullptr);
        if (processed < 0 || (processed == 0 && sd_bus_wait(bus, 50'000) < 0)) break;
    }
    if (response.message && !closed && !stop.stop_requested()) return std::move(response.message);
    CloseObject(bus, request_path, request_interface);
    return empty;
}

template<class Read>
bool Dictionary(sd_bus_message* message, Read read) {
    if (sd_bus_message_enter_container(message, 'a', "{sv}") <= 0) return false;
    int result{};
    while ((result = sd_bus_message_enter_container(message, 'e', "sv")) > 0) {
        const char* key{};
        const char* type{};
        if (sd_bus_message_read(message, "s", &key) <= 0 ||
            sd_bus_message_peek_type(message, nullptr, &type) <= 0 || !type ||
            sd_bus_message_enter_container(message, 'v', type) <= 0) return false;
        if (!read(std::string_view(key), std::string_view(type)) && sd_bus_message_skip(message, type) < 0) return false;
        if (sd_bus_message_exit_container(message) < 0 || sd_bus_message_exit_container(message) < 0) return false;
    }
    return result == 0 && sd_bus_message_exit_container(message) >= 0;
}

bool ReadStream(sd_bus_message* message, PortalStream& stream) {
    if (sd_bus_message_enter_container(message, 'a', "(ua{sv})") <= 0 ||
        sd_bus_message_enter_container(message, 'r', "ua{sv}") <= 0 ||
        sd_bus_message_read(message, "u", &stream.node) <= 0) return false;
    int width{}, height{}, logical_width{}, logical_height{};
    if (!Dictionary(message, [&](std::string_view key, std::string_view type) {
        if (type != "(ii)") return false;
        if (key == "logical_size") return sd_bus_message_read(message, "(ii)", &logical_width, &logical_height) > 0;
        if (key == "size") return sd_bus_message_read(message, "(ii)", &width, &height) > 0;
        return false;
    }) || sd_bus_message_exit_container(message) < 0 ||
        sd_bus_message_at_end(message, false) <= 0 ||
        sd_bus_message_exit_container(message) < 0) return false;
    // Older portals describe the stream's logical dimensions as size.
    stream.logical_width = logical_width > 0 && logical_height > 0 ? logical_width : width;
    stream.logical_height = logical_width > 0 && logical_height > 0 ? logical_height : height;
    return true;
}

bool Accepted(const Message& reply, bool& denied) {
    std::uint32_t code{};
    if (!reply || sd_bus_message_read(reply.get(), "u", &code) <= 0) return false;
    denied = code != 0;
    return !denied;
}

} // namespace

WaylandPortal::~WaylandPortal() {
    if (bus_ && !session_.empty() && !closed_) CloseObject(bus_, session_.c_str(), session_interface);
    sd_bus_slot_unref(closed_listener_);
    sd_bus_slot_unref(owner_listener_);
    sd_bus_unref(bus_);
}

bool WaylandPortal::Open() {
    if (!bus_ && sd_bus_open_user(&bus_) < 0) return false;
    sd_bus_set_method_call_timeout(bus_, method_timeout_us);
    return Property(bus_, remote_desktop, "version") > 0 && Property(bus_, screen_cast, "version") > 0;
}

std::optional<PortalStream> WaylandPortal::Authorize(const DesktopTarget& target, std::stop_token stop) {
    if (!Open()) return {};
    if (sd_bus_add_match(bus_, &owner_listener_,
        "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
        "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.portal.Desktop'",
        [](sd_bus_message* message, void* userdata, sd_bus_error*) -> int {
            const char* name{};
            const char* old_owner{};
            const char* new_owner{};
            if (sd_bus_message_read(message, "sss", &name, &old_owner, &new_owner) > 0 && *old_owner) {
                static_cast<WaylandPortal*>(userdata)->closed_ = true;
            }
            return 0;
        }, this) < 0) return {};
    const auto session_token = Token();
    auto created = Request(bus_, target, stop, closed_, remote_desktop, "CreateSession", nullptr, false,
        {{"session_handle_token", session_token.c_str()}});
    if (!Accepted(created, denied_) || !Dictionary(created.get(), [&](std::string_view key, std::string_view type) {
        if (key != "session_handle" || (type != "s" && type != "o")) return false;
        const char* handle{};
        if (sd_bus_message_read_basic(created.get(), type.front(), &handle) <= 0) return false;
        if (handle && std::string_view(handle).starts_with("/org/freedesktop/portal/desktop/session/") &&
            sd_bus_object_path_is_valid(handle) > 0) session_ = handle;
        return true;
    }) || session_.empty()) return {};
    if (sd_bus_match_signal(bus_, &closed_listener_, destination, session_.c_str(), session_interface, "Closed",
        [](sd_bus_message*, void* userdata, sd_bus_error*) -> int {
            static_cast<WaylandPortal*>(userdata)->closed_ = true;
            return 0;
        }, this) < 0) return {};

    const auto devices = Property(bus_, remote_desktop, "AvailableDeviceTypes") & (keyboard | pointer);
    if (!Accepted(Request(bus_, target, stop, closed_, remote_desktop, "SelectDevices", session_.c_str(), false,
        {{"types", devices}}), denied_)) return {};
    if (!Accepted(Request(bus_, target, stop, closed_, screen_cast, "SelectSources", session_.c_str(), false,
        {{"types", monitor}, {"cursor_mode", (Property(bus_, screen_cast, "AvailableCursorModes") & embedded_cursor)
            ? embedded_cursor : std::uint32_t{1}}}), denied_)) return {};

    auto started = Request(bus_, target, stop, closed_, remote_desktop, "Start", session_.c_str(), true, {});
    PortalStream stream;
    std::uint32_t granted{};
    bool has_stream{};
    if (!Accepted(started, denied_) || !Dictionary(started.get(), [&](std::string_view key, std::string_view type) {
        if (key == "devices" && type == "u") return sd_bus_message_read(started.get(), "u", &granted) > 0;
        if (key == "streams" && type == "a(ua{sv})") return has_stream = ReadStream(started.get(), stream);
        return false;
    }) || !has_stream || !StillActive(target)) return {};
    stream.keyboard = (granted & keyboard) != 0;
    stream.pointer = (granted & pointer) != 0;
    return stream;
}

int WaylandPortal::OpenPipeWire() {
    auto message = Call(bus_, screen_cast, "OpenPipeWireRemote");
    if (!message || sd_bus_message_append(message.get(), "o", session_.c_str()) < 0 ||
        !Options(message.get(), {})) return -1;
    sd_bus_message* raw_reply{};
    if (sd_bus_call(bus_, message.get(), method_timeout_us, nullptr, &raw_reply) < 0) return -1;
    const Message reply(raw_reply, sd_bus_message_unref);
    int fd{};
    return sd_bus_message_read(reply.get(), "h", &fd) > 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
}

bool WaylandPortal::Dispatch() {
    int result{};
    do {
        result = sd_bus_process(bus_, nullptr);
    } while (result > 0 && !closed_);
    return result >= 0 && !closed_;
}

bool WaylandPortal::Notify(const char* method, const char* signature, ...) {
    if (closed_) return false;
    auto message = Call(bus_, remote_desktop, method);
    if (!message || sd_bus_message_append(message.get(), "o", session_.c_str()) < 0 || !Options(message.get(), {})) {
        return false;
    }
    va_list args;
    va_start(args, signature);
    const auto appended = sd_bus_message_appendv(message.get(), signature, args);
    va_end(args);
    return appended >= 0 && sd_bus_message_set_expect_reply(message.get(), 0) >= 0 &&
        sd_bus_send(bus_, message.get(), nullptr) >= 0;
}

bool WaylandPortal::Move(std::uint32_t node, double x, double y) {
    return Notify("NotifyPointerMotionAbsolute", "udd", node, x, y);
}

bool WaylandPortal::Button(int code, bool down) {
    return Notify("NotifyPointerButton", "iu", code, static_cast<std::uint32_t>(down));
}

bool WaylandPortal::Scroll(int steps) {
    return Notify("NotifyPointerAxisDiscrete", "ui", std::uint32_t{0}, steps);
}

bool WaylandPortal::Key(int code, bool down) {
    return Notify("NotifyKeyboardKeycode", "iu", code, static_cast<std::uint32_t>(down));
}

} // namespace p2premote::linux_host
