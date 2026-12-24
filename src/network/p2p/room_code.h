// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Room codes (eight Crockford Base32 symbols) and the keys derived from them.
//
// A code has only 40 bits (32^8; the earlier eight digits had about 27), so anyone can enumerate the DHT keys.
// The keys are therefore derived through Argon2id (slow, memory-hard), and the two peers must prove knowledge of the derived secret
// to each other (auth.h) before any game traffic is accepted.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "network/p2p/types.h"

namespace Network::P2P {

/// A room code is eight Crockford Base32 symbols (40 bits). The grammar is the adapter's
/// (eden_room_code_canonicalize / _display / _generate); Eden keeps no copy of it. Without the secure room (a build
/// with no adapter) there is no grammar and every function below returns nullopt.
constexpr std::size_t RoomCodeLength = 8;

/// A new uniformly random code from the OS CSPRNG, canonical form; nullopt without randomness or adapter. (The
/// secure host draws its own code inside the adapter; this serves the EDP2 test path.)
std::optional<std::string> GenerateRoomCode();

/// Any accepted entry form ("abcd-efgh", "ABCD EFGH", O/I/L for 0/1, ...) to the canonical eight symbols that
/// every key derivation takes; nullopt for anything the adapter refuses. Never logged.
std::optional<std::string> NormalizeRoomCode(std::string_view input);

/// The eight symbols as shown and copied: "XXXX-XXXX". The adapter re-validates them (and maps any accepted entry
/// form, e.g. lower case); nullopt for anything else. Callers pass the canonical form (NormalizeRoomCode).
std::optional<std::string> DisplayRoomCode(std::string_view canonical);

/// Entry field: the text to show after an edit. ASCII a-z become upper case and every other character stays
/// exactly as typed (invalid text is kept for the error on submit, never stripped or truncated). When the edit added
/// text (`grew`) and the whole field is an accepted code, the adapter's display form "XXXX-XXXX" replaces it; a
/// deletion never reformats, so backspace over the hyphen is not undone. Never logged.
std::string RoomCodeEntryText(std::string_view typed, bool grew);

/// Nickname suggested for an empty nickname field from the current Eden user profile's name: only the characters
/// the nickname check allows (ASCII letters, digits, '.', '_', ' ', '-') are kept, cut to 20 and trimmed of
/// surrounding spaces; empty when fewer than 4 characters remain (the field then stays empty).
std::string NicknameFromProfileName(std::string_view profile_name);

/// Argon2id cost (PROTOCOL.md 3.1). Production: 4 MiB x 8 passes, chosen so a Switch (Skyline plugin) heap can
/// afford it; the code's real protection is the short code lifetime and the mutual proof, not this cost.
struct KdfParams {
    std::uint32_t memory_kib = 4 * 1024;
    std::uint32_t passes = 8;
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

    /// Same-NAT path. A side publishes its LAN address and port (48 bits) as three announce ports, one per id,
    /// announced without implied_port; each 16-bit word is XORed with a code-derived mask, so only holders of
    /// the code can read it. By Role, then word.
    static constexpr int LanWords = 3;
    Id20 lan_ids[2][LanWords]{};
    std::uint16_t lan_masks[2][LanWords]{};
    /// Preferred local UDP port of each role (49152..65535), so a peer on the same LAN knows where to send its
    /// broadcast PROBE. A side binds it if free, else an OS-chosen port. By Role.
    std::uint16_t lan_ports[2]{};
    std::uint16_t LanPortFor(Role role) const {
        return lan_ports[static_cast<int>(role)];
    }
    const Id20& LanIdFor(Role role, int word) const {
        return lan_ids[static_cast<int>(role)][word];
    }
    const Id20& IdFor(Role role, AnnounceKind kind) const {
        return role == Role::Host ? host_ids[static_cast<int>(kind)]
                                  : guest_ids[static_cast<int>(kind)];
    }
};

/// Derives the keys for a canonical code (NormalizeRoomCode). Deterministic for a code and parameter set.
/// LAN endpoint <-> the three masked announce ports. Encode fails (nullopt) when a word would be port 0, which
/// DHT nodes refuse; the same-NAT path is then skipped.
std::optional<std::array<std::uint16_t, 3>> EncodeLanEndpoint(const RoomKeys& keys, Role role,
                                                              const Endpoint& lan);
Endpoint DecodeLanEndpoint(const RoomKeys& keys, Role role, const std::array<std::uint16_t, 3>& ports);

RoomKeys DeriveRoomKeys(std::string_view code, const KdfParams& params = {});

/// Keyed BLAKE2b with a domain label, truncated to out_size (1..64).
void KeyedHash(const Key32& key, std::string_view label, const void* data, std::size_t size,
               std::uint8_t* out, std::size_t out_size);

} // namespace Network::P2P
