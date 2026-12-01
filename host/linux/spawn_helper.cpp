#include "spawn_helper.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace p2premote::linux_host {

#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))

pid_t SpawnHelper(const char* program, char* const args[], char* const environment[], int stdout_fd) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return -1;
    pid_t child{};
    const bool started = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
        (stdout_fd < 0 || (posix_spawn_file_actions_adddup2(&actions, stdout_fd, STDOUT_FILENO) == 0 &&
            posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0)) &&
        posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1) == 0 &&
        posix_spawn(&child, program, &actions, nullptr, args, environment) == 0;
    posix_spawn_file_actions_destroy(&actions);
    return started ? child : -1;
}

#else

namespace {

struct DirectoryEntry {
    std::uint64_t inode;
    std::int64_t offset;
    unsigned short size;
    unsigned char type;
    char name[1];
};

// Called after fork. Only use operations that do not take userspace locks.
bool CloseExtraDescriptors() {
#if defined(SYS_close_range)
    if (syscall(SYS_close_range, STDERR_FILENO + 1, ~0u, 0) == 0) return true;
#endif
    const int directory = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) return false;

    alignas(DirectoryEntry) char buffer[4096];
    for (;;) {
        const auto count = syscall(SYS_getdents64, directory, buffer, sizeof(buffer));
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            close(directory);
            return false;
        }
        for (long offset = 0; offset < count;) {
            const auto* entry = reinterpret_cast<const DirectoryEntry*>(buffer + offset);
            const auto* name = buffer + offset + offsetof(DirectoryEntry, name);
            offset += entry->size;
            if (*name < '0' || *name > '9') continue;

            int fd = 0;
            for (; *name; ++name) fd = fd * 10 + (*name - '0');
            if (fd > STDERR_FILENO && fd != directory) close(fd);
        }
    }
    close(directory);
    return true;
}

bool RedirectNull(int fd, int mode) {
    const int device = open("/dev/null", mode);
    if (device < 0) return false;
    if (device == fd) return true;
    const bool redirected = dup2(device, fd) >= 0;
    close(device);
    return redirected;
}

} // namespace

pid_t SpawnHelper(const char* program, char* const args[], char* const environment[], int stdout_fd) {
    const auto child = fork();
    if (child != 0) return child;

    if (!RedirectNull(STDIN_FILENO, O_RDONLY) ||
        (stdout_fd >= 0 && (dup2(stdout_fd, STDOUT_FILENO) < 0 || !RedirectNull(STDERR_FILENO, O_WRONLY))) ||
        !CloseExtraDescriptors()) {
        _exit(126);
    }
    execve(program, args, environment);
    _exit(127);
}

#endif

} // namespace p2premote::linux_host
