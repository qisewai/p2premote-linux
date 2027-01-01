// All handlers run on the session worker. Only this fixed set can receive packets.
class SessionFeature {
public:
    SessionFeature(std::string id, PluginRuntime& runtime) : id_(std::move(id)), runtime_(runtime) {}
    virtual ~SessionFeature() {
        Capture(false);
        for (const auto& [id, callback] : menu_)
            runtime_.workspace.RemoveMenu(id);
    }
    const std::string& Id() const { return id_; }
    bool RequiresUnlocked() const {
        return runtime_.host && (id_ == "clipboard-sync" || id_ == "file-clipboard" || id_ == "keyboard-sync");
    }
    bool Active() const {
        return active_ && runtime_.Connected() && (!RequiresUnlocked() || runtime_.DesktopUnlocked());
    }
    void ConnectionChanged(bool active) {
        if (active_ == active)
            return;
        active_ = active;
        if (active)
            Start();
        else {
            for (const auto& [id, callback] : menu_)
                runtime_.workspace.RemoveMenu(id);
            menu_.clear();
            due_ = 0;
            Capture(false);
            Stop();
        }
    }
    void Receive(const PluginPacket& packet) {
        try {
            Message(packet.type, packet.payload);
        } catch (const std::exception& e) {
            Log(id_, "warning", e.what());
        }
    }
    void RunTimer(Tick now) {
        if (due_ && now >= due_) {
            due_ = 0;
            Timer(now);
        }
    }
    WaitTime Wait(Tick now) const { return !due_ ? no_timeout : due_ <= now ? 0 : static_cast<WaitTime>(due_ - now); }
    void Click(unsigned id) {
        if (auto i = menu_.find(id); i != menu_.end())
            i->second();
    }
    virtual bool HandleUiEvent(const PluginUiEvent&) { return false; }
    virtual void ClipboardChanged(std::string_view) {}
    virtual void ClipboardFilesChanged(const std::vector<LocalClipboardFile>&, std::string_view) {}
    virtual void ClipboardError(std::string_view) {}
    virtual void ClipboardRead(ClipboardReadRequest) {}
    virtual void ClipboardPublished(std::uint32_t) {}
    virtual void LockStateChanged() {}

protected:
    virtual void Message(std::string_view, std::string_view) {}
    virtual void Start() {}
    virtual void Stop() {}
    virtual void Timer(Tick) {}
    void After(unsigned ms) { due_ = TickMilliseconds() + ms; }
    bool Send(std::string_view type, std::string_view data = {}) {
        return Active() && runtime_.Send({id_, type, data});
    }
    void Warn(std::string_view msg, std::string_view detail = {}) {
        PluginAction action{};
        action.notice = {Utf8ToWide(msg).value_or(L""), id_, std::string(detail), NoticeLevel::warning, true};
        runtime_.workspace.Request(std::move(action));
    }
    unsigned Menu(std::wstring label, int order, std::function<void()> callback, std::string section = {},
                  std::wstring path = {}, std::optional<bool> checked = {}) {
        const auto id = runtime_.workspace.AddMenu({0,
                                                    std::move(label),
                                                    checked,
                                                    id_,
                                                    section.empty() ? "tools" : "input",
                                                    {},
                                                    std::move(path),
                                                    std::move(section),
                                                    50,
                                                    order});
        menu_.emplace(id, std::move(callback));
        return id;
    }
    void Capture(bool capture) {
        if (capture == capturing_)
            return;
        capturing_ = capture;
        if (capture)
            ++runtime_.workspace.lock_key_consumers;
        else
            --runtime_.workspace.lock_key_consumers;
    }
    PluginSettings& Settings() {
        if (!settings_) {
            auto path = runtime_.config_root;
            if (!path.empty())
                path /= id_ + (runtime_.host ? ".host.json" : ".viewer.json");
            settings_.emplace(std::move(path));
        }
        return *settings_;
    }
    const std::string id_;
    PluginRuntime& runtime_;
    Tick due_{};

private:
    std::optional<PluginSettings> settings_;
    bool active_{}, capturing_{};
    std::map<unsigned, std::function<void()>> menu_;
};

class TextClipboard final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;

private:
    bool ready_{}, manual_{}, seen_{};
    unsigned attempts_{};
    std::string last_, watch_;
    Tick deadline_{};
    std::uint32_t sequence_{};
    void Start() override {
        if (!runtime_.clipboard->Available())
            return;
        if (runtime_.host) {
            if (seen_)
                ready_ = Send("ready");
        } else {
            attempts_ = 0;
            Timer(0);
        }
    }
    void Stop() override {
        ready_ = manual_ = false;
        last_.clear();
        watch_.clear();
    }
    void Timer(Tick) override {
        if (attempts_++ < 12 && !ready_) {
            Send("hello");
            After(500);
        }
    }
    void ClipboardChanged(std::string_view text) override {
#if defined(_WIN32)
        if (TickMilliseconds() > deadline_)
            watch_.clear();
        if (!watch_.empty()) {
            if (GetClipboardSequenceNumber() != sequence_) {
                Send("text_result", watch_ + "\n" + std::string(text));
                watch_.clear();
            }
        } else if (manual_)
            Send("clipboard_changed");
#endif
        if (text.empty() || text.size() > 60 * 1024)
            last_.clear();
        else if (ready_ && text != last_ && Send("text", text))
            last_ = text;
    }
    void Message(std::string_view kind, std::string_view text) override {
        auto& clip = *runtime_.clipboard;
        if (!clip.Available())
            return;
        if (kind == "hello" && runtime_.host && text.empty()) {
            seen_ = true;
            ready_ = Send("ready") || ready_;
        } else if (kind == "ready" && !runtime_.host && !ready_ && text.empty()) {
            ready_ = true;
            due_ = 0;
            last_.clear();
            ClipboardChanged(clip.Text());
        } else if (kind == "unavailable" && !runtime_.host) {
            Stop();
            if (text == "desktop_locked")
                Start();
        } else if (kind == "text" && ready_ && !text.empty() && text.size() <= 60 * 1024) {
            if (text != clip.Text() && clip.SetText(text))
                last_ = text;
        }
#if defined(_WIN32)
        else if (runtime_.host && kind == "manual_hello" && text == "1") {
            manual_ = Send("manual_ready", "1");
            if (manual_)
                Send("copy_supported", "1");
        } else if (runtime_.host && manual_) {
            auto pos = text.find('\n');
            const auto id = text.substr(0, pos);
            std::uint32_t number{};
            if (id.empty() || id.size() > 10 || id.front() == '0')
                return;
            auto [ptr, ec] = std::from_chars(id.data(), id.data() + id.size(), number);
            if (ec != std::errc() || ptr != id.data() + id.size())
                return;
            auto prefix = std::string(id) + "\n";
            if (kind == "watch_copy" && pos == text.npos) {
                watch_.clear();
                sequence_ = GetClipboardSequenceNumber();
                if (sequence_ && Send("copy_armed", prefix)) {
                    watch_ = id;
                    deadline_ = TickMilliseconds() + 2000;
                } else
                    Send("text_error", prefix + "read_failed");
            } else if (kind == "read_text" && pos == text.npos) {
                watch_.clear();
                if (auto data = clip.ReadTextNow())
                    Send("text_result", prefix + std::string(*data));
                else
                    Send("text_error", prefix + "read_failed");
            } else if (kind == "write_text" && pos != text.npos) {
                watch_.clear();
                text.remove_prefix(pos + 1);
                if (!text.empty() && text.size() <= 60 * 1024 && clip.SetText(text, false))
                    Send("text_written", prefix);
                else
                    Send("text_error", prefix + "write_failed");
            }
        }
#endif
    }
};

class KeyboardSync final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;

private:
    unsigned menu_{};
    bool enabled_{}, ready_{}, seen_{};
    std::string last_;
    void Start() override {
        if (runtime_.host) {
            if (seen_)
                Send("ready");
            return;
        }
#if defined(_WIN32)
        auto v = Settings().Get(L"enabled");
        enabled_ = v && v.ValueType() == JsonValueType::Boolean && v.GetBoolean();
#else
        enabled_ = Settings().value("enabled").toBool();
#endif
        menu_ = Menu(
            L"同步键盘状态到远端", 10,
            [this] {
                enabled_ = !enabled_;
                ready_ = false;
                Capture(false);
                runtime_.workspace.CheckMenu(menu_, enabled_);
#if defined(_WIN32)
                bool saved = Settings().Set(L"enabled", JsonValue::CreateBooleanValue(enabled_));
#else
                bool saved = Settings().set("enabled", enabled_);
#endif
                if (!saved)
                    Warn("键盘同步设置仅在本次连接生效");
                LockStateChanged();
            },
            "sync", {}, enabled_);
        Timer(0);
    }
    void Stop() override {
        ready_ = false;
        last_.clear();
    }
    void Timer(Tick) override {
        LockStateChanged();
        After(750);
    }
    void LockStateChanged() override {
        if (runtime_.host || !enabled_)
            return;
        if (!ready_) {
            Send("hello");
            return;
        }
        auto locks = runtime_.workspace.ReadLockState();
#if defined(_WIN32)
        if (!locks)
            locks = std::pair{bool(GetKeyState(VK_CAPITAL) & 1), bool(GetKeyState(VK_NUMLOCK) & 1)};
#endif
        if (!locks)
            return;
        auto ime = ForegroundIme();
        std::string value{char('0' + locks->first), char('0' + locks->second), ime ? char('0' + *ime) : '-'};
        if (value != last_ && Send("state", value))
            last_ = value;
    }
    void Message(std::string_view type, std::string_view data) override {
        if (!runtime_.host) {
            if (enabled_ && type == "ready" && data.empty()) {
                last_.clear();
                ready_ = true;
                Capture(true);
                LockStateChanged();
            } else if (type == "unavailable") {
                ready_ = false;
                Capture(false);
            }
            return;
        }
        if (type == "hello" && data.empty()) {
            seen_ = true;
            last_.clear();
            Send("ready");
            return;
        }
        if (type != "state" || !seen_ || data.size() != 3 || data.substr(0, 2).find_first_not_of("01") != data.npos ||
            data.find_first_not_of("01-", 2) != data.npos)
            return;
        if (last_.empty())
            last_ = "---";
        for (unsigned i = 0; i < 2; ++i) {
            if (last_[i] == data[i])
                continue;
#if defined(_WIN32)
            bool ok = SetLockKey(i ? VK_NUMLOCK : VK_CAPITAL, data[i] == '1');
#else
            bool ok = setHostLockKey(i ? "num_lock" : "caps_lock", data[i] == '1');
#endif
            if (ok)
                last_[i] = data[i];
        }
        if (data[2] != '-')
            ForegroundIme(data[2] == '1');
    }
};

class Shortcuts final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;

private:
    void Start() override {
        auto add = [this](std::wstring label, int order, std::vector<std::uint16_t> keys) {
            Menu(
                label, order,
                [this, keys] {
                    InputCommand cmd{InputCommandKind::shortcut, keys};
                    if (!runtime_.workspace.Request({PluginAction::Kind::input, {}, std::move(cmd)}))
                        Warn("快捷键暂不可用");
                },
                "macros", L"快捷键");
        };
        add(L"远端切换窗口 (Alt+Tab)", 20, {0xa4, 9});
        add(L"远端任务管理器 (Ctrl+Shift+Esc)", 30, {0xa2, 0xa0, 27});
        add(L"远端安全选项 (Ctrl+Alt+Del)", 40, {0xa2, 0xa4, 46});
        add(L"锁定远端 (Win+L)", 50, {0x5b, 'L'});
        Menu(
            L"输入文本模板", 60,
            [this] {
                std::string text = "您好，已收到。";
#if defined(_WIN32)
                auto v = Settings().Get(L"template");
                if (v && v.ValueType() == JsonValueType::String)
                    text = winrt::to_string(v.GetString());
#else
                text = Settings().value("template").toString(QString::fromStdString(text)).toStdString();
#endif
                if (auto wide = UiText(text, input_text_limit)) {
                    InputCommand cmd{InputCommandKind::text, {wide->begin(), wide->end()}};
                    runtime_.workspace.Request({PluginAction::Kind::input, {}, std::move(cmd)});
                } else
                    Warn("文本模板为空或超出长度限制");
            },
            "macros");
    }
};
class ForwardMenu final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;
    void Start() override {
        if (!runtime_.host)
            Menu(L"端口转发…", 20, [this] { runtime_.workspace.PushUiCommand({0, "port_forward", "{}"}); });
    }
};
#include "native_overlay.inc"
#include "native_clipboard.inc"
#include "native_transfer.inc"
