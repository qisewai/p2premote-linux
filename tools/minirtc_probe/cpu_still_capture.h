#pragma once

#include "raw_frame.h"
#include <cstring>

namespace minirtc {

// RawFrame owns copy-on-write storage. Retain one immutable snapshot without
// copying the desktop again. The capture backend may reuse its own input buffer.
class CpuStillCapture {
public:
    bool Observe(const RawFrame& next) {
        const bool same = previous_.Width() == next.Width() && previous_.Height() == next.Height() &&
            previous_.Size() == next.Size() && previous_.Buffer() && next.Buffer() &&
            std::memcmp(previous_.Buffer(), next.Buffer(), next.Size()) == 0;
        previous_ = next;
        return same;
    }

    void Clear() { previous_ = {}; }

private:
    RawFrame previous_;
};

} // namespace minirtc
