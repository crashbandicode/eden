// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>

namespace Network {

/// A remote transport tuple: IPv4 address in host byte order and UDP port.
struct CodeRoomTuple {
    std::uint32_t ipv4 = 0;
    std::uint16_t port = 0;
    friend bool operator==(const CodeRoomTuple&, const CodeRoomTuple&) = default;
};

/// Bytes of the per-connection challenge the room sends after a gated CONNECT.
inline constexpr std::size_t CodeRoomChallengeSize = 16;
/// Bytes of the Join proof (sent as 64 lowercase hexadecimal characters in the Join password field).
inline constexpr std::size_t CodeRoomProofSize = 32;
/// Upper bound of the authenticated Join fields (nickname length and bytes, preferred IPv4, version).
inline constexpr std::size_t CodeRoomMaxJoinFields = 512;
/// Socket reads per service turn on a code-room ENet host (room or member). Every read counts, whether ENet,
/// the intercept or nothing takes the datagram; at the limit the service call returns, so the room thread runs
/// its timers and the adapter before reading on (bundled ENet with Eden's receiveLimit patch).
inline constexpr std::uint32_t CodeRoomReceiveBudget = 32;

using CodeRoomChallenge = std::array<std::uint8_t, CodeRoomChallengeSize>;
using CodeRoomProof = std::array<std::uint8_t, CodeRoomProofSize>;

/**
 * Admission of remote members into a code room: a room reached by a room code, where each remote member
 * proves a seat it was granted during rendezvous instead of presenting a shared password.
 *
 * The room calls every method on its own service thread, so an implementation needs no locking against
 * the room. A seat is identified by an incarnation that is never reused, so a late release for a departed
 * member cannot free the seat of its replacement.
 *
 * Join sequence for a remote member: CONNECT from a tuple for which RouteAllowed holds; the room sends a
 * fresh random challenge on that connection; the member's Join carries a proof over the challenge and the
 * Join fields; VerifyJoin checks it and consumes the proof; the room inserts the member and then calls
 * Commit. Any later departure, kick or failure after VerifyJoin calls Release with the same incarnation.
 * The local creator joins over loopback with an in-process password and never reaches the gate.
 */
class CodeRoomGate {
public:
    virtual ~CodeRoomGate() = default;

    /// Whether this tuple may open (or keep sending on) a room connection: an attaching or active seat.
    virtual bool RouteAllowed(const CodeRoomTuple& tuple) = 0;

    /// Checks a Join proof for this tuple. join_fields are the Join's wire bytes between the message type
    /// and the password field. Returns the seat incarnation (nonzero) on success; the proof is then spent.
    virtual std::optional<std::uint64_t> VerifyJoin(const CodeRoomTuple& tuple,
                                                    const CodeRoomChallenge& challenge,
                                                    std::span<const std::uint8_t> join_fields,
                                                    const CodeRoomProof& proof) = 0;

    /// The member of this seat is in the room (called once, after insertion and before anyone is told). False:
    /// the seat cannot be committed; the room then removes the member again and ends the connection.
    virtual bool Commit(std::uint64_t seat) = 0;

    /// The seat's member left, was removed, or failed after VerifyJoin.
    virtual void Release(std::uint64_t seat) = 0;
    /// The local creator joined by password from this exact loopback tuple; no other creator connection is
    /// admitted for the room's life.
    virtual void CreatorBound(const CodeRoomTuple& tuple) {
        (void)tuple;
    }
};

/**
 * The member side of a code-room Join: computes the proof for a challenge over the exact Join fields this
 * member sends. Returns nothing when no proof can be made (the Join then ends with an error).
 */
using CodeRoomProver = std::function<std::optional<CodeRoomProof>(
    const CodeRoomChallenge& challenge, std::span<const std::uint8_t> join_fields)>;

} // namespace Network
