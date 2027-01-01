// The Qt dialog owns presentation. The worker alone owns file handles, sequence
// numbers and flow control, including when the interactive desktop locks.
class FileTransfer final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;

private:
    static constexpr unsigned chunk = 56 * 1024, max_jobs = 2000;
    enum class Step { idle, mkdir, scan, opening, sending, receiving, finishing };
    struct Job {
        std::string local, remote, name;
        bool upload{}, directory{};
        unsigned depth{}, qid{};
        std::uint64_t size{};
    };
    std::deque<Job> queue_;
    std::deque<Json> history_;
    std::map<std::string, bool> remote_entries_;
    Job job_;
    TransferFile file_;
    Step step_{Step::idle};
    std::string local_, remote_, pending_;
    unsigned serial_{}, browse_{}, mkdir_{}, dialog_{}, transfer_id_{}, next_{}, acked_{}, budget_{};
    bool ready_{}, upload_{};
    Tick deadline_{}, started_{}, ui_at_{}, retry_{}, pace_at_{}, sample_at_{};
    std::uint64_t total_{}, done_{};
    unsigned window_{32}, rate_{}, retries_{};
    double baseline_{};
    bool Sending() const { return upload_ != runtime_.host; }
    bool Busy() const { return step_ != Step::idle; }
    bool Post(std::string_view kind, const Json& msg) { return Send(kind, msg.dump()); }
    void Patch(const Json& patch) {
        if (dialog_)
            runtime_.workspace.PushUiCommand({dialog_, "update", patch.dump()});
    }
    void Status(std::string_view msg) { Patch({{"status_label", {{"text", msg}}}}); }
    static Json Roots() {
        Json roots = Json::array(), home = Json::object();
#if defined(_WIN32)
        auto known = [](REFKNOWNFOLDERID id) {
            PWSTR raw{};
            if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) || !raw)
                return std::string{};
            std::wstring wide(raw);
            CoTaskMemFree(raw);
            return WideToUtf8(wide);
        };
        home = {{"home", known(FOLDERID_Profile)},
                {"desktop", known(FOLDERID_Desktop)},
                { "downloads",
                  known(FOLDERID_Downloads) }};
        DWORD drives = GetLogicalDrives();
        for (unsigned i = 0; i < 26; ++i)
            if (drives & (1u << i)) {
                auto drive = std::string(1, char('A' + i)) + ":\\";
                if (GetDriveTypeA(drive.c_str()) != DRIVE_REMOTE)
                    roots.push_back({{"name", drive}, { "path", drive }});
            }
#else
        for (auto [key, location] :
             {std::pair{"home", QStandardPaths::HomeLocation}, std::pair{"desktop", QStandardPaths::DesktopLocation},
              std::pair{"downloads", QStandardPaths::DownloadLocation}}) {
            auto path = QStandardPaths::writableLocation(location);
            if (QDir(path).exists())
                home[key] = path.toStdString();
        }
        roots.push_back({{"name", "/"}, {"path", "/"}});
#endif
        return {{"roots", roots}, {"home", home}};
    }
    static std::string DefaultDir(const Json& roots) {
        for (auto key : {"desktop", "home"}) {
            auto path = roots.at("home").value(key, "");
            if (!path.empty())
                return path;
        }
        return roots.at("roots").at(0).at("path");
    }
    static Json Quick(const Json& roots) {
        auto items = Json::array();
        for (auto [key, label] :
             {std::pair{"desktop", "桌面"}, std::pair{"downloads", "下载"}, std::pair{"home", "主目录"}}) {
            auto path = roots.at("home").value(key, "");
            if (!path.empty())
                items.push_back({{"label", label}, {"kind", key}, {"value", path}});
        }
        for (auto& drive : roots.at("roots"))
            items.push_back({{"label", drive.at("name")}, {"kind", "drive"}, {"value", drive.at("path")}});
        return items;
    }
    static std::string JoinRemote(const std::string& dir, const std::string& name) {
        if (!ValidLeafName(name) || dir.empty())
            throw std::runtime_error("文件名无效");
        return dir + (dir.ends_with('/') || dir.ends_with('\\') ? "" : dir.front() == '/' ? "/" : "\\") + name;
    }
    static void MakeDir(const std::string& dir, const std::string& name) {
        auto path = CheckedPath(ChildPath(dir, name));
        if (!PlainEntry(path.parent_path(), true))
            throw std::runtime_error("目录不可用");
#if defined(_WIN32)
        if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            throw std::runtime_error("创建目录失败");
#else
        DirectoryHandle parent(path.parent_path());
        if (parent.get() < 0 || (mkdirat(parent.get(), name.c_str(), 0755) && errno != EEXIST))
            throw std::runtime_error("创建目录失败");
#endif
        if (!PlainEntry(path, true))
            throw std::runtime_error("目标不是普通目录");
    }
    Json List(const std::string& dir) {
        auto path = CheckedPath(dir);
        if (path.has_relative_path() && path.filename().empty())
            path = path.parent_path();
        if (!PlainEntry(path, true))
            throw std::runtime_error("目录不可用");
        auto entries = Json::array();
        bool truncated = false;
        size_t bytes = 0;
        for (auto& e : std::filesystem::directory_iterator(path)) {
            if (!Active())
                throw std::runtime_error("连接已断开");
            std::error_code ec;
            auto st = e.symlink_status(ec);
            bool folder = std::filesystem::is_directory(st);
            if (ec || (!folder && !std::filesystem::is_regular_file(st)))
                continue;
#if defined(_WIN32)
            if (!IsPlainPath(e.path(), folder))
                continue;
#endif
            auto name = PathText(e.path().filename());
            if (!Utf8ToWide(name))
                continue;
            auto size = folder ? 0 : e.file_size(ec);
            if (ec)
                continue;
            auto time = e.last_write_time(ec);
            auto stamp =
                ec ? 0
                   : std::chrono::system_clock::to_time_t(
                         std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                             time - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now()));
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &stamp);
#else
            localtime_r(&stamp, &tm);
#endif
            char date[32]{};
            std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &tm);
            Json row = {{"name", name}, {"is_dir", folder}, {"size", size}, {"mtime", stamp}, {"mtime_text", date}};
            bytes += row.dump().size() + 1;
            if (entries.size() >= max_fs_list_entries || bytes > (runtime_.host ? 54000 : 110000)) {
                truncated = true;
                break;
            }
            entries.push_back(std::move(row));
        }
        auto parent = path.parent_path();
        return {{"ok", true},
                {"path", PathText(path)},
                {"parent", path == parent ? "" : PathText(parent)},
                {"truncated", truncated},
                {"entries", entries}};
    }
    void ShowList(bool remote, const Json& list) {
        const std::string side = remote ? "remote" : "local";
        auto& dir = remote ? remote_ : local_;
        dir = list.at("path").get<std::string>();
        if (remote)
            remote_entries_.clear();
        auto rows = Json::array();
        for (auto& e : list.at("entries")) {
            const auto name = e.at("name").get<std::string>();
            const bool folder = e.at("is_dir");
            if (remote)
                remote_entries_[name] = folder;
            auto size = e.value("size", std::uint64_t{});
            rows.push_back({{"id", name},
                            {"icon", folder ? "dir" : "file"},
                            {"is_dir", folder},
                            {"size", size},
                            {"mtime", e.value("mtime", std::int64_t{})},
                            {"cells", Json::array({name, folder ? "文件夹" : std::to_string(size) + " B",
                                                   e.value("mtime_text", "")})}});
        }
        auto parent = list.value("parent", "");
        Patch(
            {{side + "_pane", {{"path", dir}, {"parent", parent}, {"loading", false}, {"ready", true}, {"error", ""}}},
             {side + "_up", {{"enabled", !parent.empty()}}},
             {side + "_table", {{"rows", rows}}},
             {side + "_info",
              {{"text", std::to_string(rows.size()) + " 项" + (list.value("truncated", false) ? "（已截断）" : "")}}}});
    }
    void Browse(std::string path) {
        if (!ready_) {
            Hello();
            return;
        }
        browse_ = ++serial_;
        Post("list_req", {{"req", browse_}, {"path", path}});
        retry_ = TickMilliseconds() + 8000;
        After(50);
    }
    void Hello() {
        ready_ = false;
        retries_ = 0;
        retry_ = TickMilliseconds() + 500;
        Send("hello", "1");
        After(50);
    }
    void Open() {
        if (dialog_) {
            if (!ready_)
                Hello();
            Patch({{"activate", true}});
            return;
        }
        auto roots = Roots();
        local_ = DefaultDir(roots);
        remote_.clear();
        remote_entries_.clear();
        dialog_ = runtime_.workspace.NextDialogId();
        runtime_.workspace.PushUiCommand({dialog_, "open",
                                          Json{{"file_transfer", true},
                                               {"title", "文件传输 · P2P Remote"},
                                               {"local_quick", Quick(roots)},
                                               {"local_dir", local_},
                                               {"width", 1120},
                                               {"height", 700}}
                                              .dump()});
        try {
            ShowList(false, List(local_));
        } catch (...) {
            Status("本机目录不可用，请选择其他路径");
        }
        Hello();
    }
    void Start() override {
        if (runtime_.host)
            Send("ready", "1");
        else
            Menu(L"文件传输…", 10, [this] { Open(); });
    }
    void Reset() {
        file_.Close();
        pending_.clear();
        step_ = Step::idle;
        done_ = total_ = next_ = acked_ = 0;
        pace_at_ = 0;
    }
    void Stop() override {
        Reset();
        queue_.clear();
        if (dialog_)
            runtime_.workspace.PushUiCommand({dialog_, "close", "{}"});
        dialog_ = 0;
    }
    void State() {
        if (!dialog_)
            return;
        auto q = Json::array();
        for (const auto& j : queue_) {
            if (q.size() >= 200)
                break;
            q.push_back({{"id", j.qid},
                         {"dir", j.upload ? "upload" : "download"},
                         {"name", j.name},
                         {"kind", j.directory && j.upload ? "mkdir_remote" : "file"},
                         {"size", j.size}});
        }
        Json current = false;
        if (Busy()) {
            auto bps = done_ * 1000.0 / std::max<Tick>(50, TickMilliseconds() - started_);
            current = {{"id", transfer_id_},
                       {"qid", job_.qid},
                       {"dir", upload_ ? "upload" : "download"},
                       {"name", job_.name},
                       {"done", done_},
                       {"total", total_},
                       {"percent", total_ ? int(100.0 * done_ / total_) : 0},
                       {"bps", bps},
                       {"eta_sec", bps > 1024 ? (total_ - done_) / bps : -1}};
        }
        Patch({{"transfer_state",
                {{"busy", Busy() || !queue_.empty()},
                 {"scanning", step_ == Step::scan},
                 {"pacing", rate_ > 0},
                 {"queue", q},
                 {"queue_total", queue_.size()},
                 {"history", history_},
                 {"active", current}}}});
        ui_at_ = TickMilliseconds() + 150;
    }
    void Finish(bool ok, std::string reason) {
        if (runtime_.host) {
            Reset();
            return;
        }
        history_.push_front({{"id", job_.qid},
                             {"name", job_.name},
                             {"dir", upload_ ? "upload" : "download"},
                             {"size", total_},
                             {"ok", ok},
                             {"message", reason}});
        if (history_.size() > 20)
            history_.pop_back();
        Reset();
        Status(reason);
        State();
        if (queue_.empty()) {
            budget_ = 0;
            if (ready_ && upload_)
                Browse(remote_);
            if (!upload_)
                try {
                    ShowList(false, List(local_));
                } catch (...) {
                    Status("刷新本机目录失败");
                }
        } else
            After(1);
    }
    void Abort(std::string reason, bool all = false) {
        if (all) {
            queue_.clear();
            budget_ = 0;
        }
        if (!Busy()) {
            Status(reason);
            State();
            return;
        }
        if (runtime_.host)
            Post(upload_ ? "up_err" : "dn_err", {{"id", transfer_id_}, {"err", reason}});
        else
            Post(upload_ ? "up_cancel" : "dn_cancel", {{"id", transfer_id_}});
        Finish(false, reason);
    }
    void Enqueue(Job item, bool front = false) {
        if (item.depth > 16 || ++budget_ > max_jobs || !ValidLeafName(item.name))
            throw std::runtime_error("文件名无效或批量传输超出限制");
        item.qid = ++serial_;
        if (front)
            queue_.push_front(std::move(item));
        else
            queue_.push_back(std::move(item));
    }
    void Next() {
        if (queue_.empty() || Busy())
            return;
        job_ = std::move(queue_.front());
        queue_.pop_front();
        transfer_id_ = ++serial_;
        upload_ = job_.upload;
        step_ = Step::opening;
        started_ = TickMilliseconds();
        deadline_ = started_ + 30000;
        auto& j = job_;
        Json msg = {{"id", transfer_id_}, {"dir", j.remote}, {"name", j.name}, {"win", window_}, {"pace", rate_}};
        if (j.directory) {
            msg["req"] = transfer_id_;
            if (upload_) {
                step_ = Step::mkdir;
                Post("mkdir_req", msg);
            } else {
                step_ = Step::scan;
                MakeDir(j.local, j.name);
                msg["path"] = JoinRemote(j.remote, j.name);
                Post("list_req", msg);
            }
        } else if (upload_) {
            file_.OpenRead(ChildPath(j.local, j.name));
            total_ = file_.size;
            msg["size"] = total_;
            Post("up_open", msg);
        } else {
            file_.OpenWrite(ChildPath(j.local, j.name));
            Post("dn_open", msg);
        }
        State();
    }
    void Expand(const Json& list) {
        if (!list.value("ok", false) || list.value("truncated", false))
            throw std::runtime_error("目录读取失败或清单不完整");
        auto local = ChildPath(job_.local, job_.name);
        auto remote = JoinRemote(job_.remote, job_.name);
        for (auto& e : list.at("entries"))
            Enqueue({local, remote, e.at("name"), upload_, e.at("is_dir"), job_.depth + 1, 0,
                     e.value("size", std::uint64_t{})},
                    true);
        Finish(true, "目录已创建");
    }
    bool HandleUiEvent(const PluginUiEvent& event) override {
        if (!dialog_ || event.dialog_id != dialog_ || runtime_.host)
            return false;
        try {
            const auto& c = event.control;
            if (event.event == "close" || event.event == "closed") {
                dialog_ = 0;
                Abort("已关闭", true);
                return true;
            }
            auto data = ParseJson(event.json);
            auto text = data.value("text", "");
            if (c == "local_path" || c == "local_refresh")
                ShowList(false, List(text.empty() ? local_ : text));
            else if (c == "remote_path" || c == "remote_refresh")
                Browse(text.empty() ? remote_ : text);
            else if (c == "local_mkdir") {
                MakeDir(local_, text);
                ShowList(false, List(local_));
            } else if (c == "remote_mkdir") {
                mkdir_ = ++serial_;
                Post("mkdir_req", {{"dir", remote_}, {"name", text}, {"req", mkdir_}});
            } else if (c == "cancel_btn")
                Abort("已取消", true);
            else if (c == "history_clear") {
                history_.clear();
                State();
            } else if (c == "queue_remove") {
                std::erase_if(queue_, [&](auto& j) { return j.qid == data.at("id"); });
                State();
            } else if (c == "upload_btn" || c == "upload_paths" || c == "download_btn") {
                if (!ready_ || remote_.empty())
                    throw std::runtime_error("远端目录尚未就绪");
                bool drop = c == "upload_paths", up = c != "download_btn";
                auto& names = drop ? data.at("paths") : data.at("values").at(up ? "local_table" : "remote_table");
                for (auto& name : names) {
                    auto leaf = name.get<std::string>();
                    if (up) {
                        auto path = CheckedPath(drop ? leaf : ChildPath(local_, leaf));
                        bool dir = std::filesystem::is_directory(path);
                        if (!PlainEntry(path, dir))
                            throw std::runtime_error("源路径不可用");
                        Enqueue({PathText(path.parent_path()), remote_, PathText(path.filename()), true, dir});
                    } else
                        Enqueue({local_, remote_, leaf, false, remote_entries_.at(leaf)});
                }
                After(1);
                State();
            }
        } catch (const std::exception& e) {
            if (!queue_.empty())
                After(1);
            Status(e.what());
        }
        return true;
    }
    void Tune(const Json& msg) {
        window_ = std::clamp(msg.value("win", 32), 4, 32);
        rate_ = std::clamp(msg.value("pace", 0), 0, 80 * 1024 * 1024);
    }
    void Adapt(Tick now) {
        if (runtime_.host || now < sample_at_)
            return;
        sample_at_ = now + 500;
        auto m = runtime_.workspace.ReadMetrics();
        double rtt = m.rtt_ms.value_or(0), loss = m.loss.value_or(0);
        if (rtt && (!baseline_ || rtt < baseline_))
            baseline_ = rtt;
        if (loss >= .01 || rtt > baseline_ + 60) {
            window_ = std::max(4u, window_ / 2);
            rate_ = std::max(256u * 1024, (rate_ ? rate_ : 8u * 1024 * 1024) / (loss >= .03 ? 4 : 2));
        } else if (loss < .003 && rtt <= baseline_ + 35) {
            window_ = std::min(32u, window_ + 2);
            rate_ += rate_ / 4;
            if (rate_ >= 80 * 1024 * 1024)
                rate_ = 0;
        }
        if (!upload_ && step_ == Step::receiving)
            Post("dn_pace", {{"id", transfer_id_}, {"win", window_}, {"pace", rate_}});
    }
    void Pump(Tick now) {
        // Keep a rejected frame intact until the transport accepts it.
        while (Active() && next_ - acked_ < window_ && done_ < total_ && now >= pace_at_) {
            if (pending_.empty()) {
                auto bytes = file_.Read(static_cast<size_t>(std::min<std::uint64_t>(chunk, total_ - done_)));
                if (bytes.empty())
                    throw std::runtime_error("源文件读取失败");
                pending_ = PackId(transfer_id_) + PackId(next_) + bytes;
            }
            if (!Send(upload_ ? "up_data" : "dn_data", pending_)) {
                After(10);
                return;
            }
            auto count = pending_.size() - 8;
            done_ += count;
            ++next_;
            pending_.clear();
            if (rate_)
                pace_at_ = now + count * 1000 / rate_;
        }
        if (done_ == total_ && next_ == acked_) {
            auto hash = file_.Digest();
            if (hash.size() != 64)
                throw std::runtime_error("无法计算文件校验值");
            if (!Post(upload_ ? "up_end" : "dn_end", {{"id", transfer_id_}, {"bytes", total_}, {"sha256", hash}})) {
                After(10);
                return;
            }
            if (runtime_.host)
                Reset();
            else
                step_ = Step::finishing;
        }
    }
    void Timer(Tick now) override {
        try {
            if (dialog_ && retry_ && now >= retry_) {
                if (!ready_ && ++retries_ < 12) {
                    Send("hello", "1");
                    retry_ = now + 500;
                } else {
                    retry_ = 0;
                    Patch({{"file_transfer_error", "远端目录请求超时，请刷新重试"}});
                }
            }
            if (!Busy())
                Next();
            if (Busy()) {
                if (now >= deadline_)
                    throw std::runtime_error("传输超时");
                Adapt(now);
                if (step_ == Step::sending)
                    Pump(now);
                if (dialog_ && now >= ui_at_)
                    State();
            }
        } catch (const std::exception& e) {
            Abort(e.what(), true);
        }
        if (Busy() || !queue_.empty() || (dialog_ && retry_))
            After(step_ == Step::sending ? 5 : 100);
    }
    void ReceiveData(std::string_view data) {
        if (step_ != Step::receiving || data.size() <= 8 || Unpack(data) != transfer_id_)
            return;
        auto seq = Unpack(data, 4);
        data.remove_prefix(8);
        if (seq != next_ || data.size() > chunk || data.size() > total_ - done_)
            throw std::runtime_error("文件分片错误");
        file_.Write(data);
        ++next_;
        done_ += data.size();
        deadline_ = TickMilliseconds() + 30000;
        if (next_ % 4 == 0 || data.size() < chunk || done_ == total_)
            Post(upload_ ? "up_ack" : "dn_ack",
                 {{"id", transfer_id_}, {"seq", seq}, {"win", window_}, {"pace", rate_}});
    }
    void HandleHost(std::string_view kind, const Json& msg) {
        if (kind == "roots_req") {
            Post("roots_res", Roots());
            return;
        }
        if (kind == "list_req" || kind == "mkdir_req") {
            Json result;
            try {
                if (kind == "list_req")
                    result = List(msg.contains("child")
                                      ? ChildPath(msg.at("dir").get<std::string>(), msg.at("child").get<std::string>())
                                      : msg.at("path").get<std::string>());
                else {
                    std::string dir = msg.at("dir"), name = msg.at("name");
                    MakeDir(dir, name);
                    result = {{"ok", true}, {"path", ChildPath(dir, name)}};
                }
            } catch (const std::exception& e) {
                result = {{"ok", false}, {"err", e.what()}};
            }
            result["req"] = msg.at("req");
            Post(kind == "list_req" ? "list_res" : "mkdir_res", result);
        } else if (kind == "up_open" || kind == "dn_open") {
            Reset();
            transfer_id_ = msg.at("id");
            upload_ = kind == "up_open";
            step_ = Step::opening;
            auto dir = msg.at("dir").get<std::string>();
            auto path = ChildPath(dir, msg.at("name").get<std::string>());
            if (!PlainEntry(CheckedPath(dir), true))
                throw std::runtime_error("目录不可用");
            if (upload_) {
                total_ = msg.at("size");
                file_.OpenWrite(path);
                step_ = Step::receiving;
                Post("up_ok", {{"id", transfer_id_}});
            } else {
                file_.OpenRead(path);
                total_ = file_.size;
                Tune(msg);
                step_ = Step::sending;
                Post("dn_meta", {{"id", transfer_id_}, {"size", total_}});
            }
            deadline_ = TickMilliseconds() + 30000;
            After(1);
        } else if (Busy() && msg.value("id", 0u) == transfer_id_) {
            if (kind == "up_cancel" || kind == "dn_cancel")
                Reset();
            else if (kind == "dn_pace")
                Tune(msg);
        }
    }
    void HandleViewer(std::string_view kind, const Json& msg) {
        if (!dialog_ || !ready_)
            return;
        if (kind == "roots_res") {
            Patch({{"remote_quick", {{"items", Quick(msg)}}}});
            Browse(DefaultDir(msg));
        } else if (kind == "list_res" || kind == "mkdir_res") {
            unsigned req = msg.at("req");
            if (Busy() && req == transfer_id_ && (step_ == Step::scan || step_ == Step::mkdir)) {
                if (!msg.value("ok", false))
                    throw std::runtime_error(msg.value("err", "远端目录无法访问"));
                if (step_ == Step::scan && kind == "list_res")
                    Expand(msg);
                else if (step_ == Step::mkdir && kind == "mkdir_res")
                    Expand(List(ChildPath(job_.local, job_.name)));
            } else if (kind == "list_res" && req == browse_) {
                retry_ = browse_ = 0;
                if (msg.value("ok", false))
                    ShowList(true, msg);
                else
                    Status(msg.value("err", "目录读取失败"));
            } else if (kind == "mkdir_res" && req == mkdir_) {
                if (msg.value("ok", false))
                    Browse(remote_);
                else
                    Status(msg.value("err", "创建目录失败"));
            }
        } else if (Busy() && msg.value("id", 0u) == transfer_id_) {
            if (kind == "up_err" || kind == "dn_err")
                Finish(false, msg.value("err", "远端传输失败"));
            else if (kind == "up_ok" && upload_ && step_ == Step::opening) {
                step_ = Step::sending;
                After(1);
            } else if (kind == "up_done" && step_ == Step::finishing)
                Finish(true, "上传完成");
            else if (kind == "dn_meta" && !upload_ && step_ == Step::opening) {
                total_ = msg.at("size");
                step_ = Step::receiving;
            }
        }
    }
    void Message(std::string_view kind, std::string_view data) override {
        if (runtime_.host && kind == "hello" && data == "1") {
            Send("ready", "1");
            return;
        }
        if (!runtime_.host && kind == "ready" && dialog_ && !ready_) {
            ready_ = true;
            retry_ = TickMilliseconds() + 8000;
            Send("roots_req", "{}");
            After(50);
            return;
        }
        if (!runtime_.host && kind == "unavailable") {
            const auto reason = data == "no_user_logged_in" ? "远端当前无人登录桌面"
                                : data == "desktop_locked"  ? "远端桌面已锁屏"
                                : data == "plugin_disabled" ? "远端用户已停用文件传输"
                                : data == "user_logged_out" ? "远端用户已注销"
                                                            : "远端用户态服务暂不可用";
            ready_ = false;
            retry_ = 0;
            Abort(reason, true);
            Patch({{"file_transfer_error", reason}});
            return;
        }
        try {
            if (kind == "up_data" || kind == "dn_data") {
                if ((kind == "up_data") == runtime_.host)
                    ReceiveData(data);
                return;
            }
            auto msg = ParseJson(data);
            if (!msg.is_object())
                return;
            if (Busy() && msg.value("id", 0u) == transfer_id_) {
                if (step_ == Step::sending && kind == (upload_ ? "up_ack" : "dn_ack")) {
                    auto seq = msg.at("seq").get<unsigned>();
                    if (seq >= next_ || seq < acked_)
                        return;
                    acked_ = seq + 1;
                    deadline_ = TickMilliseconds() + 30000;
                    if (runtime_.host)
                        Tune(msg);
                    After(1);
                    return;
                }
                if (step_ == Step::receiving && kind == (upload_ ? "up_end" : "dn_end")) {
                    auto hash = file_.Digest();
                    if (done_ != total_ || hash.size() != 64 || hash != msg.value("sha256", ""))
                        throw std::runtime_error("文件大小或 SHA-256 校验失败");
                    file_.Commit();
                    if (runtime_.host)
                        Post("up_done", {{"id", transfer_id_}});
                    Finish(true, "下载完成");
                    return;
                }
            }
            if (runtime_.host)
                HandleHost(kind, msg);
            else
                HandleViewer(kind, msg);
        } catch (const std::exception& e) {
            Abort(e.what(), true);
        }
    }
};
