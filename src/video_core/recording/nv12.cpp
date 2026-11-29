// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>

#include "video_core/recording/nv12.h"

namespace VideoCore::Recording {
namespace {
int FloorShift(int value) {
    const int quotient = value / 256;
    return quotient - (value < 0 && value % 256 != 0 ? 1 : 0);
}
} // namespace

void BgraToNv12(const u8* bgra, u32 bgra_stride, bool bottom_up, u32 width, u32 height, u8* y,
                u32 y_stride, u8* uv, u32 uv_stride) {
    const auto row_at = [&](u32 row) {
        const u32 source_row = bottom_up ? height - 1 - row : row;
        return bgra + static_cast<std::size_t>(source_row) * bgra_stride;
    };
    for (u32 row = 0; row < height; ++row) {
        const u8* src = row_at(row);
        u8* dst = y + static_cast<std::size_t>(row) * y_stride;
        for (u32 col = 0; col < width; ++col) {
            const u8* pixel = src + static_cast<std::size_t>(col) * 4;
            dst[col] =
                static_cast<u8>(16 + (47 * pixel[2] + 157 * pixel[1] + 16 * pixel[0] + 128) / 256);
        }
    }
    for (u32 row = 0; row < height; row += 2) {
        const u8* rows[]{row_at(row), row_at(row + 1)};
        u8* dst = uv + static_cast<std::size_t>(row / 2) * uv_stride;
        for (u32 col = 0; col < width; col += 2) {
            int r = 0, g = 0, b = 0;
            for (const u8* src : rows) {
                for (u32 x = 0; x < 2; ++x) {
                    const u8* pixel = src + static_cast<std::size_t>(col + x) * 4;
                    b += pixel[0];
                    g += pixel[1];
                    r += pixel[2];
                }
            }
            r = (r + 2) / 4;
            g = (g + 2) / 4;
            b = (b + 2) / 4;
            dst[col] = static_cast<u8>(128 + FloorShift(-26 * r - 86 * g + 112 * b + 128));
            dst[col + 1] = static_cast<u8>(128 + FloorShift(112 * r - 102 * g - 10 * b + 128));
        }
    }
}

} // namespace VideoCore::Recording
