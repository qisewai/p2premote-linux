#pragma once

#include <p2premote/lan_tls.h>

#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace p2premote {

inline constexpr char lan_control_pipe[] = "P2PRemoteLanTrust";
inline constexpr char lan_control_socket[] = "/run/p2premote/lan-trust.sock";

struct LanDesktopOwner {
    std::string id;
    bool unlocked{};
};

struct LanTrustPeer {
    std::string id;
    std::string name;
    std::string address;
    bool browser{};
    bool takeover{};
    bool browser_key_verified{};

    bool CanRemember() const noexcept { return !browser || browser_key_verified; }
};

enum class LanTrustDecision { deny, once, remember };

class LanTrustHost {
public:
    using DesktopOwner = std::function<LanDesktopOwner()>;

    LanTrustHost(std::filesystem::path directory, std::string local_control, DesktopOwner owner);
    ~LanTrustHost();
    const LanTlsContext& Identity() const noexcept { return identity_; }
    LanDesktopOwner Owner() const { return owner_(); }
    bool IsTrusted(std::string_view peer, std::string_view owner, bool browser = false) const;
    LanTrustDecision Authorize(const LanTrustPeer& peer, const LanDesktopOwner& owner,
        std::string code, std::stop_token stop, const std::function<bool()>& connected,
        const std::function<bool()>& confirmed = {}, bool verify_host = false,
        const std::function<bool()>& notify_pairing = {});
    std::string Command(std::string_view text, const LanDesktopOwner& caller);

private:
    struct SavedPeer {
        LanTrustPeer peer;
        std::string owner;
        std::int64_t added{};
        std::int64_t seen{};
    };
    struct Pairing {
        LanTrustPeer peer;
        std::string owner, token, code;
        std::optional<LanTrustDecision> decision;
    };
    bool Save() const;
    void ServeLocal(std::stop_token stop, std::string address);

    std::filesystem::path directory_;
    LanTlsContext identity_;
    DesktopOwner owner_;
    mutable std::mutex mutex_;
    std::vector<SavedPeer> peers_;
    std::optional<Pairing> pairing_;
    std::jthread control_;
};

struct LanViewerAuthorization {
    std::string peer_id, owner_id;
    LanTrustDecision decision{LanTrustDecision::deny};
    bool busy{};
    bool file_tcp{};
};

LanViewerAuthorization AuthorizeLanViewer(LanTrustHost& trust, LanTlsSocket& socket,
    std::string address, std::stop_token stop, bool occupied = false);

// The key is the normalized host address and port chosen by the viewer, not a
// discovery packet. A changed key requires removal of the corresponding pin.
std::filesystem::path LanHostPin(const std::filesystem::path& directory, std::string_view host, std::uint16_t port);

} // namespace p2premote
