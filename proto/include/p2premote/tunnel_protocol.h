#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace p2premote {

inline constexpr char tunnel_channel_name[] = "tunnel";
inline constexpr std::uint8_t tunnel_protocol_version = 1;
inline constexpr std::size_t tunnel_header_bytes = 12;
inline constexpr std::size_t tunnel_frame_limit = 16 * 1024;
inline constexpr std::size_t tunnel_max_payload = tunnel_frame_limit - tunnel_header_bytes;
inline constexpr std::uint32_t tunnel_initial_window = 256 * 1024;
inline constexpr std::size_t tunnel_max_write_buffer = 512 * 1024;
inline constexpr std::size_t tunnel_window_ack_threshold = 64 * 1024;

enum class TunnelMessageType : std::uint8_t {
    open = 1,
    open_ok = 2,
    open_err = 3,
    data = 4,
    window = 5,
    fin = 6,
    rst = 7,
};

enum class TunnelErrorCode : std::uint16_t {
    refused = 1,
    forbidden = 2,
    limit_reached = 3,
    timeout = 4,
    io_error = 5,
};

struct TunnelFrame {
    TunnelMessageType type{};
    std::uint32_t stream_id{};
    std::string_view payload;
};

struct TunnelOpenPayload {
    std::uint16_t remote_port{};
    std::uint16_t flags{};
    std::string_view target_host;
};

struct TunnelOpenErrPayload {
    TunnelErrorCode code{TunnelErrorCode::io_error};
    std::string_view detail;
};

bool IsValidTunnelMessageType(std::uint8_t raw) noexcept;
std::string_view NormalizeTunnelTarget(std::string_view host) noexcept;

std::optional<std::string> EncodeTunnelFrame(
    TunnelMessageType type, std::uint32_t stream_id, std::string_view payload = {});
std::optional<TunnelFrame> DecodeTunnelFrame(std::string_view frame) noexcept;

std::optional<std::string> EncodeTunnelOpen(
    std::uint32_t stream_id, std::uint16_t remote_port, std::uint16_t flags, std::string_view target_host);
std::optional<TunnelOpenPayload> DecodeTunnelOpen(std::string_view payload) noexcept;

std::optional<std::string> EncodeTunnelOpenOk(
    std::uint32_t stream_id, std::uint32_t initial_window = tunnel_initial_window);
std::optional<std::uint32_t> DecodeTunnelOpenOk(std::string_view payload) noexcept;

std::optional<std::string> EncodeTunnelOpenErr(
    std::uint32_t stream_id, TunnelErrorCode code, std::string_view detail = {});
std::optional<TunnelOpenErrPayload> DecodeTunnelOpenErr(std::string_view payload) noexcept;

std::optional<std::string> EncodeTunnelWindow(std::uint32_t stream_id, std::uint32_t increment);
std::optional<std::uint32_t> DecodeTunnelWindow(std::string_view payload) noexcept;

} // namespace p2premote
