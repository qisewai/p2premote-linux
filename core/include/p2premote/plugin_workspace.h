#pragma once

#include <p2premote/connection_options.h>
#include <p2premote/input_protocol.h>
#include <p2premote/overlay.h>

#include <deque>
#include <optional>
#include <string>
#include <utility>

namespace p2premote {

enum class AgentTool { system_info, screen_snapshot };
inline constexpr std::size_t agent_image_limit = 512 * 1024;

struct AgentSummary {
    std::string status;
    std::string snapshot;
    std::string image;
};

struct PluginMenuItem {
    unsigned id{};
    std::wstring label;
    std::optional<bool> checked;
    std::string plugin_id;
    std::string menu;
    std::wstring menu_title;
    std::wstring path;
    std::string section;
    int menu_order{50};
    int order{50};
    bool toolbar_button{};
};

struct PluginMetrics {
    IcePath route{};
    std::optional<double> rtt_ms;
    std::optional<double> loss;
    std::optional<std::uint32_t> download_bps;
    std::optional<std::uint32_t> upload_bps;
    std::optional<double> frame_wait_ms;
    std::string protocol;
    unsigned width{}, height{};
    double seconds{};
    std::uint64_t presented{};
};

enum class NoticeLevel { info, warning, error };

struct PluginNotice {
    std::wstring text{};
    std::string source{}, detail{};
    NoticeLevel level{NoticeLevel::info};
    bool toast{true};
};

class PluginNotices {
public:
    void push(PluginNotice notice) {
        if (pending_.size() == 500) pending_.pop_front();
        pending_.push_back(std::move(notice));
    }

    std::optional<PluginNotice> take() {
        if (pending_.empty()) return std::nullopt;
        auto notice = std::move(pending_.front());
        pending_.pop_front();
        return notice;
    }

private:
    std::deque<PluginNotice> pending_;
};

struct PluginAction {
    enum class Kind { notice, input, bitrate } kind{};
    PluginNotice notice;
    InputCommand input;
    VideoBitratePreset bitrate{VideoBitratePreset::automatic};
};

struct PluginUiCommand {
    std::uint32_t dialog_id{};
    std::string kind;
    std::string json;
};

struct PluginUiEvent {
    std::uint32_t dialog_id{};
    std::string control;
    std::string event;
    std::string json;
};

} // namespace p2premote
