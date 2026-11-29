// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/recording/annexb.h"

namespace VideoCore::Recording {

std::vector<NalUnit> SplitAnnexB(std::span<const u8>) {
    return {};
}

} // namespace VideoCore::Recording
