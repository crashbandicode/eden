// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <limits>

#include "common/common_types.h"

namespace VideoCore::Recording {

class FramePacer {
public:
    /// fps is in 1..60.
    explicit FramePacer(u32 fps_) : fps{fps_} {}
    /// t_us is non-decreasing microseconds since recording started.
    bool Accept(s64 t_us) {
        if (t_us < 0 || fps == 0 || fps > 60) {
            return false;
        }
        const s64 seconds = t_us / 1000000;
        const s64 remainder = t_us % 1000000;
        const s64 slot = seconds > (std::numeric_limits<s64>::max() - 60) / fps
                             ? std::numeric_limits<s64>::max()
                             : seconds * fps + (remainder * fps + 500000) / 1000000;
        if (slot <= last) {
            return false;
        }
        last = slot;
        return true;
    }

private:
    u32 fps;
    s64 last{-1};
};

} // namespace VideoCore::Recording
