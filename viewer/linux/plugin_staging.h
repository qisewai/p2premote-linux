#pragma once

#include <list>
#include <string>
#include <string_view>

namespace p2premote {

// The Linux desktop listener retains the handles of staging entries it
// creates for one agent. The network-facing service never sees this socket.
class PluginStagingSupervisor {
public:
    explicit PluginStagingSupervisor(int socket) : socket_(socket) {}
    ~PluginStagingSupervisor();
    PluginStagingSupervisor(const PluginStagingSupervisor&) = delete;
    PluginStagingSupervisor& operator=(const PluginStagingSupervisor&) = delete;

    int Socket() const { return socket_; }
    bool Receive();
    void CloseInheritedHandles() const;

private:
    struct Entry {
        std::string name;
        int directory;
        int file;
        void Remove() const;
    };

    int socket_;
    std::list<Entry> files_;
};

// Configured before the agent starts its PluginHost worker.
void SetPluginStagingSocket(int socket) noexcept;
bool HasPluginStagingSupervisor() noexcept;
int OpenSupervisedPluginTemp(int directory, std::string_view name);
bool LinkSupervisedPluginTemp(int directory, int file, std::string_view name);
void ReleaseSupervisedPluginTemp(std::string_view name) noexcept;

} // namespace p2premote
