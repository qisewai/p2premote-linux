#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace p2premote {

struct DesktopFrameChanges {
    std::size_t changed_tiles{};
    std::size_t total_tiles{};

    bool NeedsRefinement() const noexcept { return total_tiles && changed_tiles * 100 >= total_tiles; }
    bool IsLarge() const noexcept { return total_tiles && changed_tiles * 10 >= total_tiles; }
};

inline DesktopFrameChanges SampleDesktopFrameChanges(const std::uint8_t* current, int stride,
    const std::uint8_t* previous, int previous_stride, int width, int height, int bytes_per_pixel,
    bool ignore_alpha = false) noexcept {
    constexpr int tile_size = 32;
    const int row_step = height >= 64 ? 4 : 1;
    DesktopFrameChanges changes;
    for (int tile_y = 0; tile_y < height; tile_y += tile_size) {
        const int y_end = std::min(height, tile_y + tile_size);
        for (int tile_x = 0; tile_x < width; tile_x += tile_size) {
            const int x_begin = tile_x * bytes_per_pixel;
            const int x_end = std::min(width, tile_x + tile_size) * bytes_per_pixel;
            bool tile_dirty = false;
            for (int y = tile_y; y < y_end && !tile_dirty; y += row_step) {
                const auto* row = current + static_cast<std::size_t>(y) * stride;
                const auto* previous_row = previous + static_cast<std::size_t>(y) * previous_stride;
                if (!ignore_alpha) {
                    tile_dirty = std::memcmp(row + x_begin, previous_row + x_begin, x_end - x_begin) != 0;
                    continue;
                }
                for (int x = x_begin; x < x_end; x += bytes_per_pixel) {
                    if (std::memcmp(row + x, previous_row + x, bytes_per_pixel - 1) != 0) {
                        tile_dirty = true;
                        break;
                    }
                }
            }
            ++changes.total_tiles;
            if (tile_dirty) ++changes.changed_tiles;
        }
    }
    return changes;
}

} // namespace p2premote
