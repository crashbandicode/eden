// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <tuple>

#include "common/common_types.h"

namespace Service {

/// Packs "available since" and "available until" firmware versions of a command; 0 means not gated.
constexpr u32 MakeVersionGate(std::tuple<u32, u32, u32> since,
                              std::tuple<u32, u32, u32> until = {0, 0, 0}) {
    auto const [s_maj, s_min, s_pat] = since;
    auto const [u_maj, u_min, u_pat] = until;
    return (u_pat << 0) | (u_min << 4) | (u_maj << 8) | (s_pat << 16) | (s_min << 20) |
           (s_maj << 24);
}

/// Whether a command with `gate` is available on the installed firmware. `firmware` returns the
/// installed version (members major, minor, micro). It reads the system NAND, and every guest
/// service request comes through here: it is called only for a gated command, and then once.
template <typename Firmware>
[[nodiscard]] bool VersionGateAllows(u32 gate, Firmware&& firmware) {
    if (gate == 0)
        return true;
    auto const version = firmware();
    u32 const c_maj = version.major;
    u32 const c_min = version.minor;
    u32 const c_pat = version.micro;
    u32 const cg = (c_pat << 0) | (c_min << 4) | (c_maj << 8);
    u32 const sg = (gate >> 16) & 0xffff;
    u32 const ug = gate & 0xffff;
    // feature available after current
    if (sg && cg < sg)
        return false;
    // feature until xxx (0 = up to current)
    return ug ? ug >= cg : true;
}

} // namespace Service
