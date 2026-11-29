// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace VideoCore::Recording {

/// Converts even-sized BGRA8 to BT.709 limited-range NV12, always top-down.
/// U uses 128 + floor((-26*R - 86*G + 112*B + 128) / 256).
void BgraToNv12(const u8* bgra, u32 bgra_stride, bool bottom_up, u32 width, u32 height, u8* y,
                u32 y_stride, u8* uv, u32 uv_stride);
void BgraToNv12Scalar(const u8* bgra, u32 bgra_stride, bool bottom_up, u32 width, u32 height, u8* y,
                      u32 y_stride, u8* uv, u32 uv_stride);

} // namespace VideoCore::Recording
