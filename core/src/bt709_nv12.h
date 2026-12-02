#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace p2premote {

inline std::uint8_t Bt709Luma(int r, int g, int b) noexcept {
    return static_cast<std::uint8_t>(std::clamp(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16, 16, 235));
}

inline std::uint8_t Bt709U(int r, int g, int b) noexcept {
    return static_cast<std::uint8_t>(std::clamp(((-26 * r - 87 * g + 113 * b + 128) >> 8) + 128, 16, 240));
}

inline std::uint8_t Bt709V(int r, int g, int b) noexcept {
    return static_cast<std::uint8_t>(std::clamp(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128, 16, 240));
}

// Convert little-endian BGRA/BGRX (8 bits/channel) to limited-range BT.709 NV12.
inline void ConvertBgraToNv12Bt709(const std::uint8_t* src, int src_stride,
    std::uint8_t* dst_y, int dst_stride_y, std::uint8_t* dst_uv, int dst_stride_uv,
    int width, int height) noexcept {
    for (int y = 0; y < height; y += 2) {
        const auto* src0 = src + static_cast<std::size_t>(y) * src_stride;
        const auto* src1 = src0 + src_stride;
        auto* out_y0 = dst_y + static_cast<std::size_t>(y) * dst_stride_y;
        auto* out_y1 = out_y0 + dst_stride_y;
        auto* out_uv = dst_uv + static_cast<std::size_t>(y / 2) * dst_stride_uv;
        for (int x = 0; x < width; x += 2) {
            const auto* p00 = src0 + static_cast<std::size_t>(x) * 4;
            const auto* p01 = p00 + 4;
            const auto* p10 = src1 + static_cast<std::size_t>(x) * 4;
            const auto* p11 = p10 + 4;

            out_y0[x] = Bt709Luma(p00[2], p00[1], p00[0]);
            out_y0[x + 1] = Bt709Luma(p01[2], p01[1], p01[0]);
            out_y1[x] = Bt709Luma(p10[2], p10[1], p10[0]);
            out_y1[x + 1] = Bt709Luma(p11[2], p11[1], p11[0]);

            const int b = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
            const int g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
            const int r = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
            out_uv[x] = Bt709U(r, g, b);
            out_uv[x + 1] = Bt709V(r, g, b);
        }
    }
}

// Bilinear scale + limited-range BT.709 NV12 conversion for CPU fallback paths.
inline void ConvertBgraToNv12Bt709Scaled(const std::uint8_t* src, int src_stride, int src_w, int src_h,
    std::uint8_t* dst_y, int dst_stride_y, std::uint8_t* dst_uv, int dst_stride_uv,
    int dst_w, int dst_h) {
    if (src_w == dst_w && src_h == dst_h) {
        ConvertBgraToNv12Bt709(src, src_stride, dst_y, dst_stride_y, dst_uv, dst_stride_uv, dst_w, dst_h);
        return;
    }

    struct Coord {
        int i0;
        int i1;
        int w1;
    };
    const auto build_coords = [](int src_len, int dst_len) {
        std::vector<Coord> coords(static_cast<std::size_t>(dst_len));
        const std::int64_t max_pos = static_cast<std::int64_t>(std::max(0, src_len - 1)) * 256;
        for (int i = 0; i < dst_len; ++i) {
            const std::int64_t raw = ((2 * static_cast<std::int64_t>(i) + 1) * src_len * 256) / (2 * dst_len) - 128;
            const std::int64_t clamped = std::clamp<std::int64_t>(raw, 0, max_pos);
            const int i0 = static_cast<int>(clamped >> 8);
            const int i1 = std::min(i0 + 1, src_len - 1);
            coords[static_cast<std::size_t>(i)] = {i0, i1, static_cast<int>(clamped & 255)};
        }
        return coords;
    };
    const auto xs = build_coords(src_w, dst_w);
    const auto ys = build_coords(src_h, dst_h);

    const auto sample = [](const std::uint8_t* row0, const std::uint8_t* row1,
                           const Coord& cx, const Coord& cy, int& r, int& g, int& b) noexcept {
        const auto* p00 = row0 + static_cast<std::size_t>(cx.i0) * 4;
        const auto* p01 = row0 + static_cast<std::size_t>(cx.i1) * 4;
        const auto* p10 = row1 + static_cast<std::size_t>(cx.i0) * 4;
        const auto* p11 = row1 + static_cast<std::size_t>(cx.i1) * 4;
        const int wx0 = 256 - cx.w1;
        const int wy0 = 256 - cy.w1;
        const int w00 = wx0 * wy0;
        const int w01 = cx.w1 * wy0;
        const int w10 = wx0 * cy.w1;
        const int w11 = cx.w1 * cy.w1;
        b = (p00[0] * w00 + p01[0] * w01 + p10[0] * w10 + p11[0] * w11 + 32768) >> 16;
        g = (p00[1] * w00 + p01[1] * w01 + p10[1] * w10 + p11[1] * w11 + 32768) >> 16;
        r = (p00[2] * w00 + p01[2] * w01 + p10[2] * w10 + p11[2] * w11 + 32768) >> 16;
    };

    for (int y = 0; y < dst_h; y += 2) {
        const auto& cy0 = ys[static_cast<std::size_t>(y)];
        const auto& cy1 = ys[static_cast<std::size_t>(y + 1)];
        const auto* r00 = src + static_cast<std::size_t>(cy0.i0) * src_stride;
        const auto* r01 = src + static_cast<std::size_t>(cy0.i1) * src_stride;
        const auto* r10 = src + static_cast<std::size_t>(cy1.i0) * src_stride;
        const auto* r11 = src + static_cast<std::size_t>(cy1.i1) * src_stride;
        auto* out_y0 = dst_y + static_cast<std::size_t>(y) * dst_stride_y;
        auto* out_y1 = out_y0 + dst_stride_y;
        auto* out_uv = dst_uv + static_cast<std::size_t>(y / 2) * dst_stride_uv;
        for (int x = 0; x < dst_w; x += 2) {
            const auto& cx0 = xs[static_cast<std::size_t>(x)];
            const auto& cx1 = xs[static_cast<std::size_t>(x + 1)];
            int r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
            sample(r00, r01, cx0, cy0, r0, g0, b0);
            sample(r00, r01, cx1, cy0, r1, g1, b1);
            sample(r10, r11, cx0, cy1, r2, g2, b2);
            sample(r10, r11, cx1, cy1, r3, g3, b3);
            out_y0[x] = Bt709Luma(r0, g0, b0);
            out_y0[x + 1] = Bt709Luma(r1, g1, b1);
            out_y1[x] = Bt709Luma(r2, g2, b2);
            out_y1[x + 1] = Bt709Luma(r3, g3, b3);
            const int r = (r0 + r1 + r2 + r3 + 2) >> 2;
            const int g = (g0 + g1 + g2 + g3 + 2) >> 2;
            const int b = (b0 + b1 + b2 + b3 + 2) >> 2;
            out_uv[x] = Bt709U(r, g, b);
            out_uv[x + 1] = Bt709V(r, g, b);
        }
    }
}

} // namespace p2premote
