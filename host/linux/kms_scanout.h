#pragma once

#include <cstdint>

namespace p2premote::linux_host::kms {

struct Plane {
    std::uint32_t id{}, framebuffer{};
    int x{}, y{}, width{}, height{}, source_x{}, source_y{};
};

struct Scanout {
    Plane primary{}, cursor{};
    std::uint32_t crtc{}, mode{};
    bool supported{};

    bool SameOutput(const Scanout& other) const {
        // Query only accepts an unscaled, unrotated primary covering the output.
        // A page flip replaces its framebuffer without changing that layout.
        return supported && other.supported && crtc == other.crtc && mode == other.mode &&
            primary.id == other.primary.id && primary.width == other.primary.width &&
            primary.height == other.primary.height;
    }
};

} // namespace p2premote::linux_host::kms
