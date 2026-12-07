#pragma once

#include "lan_browser_file_rules.h"

#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>

namespace p2premote::lan_files {

class Sessions {
public:
    struct GrantState {
        const std::string token, owner;
        std::stop_source stop;
        std::size_t uploaded{}; // Only the single active transfer can use this.
    };

    void Grant(std::string token, std::string owner) {
        if (!Token(token) || owner.empty()) return;
        auto next = std::make_shared<GrantState>(GrantState{std::move(token), std::move(owner), {}, 0});
        std::lock_guard lock(mutex_);
        Replace(std::move(next));
    }

    void Revoke() {
        std::lock_guard lock(mutex_);
        Replace({});
    }

    std::shared_ptr<GrantState> Find(std::string_view token) {
        std::lock_guard lock(mutex_);
        if (!current_ || !Token(token)) return {};
        unsigned mismatch{};
        for (std::size_t i = 0; i < token.size(); ++i) mismatch |= token[i] ^ current_->token[i];
        return mismatch ? nullptr : current_;
    }

    // Linearize final publication against revoke/takeover; must not invoke I/O for a stale grant.
    template<class Function>
    bool Commit(const std::shared_ptr<GrantState>& grant, Function&& fn) {
        std::lock_guard lock(mutex_);
        if (!grant || current_ != grant) return false;
        std::forward<Function>(fn)();
        return true;
    }

private:
    void Replace(std::shared_ptr<GrantState> next) {
        if (current_) current_->stop.request_stop();
        current_ = std::move(next);
    }

    std::mutex mutex_;
    std::shared_ptr<GrantState> current_;
};

} // namespace p2premote::lan_files
