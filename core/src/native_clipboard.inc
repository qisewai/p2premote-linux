class FileSharing final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;

private:
    struct Source {
        std::string path;
        std::uint64_t size;
        std::int64_t stamp;
        bool directory;
    };
    std::vector<Source> sources_;
    std::string offer_, pending_, read_;
    std::uint32_t serial_{}, advertised_{}, remote_{}, last_request_{}, out_{}, sent_{}, total_{};
    TransferFile source_;
    ClipboardReadRequest request_{};
    unsigned received_{}, attempts_{};
    bool ready_{}, peer_{};
    Tick hello_{}, send_by_{}, receive_by_{};
    std::map<std::string, Tick> notices_;
    static constexpr unsigned window = 24 * 56 * 1024;
    void Report(std::string_view code, bool peer = false) {
        static const std::map<std::string_view, std::string_view> errors{
            {"external_files", "剪贴板只有虚拟文件。请先保存到本地，或暂停其他远控软件的剪贴板同步后重新复制。"},
            {"file_list_unreadable", "无法读取复制的文件清单。请检查文件是否可访问，或减少文件数量后重试。"},
            {"clipboard_busy", "写入剪贴板超时。请关闭正在占用剪贴板的应用，再重新复制。"},
            {"clipboard_changed", "剪贴板内容在同步时已变更，请重新复制文件。"},
            {"publish_failed", "无法写入文件剪贴板，请重新复制文件。"},
            {"manifest_invalid", "无法识别收到的文件清单，请重新复制文件。"},
            {"clipboard_too_large", "文件剪贴板内容超出上限。请使用远程工具里的文件传输。"},
            {"cache_unavailable", "无法暂存收到的文件。请检查本机临时目录和可用空间，或使用文件传输。"},
            {"mount_unavailable", "无法挂载虚拟文件剪贴板，请检查本机 FUSE (/dev/fuse) 是否可用。"},
            {"peer_unavailable", "对端文件剪贴板未就绪。请确认两端已启用文件剪贴板后重试。"},
            {"selection_expired", "复制的文件已失效，请重新复制后再粘贴。"},
            {"source_unavailable", "源文件已变更或无法读取，请重新复制后再粘贴。"},
            {"transfer_timeout", "读取文件超时。请检查远程连接，再重新粘贴。"},
            {"transfer_invalid", "文件传输数据不完整，请重新复制后再粘贴。"}};
        auto found = errors.find(code);
        if (found == errors.end())
            return;
        auto& next = notices_[std::string(peer ? "peer:" : "local:") + std::string(code)];
        auto now = TickMilliseconds();
        if (now < next)
            return;
        if (runtime_.host) {
            if (!ready_ || !Send("problem", code))
                return;
        } else {
            PluginAction action{};
            auto msg = std::string(peer ? "被控端文件剪贴板：" : "本机文件剪贴板：") + std::string(found->second);
            action.notice = {*Utf8ToWide(msg), id_, std::string(code),
                             code == "peer_unavailable" ? NoticeLevel::warning : NoticeLevel::error, true};
            runtime_.workspace.Request(std::move(action));
        }
        next = now + 8000;
    }
    void Start() override {
        if (!runtime_.file_clipboard || !runtime_.file_clipboard->Available())
            return;
        if (!runtime_.host) {
            attempts_ = 0;
            hello_ = 0;
            Timer(TickMilliseconds());
        } else if (peer_)
            ready_ = Send("ready", "2");
    }
    void CloseSource() {
        source_.Close();
        out_ = 0;
        pending_.clear();
    }
    void Cancel(bool notify) {
        if (!request_.id)
            return;
        if (notify)
            Send("cancel", PackId(request_.id));
        if (runtime_.file_clipboard)
            runtime_.file_clipboard->Reply(request_.id, std::nullopt);
        request_ = {};
        read_.clear();
    }
    void Stop() override {
        Cancel(false);
        CloseSource();
        ready_ = false;
        advertised_ = remote_ = 0;
        offer_.clear();
        sources_.clear();
    }
    void Collect(const std::string& name, const std::filesystem::path& path, Json& entries, unsigned depth = 0) {
        if (depth > 64 || sources_.size() >= max_clipboard_files || name.size() >= 1040)
            throw std::runtime_error("limit");
        const auto status = std::filesystem::symlink_status(path);
        bool dir = std::filesystem::is_directory(status);
        if ((!dir && !std::filesystem::is_regular_file(status)) || !PlainEntry(path, dir))
            return;
        Source item{PathText(path), 0, 0, dir};
        if (!dir) {
            TransferFile file;
            file.OpenRead(item.path);
            item.size = file.size;
            item.stamp = file.stamp;
        }
        entries.push_back(Json::array({name, item.size, dir}));
        sources_.push_back(item);
        if (!dir)
            return;

        // The receiver requests bytes by manifest index. Assign indices in the same
        // directories-first order on every filesystem, keeping the user's root order.
        struct Child {
            std::filesystem::path path;
            bool directory;
        };
        std::vector<Child> children;
        for (const auto& child : std::filesystem::directory_iterator(path)) {
            if (!Active())
                throw std::runtime_error("stopped");
            const auto type = child.symlink_status().type();
            if (type != std::filesystem::file_type::regular && type != std::filesystem::file_type::directory)
                continue;
            if (children.size() >= max_clipboard_files - sources_.size())
                throw std::runtime_error("limit");
            children.push_back({child.path(), type == std::filesystem::file_type::directory});
        }
        std::ranges::sort(children, [](const Child& a, const Child& b) {
            if (a.directory != b.directory)
                return a.directory;
            return a.path.native() < b.path.native();
        });
        for (const auto& child : children) {
            if (!Active())
                throw std::runtime_error("stopped");
            Collect(name + "\\" + PathText(child.path.filename()), child.path, entries, depth + 1);
        }
    }
    void Advertise() {
        if (!ready_)
            return;
        if (!offer_.empty() && advertised_ != serial_) {
            if (Send("offer", offer_))
                advertised_ = serial_;
            else
                After(50);
        } else if (offer_.empty() && advertised_) {
            if (Send("clear", PackId(advertised_)))
                advertised_ = 0;
            else
                After(50);
        }
    }
    void ClipboardFilesChanged(const std::vector<LocalClipboardFile>& files, std::string_view issue) override {
        CloseSource();
        sources_.clear();
        offer_.clear();
        try {
            Json entries = Json::array();
            for (auto& f : files)
                Collect(f.name, CheckedPath(f.path), entries);
            if (!entries.empty()) {
                auto payload = Json{{"id", ++serial_}, {"files", entries}}.dump();
                if (payload.size() <= 60 * 1024)
                    offer_ = std::move(payload);
            }
        } catch (...) {
            sources_.clear();
        }
        if (!issue.empty())
            Report(issue);
        else if (!files.empty() && offer_.empty())
            Report("file_list_unreadable");
        Advertise();
    }
    void ClipboardPublished(std::uint32_t id) override {
        if (ready_ && id == remote_)
            Send("published", PackId(id));
    }
    void ClipboardRead(ClipboardReadRequest req) override {
        Cancel(true);
        request_ = req;
        if (!ready_ || req.offer != remote_) {
            Cancel(false);
            Report("selection_expired");
            return;
        }
        received_ = 0;
        receive_by_ = TickMilliseconds() + 12000;
        read_ = PackId(req.id);
        Pack(read_, req.offer);
        Pack(read_, req.index);
        Pack(read_, req.offset);
        Pack(read_, req.size);
        Timer(TickMilliseconds());
    }
    void ClipboardError(std::string_view code) override {
        Report(code);
        Cancel(true);
    }
    void Serve(std::string_view data) {
        if (data.size() != 24)
            return;
        auto id = Unpack(data), index = Unpack(data, 8), size = Unpack(data, 20);
        auto offset = Unpack<std::uint64_t>(data, 12);
        if (id <= last_request_ || !size || size > window)
            return;
        CloseSource();
        last_request_ = id;
        try {
            if (offer_.empty() || Unpack(data, 4) != serial_ || !index || index > sources_.size())
                throw std::runtime_error("expired");
            const auto& f = sources_[index - 1];
            if (f.directory || offset > f.size || size > f.size - offset)
                throw std::runtime_error("range");
            source_.OpenRead(f.path);
            if (source_.size != f.size || source_.stamp != f.stamp)
                throw std::runtime_error("changed");
            source_.Seek(offset);
            out_ = id;
            sent_ = 0;
            total_ = size;
            send_by_ = TickMilliseconds() + 12000;
            Timer(TickMilliseconds());
        } catch (...) {
            CloseSource();
            Send("error", PackId(id));
        }
    }
    void Timer(Tick now) override {
        if (!ready_) {
            if (!runtime_.host && now >= hello_) {
                if (++attempts_ > 12) {
                    if (!offer_.empty())
                        Report("peer_unavailable", true);
                    return;
                }
                Send("hello", "2");
                hello_ = now + 500;
            }
            if (!runtime_.host)
                After(500);
            return;
        }
        Advertise();
        if (request_.id && now >= receive_by_) {
            Cancel(true);
            Report("transfer_timeout");
        }
        if (!read_.empty() && Send("read", read_))
            read_.clear();
        if (out_ && now >= send_by_)
            CloseSource();
        try {
            while (out_ && Active()) {
                if (pending_.empty()) {
                    auto chunk = source_.Read(std::min(56u * 1024, total_ - sent_));
                    if (chunk.empty())
                        throw std::runtime_error("short read");
                    pending_ = PackId(out_) + PackId(sent_) + chunk;
                }
                if (!Send("data", pending_))
                    break;
                sent_ += static_cast<unsigned>(pending_.size() - 8);
                pending_.clear();
                if (sent_ == total_)
                    CloseSource();
            }
        } catch (...) {
            Send("error", PackId(out_));
            CloseSource();
        }
        if (out_ || !read_.empty())
            After(10);
        else if (request_.id)
            After(100);
    }
    void Publish(std::string_view data) {
        try {
            if (data.size() > 60 * 1024)
                throw std::runtime_error("limit");
            auto msg = ParseJson(data);
            auto id = msg.at("id").get<std::int64_t>();
            auto& list = msg.at("files");
            if (id <= 0 || id > UINT32_MAX || !list.is_array() || list.empty() || list.size() > 512)
                throw std::runtime_error("invalid");
            if (id <= remote_)
                return;
            std::vector<ClipboardFile> files;
            for (auto& e : list) {
                auto name = e.at(0).get<std::string>();
                auto size = e.at(1).get<std::int64_t>();
                bool dir = e.at(2).get<bool>();
                if (size < 0 || !e.at(1).is_number_integer() || name.empty() || name.size() >= 1040)
                    throw std::runtime_error("invalid");
#if defined(_WIN32)
                files.push_back({Utf8ToWide(name).value(), std::uint64_t(size), dir});
#else
                files.push_back({name, std::uint64_t(size), dir});
#endif
            }
            auto offer = static_cast<std::uint32_t>(id);
#if defined(_WIN32)
            if (!runtime_.file_clipboard->Publish(offer, files))
                throw std::runtime_error("publish");
#else
            auto error = runtime_.file_clipboard->Publish(offer, files);
            if (!error.empty()) {
                Report(error);
                return;
            }
#endif
            Cancel(true);
            remote_ = offer;
            runtime_.file_clipboard_owner = this;
            runtime_.clipboard->CancelWrite();
#if !defined(_WIN32)
            ClipboardPublished(offer);
#endif
        } catch (...) {
            Report("manifest_invalid");
        }
    }
    void Message(std::string_view type, std::string_view data) override {
        if (!runtime_.file_clipboard || !runtime_.file_clipboard->Available())
            return;
        if (type == "hello" && runtime_.host && data == "2") {
            peer_ = true;
            ready_ = Send("ready", "2") || ready_;
            Advertise();
        } else if (type == "ready" && !runtime_.host && data == "2") {
            ready_ = true;
            Advertise();
        } else if (type == "unavailable" && !runtime_.host) {
            if (remote_)
                runtime_.file_clipboard->Clear(remote_);
            ready_ = false;
            advertised_ = 0;
            Cancel(false);
            CloseSource();
            if (data == "desktop_locked")
                Start();
        } else if (!ready_)
            return;
        else if (type == "offer")
            Publish(data);
        else if (type == "problem" && !runtime_.host)
            Report(data, true);
        else if (type == "read")
            Serve(data);
        else if (type == "data" && request_.id && data.size() > 8 && Unpack(data) == request_.id) {
            if (Unpack(data, 4) != received_ || data.size() - 8 > request_.size - received_) {
                Cancel(true);
                Report("transfer_invalid");
                return;
            }
            if (!runtime_.file_clipboard->Reply(request_.id, data.substr(8))) {
                Cancel(true);
                return;
            }
            received_ += static_cast<unsigned>(data.size() - 8);
            if (received_ == request_.size)
                request_ = {};
        } else if (data.size() == 4) {
            auto id = Unpack(data);
            if (type == "clear" && id && id == remote_) {
                runtime_.file_clipboard->Clear(id);
                Cancel(true);
            }
            if (type == "cancel" && id == out_)
                CloseSource();
            if (type == "error" && id && id == request_.id) {
                Report("source_unavailable");
                Cancel(false);
            }
        }
    }
};
