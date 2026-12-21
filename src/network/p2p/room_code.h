// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Eight-digit room codes and the keys derived from them.
//
// An eight-digit code has only about 27 bits, so anyone can enumerate the DHT keys. The keys are therefore
// derived through Argon2id (slow, memory-hard), and the two peers must prove knowledge of the derived secret
// to each other (auth.h) before any game traffic is accepted.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "network/p2p/types.h"

namespace Network::P2P {

constexpr std::size_t RoomCodeDigits = 8;

/// A new uniformly random eight-digit code from the OS CSPRNG; nullopt if no randomness is available.
std::optional<std::string> GenerateRoomCode();

/// Accepts eight digits with optional spaces or dashes ("1234 5678", "1234-5678"); returns the bare digits.
std::optional<std::string> NormalizeRoomCode(std::string_view input);

/// Argon2id cost. The default takes roughly 0.3-1 s on a phone.
struct KdfParams {
    std::uint32_t memory_kib = 32 * 1024;
    std::uint32_t passes = 3;
};

/// Small parameters for unit tests only.
constexpr KdfParams TestKdfParams{64, 1};

/// The DHT key a side announces on depends on its role and on whether its NAT is symmetric, so the other side
/// can refuse at once when both NATs are symmetric.
enum class AnnounceKind : std::uint8_t {
    Punchable = 0,
    Symmetric = 1,
};

struct RoomKeys {
    Key32 secret{};    ///< Argon2id(code); never leaves the process.
    Id20 host_ids[2]{};  ///< DHT infohashes the host announces on, by AnnounceKind.
    Id20 guest_ids[2]{}; ///< DHT infohashes the guest announces on, by AnnounceKind.

    /// Announced without implied_port: the entry holds the public address and the socket's *local* port, for
    /// peers behind the same NAT (LAN broadcast to that port, no hairpinning needed). By Role.
    Id20 lan_ids[2]{};
    const Id20& LanIdFor(Role role) const {
        return lan_ids[static_cast<int>(role)];
    }
    const Id20& IdFor(Role role, AnnounceKind kind) const {
        return role == Role::Host ? host_ids[static_cast<int>(kind)]
                                  : guest_ids[static_cast<int>(kind)];
    }
};

/// Derives the keys for a normalized eight-digit code. Deterministic for a code and parameter set.
RoomKeys DeriveRoomKeys(std::string_view code, const KdfParams& params = {});

/// Keyed BLAKE2b with a domain label, truncated to out_size (1..64).
void KeyedHash(const Key32& key, std::string_view label, const void* data, std::size_t size,
               std::uint8_t* out, std::size_t out_size);

} // namespace Network::P2P
