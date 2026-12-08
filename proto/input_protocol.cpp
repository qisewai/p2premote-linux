#include <p2premote/input_protocol.h>
#include <p2premote/media_settings.h>

#include <algorithm>
#include <limits>

namespace p2premote {
namespace {

constexpr std::uint8_t version = 3;
constexpr std::uint8_t command_version = 4;
constexpr std::size_t command_header = 12;
constexpr std::uint8_t media_version = 5;
constexpr std::size_t media_header = 8;
constexpr std::size_t capability_bytes = 10;
constexpr std::size_t settings_bytes = 12;
enum class MediaKind : std::uint8_t {
    capabilities = 1, request, reply, browser_rate_support, automatic_request, automatic_reply, browser_feedback,
    browser_video_target
};

void WriteLittleEndian(std::span<std::uint8_t> bytes, std::uint64_t value) {
    for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

std::uint64_t ReadLittleEndian(std::span<const std::uint8_t> bytes) {
    std::uint64_t value{};
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it) {
        value = (value << 8) | *it;
    }
    return value;
}

bool ValidCode(InputKind kind, std::uint16_t code) {
    switch (kind) {
    case InputKind::move:
    case InputKind::reset:
    case InputKind::heartbeat:
    case InputKind::cursor_ready:
        return code == 0;
    case InputKind::button_down:
    case InputKind::button_up:
        return code >= static_cast<std::uint16_t>(InputButton::left)
            && code <= static_cast<std::uint16_t>(InputButton::middle);
    case InputKind::wheel:
        return code != 0;
    case InputKind::key_down:
    case InputKind::key_up:
        return (code & 0xff) != 0 && code < 512;
    case InputKind::set_video_settings:
    case InputKind::video_settings_reply:
        return code >= static_cast<std::uint16_t>(StreamQuality::p720)
            && code <= static_cast<std::uint16_t>(StreamQuality::p1440);
    case InputKind::set_audio_settings:
        return code <= (audio_flag_speaker | audio_flag_mic | audio_flag_mic_fallback);
    }
    return false;
}

bool ValidCommand(InputCommandKind kind, std::span<const std::uint16_t> units) {
    if (units.empty()) return false;
    if (kind == InputCommandKind::shortcut) {
        if (units.size() > shortcut_limit) return false;
        for (std::size_t i = 0; i < units.size(); ++i) {
            const auto prefix = units.first(i);
            if (units[i] == 0 || units[i] > 0xfe || std::ranges::find(prefix, units[i]) != prefix.end()) return false;
        }
        return true;
    }
    if (kind != InputCommandKind::text || units.size() > input_text_limit) return false;
    bool surrogate{};
    for (const auto unit : units) {
        const bool low = unit >= 0xdc00 && unit <= 0xdfff;
        if ((unit < 32 && unit != '\n' && unit != '\r' && unit != '\t') || unit == 127 || low != surrogate) return false;
        surrogate = unit >= 0xd800 && unit <= 0xdbff;
    }
    return !surrogate;
}

bool ValidCapability(const VideoCapability& c) noexcept {
    return ColorMask(ColorFor(c.format)) && c.max_width && c.max_height &&
        c.max_width <= desktop_video_max_dimension && c.max_height <= desktop_video_max_dimension &&
        c.max_pixels && c.max_pixels <= desktop_video_max_pixels &&
        c.max_pixels <= std::uint32_t(c.max_width) * c.max_height && c.max_fps && c.max_fps <= 60;
}

bool ValidSource(std::uint16_t width, std::uint16_t height) noexcept {
    return (!width && !height) || ValidDesktopVideoSize(width, height);
}

bool ValidMediaReply(const MediaSettings& value) noexcept {
    auto settings = value;
    if (!settings.bitrate) settings.bitrate = min_quality_bitrate;
    return ValidMediaSettings(settings);
}

bool ValidBrowserFeedback(const BrowserVideoFeedback& feedback) noexcept {
    return feedback.sequence != 0 && feedback.receive_bps <= 100'000'000 &&
        feedback.path <= BrowserVideoPath::relay &&
        (feedback.loss_permille <= 1000 || feedback.loss_permille == BrowserVideoFeedback::unavailable);
}

} // namespace

std::vector<std::uint8_t> EncodeMediaMessage(const MediaMessage& message) {
    if (std::holds_alternative<BrowserVideoRateSupport>(message)) {
        return {media_version, static_cast<std::uint8_t>(MediaKind::browser_rate_support), 0, 0, 0, 0, 0, 0};
    }
    if (const auto* target = std::get_if<BrowserVideoTarget>(&message)) {
        if (!target->bitrate || target->bitrate > max_quality_bitrate) return {};
        std::array<std::uint8_t, 16> bytes{};
        bytes[0] = media_version;
        bytes[1] = static_cast<std::uint8_t>(MediaKind::browser_video_target);
        // Keep the status packet layout. The trailing bytes are reserved.
        WriteLittleEndian(std::span(bytes).subspan<4, 4>(), target->bitrate);
        return {bytes.begin(), bytes.end()};
    }
    if (const auto* feedback = std::get_if<BrowserVideoFeedback>(&message)) {
        if (!ValidBrowserFeedback(*feedback)) return {};
        std::array<std::uint8_t, 20> bytes{};
        std::span wire(bytes);
        wire[0] = media_version;
        wire[1] = static_cast<std::uint8_t>(MediaKind::browser_feedback);
        WriteLittleEndian(wire.subspan<4, 4>(), feedback->sequence);
        WriteLittleEndian(wire.subspan<8, 4>(), feedback->receive_bps);
        WriteLittleEndian(wire.subspan<12, 2>(), feedback->rtt_ms);
        WriteLittleEndian(wire.subspan<14, 2>(), feedback->jitter_ms);
        WriteLittleEndian(wire.subspan<16, 2>(), feedback->loss_permille);
        wire[18] = feedback->path_generation;
        wire[19] = static_cast<std::uint8_t>(feedback->path);
        return {bytes.begin(), bytes.end()};
    }
    if (const auto* caps = std::get_if<MediaCapabilities>(&message)) {
        if (caps->video.size() > max_media_capabilities || !ValidSource(caps->source_width, caps->source_height) ||
            !std::ranges::all_of(caps->video, ValidCapability)) return {};
        std::vector<std::uint8_t> bytes(media_header + caps->video.size() * capability_bytes);
        std::span wire(bytes);
        wire[0] = media_version;
        wire[1] = static_cast<std::uint8_t>(MediaKind::capabilities);
        wire[2] = static_cast<std::uint8_t>(caps->video.size());
        WriteLittleEndian(wire.subspan<4, 2>(), caps->source_width);
        WriteLittleEndian(wire.subspan<6, 2>(), caps->source_height);
        std::size_t offset = media_header;
        for (const auto& c : caps->video) {
            const auto entry = wire.subspan(offset, capability_bytes);
            entry[0] = static_cast<std::uint8_t>(c.format);
            entry[1] = c.max_fps;
            WriteLittleEndian(entry.subspan<2, 2>(), c.max_width);
            WriteLittleEndian(entry.subspan<4, 2>(), c.max_height);
            WriteLittleEndian(entry.subspan<6, 4>(), c.max_pixels);
            offset += capability_bytes;
        }
        return bytes;
    }
    const auto* request = std::get_if<MediaSettingsRequest>(&message);
    const auto* reply = std::get_if<MediaSettingsReply>(&message);
    const auto sequence = request ? request->sequence : reply->sequence;
    const auto& settings = request ? request->settings : reply->settings;
    if (!sequence || !(request ? ValidMediaSettings(settings) : ValidMediaReply(settings))) return {};
    std::array<std::uint8_t, settings_bytes> bytes{};
    std::span wire(bytes);
    wire[0] = media_version;
    wire[1] = static_cast<std::uint8_t>(settings.automatic
        ? (request ? MediaKind::automatic_request : MediaKind::automatic_reply)
        : (request ? MediaKind::request : MediaKind::reply));
    wire[2] = settings.fps;
    wire[3] = static_cast<std::uint8_t>(settings.color);
    WriteLittleEndian(wire.subspan<4, 4>(), sequence);
    WriteLittleEndian(wire.subspan<8, 4>(), settings.bitrate);
    return {bytes.begin(), bytes.end()};
}

std::optional<MediaMessage> DecodeMediaMessage(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < media_header || bytes[0] != media_version) return std::nullopt;
    const auto kind = static_cast<MediaKind>(bytes[1]);
    if (kind == MediaKind::browser_video_target) {
        if (bytes.size() != 16 || bytes[2] || bytes[3]) return std::nullopt;
        const auto bitrate = static_cast<std::uint32_t>(ReadLittleEndian(bytes.subspan<4, 4>()));
        if (!bitrate || bitrate > max_quality_bitrate) return std::nullopt;
        return BrowserVideoTarget{bitrate};
    }
    if (kind == MediaKind::browser_feedback) {
        if (bytes.size() != 20 || bytes[2] || bytes[3]) return std::nullopt;
        const auto sequence = static_cast<std::uint32_t>(ReadLittleEndian(bytes.subspan<4, 4>()));
        const auto rate = static_cast<std::uint32_t>(ReadLittleEndian(bytes.subspan<8, 4>()));
        const auto rtt = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<12, 2>()));
        const auto jitter = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<14, 2>()));
        const auto loss = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<16, 2>()));
        const BrowserVideoFeedback feedback{sequence, rate, rtt, jitter, loss, bytes[18],
            static_cast<BrowserVideoPath>(bytes[19])};
        if (!ValidBrowserFeedback(feedback)) return std::nullopt;
        return feedback;
    }
    if (kind == MediaKind::browser_rate_support) {
        if (bytes.size() != media_header ||
            !std::ranges::all_of(bytes.subspan(2), [](auto byte) { return byte == 0; })) return std::nullopt;
        return BrowserVideoRateSupport{};
    }
    if (kind == MediaKind::capabilities) {
        const auto count = bytes[2];
        if (bytes[3] || count > max_media_capabilities || bytes.size() != media_header + count * capability_bytes) {
            return std::nullopt;
        }
        MediaCapabilities caps;
        caps.source_width = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<4, 2>()));
        caps.source_height = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<6, 2>()));
        if (!ValidSource(caps.source_width, caps.source_height)) return std::nullopt;
        for (std::size_t offset = media_header; offset < bytes.size(); offset += capability_bytes) {
            const auto entry = bytes.subspan(offset, capability_bytes);
            const VideoCapability c{static_cast<VideoFormat>(entry[0]),
                static_cast<std::uint16_t>(ReadLittleEndian(entry.subspan<2, 2>())),
                static_cast<std::uint16_t>(ReadLittleEndian(entry.subspan<4, 2>())),
                static_cast<std::uint32_t>(ReadLittleEndian(entry.subspan<6, 4>())), entry[1]};
            if (!ValidCapability(c)) return std::nullopt;
            caps.video.push_back(c);
        }
        return caps;
    }
    const bool request = kind == MediaKind::request || kind == MediaKind::automatic_request;
    const bool automatic = kind == MediaKind::automatic_request || kind == MediaKind::automatic_reply;
    if ((!request && kind != MediaKind::reply && kind != MediaKind::automatic_reply) || bytes.size() != settings_bytes) {
        return std::nullopt;
    }
    const auto sequence = static_cast<std::uint32_t>(ReadLittleEndian(bytes.subspan<4, 4>()));
    const MediaSettings settings{static_cast<std::uint32_t>(ReadLittleEndian(bytes.subspan<8, 4>())),
        bytes[2], static_cast<VideoColor>(bytes[3]), automatic};
    if (!sequence) return std::nullopt;
    if (request) {
        if (!ValidMediaSettings(settings)) return std::nullopt;
        return MediaSettingsRequest{sequence, settings};
    }
    if (!ValidMediaReply(settings)) return std::nullopt;
    return MediaSettingsReply{sequence, settings};
}

InputBytes EncodeInput(const InputPacket& packet) {
    InputBytes bytes{};
    std::span payload(bytes);
    bytes[0] = version;
    bytes[1] = static_cast<std::uint8_t>(packet.kind);
    WriteLittleEndian(payload.subspan<2, 2>(), packet.code);
    WriteLittleEndian(payload.subspan<4, 2>(), packet.x);
    WriteLittleEndian(payload.subspan<6, 2>(), packet.y);
    WriteLittleEndian(payload.subspan<8, 4>(), packet.sequence);
    WriteLittleEndian(payload.subspan<12, 8>(), packet.sent_ms);
    return bytes;
}

std::optional<InputPacket> DecodeInput(std::span<const std::uint8_t> bytes) {
    if (bytes.size() != InputBytes{}.size() || bytes[0] != version) {
        return std::nullopt;
    }
    const auto kind = static_cast<InputKind>(bytes[1]);
    const auto code = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<2, 2>()));
    const auto sequence = static_cast<std::uint32_t>(ReadLittleEndian(bytes.subspan<8, 4>()));
    if (!sequence || !ValidCode(kind, code)) {
        return std::nullopt;
    }
    const auto x = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<4, 2>()));
    const auto y = static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan<6, 2>()));
    const InputPacket packet{kind, code, x, y, sequence, ReadLittleEndian(bytes.subspan<12, 8>())};
    if (IsVideoSettingsMessage(kind)) {
        const auto bitrate = VideoSettingsBitrate(packet);
        const bool rejected = kind == InputKind::video_settings_reply && bitrate == 0;
        if (!rejected && (bitrate < VideoBitrateLimit(VideoBitratePreset::economy)
                || bitrate > max_video_bitrate_bps)) return std::nullopt;
    }
    if (IsAudioSettingsMessage(kind) && (x != 0 || y != 0)) return std::nullopt;
    return packet;
}

std::vector<std::uint8_t> EncodeInputCommand(const InputCommand& command) {
    if (!ValidCommand(command.kind, command.units)) return {};
    std::vector<std::uint8_t> bytes(command_header + 2 * command.units.size());
    std::span wire(bytes);
    bytes[0] = command_version;
    bytes[1] = static_cast<std::uint8_t>(command.kind);
    WriteLittleEndian(wire.subspan<2, 2>(), command.units.size());
    WriteLittleEndian(wire.subspan<4, 8>(), command.sent_ms);
    for (std::size_t i = 0; i < command.units.size(); ++i) {
        WriteLittleEndian(wire.subspan(command_header + 2 * i, 2), command.units[i]);
    }
    return bytes;
}

std::optional<InputCommand> DecodeInputCommand(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < command_header || bytes[0] != command_version) return std::nullopt;
    const auto count = ReadLittleEndian(bytes.subspan<2, 2>());
    if (!count || count > input_text_limit || bytes.size() != command_header + 2 * count) return std::nullopt;
    InputCommand command{static_cast<InputCommandKind>(bytes[1]), {}, ReadLittleEndian(bytes.subspan<4, 8>())};
    command.units.reserve(static_cast<std::size_t>(count));
    for (std::size_t offset = command_header; offset < bytes.size(); offset += 2) {
        command.units.push_back(static_cast<std::uint16_t>(ReadLittleEndian(bytes.subspan(offset, 2))));
    }
    if (!ValidCommand(command.kind, command.units)) return std::nullopt;
    return command;
}

bool InputReceiveClock::IsFresh(std::uint64_t sent_ms, std::uint64_t received_ms) {
    constexpr auto max_ticks = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (sent_ms > max_ticks || received_ms > max_ticks) return false;

    // Uptime epochs differ by machine. The smallest observed offset includes the least transit delay.
    const auto offset = static_cast<std::int64_t>(received_ms) - static_cast<std::int64_t>(sent_ms);
    if (!best_offset_ms_ || offset < *best_offset_ms_) {
        best_offset_ms_ = offset;
        return true;
    }
    const auto excess = static_cast<std::uint64_t>(offset) - static_cast<std::uint64_t>(*best_offset_ms_);
    return excess <= input_max_age_ms;
}

std::optional<InputPacket> InputReceiveState::Accept(const InputPacket& input, std::uint64_t received_ms) {
    if (!clock_.IsFresh(input.sent_ms, received_ms)) {
        last_pointer_sequence_ = std::max(last_pointer_sequence_, input.sequence);
        if (input.kind == InputKind::move) return std::nullopt;
        return InputPacket{InputKind::reset};
    }
    if (input.kind == InputKind::move && input.sequence <= last_pointer_sequence_) return std::nullopt;
    if (input.kind == InputKind::move || input.kind == InputKind::button_down || input.kind == InputKind::button_up
            || input.kind == InputKind::wheel || input.kind == InputKind::reset) {
        last_pointer_sequence_ = std::max(last_pointer_sequence_, input.sequence);
    }
    return input;
}

} // namespace p2premote
