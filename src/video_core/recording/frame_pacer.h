// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

namespace VideoCore::Recording {

class FramePacer {
public:
    /// fps is in 1..60.
    explicit FramePacer(u32 fps_) : fps{static_cast<s64>(fps_)} {}
    /// Limits the average rate with half a frame of tolerance; an early frame is accepted
    /// whenever the accumulated credit permits it.
    bool Accept(s64 t_us) {
        if (first) {
            first = false;
            credit = 1000000;
            last_t = t_us;
        } else {
            credit += std::max<s64>(0, t_us - last_t) * fps;
            last_t = t_us;
            credit = std::min<s64>(credit, 2000000);
        }
        if (credit * 2 > 1000000) {
            credit -= 1000000;
            return true;
        }
        return false;
    }

private:
    s64 fps;
    s64 credit{};
    s64 last_t{};
    bool first{true};
};

} // namespace VideoCore::Recording
