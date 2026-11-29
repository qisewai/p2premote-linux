#pragma once

#include <functional>
#include <memory>
#include <string_view>

namespace p2premote {

class WinUserPluginBridge {
public:
    using Send = std::function<bool(std::string_view)>;
    explicit WinUserPluginBridge(Send send);
    ~WinUserPluginBridge();

    void SetConnected(bool connected) noexcept;
    void Receive(std::string_view frame) noexcept;
    void Stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace p2premote
