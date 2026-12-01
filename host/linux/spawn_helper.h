#pragma once

#include <sys/types.h>

namespace p2premote::linux_host {

// Helpers take stdin from /dev/null. When capturing stdout, also silence stderr.
pid_t SpawnHelper(const char* program, char* const args[], char* const environment[], int stdout_fd = -1);

} // namespace p2premote::linux_host
