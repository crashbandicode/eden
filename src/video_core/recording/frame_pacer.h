// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace VideoCore::Recording {

class FramePacer {
public:
    /// fps is in 1..60.
    explicit FramePacer(u32) {}
    /// t_us is non-decreasing microseconds since recording started.
    bool Accept(s64) { return false; }
};

} // namespace VideoCore::Recording
