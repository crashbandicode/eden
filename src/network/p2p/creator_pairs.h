// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.1 (R1250 A, CONTRACT-creator-links): the room creator's own pairs. The creator is an ordinary pair member for
// every guest whose seat agreed creator links (capability bit 3): one pair session per such seat, sealed by the hub
// (eden_room_m2_seal_own_intro), on the room's existing connection only (the seat's observed room address, nothing
// else probed or accepted). It runs in the same pair engine as the guests' (GuestPairs): Route, RouteBroadcast, the
// R1248 detour, stall and fallback, sampling and the R1250 B drain are one code path. What is only the creator's: its
// roster, addresses and pair sessions come from the hub (it holds no member control), its datagrams leave on the room
// socket, and its hub-path frames are opened by the hub itself. Internal to network_p2p (hub.cpp, pair_engine.cpp).

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "eden_room_v3.h"
#include "network/raw_intercept.h"
#include "network/p2p/pair_engine.h"

namespace Network::P2P {

class CreatorPairs : public CodeRoomPairs {
public:
    /// The room as the hub sealed it: the roster (the creator is its coordinator) and the members' room addresses
    /// in roster order. On the hub's thread, after each roster and map the hub sends.
    virtual void SetRoom(const eden_room_m2_roster_info& roster, const eden_room_m2_roster_addresses& addresses,
                         std::span<const std::uint8_t, 16> self) = 0;
    /// A pair session the hub sealed for the creator with one guest (seal_own_intro): the engine owns `pair` from
    /// here (also when it refuses it). `room` is the guest's observed room address, the pair's only candidate.
    virtual bool AdoptOwnPair(eden_room_m2_pair* pair, eden_room_m2_intro_info& intro, std::uint64_t opened_ms,
                              const Endpoint& room) = 0;
    /// A raw datagram the hub's room socket received from `from`: true when it was this engine's (a pair frame of a
    /// creator pair from exactly that pair's room address), false to leave it to the hub.
    virtual bool OnRoomDatagram(const Endpoint& from, std::span<const std::uint8_t> data) = 0;
    /// The hub's idle pass on its service thread: the engine's timers (probes, stalls, recovery, routes).
    virtual void OnHubIdle() = 0;

    // Routes with the creator as an endpoint, all on the hub's room service thread. The hub holds the pool: it opens
    // the creator's end of an allocation (relay_path_own), applies a healthy return to it (return_own), frees the
    // grants the engine gives up (release_own) and ends its end when anyone else's release frees the grant. The
    // engine proves, carries, samples and ends it as any endpoint's route. The core calls below run under the
    // engine's own lock and send nothing.

    /// The creator's end of the room route for its pair with `guest`: `open` gets that pair's session and answers
    /// the path (relay_path_own; null: refused), which becomes the pair's route. False: no such pair, or refused.
    virtual bool OpenOwnRoute(std::span<const std::uint8_t, 16> guest,
                              const std::function<eden_room_m3b_relay_path*(eden_room_m2_pair*)>& open) = 0;
    /// A healthy return of the route to `guest`: `apply` gives the hub's receipt to its path (return_own) and answers
    /// the drain's end (0: refused). The route then sends nothing more and ends as returned at that time.
    virtual bool ReturnOwnRoute(std::span<const std::uint8_t, 16> guest,
                                const std::function<std::uint64_t(eden_room_m3b_relay_path*)>& apply) = 0;
    /// The grant of the route to `guest` was freed by someone else (a member's release, a party left): it is lost.
    virtual void DropOwnRoute(std::span<const std::uint8_t, 16> guest, const char* why) = 0;
    /// The routes the engine gave up since the last call (never proved, stalled), with `failed` (the carrier is
    /// barred for the pair, release_own). The hub frees each grant and tells the other participants.
    virtual std::vector<std::pair<std::array<std::uint8_t, 16>, bool>> TakeOwnReleases() = 0;
    /// The pool's consent snapshot for the engine's relay state (eden_room_m3b_relay_pool_consent; owned from here,
    /// null: none). Given again whenever the hub tells a new snapshot.
    virtual void SetOwnConsent(eden_room_m3b_relay_consent* consent) = 0;
    /// The live samples of the creator's own pairs in roster order (observe_creator_pairs). False: none sampled.
    virtual bool SampleOwnLegs(std::uint64_t now, eden_room_m3b_relay_leg_sample (&legs)[8],
                               std::uint16_t& ack_delay, std::uint64_t& sampled_at) = 0;
    /// The guests whose pair with the creator is direct both ways now (the creator's proved legs).
    virtual std::vector<std::array<std::uint8_t, 16>> DirectOwnPairs() const = 0;
    /// The hub's hand-over is under way (true from its check on; false again once refused or cancelled). On, every
    /// creator pair goes back to the hub path with the existing fallback and its route ends without drain (contract
    /// 4.8); nothing recovers or routes until it is off again.
    virtual void SetHandOver(bool active) = 0;
    /// Last in the room's service pass (Ruling 1264): one recovery datagram for a creator pair that ended, to that
    /// seat's room address only, into the room socket's spare slot (sent by the room after this returns). Nothing
    /// while a hand-over runs.
    virtual void OnHubSpare(Network::RawIntercept::Spare& out) = 0;
};

/// The room creator's engine. The hub binds its sink (Bind): `datagram` on the room socket, `relay` into the hub's
/// own forwarding as from the creator, `deliver` and `room` into the creator's own room member.
std::shared_ptr<CreatorPairs> MakeCreatorPairs(std::function<void(const std::string&)> trace);

} // namespace Network::P2P
