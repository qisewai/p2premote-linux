#include <p2premote/tunnel_protocol.h>

#include <algorithm>
#include <cctype>

namespace p2premote {
namespace {

constexpr std::size_t kMaxTargetHostBytes = 255;
constexpr std::size_t kMaxErrorDetailBytes = 1024;

void AppendU16Le(std::string& out, std::uint16_t value) {
    out.push_back(static_cast<char>(value & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
}

void AppendU32Le(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
    out.push_back(static_cast<char>((value >> 16) & 0xff));
    out.push_back(static_cast<char>((value >> 24) & 0xff));
}

std::uint16_t ReadU16Le(std::string_view data, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset])) |
        (static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset + 1])) << 8);
}

std::uint32_t ReadU32Le(std::string_view data, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset])) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 1])) << 8) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 2])) << 16) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 3])) << 24);
}

bool EqualsAsciiInsensitive(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char left, unsigned char right) {
        return std::tolower(left) == std::tolower(right);
    });
}

} // namespace

bool IsValidTunnelMessageType(std::uint8_t raw) noexcept {
    return raw >= static_cast<std::uint8_t>(TunnelMessageType::open) &&
        raw <= static_cast<std::uint8_t>(TunnelMessageType::rst);
}

std::string_view NormalizeTunnelTarget(std::string_view host) noexcept {
    if (host.empty() || EqualsAsciiInsensitive(host, "localhost")) return "127.0.0.1";
    return host;
}

std::optional<std::string> EncodeTunnelFrame(
    TunnelMessageType type, std::uint32_t stream_id, std::string_view payload) {
    const auto raw_type = static_cast<std::uint8_t>(type);
    if (!IsValidTunnelMessageType(raw_type) || stream_id == 0 || payload.size() > tunnel_max_payload) {
        return std::nullopt;
    }
    if ((type == TunnelMessageType::fin || type == TunnelMessageType::rst) && !payload.empty()) {
        return std::nullopt;
    }
    std::string frame;
    frame.reserve(tunnel_header_bytes + payload.size());
    frame.push_back(static_cast<char>(tunnel_protocol_version));
    frame.push_back(static_cast<char>(raw_type));
    frame.push_back(0);
    frame.push_back(0);
    AppendU32Le(frame, stream_id);
    AppendU32Le(frame, static_cast<std::uint32_t>(payload.size()));
    frame.append(payload);
    return frame;
}

std::optional<TunnelFrame> DecodeTunnelFrame(std::string_view frame) noexcept {
    if (frame.size() < tunnel_header_bytes || frame.size() > tunnel_frame_limit) return std::nullopt;
    if (static_cast<std::uint8_t>(frame[0]) != tunnel_protocol_version) return std::nullopt;
    const auto raw_type = static_cast<std::uint8_t>(frame[1]);
    if (!IsValidTunnelMessageType(raw_type)) return std::nullopt;
    if (frame[2] != 0 || frame[3] != 0) return std::nullopt;
    const auto stream_id = ReadU32Le(frame, 4);
    if (stream_id == 0) return std::nullopt;
    const auto payload_len = ReadU32Le(frame, 8);
    if (payload_len != frame.size() - tunnel_header_bytes) return std::nullopt;
    const auto type = static_cast<TunnelMessageType>(raw_type);
    const auto payload = frame.substr(tunnel_header_bytes);
    if ((type == TunnelMessageType::fin || type == TunnelMessageType::rst) && !payload.empty()) {
        return std::nullopt;
    }
    return TunnelFrame{type, stream_id, payload};
}

std::optional<std::string> EncodeTunnelOpen(
    std::uint32_t stream_id, std::uint16_t remote_port, std::uint16_t flags, std::string_view target_host) {
    if (remote_port == 0 || target_host.size() > kMaxTargetHostBytes) return std::nullopt;
    std::string payload;
    payload.reserve(6 + target_host.size());
    AppendU16Le(payload, remote_port);
    AppendU16Le(payload, flags);
    AppendU16Le(payload, static_cast<std::uint16_t>(target_host.size()));
    payload.append(target_host);
    return EncodeTunnelFrame(TunnelMessageType::open, stream_id, payload);
}

std::optional<TunnelOpenPayload> DecodeTunnelOpen(std::string_view payload) noexcept {
    if (payload.size() < 6) return std::nullopt;
    const auto remote_port = ReadU16Le(payload, 0);
    const auto flags = ReadU16Le(payload, 2);
    const auto host_len = ReadU16Le(payload, 4);
    if (remote_port == 0 || host_len > kMaxTargetHostBytes || payload.size() != 6 + static_cast<std::size_t>(host_len)) {
        return std::nullopt;
    }
    return TunnelOpenPayload{remote_port, flags, payload.substr(6, host_len)};
}

std::optional<std::string> EncodeTunnelOpenOk(std::uint32_t stream_id, std::uint32_t initial_window) {
    if (initial_window == 0) return std::nullopt;
    std::string payload;
    payload.reserve(4);
    AppendU32Le(payload, initial_window);
    return EncodeTunnelFrame(TunnelMessageType::open_ok, stream_id, payload);
}

std::optional<std::uint32_t> DecodeTunnelOpenOk(std::string_view payload) noexcept {
    if (payload.size() != 4) return std::nullopt;
    const auto initial_window = ReadU32Le(payload, 0);
    if (initial_window == 0) return std::nullopt;
    return initial_window;
}

std::optional<std::string> EncodeTunnelOpenErr(
    std::uint32_t stream_id, TunnelErrorCode code, std::string_view detail) {
    if (detail.size() > kMaxErrorDetailBytes) detail = detail.substr(0, kMaxErrorDetailBytes);
    std::string payload;
    payload.reserve(4 + detail.size());
    AppendU16Le(payload, static_cast<std::uint16_t>(code));
    AppendU16Le(payload, static_cast<std::uint16_t>(detail.size()));
    payload.append(detail);
    return EncodeTunnelFrame(TunnelMessageType::open_err, stream_id, payload);
}

std::optional<TunnelOpenErrPayload> DecodeTunnelOpenErr(std::string_view payload) noexcept {
    if (payload.size() < 4) return std::nullopt;
    const auto raw_code = ReadU16Le(payload, 0);
    if (raw_code < static_cast<std::uint16_t>(TunnelErrorCode::refused) ||
        raw_code > static_cast<std::uint16_t>(TunnelErrorCode::io_error)) {
        return std::nullopt;
    }
    const auto detail_len = ReadU16Le(payload, 2);
    if (detail_len > kMaxErrorDetailBytes || payload.size() != 4 + static_cast<std::size_t>(detail_len)) {
        return std::nullopt;
    }
    return TunnelOpenErrPayload{static_cast<TunnelErrorCode>(raw_code), payload.substr(4, detail_len)};
}

std::optional<std::string> EncodeTunnelWindow(std::uint32_t stream_id, std::uint32_t increment) {
    if (increment == 0) return std::nullopt;
    std::string payload;
    payload.reserve(4);
    AppendU32Le(payload, increment);
    return EncodeTunnelFrame(TunnelMessageType::window, stream_id, payload);
}

std::optional<std::uint32_t> DecodeTunnelWindow(std::string_view payload) noexcept {
    if (payload.size() != 4) return std::nullopt;
    const auto increment = ReadU32Le(payload, 0);
    if (increment == 0) return std::nullopt;
    return increment;
}

} // namespace p2premote
