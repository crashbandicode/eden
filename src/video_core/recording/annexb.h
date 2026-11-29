// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace VideoCore::Recording {

struct NalUnit {
    const u8* data;
    std::size_t size;
    u8 type;
};

/// Splits three- or four-byte Annex-B start codes, dropping trailing zero bytes.
std::vector<NalUnit> SplitAnnexB(std::span<const u8> data);

} // namespace VideoCore::Recording
