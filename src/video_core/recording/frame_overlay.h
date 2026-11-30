// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

#include "common/common_types.h"

namespace VideoCore::Recording {

/// Immutable software-keyboard pixels sampled on the GUI thread.
/// Pixels are RGBA8888; x/y and the destination rectangle use logical viewport units.
struct FrameOverlay {
    std::vector<u8> rgba;
    u32 width{};
    u32 height{};
    u32 stride{};
    s32 x{};
    s32 y{};
    u32 rect_width{};
    u32 rect_height{};
    u32 viewport_width{};
    u32 viewport_height{};
};

/// Alpha-composites the overlay into a BGRA frame at output size.
/// Returns false, without changing the frame, when there is no valid overlay.
bool CompositeOverlay(u8* bgra, u32 frame_width, u32 frame_height, u32 frame_stride,
                      bool frame_bottom_up, const FrameOverlay* overlay) noexcept;

} // namespace VideoCore::Recording
