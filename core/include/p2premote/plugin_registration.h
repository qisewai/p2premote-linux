#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace p2premote {

enum class PluginRegistration { installed, disabled, removed };

inline constexpr char retired_stopwatch_plugin[] = "session-stopwatch";
inline constexpr char retired_agent_plugin[] = "ai-agent";
inline constexpr char retired_remote_terminal_plugin[] = "remote-terminal";

inline std::filesystem::path PluginRegistrationFile(const std::filesystem::path& root, std::string_view id) {
    return root / (std::string(id) + ".registration");
}

inline PluginRegistration ReadPluginRegistration(const std::filesystem::path& root, std::string_view id) {
    // In-place upgrades may leave the retired bitrate controller on disk.
    if (id == "adaptive-quality") return PluginRegistration::removed;
    if (id == retired_stopwatch_plugin || id == retired_remote_terminal_plugin || id == retired_agent_plugin) {
        return PluginRegistration::removed;
    }
    if (root.empty()) return PluginRegistration::installed;
    const auto path = PluginRegistrationFile(root, id);
    std::error_code error;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) {
        return PluginRegistration::installed;
    }
    std::ifstream file(path, std::ios::binary);
    char buffer[9]{};
    file.read(buffer, sizeof(buffer));
    const std::string_view value(buffer, static_cast<std::size_t>(file.gcount()));
    if (value == "disabled") return PluginRegistration::disabled;
    if (value == "removed") return PluginRegistration::removed;
    return PluginRegistration::installed;
}

} // namespace p2premote
