// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// M3b part 3b: the replacement carrier of a planned hand-over with members that follow (R787). During the hand-over
// each follower keeps a standby ENet connection to the candidate over their proved direct route, on both members'
// own room sockets: the candidate runs an ENet server, a follower an ENet client. Neither host reads the socket
// (ENetHost::noReceive). The member's raw intercept (the pair engine) offers it the datagrams that came from a leg's
// proved tuple and are not pair traffic (EDMP probes, EDMT frames): no ENet datagram of these hosts starts like
// those, since an ENet header starting with 'E' (0x45) would carry the compressed flag, which these hosts never
// set. The member's room server keeps its own tuple: it is never a leg.
//
// Frames go on the reliable channel 1 in the SSC envelopes (standby.rs at 860e1e3), byte for byte:
//   [0x01][frame]                     a frame of the leg between the two ends (1..=StandbyCarried bytes);
//   [0x02][member:16][0x03][drain:64] a follower-to-follower pair drain carried by the candidate: the member it goes
//                                     to on the way in, the member it came from on the way out.
// The candidate forwards a relayed drain once, only to a different follower of this hand-over, and at most
// StandbyForwardCap times per directed pair. A forward waits in order until the second leg connects.
//
// A leg that cannot connect fails: there is no reconnect (the plan fails closed or cancels; R787).
//
// Plain header (no ENet): the pair engine uses the interface; the ENet implementation is in the network module
// (RoomMember::MakeStandbyLeg), and the transport is adopted by the successor's room in part 5.
//
// Privacy: counts only, never an id, address or port.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "network/adopted_socket.h"

namespace Network {

struct StandbyEndpoint {
    std::uint32_t ip = 0;   ///< host order
    std::uint16_t port = 0; ///< host order
    friend bool operator==(const StandbyEndpoint&, const StandbyEndpoint&) = default;
};

using StandbyMember = std::array<std::uint8_t, 16>;

struct StandbyPeer {
    StandbyMember id{};
    StandbyEndpoint route{};
};

inline constexpr std::uint8_t StandbyLegKind = 1;
inline constexpr std::uint8_t StandbyRelayKind = 2;
/// The pair-drain tag (retain.rs DRAIN) and its sealed body (EDEN_ROOM_M3B_PAIR_MARKER_LEN).
inline constexpr std::uint8_t StandbyDrainTag = 3;
inline constexpr std::size_t StandbyDrainSealed = 64;
inline constexpr std::size_t StandbyDrainFrame = 1 + StandbyDrainSealed;
/// The largest leg frame: a tag and the largest sealed body (EDEN_ROOM_M3B_SHADOW_LEN).
inline constexpr std::size_t StandbyCarried = 1 + 96;
/// Relayed drains the candidate forwards per directed pair, ever (an offer and an acknowledgement).
inline constexpr std::size_t StandbyForwardCap = 2;
/// Followers per candidate: the other survivors of a room of at most eight (HubCapacity).
inline constexpr std::size_t StandbyMaxPeers = 7;
/// The ENet channel of the standby connection (reliable, ordered).
inline constexpr std::uint8_t StandbyChannel = 1;

// The standby envelopes never read as room traffic (0x1a code-room control, 0x1b relay).
static_assert(StandbyLegKind != 0x1a && StandbyRelayKind != 0x1a && StandbyLegKind != 0x1b &&
              StandbyRelayKind != 0x1b);

class StandbyLeg {
public:
    enum class LegState : std::uint8_t {
        Connecting,
        Connected,
        Failed, ///< Never connected in time, or the connection was lost: no reconnect.
    };
    struct Counts {
        std::uint64_t offered = 0;        ///< Datagrams from a leg's tuple taken into the inbox.
        std::uint64_t dropped = 0;        ///< Inbox full, oversize, or the leg closed.
        std::uint64_t injected_bad = 0;   ///< Datagrams ENet refused.
        std::uint64_t heard = 0;          ///< Frames handed to the owner.
        std::uint64_t refused = 0;        ///< Frames that were not a valid envelope (or wrong channel / sender).
        std::uint64_t forwarded = 0;      ///< Candidate: relayed drains queued for their second leg.
        std::uint64_t forward_capped = 0; ///< Candidate: relayed drains over the per-pair cap.
        std::uint64_t sent = 0;           ///< Frames ENet accepted on the reliable channel.
        std::uint64_t timed_out = 0;      ///< Legs that did not connect by the deadline.
        std::uint64_t lost = 0;           ///< Legs whose ENet peer disconnected (connected or not).
    };

    virtual ~StandbyLeg() = default;

    /// True when this end is the candidate (an ENet server); false for a follower (a client).
    virtual bool Candidate() const = 0;
    /// The socket reader (any thread, never blocks or allocates): true when `from` is one of this leg's peers, and
    /// then the datagram is this leg's (queued, or counted as dropped). False: not this leg's; leave it alone.
    virtual bool Offer(const StandbyEndpoint& from, const std::uint8_t* data, std::size_t size) noexcept = 0;

    // Owner thread only (the one that services the host).

    /// Takes in the offered datagrams, runs ENet, forwards what the candidate carries, and hands each frame heard to
    /// `heard(from, frame)` (the member it came from; for a relayed drain the original sender).
    virtual void Service(const std::function<void(const StandbyMember& from, std::span<const std::uint8_t> frame)>&
                             heard) = 0;
    /// A leg frame to `to` (the candidate for a follower, a follower for the candidate). True when ENet's reliable
    /// queue took it (the `*_queued` point); false when the leg is not connected or the frame is invalid.
    virtual bool SendLeg(const StandbyMember& to, std::span<const std::uint8_t> frame) = 0;
    /// Follower: a pair drain (StandbyDrainFrame bytes, tag first) for another follower, through the candidate.
    virtual bool SendRelay(const StandbyMember& to, std::span<const std::uint8_t> drain) = 0;
    virtual LegState State(const StandbyMember& peer) const = 0;
    /// True when every leg is connected.
    virtual bool AllConnected() const = 0;
    virtual Counts Count() const = 0;
    /// Ends the leg: later offers are dropped and counted. The socket stays with its owner.
    virtual void Close() noexcept = 0;
};

/// Checks a leg's peer list: 1..=StandbyMaxPeers peers, distinct ids and tuples, no zero port; a follower names
/// exactly one peer (its candidate).
inline bool ValidStandbyPeers(bool candidate, std::span<const StandbyPeer> peers) {
    if (peers.empty() || peers.size() > StandbyMaxPeers || (!candidate && peers.size() != 1)) {
        return false;
    }
    for (std::size_t i = 0; i < peers.size(); ++i) {
        if (peers[i].route.port == 0 || peers[i].route.ip == 0) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (peers[i].id == peers[j].id || peers[i].route == peers[j].route) {
                return false;
            }
        }
    }
    return true;
}

} // namespace Network
