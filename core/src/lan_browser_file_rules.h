#pragma once

#include <charconv>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace p2premote::lan_files {

inline constexpr std::size_t max_header_size = 8192;
inline constexpr std::size_t max_size = 32 * 1024 * 1024;
inline constexpr std::string_view route = "/api/lan-file";
inline constexpr std::string_view temp_prefix = ".p2p-lan-";

inline std::optional<std::size_t> Length(std::string_view value) {
    if (value.empty()) return {};
    std::size_t n{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), n);
    if (error != std::errc{} || end != value.data() + value.size()) return {};
    return n;
}

inline int Hex(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

struct HttpRequest {
    std::string path;
    std::string initial;
    bool post{};
    std::map<std::string, std::string, std::less<>> headers;

    std::string_view Header(std::string_view name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string_view{} : std::string_view(it->second);
    }
};

// The caller supplies a proxy authority only for loopback connections while
// our own foreground Tailscale Serve route is active.
inline bool IsServeRequest(const HttpRequest& request, std::string_view expected) {
    return !expected.empty() && request.Header("host") == expected &&
        request.Header("x-forwarded-host") == expected && request.Header("x-forwarded-proto") == "https";
}

inline std::string LowerAscii(std::string_view text) {
    std::string lower(text);
    for (auto& ch : lower) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    return lower;
}

inline std::string_view Trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

// This small one-request listener does not implement keep-alive or chunked uploads.
inline bool ParseHead(std::string_view header, HttpRequest& request) {
    const auto boundary = header.find("\r\n\r\n");
    if (boundary == std::string::npos || boundary + 4 > max_header_size) return false;
    std::string_view remaining(header.data(), boundary + 4);
    request.initial = std::string(header.substr(boundary + 4));
    const auto first_line = remaining.find("\r\n");
    const auto line = remaining.substr(0, first_line);
    request.post = line.starts_with("POST ");
    const auto method_width = request.post ? 5u : 4u;
    if ((!request.post && !line.starts_with("GET ")) || line.size() <= method_width + 9 ||
        !line.ends_with(" HTTP/1.1")) return false;
    request.path = line.substr(method_width, line.size() - method_width - 9);
    remaining.remove_prefix(first_line + 2);
    while (!remaining.starts_with("\r\n")) {
        const auto end = remaining.find("\r\n");
        const auto field = remaining.substr(0, end);
        remaining.remove_prefix(end + 2);
        const auto colon = field.find(':');
        if (colon == 0 || colon == std::string_view::npos) return false;
        const auto name = LowerAscii(field.substr(0, colon));
        if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) return false;
        const auto value = Trim(field.substr(colon + 1));
        for (const unsigned char c : value) if ((c < 32 && c != '\t') || c == 127) return false;
        if (!request.headers.emplace(name, value).second) return false;
    }
    if (request.headers.contains("transfer-encoding") || request.headers.contains("expect")) return false;
    const auto length = request.Header("content-length");
    if (request.post) return request.path == route && Length(length).has_value();
    return request.initial.empty() && (!request.headers.contains("content-length") || length == "0");
}

// A single leaf, never a path. UTF-8 is checked again during Win32 conversion.
inline std::optional<std::string> Leaf(std::string_view value) {
    if (value.empty() || value.size() > 720) return {};
    std::string decoded;
    for (std::size_t i = 0; i < value.size(); ++i) {
        auto c = static_cast<unsigned char>(value[i]);
        if (c == '%') {
            if (i + 2 >= value.size()) return {};
            const int a = Hex(value[++i]), b = Hex(value[++i]);
            if (a < 0 || b < 0) return {};
            c = static_cast<unsigned char>(a * 16 + b);
        }
        if (c < 32 || c == 127 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) return {};
        decoded.push_back(static_cast<char>(c));
    }
    if (decoded.size() > 240 || decoded.front() == ' ' || decoded.back() == ' ' || decoded.back() == '.') return {};
    std::string folded(decoded);
    for (auto& c : folded) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (folded.starts_with(temp_prefix)) return {};
    auto base = std::string_view(folded).substr(0, folded.find('.'));
    while (base.ends_with(' ')) base.remove_suffix(1);
    const auto suffix = base.size() > 3 ? base.substr(3) : std::string_view{};
    const bool numbered = !suffix.empty() && (suffix.find_first_not_of("0123456789") == std::string_view::npos ||
        suffix == "\xc2\xb9" || suffix == "\xc2\xb2" || suffix == "\xc2\xb3");
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" ||
        base == "conin$" || base == "conout$" || (numbered && (base.starts_with("com") || base.starts_with("lpt")))) return {};
    return decoded;
}

inline bool Token(std::string_view value) noexcept {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

} // namespace p2premote::lan_files
