// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.2 volunteering (CONTRACT-volunteer.md a6c5a2c2, Rulings 1269-1284): the process-wide, default-off volunteer.
// While the player's setting is on and the program is open, one code-free core worker (eden_room_m3b_volunteer_open)
// runs on its own thread and its own UDP socket: it offers a place in the public volunteer directory, keeps standby
// tickets for rooms that sign up, and carries at most one outside route (another room's newcomer) over the EDRA
// tunnel. Opt-out and program exit stop it in the same pass. In-room routing never depends on any of this.
//
// Own gameplay first: while this program is in a room, nothing new is taken (the core's AllowNew is off) and an
// already committed route shares the member's forwarder (its byte window: the core's 32 KiB per direction over 17 x
// 63 ms) and the member's per-pass share of its raw queue, after the member's own traffic and its own room's grants.
// The forwarder is only touched under the pair engine's lock, and nothing is sent, waited for or ticked under it: the
// core's send callback there only queues, and the queue goes out on the volunteer's socket after the lock.
//
// Logs: fixed texts and counts only (never a code, address, port or id).

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "network/p2p/volunteer_policy.h"

struct eden_room_m3b_relay_forwarder; // eden_room_v3.h (the adapter's, network_p2p only)

namespace Network::P2P {

class CodeRoomPairs;

/// True when this build links the core's volunteer calls (eden_room_m3b_volunteer_open and the outside seats).
bool VolunteeringAvailable();

struct VolunteerOptions {
    std::vector<std::string> bootstrap_nodes;   ///< Empty: DefaultBootstrapNodes().
    std::uint64_t bootstrap_dns_timeout_ms = 3'000;
    bool allow_loopback = false;                ///< Tests only: bind 127.0.0.1 and take loopback peers.
    std::uint32_t pass_ms = 20;                 ///< The worker's pass (socket wait bound).
    std::function<void(const std::string&)> trace;
    /// Tests only: overrides "this program is in a room" (own match). Empty: an active hub or a live joined engine.
    std::function<bool()> test_own_match;
};

/// Tests only (VolunteerOptions::allow_loopback, SessionOptions::allow_loopback): the volunteer's public view of the
/// loopback network. The code-free worker opens with lan=0, so the core keeps only public seeds (room.rs
/// allowed_seed/public); on loopback the worker therefore sees 127.0.0.1 as this address (same port) and maps it back
/// on every send. 192.88.99.1: passes the core's public() filter, in the retired 6to4 relay anycast block (RFC 7526),
/// and never leaves a socket (mapped back before every send). Unused when allow_loopback is false.
inline constexpr std::uint32_t TestLoopbackPublicIpv4 = 0xC0586301u; // 192.88.99.1

/// Counts only (R1265 D style).
struct VolunteerCounts {
    std::uint32_t running = 0;               ///< 1 while a worker runs.
    std::uint64_t opened = 0, open_failed = 0, stopped = 0, service_refused = 0, optout_refused = 0;
    std::uint64_t passes = 0;                ///< Worker passes.
    std::uint64_t received = 0;              ///< Datagrams read from the volunteer socket.
    std::uint64_t ingested = 0;              ///< ... the core's ingress queued for its tick.
    std::uint64_t ingest_dropped = 0;        ///< ... it consumed at once without queuing (its own drop counts).
    std::uint64_t tunnel_unrouted = 0;       ///< EDRA frames no live outside route took (handed to the ingress).
    std::uint64_t ingest_not_mine = 0;       ///< ... it called not its own (dropped: nothing else reads this socket).
    std::uint64_t ingest_refused = 0;        ///< ... it refused (result not OK).
    std::uint64_t forwarded = 0;             ///< Outside-route datagrams carried on (sent whole).
    std::uint64_t forwarded_bytes = 0;       ///< UDP payload bytes of `forwarded`.
    std::uint64_t forward_consumed = 0;      ///< Frames the route consumed without a send (renewal with no reply).
    std::uint64_t forward_refused = 0;       ///< Route frames refused by the pass's share (own gameplay first).
    std::uint64_t forward_declined = 0;      ///< Datagrams of a consumed frame's call that the call could not take.
    std::uint64_t forward_shared = 0;        ///< Forward calls on the member's own forwarder (in a room).
    std::uint64_t send_failed = 0;           ///< Datagrams the socket refused.
    std::uint64_t ticks = 0, tick_refused = 0;
    std::uint64_t busy = 0, unused_tickets = 0; ///< The core's own counts (busy answers, tickets that never carried).
    std::uint64_t counts_refused = 0;
    std::uint64_t seed_refused = 0;          ///< Bootstrap answers eden_room_v3_seed refused.
    std::uint64_t open_seeds = 0;            ///< Seeds handed to the worker at its open (first bootstrap answers).
    std::uint64_t sent = 0;                  ///< Datagrams the core sent on the worker socket (whole).
    std::uint64_t send_would_block = 0;      ///< ... the socket refused for now (the core retries).
    std::uint32_t tick_published = 0;        ///< The last tick's poll: publications the core counts as made.
    std::uint32_t tick_acks = 0;             ///< The last tick's poll: DHT acknowledgements.
    std::uint64_t reclaims = 0;              ///< Passes told Reclaim (a blocked pair of the own room).
};

/// The player's setting (Volunteering::Setting): off until turned on. On starts the worker if the program is open;
/// off stops it in the same pass (the call returns after that pass). Safe from any thread but the worker's.
void SetVolunteering(bool on);
/// The setting as last set.
bool VolunteeringOn();
/// Options for the next worker (before turning the setting on; a running worker keeps its own).
void SetVolunteerOptions(VolunteerOptions options);
/// Program exit: the worker stops in the same pass and no later one starts, whatever the setting.
void StopVolunteering();
/// The program is open again after StopVolunteering. Android keeps the process when its main screen finishes and
/// opens the next one in it: without this the stored setting would start nothing until the process ends. Starts no
/// worker itself; apply the setting after it.
void ReopenVolunteering();
/// After StopVolunteering (tests only): the program counts as open again.
void ResetVolunteeringForTests();
VolunteerCounts VolunteerCount();

/// Ruling 1288: an enable the core refuses (no lookup place fits, or called too late) is counted, never dropped
/// silently. Process-wide, any thread.
enum class RefusedEnable { MemberAdmission, OutsideAdmission, SessionPaths };
void CountRefusedEnable(RefusedEnable which);
struct RefusedEnableCounts {
    std::uint64_t member_admission = 0;  ///< eden_room_m3b_member_admission_enable refusals (creator and guest).
    std::uint64_t outside_admission = 0; ///< eden_room_m3b_volunteer_admission_enable refusals (creator and guest).
    std::uint64_t session_paths = 0;     ///< eden_room_m3c_session_paths_enable refusals (creator and guest).
};
RefusedEnableCounts RefusedEnables();

/// The joined guest engine of this program's current room (AttachCodeRoomPairs registers it): its forwarder and its
/// raw-queue share are what an outside route shares while the program is in a room.
void SetVolunteerShare(const std::shared_ptr<CodeRoomPairs>& pairs);

} // namespace Network::P2P
