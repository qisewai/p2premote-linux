class ConnectionOverlay final : public SessionFeature {
public:
    using SessionFeature::SessionFeature;
    void Start() override {
        started_ = TickMilliseconds();
        Timer(started_);
    }
    void Stop() override { runtime_.overlays.Clear(L"connection-status"); }

private:
    Tick started_{}, sample_{};
    double seconds_{};
    std::uint64_t frames_{};
    static std::wstring Clock(Tick tenths, bool fractional) {
        wchar_t text[64]{};
        std::swprintf(text, 64, fractional ? L"%02llu:%02llu:%02llu.%llu" : L"%02llu:%02llu:%02llu",
                      (unsigned long long)(tenths / 36000), (unsigned long long)(tenths / 600 % 60),
                      (unsigned long long)(tenths / 10 % 60), (unsigned long long)(tenths % 10));
        return text;
    }
    static std::wstring Rate(std::optional<std::uint32_t> bps) {
        if (!bps)
            return L"—";
        wchar_t buf[48]{};
        bool mb = *bps >= 1000000;
        std::swprintf(buf, 48, mb ? L"%.1f Mbps" : L"%.1f Kbps", *bps / (mb ? 1e6 : 1e3));
        return buf;
    }
    static std::wstring Delay(std::optional<double> ms) {
        if (!ms)
            return L"—";
        wchar_t buf[48]{};
        std::swprintf(buf, 48, L"%.1f ms", *ms);
        return buf;
    }
    void Timer(Tick now) override {
        After(100);
        PluginOverlayItem clock{L"connection-status:clock",
                                L"connection-status",
                                L"会话秒表",
                                Clock((now - started_) / 100, true),
                                OverlayAnchor::top_right,
                                10,
                                12};
        clock.monospace = true;
        clock.default_visible = false;
        runtime_.overlays.Set(std::move(clock));
        if (now < sample_)
            return;
        sample_ = now + 250;
        const auto s = runtime_.workspace.ReadMetrics();
        if (!s.width || s.seconds <= seconds_)
            return;
        std::wostringstream text;
        text << Clock(static_cast<Tick>(s.seconds) * 10, false) << L"  ·  ";
        for (unsigned char c : s.protocol)
            text << wchar_t(std::toupper(c));
        text << (s.route == IcePath::host    ? L" 局域网"
                 : s.route == IcePath::relay ? L" 中继"
                 : s.route == IcePath::nat   ? L" 直连"
                                             : L" 连接中")
             << L"\r\n"
             << s.width << L"×" << s.height << L"  ·  " << std::fixed << std::setprecision(0)
             << (s.presented - std::min(s.presented, frames_)) / (s.seconds - seconds_) << L" fps\r\nRTT "
             << Delay(s.rtt_ms) << L"  ·  原包丢包 ";
        if (!s.loss)
            text << L"—";
        else if (*s.loss > 0 && *s.loss < .0001)
            text << L"<0.01%";
        else
            text << std::setprecision(2) << *s.loss * 100 << L"%";
        text << L"\r\n↓ " << Rate(s.download_bps) << L"  ↑ " << Rate(s.upload_bps) << L"\r\n帧等待 "
             << Delay(s.frame_wait_ms);
        seconds_ = s.seconds;
        frames_ = s.presented;
        runtime_.overlays.Set({L"connection-status:default", L"connection-status", L"连接状态", text.str(),
                               OverlayAnchor::bottom_right, 20});
    }
};
