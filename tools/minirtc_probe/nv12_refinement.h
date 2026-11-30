#pragma once

#include "resolution_adapter/nv12_scaler.h"
#include <algorithm>

namespace minirtc {

// The encoder submits Pixels() before revealing the next macroblock-aligned band.
class Nv12Refinement {
public:
    bool Begin(const uint8_t* source, unsigned width, unsigned height) {
        Clear();
        if (!source || width < 2 || height < 2 || ((width | height) & 1)) return false;
        const unsigned w = std::max(2u, (width / 28) & ~1u);
        const unsigned h = std::max(2u, (height / 28) & ~1u);
        const size_t small_plane = size_t(w) * h, plane = size_t(width) * height;
        std::vector<uint8_t> thumbnail(small_plane * 3 / 2), scratch;
        pixels_.resize(plane * 3 / 2);
        if (ScaleNv12ViaI420(source, width, source + plane, width, width, height,
                thumbnail.data(), w, thumbnail.data() + small_plane, w, w, h, libyuv::kFilterBox, &scratch) ||
            ScaleNv12ViaI420(thumbnail.data(), w, thumbnail.data() + small_plane, w, w, h,
                pixels_.data(), width, pixels_.data() + plane, width, width, height,
                libyuv::kFilterBilinear, &scratch)) { Clear(); return false; }
        return true;
    }

    const uint8_t* Pixels() const { return pixels_.empty() ? nullptr : pixels_.data(); }

    bool Advance(const uint8_t* source, unsigned width, unsigned height) {
        const size_t plane = size_t(width) * height;
        constexpr unsigned target_bands = 48;
        constexpr unsigned macroblock_rows = 16;
        constexpr unsigned span = macroblock_rows * target_bands;
        const unsigned band_rows = macroblock_rows * ((height + span - 1) / span);
        const unsigned rows = std::min(height - row_, band_rows);
        std::copy_n(source + size_t(row_) * width, size_t(rows) * width,
            pixels_.data() + size_t(row_) * width);
        std::copy_n(source + plane + size_t(row_ / 2) * width, size_t(rows / 2) * width,
            pixels_.data() + plane + size_t(row_ / 2) * width);
        row_ += rows;
        if (row_ < height) return true;
        Clear();
        return false;
    }

    void Clear() { pixels_.clear(); row_ = 0; }

private:
    std::vector<uint8_t> pixels_;
    unsigned row_{};
};

} // namespace minirtc
