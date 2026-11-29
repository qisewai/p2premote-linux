#pragma once

#include <functional>

namespace p2premote {

// Capture the installed package and role at session creation. The returned
// predicate checks live registration and, for service hosts, machine policy.
std::function<bool()> PortForwardPolicy(bool host, bool service = false);

}
