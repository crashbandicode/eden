// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/recording/frame_overlay.h"

#include <algorithm>

namespace VideoCore::Recording {
namespace {

s64 FloorDiv(s64 numerator, s64 denominator) {
    const auto quotient = numerator / denominator;
    const auto remainder = numerator % denominator;
    return quotient - (remainder < 0 ? 1 : 0);
}

s64 CeilDiv(s64 numerator, s64 denominator) {
    return -FloorDiv(-numerator, denominator);
}

} // namespace

bool CompositeOverlay(u8* bgra, u32 frame_width, u32 frame_height, u32 frame_stride,
                      bool frame_bottom_up, const FrameOverlay* overlay) noexcept {
    if (!bgra || !overlay || !frame_width || !frame_height || !overlay->width ||
        !overlay->height || !overlay->viewport_width || !overlay->viewport_height ||
        !overlay->rect_width || !overlay->rect_height ||
        overlay->stride < static_cast<u64>(overlay->width) * 4 ||
        frame_stride < static_cast<u64>(frame_width) * 4 ||
        overlay->rgba.size() < static_cast<u64>(overlay->stride) * overlay->height) {
        return false;
    }

    const s64 left = FloorDiv(static_cast<s64>(overlay->x) * frame_width,
                              overlay->viewport_width);
    const s64 top = FloorDiv(static_cast<s64>(overlay->y) * frame_height,
                             overlay->viewport_height);
    const s64 right = CeilDiv((static_cast<s64>(overlay->x) + overlay->rect_width) * frame_width,
                              overlay->viewport_width);
    const s64 bottom = CeilDiv((static_cast<s64>(overlay->y) + overlay->rect_height) * frame_height,
                               overlay->viewport_height);
    if (right <= left || bottom <= top) {
        return false;
    }

    const s64 clipped_left = std::max<s64>(left, 0);
    const s64 clipped_top = std::max<s64>(top, 0);
    const s64 clipped_right = std::min<s64>(right, frame_width);
    const s64 clipped_bottom = std::min<s64>(bottom, frame_height);
    if (clipped_left >= clipped_right || clipped_top >= clipped_bottom) {
        return false;
    }

    const s64 destination_width = right - left;
    const s64 destination_height = bottom - top;
    for (s64 y = clipped_top; y < clipped_bottom; ++y) {
        const auto source_y = static_cast<u32>(std::min<s64>(
            overlay->height - 1,
            ((y - top) * overlay->height) / destination_height));
        const auto memory_y = frame_bottom_up ? frame_height - 1 - static_cast<u32>(y)
                                              : static_cast<u32>(y);
        auto* const destination_row = bgra + static_cast<std::size_t>(memory_y) * frame_stride;
        const auto* const source_row = overlay->rgba.data() +
                                       static_cast<std::size_t>(source_y) * overlay->stride;
        for (s64 x = clipped_left; x < clipped_right; ++x) {
            const auto source_x = static_cast<u32>(std::min<s64>(
                overlay->width - 1,
                ((x - left) * overlay->width) / destination_width));
            const auto* const source = source_row + static_cast<std::size_t>(source_x) * 4;
            auto* const destination = destination_row + static_cast<std::size_t>(x) * 4;
            const u32 alpha = source[3];
            if (!alpha) {
                continue;
            }
            const u32 inverse_alpha = 255 - alpha;
            destination[0] = static_cast<u8>(
                (source[2] * alpha + destination[0] * inverse_alpha + 127) / 255);
            destination[1] = static_cast<u8>(
                (source[1] * alpha + destination[1] * inverse_alpha + 127) / 255);
            destination[2] = static_cast<u8>(
                (source[0] * alpha + destination[2] * inverse_alpha + 127) / 255);
        }
    }
    return true;
}

} // namespace VideoCore::Recording
