// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SHA-1 (FIPS 180-4), only for the B0 baseline lookup target (BitTorrent info-hashes are SHA-1). Not used
// for any security purpose: the room's authentication keys come from Argon2id + BLAKE2b (room_code.h).

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "network/p2p/types.h"

namespace Network::P2P {

std::array<std::uint8_t, 20> Sha1(std::span<const std::uint8_t> data);

/// B0 baseline lookup target, derivation "EDEN-P2P-B0-v1": SHA-1 of that prefix, a colon and the normalized
/// eight ASCII digits (leading zeroes kept). Test mode only: an 8-digit code hashed once is enumerable by anyone.
Id20 B0Target(std::string_view normalized_code);

} // namespace Network::P2P
