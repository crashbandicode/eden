// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/pair_engine.h"

#ifndef EDEN_P2P_ROOM_M2

namespace Network::P2P {
bool PairsAvailable() {
    return false;
}
bool RecoveryAvailable() {
    return false;
}
bool HandOverAvailable() {
    return false;
}
bool PlannedAvailable() {
    return false;
}
bool PlannedAbortAvailable() {
    return false;
}
bool PlannedVerifyAvailable() {
    return false;
}
bool HandOverCheckAvailable() {
    return false;
}
bool RelayIntentAvailable() {
    return false;
}
bool RelayStreamAvailable() {
    return false;
}
} // namespace Network::P2P

#else

#include <algorithm>
#include <iterator>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include "monocypher.h"
#include "network/p2p/creator_pairs.h"
#ifdef EDEN_P2P_MEMBER_ADMISSION
#include "network/p2p/admission_guest.h"
#endif
#include "network/p2p/early_frames.h"
#include "network/p2p/os_random.h"
#include "network/p2p/relay_peaks.h"
#include "network/p2p/room_v3_abi.h"
#include "network/p2p/stage_3b.h"

namespace Network::P2P {

bool PairsAvailable() {
    return true;
}

bool RecoveryAvailable() {
#ifdef EDEN_P2P_ROOM_RECOVERY
    return true;
#else
    return false;
#endif
}

bool HandOverAvailable() {
#ifdef EDEN_P2P_ROOM_M3
    return true;
#else
    return false;
#endif
}

bool PlannedAvailable() {
#ifdef EDEN_P2P_ROOM_PLANNED
    return true;
#else
    return false;
#endif
}

bool PlannedAbortAvailable() {
#if defined(EDEN_P2P_ROOM_PLANNED) && defined(EDEN_ROOM_M3B_PLANNED_ABORT)
    return true;
#else
    return false;
#endif
}

bool PlannedVerifyAvailable() {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    return true;
#else
    return false;
#endif
}

bool HandOverCheckAvailable() {
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
    return true;
#else
    return false;
#endif
}

bool RelayIntentAvailable() {
#ifdef EDEN_P2P_ROOM_RELAY
    return true;
#else
    return false;
#endif
}

bool RelayStreamAvailable() {
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
    return true;
#else
    return false;
#endif
}

namespace {

using RoomAbi::FromAbi;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;
using MemberId = std::array<std::uint8_t, 16>;

constexpr std::uint8_t ControlType = 0x1a;
constexpr std::uint8_t RelayType = 0x1b;
constexpr std::uint8_t IntroKind = 1;
constexpr std::uint8_t RosterKind = 2;
constexpr std::uint8_t AddressesKind = 4;
#ifdef EDEN_P2P_ROOM_M3
constexpr std::uint8_t SnapshotKind = 3;    ///< The live snapshot, sealed while the creator is leased.
constexpr std::uint8_t VoterRosterKind = 6; ///< The creator's live cohort, sent only at a hand-over.
constexpr std::uint8_t AuthorityKind = 7;   ///< An EDAE message on the control.
constexpr std::uint8_t CertificationKind = 11; ///< The host's background certification (Ruling 753).
#ifdef EDEN_P2P_ROOM_PLANNED
constexpr std::uint8_t PlannedRosterKind = 10; ///< The planned flow's live cohort (EDMI 10), before the snapshot.
#endif
#ifdef EDEN_P2P_ROOM_RELAY
constexpr std::uint8_t RelayConsentKind = 13; ///< The coordinator's relay consent snapshot (EDMI 13).
constexpr std::uint8_t RelayGrantKind = 14;   ///< Relay grant material (EDMI 14).
/// What this member forwards for others takes at most half of the member's raw queue (RoomMember's
/// CodeQueueLimit of 128) between two of its drains, so that its own datagrams always find room: a full queue
/// refuses them and sends their pairs back to the hub.
constexpr std::size_t ForwardPerPass = 64;
#endif
/// A guest signs the creator's removal once its lease vote is no longer held (5 s), within this long.
constexpr std::uint64_t RemovalWaitMs = 8'000;
/// The successor turn rule (both products): a guest with a proved route to every other staying guest asks at
/// installed + place x the core's successor turn (1 s), asks again with the next sequence after its ask-again window
/// (2 s) without a majority, and the room ends when nobody has a lease 20 s after the removal. The turn and the
/// ask-again window come from the core's timing (PairTiming).
constexpr std::uint64_t SuccessionMs = 20'000;
#endif

constexpr std::size_t PayloadMax = EDEN_ROOM_M2_PAIR_PAYLOAD_MAX;
constexpr std::size_t FrameMax = PayloadMax + EDEN_ROOM_M2_PAIR_OVERHEAD;
constexpr std::uint64_t CountsEveryMs = 30'000; ///< Log only: the per-pair counts lines.
// From the core's timing (PairTiming, Ruling 855), read once per engine: the probe interval (200 ms); the ACK wait
// (250 ms, the stall timeout); ack_strikes (2, R828 item 1a: the first ACK-wait timeout of a direct path copies its
// unacknowledged frames on the hub and keeps the route, the second consecutive one without direct evidence falls
// back; no timer of its own); and direct_window (8: the core seals a direct frame only while fewer than this many
// await acknowledgement, so the engine's copies of them never exceed it).

// An IdProxyPacket room message: type, local (family, ip[4], port), remote (family, ip[4], port), protocol,
// broadcast, then the u32 length of the data and the data.
constexpr std::uint8_t ProxyType = 0x05;
constexpr std::size_t ProxyFixed = 1 + 2 * (1 + 4 + 2) + 1 + 1 + 4;
constexpr std::size_t ProxyLocalIp = 2;
constexpr std::size_t ProxyRemoteIp = 9;
constexpr std::size_t ProxyBroadcast = 16;

bool StartsWith(std::span<const std::uint8_t> data, const char (&magic)[6]) {
    return data.size() >= 5 && std::memcmp(data.data(), magic, 5) == 0;
}

/// Exactly one unicast room message.
bool IsUnicastMessage(std::span<const std::uint8_t> message) {
    return message.size() > ProxyFixed && message.size() <= PayloadMax && message[0] == ProxyType &&
           message[ProxyBroadcast] == 0;
}

#ifdef EDEN_P2P_ROOM_STREAM
// The game's broadcast stream (R1002 C, contract of 21:32Z): EDMT v2 kind 9, body = the 8-byte feedback, then the
// addressed proxy packet; at most the pair payload together. The core's open names it result kind 7.
constexpr std::uint8_t StreamFrameKind = 9;
constexpr std::uint32_t StreamOpened = 7;
constexpr std::size_t StreamPayloadMax = EDEN_ROOM_M3B_STREAM_PAYLOAD_MAX;
static_assert(StreamPayloadMax == PayloadMax - 8);

/// A game broadcast as the room member offers it (one complete proxy packet, broadcast flag set).
bool IsBroadcastMessage(std::span<const std::uint8_t> message) {
    return message.size() > ProxyFixed && message[0] == ProxyType && message[ProxyBroadcast] == 1;
}
#endif

#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
static_assert(M3b::ShadowFrame == EDEN_ROOM_M3B_SHADOW_LEN);
static_assert(M3b::DrainSealed == EDEN_ROOM_M3B_PAIR_MARKER_LEN);
static_assert(1 + M3b::DrainSealed == Network::StandbyDrainFrame && M3b::Drain == Network::StandbyDrainTag);
static_assert(M3b::Carried == Network::StandbyCarried);
/// Most game messages held for draining pairs (they go on in order once the drain ends).
constexpr std::size_t HeldLimit = 256;

/// Part 3b: one replacement leg, the adapter's shadow control (owned; it keeps no reference to the pair).
class ShadowLeg final : public M3b::Leg {
public:
    explicit ShadowLeg(eden_room_m3b_shadow* shadow_) : shadow{shadow_} {}
    ~ShadowLeg() override {
        eden_room_m3b_shadow_stop(shadow);
    }
    ShadowLeg(const ShadowLeg&) = delete;
    ShadowLeg& operator=(const ShadowLeg&) = delete;

    std::optional<M3b::Bytes> Seal(M3b::Phase phase, const M3b::Boundary& boundary) override {
        M3b::Bytes out(EDEN_ROOM_M3B_SHADOW_LEN);
        if (eden_room_m3b_shadow_seal(shadow, static_cast<std::uint32_t>(phase), boundary.data(), out.data()) !=
            EDEN_DHT_OK) {
            return std::nullopt;
        }
        return out;
    }
    bool Queued(M3b::Phase phase) override {
        return eden_room_m3b_shadow_queued(shadow, static_cast<std::uint32_t>(phase)) == EDEN_DHT_OK;
    }
    bool Open(M3b::Phase phase, const M3b::Boundary& boundary, std::span<const std::uint8_t> frame) override {
        return frame.size() == EDEN_ROOM_M3B_SHADOW_LEN &&
               eden_room_m3b_shadow_open(shadow, static_cast<std::uint32_t>(phase), boundary.data(), frame.data()) ==
                   EDEN_DHT_OK;
    }
    bool Confirmed(M3b::Phase phase) const override {
        return eden_room_m3b_shadow_confirmed(shadow, static_cast<std::uint32_t>(phase)) == EDEN_DHT_OK;
    }

private:
    eden_room_m3b_shadow* shadow;
};
#endif

class GuestPairs final : public CreatorPairs, public std::enable_shared_from_this<GuestPairs> {
public:
    GuestPairs(TakeGuestControl take_, std::function<void(const std::string&)> trace_,
               std::optional<InterfaceInfo> local_pair_lan_, WithGuestWorker worker_ = {})
        : take{std::move(take_)}, trace{std::move(trace_)}, local_pair_lan{local_pair_lan_} {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        worker = std::move(worker_);
#else
        (void)worker_;
#endif
        // Fatal for the engine without the core's timing (Ruling 855): this guest stays on the hub.
        if (const auto& core = RoomAbi::PairTiming()) {
            timing = *core;
        } else {
            failed = true;
            Trace("core timing refused; this guest stays on the hub");
        }
    }

    /// 0.3.1 (R1250 A): the room creator's own engine. It holds no member control (Seated without one); its roster,
    /// addresses and pair sessions come from the hub, and its datagrams leave on the room socket.
    struct CreatorRole {};
    GuestPairs(CreatorRole, std::function<void(const std::string&)> trace_)
        : trace{std::move(trace_)}, creator_role{true} {
        if (const auto& core = RoomAbi::PairTiming()) {
            timing = *core;
        } else {
            failed = true;
            Trace("core timing refused; the creator plays over the room connection");
        }
    }

    ~GuestPairs() override {
        TraceCounts("end");
#ifdef EDEN_P2P_MEMBER_ADMISSION
        ClearCarrier(); // forwarding and publication end before the forwarder and the control
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        StopRelayRoute();
        StopForwarder("end");
#ifdef EDEN_P2P_ROOM_ROUTING
        ClearRoomGrants("end"); // on the same forwarder, before it stops
#endif
        eden_room_m3b_relay_forwarder_stop(forwarder);
        forwarder = nullptr;
#endif
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        StopChairStreams(nullptr);
#endif
        for (auto& [id, pair] : pairs) {
            eden_room_m2_pair_stop(pair.handle);
        }
        pairs.clear();
#ifdef EDEN_P2P_ROOM_M3
        eden_room_m3_lease_attempt_stop(asking);
        eden_room_m3_lease_stop(successor_lease);
        if (follow_control != nullptr) {
            eden_room_m2_control_stop(follow_control);
        }
        eden_room_m3_snapshot_stop(snapshot);
        eden_room_m3_roster_stop(next_cohort);
        eden_room_m3_roster_stop(cohort);
#ifdef EDEN_P2P_ROOM_PLANNED
        ClearPlanned();
#endif
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        StopCarried("end"); // after its pairs: none is left to end
#endif
        StopCertification();
        if (voter != nullptr) {
            eden_room_m3_voter_stop(voter);
        }
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        ClearRelayConsent();
#endif
        if (control != nullptr) {
            eden_room_m2_control_stop(control);
        }
    }

    bool VoterKeySent() const override {
        std::lock_guard lock{mutex};
        return voter_key_sent;
    }

#ifdef EDEN_P2P_PLANNED_FIXTURES
    void SetRelayRefusalForTest(std::function<bool()> refuse) override {
        std::lock_guard lock{mutex};
        refuse_for_test = std::move(refuse);
    }
    void SetMemberTupleForTest(const Endpoint& wire_end, const Endpoint& real) override {
        std::lock_guard lock{mutex};
        member_tuple_for_test.emplace_back(wire_end, real);
    }
#endif

    void SetRelayConsentSource(std::function<bool()> source) override {
#ifdef EDEN_P2P_ROOM_RELAY
        std::lock_guard lock{mutex};
        relay_source = std::move(source);
#else
        (void)source;
#endif
    }

    std::uint32_t RelayingFor() const override {
        return relaying.load();
    }

#if defined(EDEN_P2P_VOLUNTEER) && defined(EDEN_P2P_ROOM_RELAY)
    // --- 0.3.2 volunteering: an outside route shares this member's forwarder (CONTRACT-volunteer.md line 45) ----------
    //
    // While this program is in a room, the volunteer's committed outside route (another room's newcomer) spends the
    // same forwarder byte window as this member's room grants (the core's 32 KiB per direction over 17 x 63 ms) and
    // the same per-pass share of the raw queue (ForwardPerPass), after the member's own traffic and its room's grants.
    // Called on the volunteer's worker thread under this engine's lock; `forward` only queues (volunteer.cpp sends
    // after the lock), so nothing is sent, waited for or ticked here.
    int VolunteerForward(const std::function<bool(eden_room_m3b_relay_forwarder*, bool)>& forward) override {
        std::lock_guard lock{mutex};
        if (failed || departing || returning || moved || control == nullptr) {
            return -1; // not a live member: the volunteer uses its own forwarder
        }
        if (forwarder == nullptr) {
            (void)EnsureForwarder(); // with the peaks; normally already there since the join
            if (forwarder == nullptr) {
                ++counters.volunteer_share_refused;
                return -1;
            }
        }
        // Ruling 1296: from the blocked pair's install on, the outside route gets no slot here, so it carries nothing
        // more even before the volunteer's next pass takes the reclaim and closes it.
        const bool allow = !volunteer_reclaim.load() &&
                           Volunteering::OutsideMayForward(forward_in_pass, volunteer_in_pass, ForwardPerPass);
        if (!allow) {
            // This pass's share is used up, or the rest of it is kept for the room's own frames (Ruling 1295 C): an
            // outside frame gets no send.
            ++counters.volunteer_share_closed;
        }
        if (!forward(forwarder, allow)) {
            return 0;
        }
        ++forward_in_pass;
        ++volunteer_in_pass;
        ++counters.volunteer_forwarded;
        return 1;
    }

    bool InRoom() const override {
        std::lock_guard lock{mutex};
        return control != nullptr && !failed && !departing;
    }

    bool TakeVolunteerReclaim() override {
        return volunteer_reclaim.exchange(false);
    }
#endif

    bool BeginDeparture() override {
#ifdef EDEN_P2P_ROOM_CERTIFY
        std::lock_guard lock{mutex};
        // Only an ordinary member of the live electorate, never in a hand-over (no such notice during retirement).
        const bool handing_over = view.cohort || view.voted || view.snapshot || view.removal_voted || view.asked ||
                                  view.leased || view.followed || view.voted_next || view.restored || returning;
        if (failed || departing || certification == nullptr || voter == nullptr || control == nullptr ||
            !voter_key_sent || handing_over) {
            return false;
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        if (PlannedFenced()) {
            return false; // no old-term departure vote during or after verified retirement
        }
        ClearPlanned();
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        relay_pending.reset();
#endif
        outbox.clear(); // discard unsubmitted ordinary replies before the leave notice
#ifdef EDEN_P2P_MEMBER_ADMISSION
        ClearCarrier(); // contract: a departure withdraws the nomination and ends what this member carries, at once
#endif
        departing = true;
        early_frames.Clear();
        Trace("departure: leaving with the vote carried");
        return true;
#else
        return false;
#endif
    }

    bool DepartureVoted() const override {
        std::lock_guard lock{mutex};
        return departure_voted && outbox.empty();
    }

    HandOverView HandOver() const override {
        std::lock_guard lock{mutex};
        auto seen = view;
#ifdef EDEN_P2P_ROOM_M3
        // Reported once the key and EDAE 7 left this engine for the member's queue, ahead of the Join.
        seen.reported = returning && report_queued && !voter_key && outbox.empty();
#endif
        return seen;
    }

#ifdef EDEN_P2P_ROOM_M3
    std::shared_ptr<CodeRoomHub> OpenSuccessor(const SessionOptions& options, std::shared_ptr<StepTimeline> timeline,
                                               AdoptedSocket::Native socket, Failure& failure) override {
        std::lock_guard lock{mutex};
        failure = Failure::None;
#ifdef EDEN_P2P_ROOM_PLANNED
        if (PlannedFenced() && !PlannedSuccession()) {
            failure = Failure::Busy;
            return nullptr;
        }
#endif
        const auto own = addresses.find(self_id);
        if (!view.leased || view.restored || successor_lease == nullptr || SuccessionSnapshot() == nullptr ||
            own == addresses.end()) {
            failure = Failure::Busy;
            return nullptr;
        }
        SuccessorSeed seed;
        seed.snapshot = SuccessionSnapshot();
        seed.voter = voter;
        seed.roster = RemovalTo();
        seed.lease = &successor_lease;
        seed.term = next_term;
        seed.capacity = grant.capacity;
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (planned_removal) {
            // Part 5: the staged successor opens on its confirmed legs, one per follower.
            seed.plan = &planned_plan;
            seed.prepared = planned_prepared.data();
            seed.retired = planned_retire.data();
            for (const auto& id : staying) {
                const auto leg = planned_shadows.find(id);
                if (leg == planned_shadows.end()) {
                    failure = Failure::NoDirectRoute;
                    return nullptr;
                }
                seed.shadows.push_back(leg->second);
            }
        }
#endif
        for (const auto& id : staying) {
            if (planned_removal) {
                break; // the staged legs above stand for the pairs
            }
            const auto it = pairs.find(id);
            if (it == pairs.end()) {
                failure = Failure::NoDirectRoute;
                return nullptr;
            }
            seed.pairs.push_back(it->second.handle);
        }
        std::copy(std::begin(grant.room), std::end(grant.room), seed.room.begin());
        seed.self = self_id;
        seed.self_address = own->second;
        seed.request_digest = ask_digest;
        seed.socket = socket;
#ifdef EDEN_P2P_ROOM_RECOVERY
        if (RecoveryOwner() != nullptr) {
            seed.recovery = recovery_owner; // the socket's one owner moves on with the socket
        }
#endif
        auto hub = CodeRoomHub::Restore(options, std::move(timeline), seed, failure);
        if (!hub) {
            Trace("successor room not restored");
            return nullptr;
        }
        voter = seed.voter; // null: the successor's hub has it
        view.restored = true;
        Trace("successor room restored");
        return hub;
    }

    bool ReportInstalled() override {
        std::lock_guard lock{mutex};
#ifdef EDEN_P2P_ROOM_PLANNED
        if (PlannedFenced() && !PlannedSuccession()) {
            return false;
        }
#endif
        if (!view.restored || install_reported || !outbox.empty() || voter_key) {
            return false;
        }
        install_reported = true;
        // Do not leave a delayed success in the retry queue if the old connection cannot take it.
        if (!Queue(EDEN_ROOM_M3_SUCCESSOR_ATTACHED, ask_digest) || !outbox.empty()) {
            outbox.clear();
            return false;
        }
        return true;
    }

    std::optional<Endpoint> SuccessorRoute() const override {
        std::lock_guard lock{mutex};
        return view.followed ? successor_route : std::nullopt;
    }

    bool PrepareReturn() override {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        // The seat's resume (the tunnel's pass, on the member's servicing thread) uses this engine's member control
        // after ResumeScope released the engine lock. That control stops below, on this thread: end the resume first,
        // which waits for a pass under way. Before the engine lock, never under it (the resume calls take this lock
        // inside the tunnel's own). The seat belonged to the old creator's room; the successor's is a new one.
        if (admission) {
            admission->EndResume();
            seat_volunteer.store(false);
        }
#endif
        std::lock_guard lock{mutex};
#ifdef EDEN_P2P_ROOM_PLANNED
        if (PlannedFenced() && !PlannedSuccession()) {
            return false;
        }
#endif
        if (!view.followed || follow_control == nullptr || !successor_route || returning) {
            return false;
        }
        // Which pairs carry on (Ruling 856 a): after a planned Retire whose stage committed into the retained set,
        // each pair installed there keeps its handle, route and dispatch, as long as its member is a guest of the
        // successor's room (a staying member other than the successor). Every other pair ends here with the old
        // creator's channels, as in the leased flow. The successor still introduces every two members again (the
        // inventory skip, R856 d, waits for its pin); the introduction then replaces the pair once.
        const auto carried = [&](const MemberId& id, const Pair& pair) {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            return planned_removal && planned_retained != nullptr && pair.retained && id != PlannedCandidateId() &&
                   std::find(staying.begin(), staying.end(), id) != staying.end();
#else
            (void)id;
            (void)pair;
            return false;
#endif
        };
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (planned_removal) {
            // The retired stage ends here: its legs and standby leg. Held game data went on at the commit; any still
            // held belongs to a pair that ends below.
            planned_shadows.clear();
            stage.reset();
            if (standby) {
                standby->Close();
                standby.reset();
            }
            counters.refused += held.size();
            held.clear();
        }
#endif
        TraceCounts("handover");
#ifdef EDEN_P2P_ROOM_RELAY
        StopRelayRoute(); // a grant of the old control's relay pool
        StopForwarder("handover");
#endif
#ifdef EDEN_P2P_ROOM_ROUTING
        ClearRoomGrants("handover");
#endif
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        StopChairStreams("handover"); // a term change invalidates the handle
#endif
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        StopHandOverAsk(); // before the admitted control it was opened on retires
#endif
        std::size_t kept = 0;
        carried_marks.clear();
        for (auto it = pairs.begin(); it != pairs.end();) {
            if (carried(it->first, it->second)) {
                // Recorded at the event: the pair as kept, for the equality traced when an introduction replaces it.
                carried_marks[it->first] = {it->second.instance, it->second.incarnation};
                Trace(std::string{"carried pair kept retained="} + (it->second.retained ? "1" : "0") +
                      " incarnation_set=" + (it->second.incarnation != 0 ? "1" : "0"));
                ++kept;
                ++it;
                continue;
            }
            eden_room_m2_pair_stop(it->second.handle);
            it = pairs.erase(it);
        }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        // The retained set owns the carried pairs' next-term links: it outlives the old control and the attempt
        // (Ruling 856 b), until the engine ends or the next attempt prepares.
        if (kept != 0) {
            eden_room_m3b_pairs_stop(retained_pairs);
            retained_pairs = planned_retained;
            planned_retained = nullptr;
        }
#endif
        Trace("pairs carried=" + std::to_string(kept));
#ifdef EDEN_P2P_MEMBER_ADMISSION
        ClearCarrier(); // the old term's control goes: nothing carried survives it (R1265 B: a term change)
#endif
        if (control != nullptr) {
            eden_room_m2_control_stop(control);
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        ClearPlanned(); // never carry old-control attempts to the restored channel
#endif
        control = follow_control;
        follow_control = nullptr;
        // Its certification state belonged to the old control; the successor's first frame opens a new one.
        StopCertification();
        grant.coordinator_generation = next_term;
        roster = {};
        roster_count = 0;
        early_frames.Clear(); // nothing of the old host's room is introduced any more
        // A returning member keeps its room address (the successor restores it): a carried pair's messages are
        // checked against the same two addresses until the successor's map replaces them.
        std::erase_if(addresses, [this](const auto& entry) {
            return entry.first != self_id && !pairs.contains(entry.first);
        });
        outbox.clear();
#ifdef EDEN_P2P_ROOM_RELAY
        relay_pending.reset();
        relay_on_for.reset();
        ClearRelayConsent(); // opened on the old control
        relay_report_queued.reset();
        relay_answer_queued.reset();
#endif
        voter_key.reset();
        returning = true;
        report_queued = false;
        Trace("returns to the successor");
        return true;
    }
#endif

#ifdef EDEN_P2P_ROOM_M3
    void SettleReturn() override {
        std::lock_guard lock{mutex};
        if (!returning) {
            return;
        }
        // The change of the host is over for this member. What it kept for that one is gone; its voting key with the
        // certified electorate, the control at the new host and the carried pairs stay. The next change starts as the
        // first one did.
        eden_room_m3_lease_attempt_stop(std::exchange(asking, nullptr));
        eden_room_m3_lease_stop(std::exchange(successor_lease, nullptr));
        eden_room_m3_snapshot_stop(std::exchange(snapshot, nullptr));
        eden_room_m3_roster_stop(std::exchange(next_cohort, nullptr));
        eden_room_m3_roster_stop(std::exchange(cohort, nullptr));
        cohort_generation = 0;
        removal_pending = false;
        removal_until = 0;
        removal_digest = {};
        removal_old.clear();
        removal_new.clear();
        next_members.clear();
        staying.clear();
        installed_ms = 0;
        place = 0;
        ask_started = 0;
        ask_digest = {};
        ask_ballots.clear();
        voted_for.reset();
        early_request.reset();
        successor_route.reset();
        followed_digest = {};
        install_reported = false;
        report_queued = false;
        returning = false;
        moved = true;
        view = {};
        Trace("settled at the new host");
    }
#endif

    void Bind(Sink sink_) override {
        std::lock_guard lock{mutex};
        sink = std::move(sink_);
    }

    void OnFrame(std::uint8_t type, std::span<const std::uint8_t> body) override {
        std::vector<std::vector<std::uint8_t>> deliveries;
        {
            std::unique_lock lock{mutex};
            if (departing) {
#ifdef EDEN_P2P_ROOM_CERTIFY
                if (!departure_voted && type == ControlType && body.size() >= 16 &&
                    StartsWith(body, "EDMI\x01") && body[5] == CertificationKind) {
                    OnCertification(body);
                }
#endif
                return;
            }
            if (type == ControlType) {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
                if (verifying_retire) {
                    return; // only the ordered old member loop can start receipt verification
                }
#endif
                OnControl(body);
                OpenEarly(deliveries);
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
                if (prepare_message && !planned_verified && !verifying_prepare) {
                    VerifyPrepare(lock);
                }
                if (verifying_retire) {
                    VerifyRetire(lock);
                }
#endif
            } else if (type == RelayType && body.size() > 16) {
                MemberId from{};
                std::copy_n(body.begin(), 16, from.begin());
                if (!KeepEarly(from, body.subspan(16))) {
                    OnPairFrame(from, nullptr, body.subspan(16), deliveries);
                }
            }
        }
        Deliver(deliveries);
    }

    bool Route(std::span<const std::uint8_t> message) override {
#ifdef EDEN_P2P_ROOM_STREAM
        if (IsBroadcastMessage(message)) {
            return RouteBroadcast(message);
        }
#endif
        if (!IsUnicastMessage(message)) {
            return false;
        }
        std::lock_guard lock{mutex};
        if (departing || addresses.empty() || !Seated()) {
            return false;
        }
        const std::array<std::uint8_t, 4> to{message[ProxyRemoteIp], message[ProxyRemoteIp + 1],
                                             message[ProxyRemoteIp + 2], message[ProxyRemoteIp + 3]};
        const auto member = MemberAt(to);
        if (!member) {
            return false; // the host, or nobody this guest has a pair with
        }
        const auto it = pairs.find(*member);
        if (it == pairs.end()) {
            return false;
        }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        // A draining pair takes no new data before its boundary: held in order, sent when the drain ends.
        if (stage && stage->Draining(*member)) {
            if (held.size() >= HeldLimit) {
                ++held_dropped;
                ++counters.refused;
            } else {
                held.emplace_back(*member, std::vector<std::uint8_t>(message.begin(), message.end()));
            }
            return true;
        }
#endif
#if defined(EDEN_P2P_ROOM_STREAM) && defined(EDEN_P2P_ROOM_ROUTING)
        if (SendOnDetour(it->first, it->second, message)) {
            return true; // R1248: on the pair's detour, as its broadcast copies (no order promise there)
        }
#endif
        Send(it->first, it->second, message);
        return true; // once a pair exists, its member's messages stay on it in order
    }

#ifdef EDEN_P2P_MEMBER_ADMISSION
    // --- 0.3.2: this member as an admission carrier (CONTRACT-admission-through-member) -------------------------
    //
    // A member whose control agreed bit 4 offers the core its one forwarder for carried joins (admission_member_begin).
    // The creator's nomination, its replies to a joiner's flights and route grants/closes (EDMI 22, 23, 24) are
    // applied with admission_member_control (a reply goes to the joiner through CarrierUdp); a
    // joiner's EDRA handshake datagrams go to admission_member_receive (its flights onto this member's control,
    // EDMI 23, through a submit callback that drops a refused frame: the carried join fails, the seat stays); a bound
    // route's datagrams in either direction go to admission_member_forward. Every UDP send is the core's chosen
    // destination, queued on the member's socket like any relay datagram. The guest's own DHT worker publishes the
    // nomination (sync_publications) and is ticked, and fed the DHT replies from unknown nodes, only while a
    // nomination is live (R1270 A1-A6): idle otherwise. Before the control goes, member_clear tears it all down.

    static std::uint32_t CarrierUdp(void* context, eden_dht_endpoint to, const std::uint8_t* bytes,
                                    std::size_t size) {
        auto* self = static_cast<GuestPairs*>(context);
        if (!self->RelayDatagram(to, bytes, size)) {
            ++self->counters.carrier_udp_refused;
            return 1; // not queued now
        }
        ++self->counters.carrier_udp_sent;
        self->counters.carrier_udp_bytes += size;
        return 0;
    }

    static std::uint32_t CarrierSubmit(void* context, const std::uint8_t* frame, std::size_t size) {
        auto* self = static_cast<GuestPairs*>(context);
        if (!self->sink.control || !self->sink.control(std::span<const std::uint8_t>{frame, size})) {
            ++self->counters.carrier_flights_refused; // dropped: that carried join fails, this seat stays
            return 1;
        }
        ++self->counters.carrier_flights;
        return 0;
    }

    /// Once the control is taken and agreed bit 4: the core takes this member's forwarder as a possible carrier.
    void BeginCarrier(std::uint64_t now) {
        if (carrier_begun || creator_role || departing || control == nullptr ||
            eden_room_m3b_member_admission_capable(control) == 0) {
            return;
        }
        if (forwarder == nullptr) {
            (void)EnsureForwarder(); // with the peaks; normally already there since the join
            if (forwarder == nullptr) {
                return;
            }
        }
        if (eden_room_m3b_admission_member_begin(forwarder, control, now, &RoomAbi::OsEntropy, nullptr) ==
            EDEN_DHT_OK) {
            carrier_begun = true;
            counters.carrier_begun = 1;
            Trace("admission: this member may carry a join");
        }
    }

    /// The creator's nomination (22), its reply to a carried joiner's flight (23: the core sends it to the joiner
    /// through CarrierUdp) or a route grant/close (24) for this member.
    // FFI-CHANGES-paths.md row 4 (batch 2, not final): the Backup-scope member-control kind is passed on here like
    // the other kinds (and in hub.cpp's control dispatch).
    void OnCarrierControl(std::uint8_t kind, std::span<const std::uint8_t> frame) {
        const auto now = SteadyMs();
        BeginCarrier(now);
        if (!carrier_begun ||
            eden_room_m3b_admission_member_control(forwarder, control, now, frame.data(), frame.size(),
                                                   &GuestPairs::CarrierUdp, this) != EDEN_DHT_OK) {
            ++counters.carrier_controls_refused;
            return;
        }
        ++counters.carrier_controls;
        if (kind == EDEN_ROOM_WIRE_MEMBER_ADMISSION_FLIGHT) {
            ++counters.carrier_replies;
        }
        // Whether a nomination is live is the core's answer after the next sync (ServiceCarrier).
    }

    /// An EDRA datagram at this member: a bound route's (either direction) or a joiner's handshake.
    void OnCarrierDatagram(const Endpoint& from, std::span<const std::uint8_t> bytes) {
        if (!carrier_begun) {
            ++counters.carrier_datagrams_refused;
            return;
        }
        const auto now = SteadyMs();
        const bool down = from == room; // from the creator's room tuple toward the carried guest
        if (eden_room_m3b_admission_member_forward(forwarder, control, now, ToAbi(from), bytes.data(), bytes.size(),
                                                   &GuestPairs::CarrierUdp, this) == EDEN_DHT_OK) {
            ++counters.carrier_datagrams;
            ++(down ? counters.carrier_down_forwarded : counters.carrier_up_forwarded);
            (down ? counters.carrier_down_bytes : counters.carrier_up_bytes) += bytes.size();
        } else if (eden_room_m3b_admission_member_receive(forwarder, control, now, ToAbi(from), bytes.data(),
                                                          bytes.size(), &GuestPairs::CarrierUdp,
                                                          &GuestPairs::CarrierSubmit, this) == EDEN_DHT_OK) {
            ++counters.carrier_datagrams;
        } else {
            ++counters.carrier_datagrams_refused;
            ++(down ? counters.carrier_down_refused : counters.carrier_up_refused);
            (down ? counters.carrier_down_refused_bytes : counters.carrier_up_refused_bytes) += bytes.size();
        }
    }

    /// The idle pass, under the engine lock: publications on the guest's own worker (its forwarder and control are
    /// the engine's). True when a nomination is live, so the worker is ticked next, outside the lock.
    bool ServiceCarrier(std::uint64_t now) {
        if (!carrier_begun || !worker) {
            return false;
        }
        const bool was_live = nomination_live;
        std::uint32_t synced = EDEN_DHT_OK;
        worker([&](eden_room_v3_handle* handle) {
            synced = eden_room_m3b_admission_sync_publications(handle, forwarder, control, now);
            // R1270 A / R1272 3: the core says after the sync whether a nomination is published on this worker.
            nomination_live = eden_room_m3b_admission_publishing(handle) != 0;
        });
        if (!carrier_sync_traced) {
            carrier_sync_traced = true;
            Trace("admission: first publication sync=" + std::to_string(synced) +
                  " published=" + (nomination_live ? std::string{"1"} : std::string{"0"}));
        }
        if (nomination_live != was_live) {
            // R1311 A: the step a joiner's member lookup depends on, on the trace (once per change).
            Trace(std::string("admission: this member's nomination ") +
                  (nomination_live ? "is published on its worker" : "is no longer published") +
                  " sync=" + std::to_string(synced));
        }
        return nomination_live;
    }

    /// The worker's tick, on the servicing thread and outside the engine lock (R1284 3): it touches only the handle,
    /// under the handle's own lock; the count is handed over under the engine lock.
    void TickWorker(std::uint64_t now) {
        WithGuestWorker use;
        {
            std::lock_guard lock{mutex};
            use = worker;
        }
        if (!use) {
            return;
        }
        use([&](eden_room_v3_handle* handle) {
            eden_room_v3_poll polled{};
            (void)eden_room_v3_tick(handle, RoomAbi::UtcSeconds(), now, &polled);
        });
        std::lock_guard lock{mutex};
        ++counters.carrier_ticks;
    }

    /// A datagram from an unknown node for the worker (its DHT replies): while a nomination is live, and (Ruling 1407)
    /// while this member holds a seat, whose own volunteer and spare are looked up on this handle every pass.
    bool IngestForWorker(const Endpoint& from, const std::uint8_t* data, std::size_t size) {
        if (!worker) {
            return false;
        }
        if (!(carrier_begun && nomination_live)) {
            // A seat only: its DHT replies (KRPC, a bencoded dictionary) and a volunteer's Knock (EDVT); never a pair's
            // gameplay datagram, which keeps its path without a call into the worker.
            const bool dht_reply = size > 0 && data[0] == 'd';
            const bool knock = size >= 4 && std::memcmp(data, "EDVT", 4) == 0;
            if (!seat_volunteer.load() || !(dht_reply || knock)) {
                return false;
            }
        }
        bool consumed = false;
        worker([&](eden_room_v3_handle* handle) {
            std::uint32_t disposition = EDEN_ROOM_M1_NOT_MINE;
            consumed = eden_room_m1_ingest(handle, ToAbi(from), data, size, &disposition) == EDEN_DHT_OK &&
                       disposition != EDEN_ROOM_M1_NOT_MINE;
        });
        return consumed;
    }

    /// Before the control goes (or the roster changes term): forwarding and publication torn down.
    void ClearCarrier() {
        if (!carrier_begun) {
            return;
        }
        if (worker) {
            worker([&](eden_room_v3_handle* handle) { eden_room_m3b_admission_member_clear(handle, forwarder); });
        }
        carrier_begun = false;
        nomination_live = false;
        counters.carrier_begun = 0;
        Trace("admission: this member carries no join any more");
    }
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
    void SetAdmission(std::shared_ptr<AdmissionGuest> admission_) override {
        admission = std::move(admission_);
    }

    std::shared_ptr<Network::AdmissionTunnel> Tunnel() const override {
#ifdef EDEN_P2P_ROOM_M3
        std::lock_guard lock{mutex};
        if (returning || moved) {
            // The tunnel ran to the old creator. A successor that carried this guest has the tunnel's own peer tuple, so
            // a tunnel staged for the return would seal its Join into the old room.
            return nullptr;
        }
#endif
        return admission;
    }

    /// FFI-CHANGES-paths R3/R7, §4a/§12: the seat's resume calls on this engine's room handle, member control and
    /// pairs. Called by the tunnel on the servicing thread; each copies what it needs under the engine lock.
    /// R3: the seat's session from the join (eden_room_m3c_seat_take): the tunnel owns it and resumes through it.
    void InstallSeat(eden_room_m3c_seat* seat) override {
        if (admission) {
            admission->SetSeat(seat, SeatResume()); // F3: a direct by-code seat too (its plain path)
            seat_volunteer.store(true);             // Ruling 1407: its volunteer lookups' replies reach the worker
        } else {
            eden_room_m3c_seat_stop(seat); // no path object (a room without member admission)
        }
    }

    AdmissionGuest::Resume SeatResume() {
        std::weak_ptr<GuestPairs> weak = weak_from_this();
        AdmissionGuest::Resume resume;
        resume.volunteer = [weak](eden_room_m3c_seat* seat, eden_room_m3b_admission_endpoint* endpoint,
                                  std::uint64_t now, eden_room_m3b_admission_endpoint** fresh) -> std::uint32_t {
            const auto self = weak.lock();
            if (!self) {
                return 0;
            }
            const auto [use, scope_control, generation] = self->ResumeScope();
            std::uint32_t step = 0;
            if (use && scope_control != nullptr) {
                use([&](eden_room_v3_handle* handle) {
                    // Tick first: a volunteer's cookie the tunnel ingested is taken by the handle's tick.
                    eden_room_v3_poll polled{};
                    (void)eden_room_v3_tick(handle, RoomAbi::UtcSeconds(), now, &polled);
                    // A carried seat keeps (rebinds) its own endpoint; a direct one gets the lane's (F3, the tunnel's).
                    if (eden_room_m3c_volunteer_resume(handle, seat, endpoint, scope_control, generation, now, &step,
                                                       fresh) != EDEN_DHT_OK) {
                        step = 0;
                    }
                });
            }
            return step;
        };
        resume.volunteer_end = [weak] {
            if (const auto self = weak.lock()) {
                if (const auto use = std::get<0>(self->ResumeScope())) {
                    use([](eden_room_v3_handle* handle) { (void)eden_room_m3c_volunteer_resume_end(handle); });
                }
            }
        };
        resume.ingest = [weak](const Endpoint& from, const std::uint8_t* data, std::size_t size) {
            const auto self = weak.lock();
            const auto use = self ? std::get<0>(self->ResumeScope()) : WithGuestWorker{};
            bool consumed = false;
            if (use) {
                use([&](eden_room_v3_handle* handle) {
                    std::uint32_t disposition = EDEN_ROOM_M1_NOT_MINE;
                    consumed = eden_room_m1_ingest(handle, ToAbi(from), data, size, &disposition) == EDEN_DHT_OK &&
                               disposition != EDEN_ROOM_M1_NOT_MINE;
                });
            }
            return consumed;
        };
        resume.members = [weak] {
            std::vector<Endpoint> out;
            if (const auto self = weak.lock()) {
                std::lock_guard lock{self->mutex};
                for (const auto& [id, pair] : self->pairs) {
                    const bool creator = std::equal(id.begin(), id.end(), std::begin(self->roster.coordinator));
                    // co9: a fallen-back pair still names its member's tuple. A seat whose own address moved loses
                    // every pair before its own stall, so skipping those left it without any member lane.
                    if (creator) {
                        continue;
                    }
                    if (pair.route) { // the tuple the member answered from (a fallback keeps it): same home included
                        out.push_back(*pair.route);
                        continue;
                    }
                    for (const auto& candidate : pair.candidates) {
                        if (const auto member = FromAbi(candidate); member.ip != 0 && member.port != 0) {
                            out.push_back(member); // the member's own tuple (its pair's first candidate)
                            break;
                        }
                    }
                }
#ifdef EDEN_P2P_PLANNED_FIXTURES
                for (auto& member : out) {
                    for (const auto& [wire_end, real] : self->member_tuple_for_test) {
                        if (member == wire_end) {
                            member = real; // the fixture's pair wire end: the member's real socket
                        }
                    }
                }
#endif
            }
            return out;
        };
        resume.start_lane = [weak](const Endpoint& member, std::uint64_t now, std::uint8_t* out, std::size_t capacity,
                                   std::size_t* written) -> eden_room_m3c_member_resume* {
            const auto self = weak.lock();
            const auto use = self ? std::get<0>(self->ResumeScope()) : WithGuestWorker{};
            eden_room_m3c_member_resume* lane = nullptr;
            if (use) {
                use([&](eden_room_v3_handle* handle) {
                    if (eden_room_m3c_member_resume_start(handle, ToAbi(member), now, out, capacity, written, &lane) !=
                        EDEN_DHT_OK) {
                        lane = nullptr;
                    }
                });
            }
            return lane;
        };
        resume.take_direct = [weak]() -> std::optional<Endpoint> {
            const auto self = weak.lock();
            if (!self) {
                return std::nullopt;
            }
            std::lock_guard lock{self->mutex};
            return std::exchange(self->direct_to_prove, std::nullopt);
        };
        resume.control = [weak]() -> std::pair<const eden_room_m2_control*, std::uint64_t> {
            const auto self = weak.lock();
            if (!self) {
                return {nullptr, 0};
            }
            const auto [use, scope_control, generation] = self->ResumeScope();
            return {scope_control, generation};
        };
        return resume;
    }

    /// The room handle's worker, the member control and the last roster generation, under the engine lock.
    std::tuple<WithGuestWorker, const eden_room_m2_control*, std::uint64_t> ResumeScope() {
        std::lock_guard lock{mutex};
        return {worker, control, roster.generation};
    }

    /// The receive intercept's tunnel step: before anything else, on the member's servicing thread.
    static int OnTunnel(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                        std::size_t size, std::uint8_t* out, std::size_t capacity, std::size_t* written,
                        std::uint32_t* from_ip, std::uint16_t* from_port) noexcept {
        auto* self = static_cast<GuestPairs*>(context);
        return self->admission
                   ? self->admission->Tunnel(ip, port, data, size, out, capacity, written, from_ip, from_port)
                   : -1;
    }
#endif

    Network::RawIntercept MakeIntercept(const Endpoint& room_) override {
        {
            std::lock_guard lock{mutex};
            room = room_;
#ifdef EDEN_P2P_MEMBER_ADMISSION
            // The tunnel carries the room connection this guest joined with, and only that one. The attach of a
            // return to a successor (hand_over_swap.h, after PrepareReturn) is a new connection on the raw socket at
            // the successor's proved tuple: its ENet datagrams come from `room` again, as for any guest.
            room_in_tunnel = admission != nullptr && admission->Carried(); // F3: a direct seat's room is plain
#ifdef EDEN_P2P_ROOM_M3
            if (returning || moved) {
                room_in_tunnel = false;
            }
#endif
#endif
        }
        Network::RawIntercept hook;
        hook.on_datagram = &GuestPairs::OnDatagram;
        hook.on_idle = &GuestPairs::OnIdle;
#ifdef EDEN_P2P_MEMBER_ADMISSION
        if (admission) {
            hook.on_tunnel = &GuestPairs::OnTunnel; // 0.3.2: the room connection in a member's tunnel
        }
#endif
#ifdef EDEN_P2P_ROOM_RECOVERY
        hook.on_spare = &GuestPairs::OnSpare;
#endif
        hook.context = shared_from_this();
        return hook;
    }

    std::vector<PairView> PairsNow() const override {
        std::lock_guard lock{mutex};
        std::vector<PairView> out;
        for (const auto& [id, pair] : pairs) {
            out.push_back({pair.instance, pair.incarnation, pair.route, pair.direct && !pair.ended, pair.retained});
        }
        return out;
    }

    // --- 0.3.1 (R1250 A): the room creator's own engine (creator_pairs.h). A guest's engine never gets these calls.

    void SetRoom(const eden_room_m2_roster_info& opened, const eden_room_m2_roster_addresses& map,
                 std::span<const std::uint8_t, 16> self) override {
        std::lock_guard lock{mutex};
        if (!creator_role) {
            return;
        }
        std::copy(self.begin(), self.end(), self_id.begin());
#ifdef EDEN_P2P_ROOM_RELAY
        (void)EnsureForwarder(); // FFI batch 1 row 3c: the creator's own engine, from its room on
#endif
        ApplyRoster(opened);
        addresses.clear();
        for (std::size_t i = 0; i < roster_count; ++i) {
            MemberId id{};
            std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
            addresses[id] = {map.addrs[i][0], map.addrs[i][1], map.addrs[i][2], map.addrs[i][3]};
        }
    }

    bool AdoptOwnPair(eden_room_m2_pair* handle, eden_room_m2_intro_info& intro, std::uint64_t opened_ms,
                      const Endpoint& room_address) override {
        std::lock_guard lock{mutex};
        if (!creator_role || failed || handle == nullptr) {
            if (handle != nullptr) {
                eden_room_m2_pair_stop(handle);
            }
            crypto_wipe(&intro, sizeof(intro));
            return false;
        }
        // The pair's only candidate is the guest's observed room address (contract 4.2): nothing else is probed.
        intro.candidates[0] = ToAbi(room_address);
        for (std::size_t i = 1; i < std::size(intro.candidates); ++i) {
            intro.candidates[i] = {};
        }
        AdoptPair(handle, intro, opened_ms);
        return true;
    }

    bool OnRoomDatagram(const Endpoint& from, std::span<const std::uint8_t> data) override {
        {
            std::lock_guard lock{mutex};
            // Only pair traffic from a creator pair's own room address is ours: probes, pair frames, recovery and
            // relay envelopes (none is an ENet header). Everything else on the room socket, that guest's ENet
            // included, is the hub's.
            if (!creator_role || !HasOwnPairAt(from) || !OwnPairDatagram(data)) {
                return false;
            }
        }
        (void)OnDatagram(this, from.ip, from.port, data.data(), data.size(), nullptr, nullptr);
        return true;
    }

    /// Whether a datagram on the room socket is pair traffic (never an ENet header): a pair probe, a pair frame, a
    /// recovery datagram or a relay envelope.
    static bool OwnPairDatagram(std::span<const std::uint8_t> bytes) {
        const auto size = bytes.size();
        if (size == EDEN_ROOM_M2_PROBE_BYTES && StartsWith(bytes, "EDMP\x01")) {
            return true;
        }
        if (StartsWith(bytes, "EDMT\x02")) {
            return true;
        }
#ifdef EDEN_P2P_ROOM_RECOVERY
        if (size == EDEN_ROOM_M2_PROBE_BYTES && eden_room_m3b_recovery_frame(bytes.data(), size) != 0) {
            return true;
        }
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        if (eden_room_m3b_relay_frame(bytes.data(), size) != 0) {
            return true;
        }
#endif
        return false;
    }

    /// Whether `at` is an address of a creator pair: its room connection's, or for a carried guest one of the creator's
    /// room endpoints from its join's record (R6).
    bool HasOwnPairAt(const Endpoint& at) const {
        for (const auto& [id, pair] : pairs) {
            if (pair.creator_link && IsCandidate(pair, at)) {
                return true;
            }
        }
        return false;
    }

    void OnHubIdle() override {
        if (creator_role) {
            OnIdle(this);
        }
    }

    /// R1284 2: 198.18.0.0/15 holds only a room's synthetic addresses for carried seats: with member admission on,
    /// nothing addressed there ever leaves this member's socket.
    bool SyntheticCarried(const Endpoint& to) const {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        return (worker || admission) && (to.ip & 0xFFFE0000u) == 0xC6120000u;
#else
        (void)to;
        return false;
#endif
    }

    static MemberId IdFrom(std::span<const std::uint8_t, 16> raw) {
        MemberId id{};
        std::copy(raw.begin(), raw.end(), id.begin());
        return id;
    }

    bool OpenOwnRoute(std::span<const std::uint8_t, 16> guest,
                      const std::function<eden_room_m3b_relay_path*(eden_room_m2_pair*)>& open) override {
        std::lock_guard lock{mutex};
        const auto id = IdFrom(guest);
        const auto it = pairs.find(id);
        if (!creator_role || RelayFenced() || it == pairs.end() || !it->second.creator_link ||
            it->second.handle == nullptr) {
            return false;
        }
        auto* path = open(it->second.handle);
        if (path == nullptr) {
            return false;
        }
        AdoptRelayPath(id, path); // as a guest's grant: the same route from here
        return relay_routes.contains(id);
    }

    bool ReturnOwnRoute(std::span<const std::uint8_t, 16> guest,
                        const std::function<std::uint64_t(eden_room_m3b_relay_path*)>& apply) override {
        std::lock_guard lock{mutex};
        const auto id = IdFrom(guest);
        const auto found = relay_routes.find(id);
        if (!creator_role || found == relay_routes.end() || found->second.drain_until != 0) {
            return false;
        }
        const auto drain_until = apply(found->second.path);
        if (drain_until == 0) {
            return false;
        }
        ++counters.relay_notices; // the creator's own end of the return: no notice crosses a control for it
        BeginReturnDrain(id, found->second, drain_until);
        return true;
    }

    void DropOwnRoute(std::span<const std::uint8_t, 16> guest, const char* why) override {
        std::lock_guard lock{mutex};
        if (creator_role) {
            DropRelayRoute(IdFrom(guest), why);
        }
    }

    std::vector<std::pair<MemberId, bool>> TakeOwnReleases() override {
        std::lock_guard lock{mutex};
        std::vector<std::pair<MemberId, bool>> out;
        out.swap(own_releases);
        return out;
    }

    void SetOwnConsent(eden_room_m3b_relay_consent* consent) override {
        std::lock_guard lock{mutex};
        if (!creator_role) {
            eden_room_m3b_relay_consent_stop(consent);
            return;
        }
        // As OnRelayConsent: a later snapshot of the same pool supersedes the earlier one; room routes stay.
        ClearRelayConsent(false);
        DropRelayRoutes("consent", true);
        relay_consent = consent;
        if (consent != nullptr) {
            ++counters.relay_consents;
        }
    }

    bool SampleOwnLegs(std::uint64_t now, eden_room_m3b_relay_leg_sample (&legs)[8], std::uint16_t& ack_delay,
                       std::uint64_t& sampled_at) override {
#ifdef EDEN_P2P_ROOM_ROUTING
        std::lock_guard lock{mutex};
        if (!creator_role) {
            return false;
        }
        const auto samples = SampleLegs(now); // the same samples a guest's report v2 carries
        std::copy(std::begin(samples.legs), std::end(samples.legs), std::begin(legs));
        ack_delay = samples.ack_delay;
        sampled_at = samples.sampled_at;
        if (sampled_at == 0) {
            ++counters.route_unsampled;
        }
        counters.route_sampled_at = std::max(counters.route_sampled_at, sampled_at);
        return sampled_at != 0;
#else
        (void)now, (void)legs, (void)ack_delay, (void)sampled_at;
        return false;
#endif
    }

    void SetHandOver(bool active) override {
        std::lock_guard lock{mutex};
        if (!creator_role || creator_handover == active) {
            return;
        }
        creator_handover = active;
        Trace(active ? "creator links: hand-over, creator pairs back on the hub path" : "creator links: hand-over off");
        if (active) {
            FallBackCreatorPairs();
        }
    }

    void OnHubSpare(Network::RawIntercept::Spare& out) override {
#ifdef EDEN_P2P_ROOM_RECOVERY
        std::lock_guard lock{mutex};
        // Ruling 1264 (as SSC own_recover): the creator's links that ended poll the core's recovery on the room
        // socket's spare slot, to the seat's room address only (AllowPairDestination keeps a creator pair to its
        // one candidate), with the existing limits; nothing while a hand-over runs.
        if (!creator_role || departing || creator_handover) {
            return;
        }
        RecoveryTick(SteadyMs(), out);
#else
        (void)out;
#endif
    }

    /// Contract 4.8: before a planned hand-over prepares, both ends of every creator pair take it back to the hub
    /// path with the existing fallback (everything unacknowledged goes on the room connection in order) and end its
    /// route without drain. Recovery stays held meanwhile (planned_live at a guest, creator_handover at the creator).
    void FallBackCreatorPairs() {
        for (auto& [id, pair] : pairs) {
            if (!pair.creator_link) {
                continue;
            }
#ifdef EDEN_P2P_ROOM_RELAY
            DropRelayRoute(id, "hand-over");
#endif
            if (!pair.ended) {
                Fallback(id, pair, "hand-over");
            }
        }
    }

    std::vector<MemberId> DirectOwnPairs() const override {
        std::lock_guard lock{mutex};
        std::vector<MemberId> out;
        for (const auto& [id, pair] : pairs) {
            if (creator_role && pair.creator_link && pair.route && !pair.ended) {
                out.push_back(id);
            }
        }
        return out;
    }

    /// Seated in the room: a guest once it holds its member control; the creator's own engine always (it needs
    /// none). Every gate that waited for the member control asks this, in both roles.
    bool Seated() const {
        return creator_role || control != nullptr;
    }

    Counters Count() const override {
        std::lock_guard lock{mutex};
        auto counted = counters;
        counted.pairs = static_cast<std::uint32_t>(pairs.size());
#ifdef EDEN_P2P_ROOM_ROUTING
        counted.room_routing = RouteSampling() ? 1 : 0;
#endif
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        if (forwarder != nullptr) {
            eden_room_m3b_relay_stream_stats stats{};
            if (eden_room_m3b_relay_forwarder_stream_stats(forwarder, &stats) == EDEN_DHT_OK) {
                counted.forward_stream = stats.forwarded;
                counted.forward_stream_budget_dropped = stats.budget_dropped;
                // FFI-CHANGES-batch1.md row 3b: copies dropped because this helper holds no route for them.
                counted.forward_stream_unrouted = eden_room_m3b_relay_forwarder_stream_unrouted(forwarder);
                counted.forward_stream_send_dropped = stats.send_dropped;
            }
        }
#endif
#ifdef EDEN_P2P_ROOM_STREAM_HOLD
        for (const auto& [id, pair] : pairs) {
            counted.stream_holds += eden_room_m3b_pair_stream_holds(pair.handle); // the live pairs' (core count)
        }
#endif
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        counted.early_checks = std::count_if(pairs.begin(), pairs.end(),
                                             [](const auto& item) { return item.second.early_check.has_value(); });
#endif
        return counted;
    }

private:
    struct Pair {
        eden_room_m2_pair* handle = nullptr;
        std::array<eden_dht_endpoint, 4> candidates{};
        std::optional<Endpoint> route; ///< The proved direct tuple.
        /// R1250 A: a pair with the room's creator (either end): candidates[0], the room connection's address, is
        /// the only address it probes or accepts (AllowPairDestination).
        bool creator_link = false;
        std::array<std::uint8_t, 16> introduction_id{}; ///< The pair number that its frames carry.
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        // Released with this introduction. Keep the actual source for the core's check after arming.
        std::optional<std::pair<Endpoint, std::array<std::uint8_t, EDEN_ROOM_M2_PROBE_BYTES>>> early_check;
#endif
        /// R835: the first proof's deadline, the introduction's own (open_intro's now + lifetime_ms): from then on the
        /// core takes no first-flight datagram for this pair, so a proof not complete by then never completes.
        std::uint64_t proof_until_ms = 0;
        /// The core holds a direct endpoint for this pair: its first proof completed (OnProbe) or a recovery returned
        /// it to direct. Until then its recovery openings go to the introduction's candidate (R835).
        bool proved_direct = false;
        bool proved_local = false; ///< Exact appended tuple completed the proof on this pair handle.
        // A reliable OFFER may arrive before the last raw EDMP flight. Hold only one
        // opaque switch envelope and authenticate it through the adapter after proof.
        std::optional<std::array<std::uint8_t, EDEN_ROOM_M2_PAIR_OVERHEAD + 16>> early_offer;
        bool direct = false;           ///< Our outgoing direct path is active.
        bool ended = false;            ///< On fallback until both cutovers complete.
        bool ack_due = false;
        /// Our proof ended by answering with the final EDMP flight (Confirmed), which may still be on its way.
        /// We offer only once the peer's offer arrives, so our offer never reaches an end that has not proved
        /// the route (the rule SSC follows; an SSC end refuses an offer before its proof and keeps no copy).
        bool offer_deferred = false;
        bool stall_seen = false;    ///< The stall deadline passed on the last pass; decide on the next one.
        bool relay_blocked = false; ///< A fallback frame could not be queued; the drain resumes from it.
        bool fallback_told = false; ///< The peer has (or was sent) the fallback control for this fallback.
        /// Recovery after the fallback (reset at each fallback). The core owns the proof and the switch; these only
        /// mirror its two cutover events, which end the fallback when both have happened.
        struct Recovery {
            bool replay_due = false;
            bool armed = false;     ///< An authenticated recovery flight went by since the fallback.
            bool accepted = false;  ///< We accepted the peer's offer: its frames may come direct.
            bool activated = false; ///< The peer accepted ours: our frames go direct.
            std::uint64_t sent = 0; ///< Log only: recovery datagrams sent for this pair since the fallback.
        } recovery;
        /// The socket refused a direct frame (set on the network thread, after the datagram left this engine).
        std::shared_ptr<std::atomic<bool>> send_failed = std::make_shared<std::atomic<bool>>(false);
#ifdef EDEN_P2P_ROOM_ROUTING
        /// 0.3.2: the last direct stream frame sealed for this pair, until its dispatch is noted to the core. The
        /// header is what the note reads; `sent_at` is written once by the network thread right after the socket
        /// accepted the frame (0: not sent). A later seal replaces it, as the core keeps the newest sealed frame only.
        struct StreamNote {
            std::array<std::uint8_t, EDEN_ROOM_M2_PAIR_OVERHEAD + 8> head; // value-initialized by emplace()
            std::shared_ptr<std::atomic<std::uint64_t>> sent_at;
        };
        std::optional<StreamNote> stream_note;
#endif
        std::uint64_t watermark = 0;  ///< The peer's highest cumulative delivery acknowledgement.
        std::uint64_t next_probe_ms = 0;
        std::uint64_t progress_ms = 0; ///< Start of the current ACK interval, including a held interval.
        /// R828 item 1a. The exact sealed bytes of the direct frames not yet acknowledged, oldest first: the core
        /// retains them too but shows them (relay_peek) only once the direct path ended. Since the last fallback only,
        /// so of the current traffic term; at most timing.direct_window.
        std::deque<std::vector<std::uint8_t>> unacked;
        std::uint8_t strikes = 0; ///< Consecutive ACK timeouts on the direct path.
        std::uint64_t hedged = 0; ///< The highest sequence the last hold copied on the hub (the watermark if none).
        /// R1003 B2: when the first frame after the hold went straight (only there); 0 while none is outstanding.
        std::uint64_t straight_ms = 0;
        std::uint64_t drain_ms = 0;   ///< Since when a hand-over's drain waits for an acknowledgement (DrainRest).
        std::uint64_t drain_sent = 0; ///< The highest sequence that drain also put on the hub.
        std::uint64_t hold_ms = 0; ///< When the last hold copied (R1003 review a: a window still full 250 ms later).
        std::uint64_t window_streamed = 0; ///< R1004 B: log only, one-to-one packets on the stream lane (full window).
        std::uint64_t window_dropped = 0;  ///< R1004 B: log only, such packets the lane did not seal (dropped).
        // Log only: this pair's frames by path (the engine-wide Counters stay as they are).
        std::uint64_t sent_direct = 0;
        std::uint64_t sent_hub = 0;
        std::uint64_t delivered = 0;
        std::uint64_t delivered_direct = 0;
        std::uint64_t last_delivery_ms = 0; ///< When the last game datagram from this pair was accepted (0: none).
        std::uint64_t max_gap_ms = 0;       ///< Longest interval between two deliveries since the last counts line.
        std::uint64_t instance = 0;    ///< This engine's serial of the introduction that opened the handle.
        std::uint64_t incarnation = 0; ///< The peer's last accepted switch offer's incarnation (0: none yet).
        /// A planned hand-over installed this pair in the next term (pair_install into the retained set): the same
        /// handle carries on past Retire, the commit and the return to the successor (Ruling 856 a).
        bool retained = false;
        bool offer_after_install = false;
        // R1002 C6, this pair's part of the game's broadcast stream (log only, in the counts line).
        std::uint64_t stream_sent = 0;
        std::uint64_t stream_received = 0;
        std::uint64_t stream_missing = 0;
        std::uint64_t stream_late = 0;
        std::uint64_t hub_copies = 0;
        std::uint32_t stream_stalls = 0;
        std::uint64_t stream_acks = 0;  ///< Bare stream acknowledgements sent.
        std::uint64_t stream_sent_relay = 0;     ///< R1006: of stream_sent, through the volunteer.
        std::uint64_t stream_received_relay = 0; ///< R1006: of stream_received, through the volunteer.
        bool stream_seen = false;      ///< A stream frame of `stream_term` opened.
        std::uint64_t stream_term = 0; ///< The authenticated term of the last stream frame.
        std::uint64_t stream_high = 0; ///< Its highest authenticated sequence.
        std::uint64_t stream_accepted = 0; ///< Frames of that term accepted (bare acknowledgements included).
        std::uint64_t stream_missing_now = 0;    ///< That term's missing now (its part of stream_missing).
        std::uint64_t stream_carried_unseen = 0; ///< Chair-carried frames before any term was seen here.
    };

    void Trace(const std::string& line) const {
        if (trace) {
            trace("pairs " + line);
        }
    }

    /// Log only: one counts line for a pair, named by its ordinal in this visit's pair map (never a member id).
    /// direct = the outgoing direct path is active now; fallbacks = it fell back to the hub (for good).
    /// max_gap_ms = the longest interval between two accepted game datagrams from this pair (any route) since its
    /// previous counts line (0 until two exist); each line starts a new window. A gap still open is not counted.
    void TracePair(std::size_t ordinal, Pair& pair, const char* when) const {
        Trace("counts pair=" + std::to_string(ordinal) + " at=" + when + " proved=" + (pair.route ? "1" : "0") +
              " direct=" + (pair.direct && !pair.ended ? "1" : "0") + " fallbacks=" + (pair.ended ? "1" : "0") +
              " sent_direct=" + std::to_string(pair.sent_direct) + " sent_hub=" + std::to_string(pair.sent_hub) +
              " delivered=" + std::to_string(pair.delivered) +
              " delivered_direct=" + std::to_string(pair.delivered_direct) +
              " max_gap_ms=" + std::to_string(pair.max_gap_ms) + " recovery_sent=" + std::to_string(pair.recovery.sent) +
              " stream_sent=" + std::to_string(pair.stream_sent) +
              " stream_received=" + std::to_string(pair.stream_received) +
              " stream_missing=" + std::to_string(pair.stream_missing) +
              " stream_late=" + std::to_string(pair.stream_late) + " hub_copies=" + std::to_string(pair.hub_copies) +
              " stream_stalls=" + std::to_string(pair.stream_stalls) +
              " stream_acks=" + std::to_string(pair.stream_acks) +
              " stream_sent_relay=" + std::to_string(pair.stream_sent_relay) +
              " stream_received_relay=" + std::to_string(pair.stream_received_relay) +
              " window_streamed=" + std::to_string(pair.window_streamed) +
              " window_dropped=" + std::to_string(pair.window_dropped) +
#ifdef EDEN_P2P_ROOM_STREAM_HOLD
              " stream_holds=" + std::to_string(eden_room_m3b_pair_stream_holds(pair.handle)) +
#endif
              " single_broadcasts=" + std::to_string(counters.single_broadcasts) +
              " single_for_reserve=" + std::to_string(counters.single_for_reserve));
        pair.max_gap_ms = 0;
    }

    void TraceCounts(const char* when) {
        std::size_t ordinal = 0;
        for (auto& [id, pair] : pairs) {
            TracePair(++ordinal, pair, when);
        }
    }

    std::optional<MemberId> MemberAt(const std::array<std::uint8_t, 4>& address) const {
        for (const auto& [id, mapped] : addresses) {
            if (mapped == address) {
                return id;
            }
        }
        return std::nullopt;
    }
    std::optional<std::array<std::uint8_t, 4>> AddressOf(const MemberId& member) const {
        const auto it = addresses.find(member);
        return it == addresses.end() ? std::nullopt : std::optional{it->second};
    }
    bool Listed(const MemberId& member) const {
        return std::any_of(roster.members, roster.members + roster_count,
                           [&](const auto& m) { return std::equal(member.begin(), member.end(), m); });
    }

    bool Relay(const MemberId& to, const std::uint8_t* frame, std::size_t size) {
        return sink.relay && size != 0 &&
               sink.relay(std::span<const std::uint8_t, 16>{to}, std::span<const std::uint8_t>{frame, size});
    }
    static bool IsCandidate(const Pair& pair, const Endpoint& to) {
        return to.port != 0 && std::any_of(pair.candidates.begin(), pair.candidates.end(),
                                           [&](const auto& candidate) { return FromAbi(candidate) == to; });
    }
    /// The second candidate is an address at home only between two guests. A carried guest's creator pair has the
    /// creator's room endpoints there (R6): taken for an address at home, the second of them was never tried.
    static bool IsLocalHint(const Pair& pair, const Endpoint& to) {
        return !pair.creator_link && to.port != 0 && FromAbi(pair.candidates[1]) == to;
    }

    bool AllowPairDestination(const Pair& pair, const Endpoint& to, bool require_proof) const {
        if (pair.creator_link) {
            // R1250 A (contract 4.2): a pair with the creator uses only the room's established connection, the
            // creator the seat's observed room address and the guest its room connection's remote address; a carried
            // guest the creator's room endpoints from its join's record (R6). The other places are empty.
            return IsCandidate(pair, to);
        }
        if (!IsLocalHint(pair, to)) {
            return true;
        }
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
        if (local_pair_lan && (!require_proof || pair.proved_local)) {
            return RoomAbi::LocalPairAllowed(*local_pair_lan, to);
        }
#else
        (void)require_proof;
#endif
        return false;
    }

#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
    std::function<bool()> LocalSendGuard(const Pair& pair, const Endpoint& to) const {
        const std::weak_ptr alive{pair.send_failed};
        return [lan = *local_pair_lan, to, alive] {
            return !alive.expired() && RoomAbi::LocalPairAllowed(lan, to);
        };
    }
#endif

#ifdef EDEN_P2P_ROOM_ROUTING
    /// Whether this engine's pairs feed the core's route sampler (their control agreed in-room routing; the creator's
    /// own engine always: its pairs exist only with routing agreed).
    bool RouteSampling() const {
        return creator_role || (control != nullptr && eden_room_m3b_relay_control_capable(control) != 0);
    }
#endif

    /// A direct stream frame of `pair` (data, probe or feedback). On a routing-capable control the core's timing
    /// sample starts at the real send (route_sample.rs: when the socket accepts the datagram): the network thread
    /// stamps the time right after its send, without a lock, and the engine hands it to the core under its own lock
    /// before this pair's next stream seal, stream open or report (NoteStreamSent).
    void StreamDatagram(const Endpoint& to, const std::uint8_t* bytes, std::size_t size, Pair& pair) {
        std::function<void()> sent;
#ifdef EDEN_P2P_ROOM_ROUTING
        pair.stream_note.reset(); // the core dropped the older sealed frame's sample with this seal
        if (sink.datagram_sent && RouteSampling() && size >= EDEN_ROOM_M2_PAIR_OVERHEAD + 8) {
            auto& note = pair.stream_note.emplace();
            std::copy_n(bytes, note.head.size(), note.head.begin());
            note.sent_at = std::make_shared<std::atomic<std::uint64_t>>(0);
            sent = [at = note.sent_at] { at->store(std::max<std::uint64_t>(SteadyMs(), 1)); };
        }
#endif
        Datagram(to, bytes, size, &pair, false, std::move(sent));
    }

    /// Hands a stamped stream send to the core (eden_room_m3b_relay_note_stream_dispatch). Telemetry only.
    void NoteStreamSent(Pair& pair) {
#ifdef EDEN_P2P_ROOM_ROUTING
        if (!pair.stream_note || pair.handle == nullptr) {
            return;
        }
        const auto at = pair.stream_note->sent_at->load();
        if (at == 0) {
            return; // not sent yet, or refused: no sample
        }
        if (eden_room_m3b_relay_note_stream_dispatch(pair.handle, pair.stream_note->head.data(),
                                                     pair.stream_note->head.size(), at) == EDEN_DHT_OK) {
            ++counters.route_notes;
        } else {
            ++counters.route_notes_refused;
        }
        pair.stream_note.reset();
#else
        (void)pair;
#endif
    }

    void Datagram(const Endpoint& to, const std::uint8_t* bytes, std::size_t size, Pair* pair = nullptr,
                  bool proof_flight = false, std::function<void()> sent = {}) {
        if (!sink.datagram || size == 0 || to.port == 0 || SyntheticCarried(to)) {
            return;
        }
        std::function<bool()> allow;
        if (pair != nullptr && IsLocalHint(*pair, to)) {
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
            if (!local_pair_lan || (!proof_flight && !pair->proved_local)) {
                return;
            }
            allow = LocalSendGuard(*pair, to);
#else
            return;
#endif
        }
        std::function<void()> on_failure;
        if (pair != nullptr && !proof_flight) {
            on_failure = [flag = std::weak_ptr{pair->send_failed}] {
                if (auto alive = flag.lock()) {
                    alive->store(true); // read on the next pass
                }
            };
        }
        if (sent && sink.datagram_sent) {
            sink.datagram_sent(to, std::vector<std::uint8_t>(bytes, bytes + size), std::move(on_failure),
                               std::move(allow), std::move(sent));
            return;
        }
        sink.datagram(to, std::vector<std::uint8_t>(bytes, bytes + size), std::move(on_failure), std::move(allow));
    }

    // --- control channel -----------------------------------------------------------------------------------------

    void OnControl(std::span<const std::uint8_t> frame) {
        if (frame.size() < 16 || !StartsWith(frame, "EDMI\x01") || failed) {
            return;
        }
        if (control == nullptr) {
            // The first control frame follows our JoinSuccess on the same channel: take the channel now.
            control = take(&grant);
            if (control == nullptr) {
                failed = true;
                Trace("control not taken; this guest stays on the hub");
                return;
            }
            std::copy(std::begin(grant.member), std::end(grant.member), self_id.begin());
#ifdef EDEN_P2P_ROOM_RELAY
            (void)EnsureForwarder(); // FFI batch 1 row 3c: at the join, before the first route report
#endif
            OpenVoter();
#ifdef EDEN_P2P_MEMBER_ADMISSION
            BeginCarrier(SteadyMs());
#endif
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        // No old roster, map, introduction, legacy cohort, certification or snapshot
        // can mutate the committed attempt. Authenticate late Aborts for diagnostics.
        if (PlannedFenced() && frame[5] != AuthorityKind) {
            return;
        }
#endif
        switch (frame[5]) {
        case RosterKind:
            OnRoster(frame);
            break;
        case AddressesKind: {
            eden_room_m2_roster_addresses opened{};
            if (eden_room_m2_open_addresses(control, frame.data(), frame.size(), &opened) == EDEN_DHT_OK) {
                // The adapter checked it against the current roster: same order, distinct usable addresses.
                addresses.clear();
                for (std::size_t i = 0; i < roster_count; ++i) {
                    MemberId id{};
                    std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
                    addresses[id] = {opened.addrs[i][0], opened.addrs[i][1], opened.addrs[i][2], opened.addrs[i][3]};
                }
#ifdef EDEN_P2P_ROOM_M3
                ReportReturn();
#endif
            } else {
                Trace("address map refused");
            }
            break;
        }
        case IntroKind:
            OnIntroduction(frame);
            break;
#ifdef EDEN_P2P_ROOM_M3
        case VoterRosterKind:
            OnCohort(frame);
            break;
        case SnapshotKind:
            OnSnapshot(frame);
            break;
        case AuthorityKind:
            OnAuthority(frame);
            break;
        case CertificationKind:
            OnCertification(frame);
            break;
#endif
#ifdef EDEN_P2P_ROOM_PLANNED
        case PlannedRosterKind:
            OnPlannedCohort(frame);
            break;
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        case RelayConsentKind:
            OnRelayConsent(frame);
            break;
        case RelayGrantKind:
            OnRelayGrant(frame);
            break;
#ifdef EDEN_P2P_MEMBER_ADMISSION
        case EDEN_ROOM_WIRE_MEMBER_ADMISSION_NOMINATION:
        case EDEN_ROOM_WIRE_MEMBER_ADMISSION_FLIGHT: // the creator's reply, sent down to the joiner by the core
        case EDEN_ROOM_WIRE_MEMBER_ADMISSION_ROUTE:
            OnCarrierControl(frame[5], frame);
            break;
#endif
        case EDEN_ROOM_M3B_RELAY_RELEASE_KIND:
            OnRelayReleaseNotice(frame);
            break;
#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
        case EDEN_ROOM_M3B_RELAY_RETURN_KIND:
            OnRelayReturnNotice(frame);
            break;
#endif
#endif
        default:
            ++counters.control_unknown; // no case in this build: dropped, but never silently
            counters.control_unknown_kind = frame[5];
            break;
        }
    }

#ifdef EDEN_P2P_ROOM_M3
    // --- planned hand-over, the guest's part ---------------------------------------------------------------------
    //
    // Everything here arrives on this member's own control from the creator and only after it began a hand-over:
    // the live cohort (EDMI 6), the lease request (EDAE 1, answered with this member's ballot, EDAE 2), the live
    // snapshot (EDMI 3), the proposed cohort without the creator (EDAE 4, answered with a transition ballot, EDAE 5,
    // once the lease vote is no longer held) and the two halves of the removal certificate (EDAE 6). The adapter
    // verifies every signature; framing alone grants nothing.

    using Ballot = std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN>;
    using Ballots = const std::uint8_t (*)[EDEN_ROOM_M3_BALLOT_LEN];

    void OnCohort(std::span<const std::uint8_t> frame) {
        if (voter == nullptr || cohort != nullptr || frame.size() != EDEN_ROOM_M3_VOTER_ROSTER_LEN) {
            Trace("cohort ignored");
            return;
        }
        eden_room_m3_roster* opened = nullptr;
        if (eden_room_m3_open_voter_roster(control, voter, frame.data(), &opened) != EDEN_DHT_OK ||
            !Register(opened)) {
            eden_room_m3_roster_stop(opened);
            Trace("cohort refused");
            return;
        }
#ifdef EDEN_P2P_ROOM_RELAY
        DiscardRelayQueued(); // the creator hands the room over: no unsent measurement crosses it
#endif
#ifdef EDEN_P2P_ROOM_PLANNED
        if (!PlannedFenced()) {
            ClearPlanned();
        }
#endif
        cohort = opened;
        cohort_generation = roster.generation;
        view.cohort = true;
    }

    /// The hand-over's cohort for this member's voter. In a certifying room the voter already installed the
    /// certified electorate, and the creator hands over exactly that one: the planned entry accepts the identical
    /// electorate again (and only it). Without certification it registers the first cohort, as before.
    bool Register(const eden_room_m3_roster* opened) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        return eden_room_m3b_voter_register_planned(voter, opened) == EDEN_DHT_OK;
#else
        return eden_room_m3_voter_register(voter, opened) == EDEN_DHT_OK;
#endif
    }

    // --- background certification (Ruling 753), the member's part ----------------------------------------------
    //
    // The host offers each change of the electorate on this member's control (EDMI 11): the prior cohort, the
    // proposal, then both certified halves. The adapter checks each against this member's voter and answers with
    // at most one frame (its vote or its install acknowledgement), which goes into the outbox in order behind the
    // voting key. Nothing here waits or ends the visit; a refused frame is only counted.

    void OnCertification(std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        if (voter == nullptr) {
            return;
        }
        if (certification == nullptr) {
            certification = eden_room_m3b_certify_member_open();
            certification_work = std::make_unique<eden_room_m3b_cert_buffers>();
            if (certification == nullptr) {
                return;
            }
        }
        // A departing member keeps its pre-departure view and answers only the proposal: its old-half vote.
        if (eden_room_m3b_certify_member_receive(control, certification, voter, departing ? 1 : 0, SteadyMs(),
                                                 frame.data(), frame.size(),
                                                 certification_work.get()) != EDEN_DHT_OK) {
            ++certification_refused;
            return;
        }
        ++certification_heard;
        if (eden_room_m3b_certify_member_send(control, certification, certification_work.get(), &QueueCertification,
                                              this) == EDEN_DHT_OK) {
            ++certification_sent;
            if (departing) {
                departure_voted = true;
                Trace("departure: vote queued");
            }
        }
        Flush();
#else
        (void)frame;
#endif
    }

#ifdef EDEN_P2P_ROOM_CERTIFY
    /// The adapter's submit: a copy into the outbox (bounded by one answer per frame heard; nothing re-enters).
    static std::uint32_t QueueCertification(void* context, const std::uint8_t* frame, std::size_t size) {
        auto* self = static_cast<GuestPairs*>(context);
        self->outbox.emplace_back(frame, frame + size);
        return EDEN_DHT_OK;
    }
#endif

    void StopCertification() {
#ifdef EDEN_P2P_ROOM_CERTIFY
        if (certification != nullptr || certification_heard != 0 || certification_refused != 0) {
            Trace("certification heard=" + std::to_string(certification_heard) +
                  " sent=" + std::to_string(certification_sent) +
                  " refused=" + std::to_string(certification_refused));
        }
        eden_room_m3b_certify_member_stop(certification);
        certification = nullptr;
        certification_work.reset();
        certification_heard = certification_sent = certification_refused = 0;
#endif
    }

    void OnSnapshot(std::span<const std::uint8_t> frame) {
        eden_room_m3_snapshot* opened = nullptr;
        if (frame.size() != EDEN_ROOM_M3_SNAPSHOT_LEN ||
            eden_room_m3_open_snapshot(control, frame.data(), &opened) != EDEN_DHT_OK) {
            Trace("snapshot refused");
            return;
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        // Never expose an uncommitted planned snapshot to legacy succession or the departure veto.
        if (planned_live != nullptr) {
            if (PlannedCurrent(SteadyMs()) && planned_snapshot == nullptr) {
                planned_snapshot.reset(opened, eden_room_m3_snapshot_stop);
            } else {
                eden_room_m3_snapshot_stop(opened);
            }
            return;
        }
        if (cohort == nullptr) {
            eden_room_m3_snapshot_stop(opened);
            return;
        }
#endif
        eden_room_m3_snapshot_stop(snapshot); // a later snapshot supersedes an earlier one
        snapshot = opened;
        view.snapshot = true;
    }

#ifdef EDEN_P2P_ROOM_PLANNED
    // --- the M3b planned flow (R760 b), a survivor's part 1 ----------------------------------------------------------
    //
    // On this member's own control, in the incumbent's order: the live cohort (EDMI 10), the frozen snapshot (EDMI 3),
    // the collection context (EDAE 9, answered with this member's reachability report, EDAE 10) and the Prepare
    // (EDAE 11: manifest then receipt). A later attempt's cohort replaces an earlier one; the planned registration
    // keeps the certified electorate and its vote state. The adapter checks every frame; framing grants nothing.

    void ClearPlanned() {
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        StopHandOverAsk(); // a matched Abort, expiry, replacement or the end of the attempt
#endif
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        // Rollback before Retire (inbox 342571): every begun pair back to its old term, legs and standby closed,
        // queued frames dropped; the held game data goes on. Before the retained set it uses.
        CancelStage("attempt ended");
        // The plan borrows the rosters: drop it before them.
        eden_room_m3b_pairs_stop(planned_retained);
        planned_retained = nullptr;
        planned_installed_sent = false;
        planned_retired = false;
        planned_removal = false;
        crypto_wipe(planned_retire.data(), planned_retire.size());
        planned_verified = false;
        planned_plan = {};
        crypto_wipe(planned_prepared.data(), planned_prepared.size());
        eden_room_m3_roster_stop(planned_survivors);
        planned_survivors = nullptr;
#endif
        prepare_message.reset();
        // A report can only be queued on an empty outbox. Do not retry its sealed bytes after expiry.
        if (planned_report_pending && !outbox.empty()) {
            outbox.pop_front();
        }
        planned_report_pending = false;
        planned_reported = false;
        planned_until = 0;
        planned_snapshot.reset();
        planned_live.reset();
    }

#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    /// Ends the carried set (Ruling 856 b): at the next attempt's prepare and at teardown. A carried pair the
    /// successor has not replaced yet loses its next-term link with it, so it ends here too (its member keeps the
    /// hub, and the successor's introduction brings a new pair).
    void StopCarried(const char* why) {
        if (retained_pairs == nullptr) {
            return;
        }
        std::size_t ended = 0;
        for (auto it = pairs.begin(); it != pairs.end();) {
            if (!it->second.retained) {
                ++it;
                continue;
            }
#ifdef EDEN_P2P_ROOM_RELAY
            ForgetRelayMember(it->first);
#endif
            eden_room_m2_pair_stop(it->second.handle);
            it = pairs.erase(it);
            ++ended;
        }
        eden_room_m3b_pairs_stop(retained_pairs);
        retained_pairs = nullptr;
        carried_marks.clear();
        Trace(std::string{"carried pairs ended "} + why + " pairs=" + std::to_string(ended));
    }
#endif

    /// A verified Retire is never rolled back: not by expiry, replacement, roster change or Abort.
    bool PlannedFenced() const {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        return verifying_retire || planned_retired;
#else
        return false;
#endif
    }

    /// After a verified Retire the old term's only work is the planned joint removal (EDAE 4-6 on the old control)
    /// and the survivors' lease on their pairs (EDAE 1-3); nothing else reopens (E-P1 parts 4 and 5).
    bool PlannedSuccession() const {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        return planned_retired && !verifying_retire;
#else
        return false;
#endif
    }

#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    /// The verified plan's candidate.
    MemberId PlannedCandidateId() const {
        MemberId id{};
        std::copy_n(planned_plan.candidate, id.size(), id.begin());
        return id;
    }
    bool PlannedCandidate() const {
        return planned_verified && PlannedCandidateId() == self_id;
    }
#endif

    // Local retention ceiling only. The incumbent's original freeze deadline governs Retire.
    bool PlannedCurrent(std::uint64_t now) {
        if (planned_live != nullptr && now >= planned_until && !PlannedFenced()) {
            ClearPlanned();
            Trace("planned state expired");
        }
        return planned_live != nullptr;
    }

    void OnPlannedCohort(std::span<const std::uint8_t> frame) {
        if (PlannedFenced()) {
            Trace("planned cohort ignored: retired");
            return;
        }
        eden_room_m3_roster* opened = nullptr;
        if (voter == nullptr || frame.size() != EDEN_ROOM_M3B_PLANNED_VOTER_ROSTER_LEN ||
            eden_room_m3b_open_planned_voter_roster(control, voter, frame.data(), &opened) != EDEN_DHT_OK) {
            eden_room_m3_roster_stop(opened);
            Trace("planned cohort refused");
            return;
        }
        // Successful EDMI 10 open has already replaced the control's freeze anchor.
        // Even if the voter refuses registration, no previous attempt can survive it.
        ClearPlanned();
#ifdef EDEN_P2P_ROOM_RELAY
        DiscardRelayQueued();
        // The planned collection needs an empty outbox. A blocked intent still owns the
        // head and has never reached the sink. Re-evaluate the setting after cancellation.
        if (relay_pending) {
            if (!outbox.empty()) {
                outbox.pop_front();
            }
            relay_pending.reset();
        }
#endif
        if (eden_room_m3b_voter_register_planned(voter, opened) != EDEN_DHT_OK) {
            eden_room_m3_roster_stop(opened);
            Trace("planned registration refused");
            return;
        }
        planned_live.reset(opened, eden_room_m3_roster_stop);
        planned_until = SteadyMs() + SuccessionMs;
        Trace("planned cohort registered");
        FallBackCreatorPairs(); // R1250 A: the pair with the leaving creator goes back to the hub path first
    }

    void OnCollection(std::span<const std::uint8_t> context) {
#ifdef EDEN_P2P_ROOM_RELAY
        if (!PlannedCurrent(SteadyMs()) || planned_snapshot == nullptr) {
            AnswerRelayCollection(context); // no hand-over runs: the coordinator's relay collection
            return;
        }
#endif
        if (!PlannedCurrent(SteadyMs()) || planned_snapshot == nullptr || planned_reported ||
            context.size() != EDEN_ROOM_M3B_COLLECTION_LEN) {
            Trace("collection ignored");
            return;
        }
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        // The report waits while a checked leg still waits for its echo (bounded by the ask's own window); Tick
        // files it then, with the fresh proof the core takes for this collection.
        if (handover_ask != nullptr &&
            !std::equal(context.begin(), context.end(), handover_collection.begin())) {
            return;
        }
        if (HandOverCheckPending(SteadyMs()) || !outbox.empty()) {
            if (!collection_waiting) {
                collection_waiting.emplace();
                std::copy(context.begin(), context.end(), collection_waiting->begin());
                Trace("reachability report waits for the hand-over check");
            }
            return;
        }
        collection_waiting.reset();
#endif
        // Direct evidence from this member's pairs (at most seven), in no particular order.
        std::vector<const eden_room_m2_pair*> handles;
        for (const auto& [id, pair] : pairs) {
            if (pair.handle != nullptr && handles.size() < 7) {
                handles.push_back(pair.handle);
            }
        }
        std::array<std::uint8_t, EDEN_ROOM_M3B_REPORT_LEN> report{};
        if (eden_room_m3b_collect_report(context.data(), &roster, self_id.data(),
                                         handles.empty() ? nullptr : handles.data(), handles.size(), SteadyMs(),
                                         report.data()) != EDEN_DHT_OK) {
            Trace("reachability report refused");
            return;
        }
        if (outbox.empty() && Queue(EDEN_ROOM_M3B_REACHABILITY_REPORT, report)) {
            planned_reported = true;
            planned_report_pending = !outbox.empty();
            ++reports_queued;
            Trace("reachability report queued pairs=" + std::to_string(handles.size()));
        }
    }

    void OnPrepare(std::span<const std::uint8_t> body) {
        if (!PlannedCurrent(SteadyMs()) || planned_snapshot == nullptr || !planned_reported ||
            prepare_message || body.size() != EDEN_ROOM_M3B_PREPARE_MESSAGE_LEN) {
            Trace("prepare ignored");
            return;
        }
        prepare_message.emplace();
        std::copy(body.begin(), body.end(), prepare_message->begin());
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        StopHandOverAsk(); // the collection is over
#endif
        Trace("prepare received");
    }

#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    /// The held Prepare against this attempt's snapshot and rosters (R784/R786). A strict transfer binds the live
    /// cohort as its prior, so the one EDMI 10 roster stands for both; the survivors roster is derived from it with
    /// the manifest's disposition (its last byte) and holds only if manifest_open accepts the exact bytes and the
    /// chair's signed Prepare. A Prepare that does not verify ends this attempt here: nothing may act on it.
    void VerifyPrepare(std::unique_lock<std::mutex>& lock) {
        // The member loop still serializes the old control. Pin the immutable inputs and
        // let game sends take the pair mutex during roster construction and signature checks.
        const auto live = planned_live;
        const auto frozen_snapshot = planned_snapshot;
        const auto frozen_roster = roster;
        const auto message = *prepare_message;
        verifying_prepare = true;
        lock.unlock();
        const std::uint8_t disposition = message[EDEN_ROOM_M3B_MANIFEST_LEN - 1];
        eden_room_m3_roster* survivors = nullptr;
        eden_room_m3b_plan plan{};
        std::array<std::uint8_t, EDEN_ROOM_M3B_RECEIPT_BYTES> prepared{};
        const bool verified =
            eden_room_m3b_planned_survivors_roster(live.get(), frozen_roster.coordinator, disposition, &survivors) ==
                EDEN_DHT_OK &&
            eden_room_m3b_manifest_open(message.data(), frozen_snapshot.get(), &frozen_roster, live.get(),
                                        live.get(), survivors, 0, &plan, prepared.data()) == EDEN_DHT_OK;
        // pairs_prepare re-verifies the signature. Keep that work off the game-send mutex too.
        eden_room_m3b_retained_pairs* retained = nullptr;
        if (verified) {
            if (eden_room_m3b_pairs_prepare(frozen_snapshot.get(), &plan, prepared.data(), &retained) != EDEN_DHT_OK) {
                retained = nullptr;
            }
        }
        lock.lock();
        verifying_prepare = false;
        if (planned_live != live || planned_snapshot != frozen_snapshot || !PlannedCurrent(SteadyMs())) {
            eden_room_m3b_pairs_stop(retained);
            plan = {};
            eden_room_m3_roster_stop(survivors);
            crypto_wipe(prepared.data(), prepared.size());
            return;
        }
        if (!verified) {
            eden_room_m3_roster_stop(survivors);
            crypto_wipe(prepared.data(), prepared.size());
            ClearPlanned();
            Trace("prepare refused");
            return;
        }
        StopCarried("next attempt");
        planned_retained = retained;
        planned_survivors = survivors;
        planned_plan = plan;
        planned_prepared = prepared;
        crypto_wipe(prepared.data(), prepared.size());
        planned_verified = true;
        Trace(std::string{"prepare verified disposition="} + (disposition == 0 ? "leave" : "stay"));
        PlannedInstalled();
    }

    /// Part 3a: a sole survivor's Installed report (EDAE 13) on its old control: the transfer digest
    /// (prepared[32..64]) and its retained-pair boundary, which for an empty pair set is the transfer digest.
    /// Part 3b: with other survivors the stage (pair drain, then the shadow exchange on the standby legs) comes
    /// first, and CarryStage reports once it is complete. Without a stage there is no report, and the incumbent's
    /// window cancels the attempt with the room kept.
    void PlannedInstalled() {
        const std::size_t others = static_cast<std::size_t>(
            std::count_if(roster.members, roster.members + roster_count, [&](const auto& member) {
                return !std::equal(std::begin(member), std::end(member), roster.coordinator) &&
                       !std::equal(self_id.begin(), self_id.end(), std::begin(member));
            }));
        if (others != 0) {
            Trace("installed waits for the pair drain survivors=" + std::to_string(others + 1));
            if (!stage) {
                BuildStage();
            }
            return;
        }
        std::array<std::uint8_t, 64> body{};
        std::copy(planned_prepared.begin() + 32, planned_prepared.begin() + 64, body.begin());
        if (planned_retained == nullptr ||
            eden_room_m3b_shadow_boundary(planned_retained, nullptr, 0, body.data() + 32) != EDEN_DHT_OK) {
            Trace("installed report refused");
            return;
        }
        if (!outbox.empty() || !Queue(EDEN_ROOM_M3B_PLANNED_INSTALLED, body)) {
            Trace("installed report not queued");
            return;
        }
        planned_report_pending = !outbox.empty(); // purge this unsent head on expiry or Abort too
        planned_installed_sent = true;
        Trace("installed report queued");
    }

    // --- part 3b: the stage of a hand-over with members that follow (R787) ------------------------------------------

    /// The retained set and each surviving pair's drain, by the pair's other member (the adapter's calls).
    class PairKeep final : public M3b::Keep {
    public:
        explicit PairKeep(GuestPairs& engine_) : engine{engine_} {}

        bool Has(const M3b::Id& m) const override {
            return Handle(m) != nullptr && engine.planned_retained != nullptr;
        }
        bool Begin(const M3b::Id& m) override {
            return Has(m) && eden_room_m3b_pair_begin(Handle(m), engine.planned_retained) == EDEN_DHT_OK;
        }
        std::optional<M3b::Bytes> Frame(const M3b::Id& m) override {
            M3b::Bytes out(EDEN_ROOM_M3B_PAIR_MARKER_LEN);
            if (!Has(m) || eden_room_m3b_pair_marker(Handle(m), out.data()) != EDEN_DHT_OK) {
                return std::nullopt;
            }
            return out;
        }
        bool Queued(const M3b::Id& m, std::span<const std::uint8_t> sent) override {
            return Has(m) && sent.size() == EDEN_ROOM_M3B_PAIR_MARKER_LEN &&
                   eden_room_m3b_pair_marker_queued(Handle(m), sent.data()) == EDEN_DHT_OK;
        }
        bool Receive(const M3b::Id& m, std::span<const std::uint8_t> wire) override {
            return Has(m) && wire.size() == EDEN_ROOM_M3B_PAIR_MARKER_LEN &&
                   eden_room_m3b_pair_receive_marker(Handle(m), wire.data()) == EDEN_DHT_OK;
        }
        bool Drained(const M3b::Id& m) const override {
            return Has(m) && eden_room_m3b_pair_drained(Handle(m)) == EDEN_DHT_OK;
        }
        bool Cancel(const M3b::Id& m) override {
            return Has(m) && eden_room_m3b_pair_cancel(Handle(m), engine.planned_retained) == EDEN_DHT_OK;
        }
        bool Install(const M3b::Id& m) override {
            if (!Has(m) || eden_room_m3b_pair_install(Handle(m), engine.planned_retained) != EDEN_DHT_OK) {
                return false;
            }
            auto& pair = engine.pairs.find(m)->second;
            pair.retained = true;
            pair.offer_after_install = pair.route && !pair.ended && !pair.direct;
            return true;
        }
        void Remove(const M3b::Id& m) override {
            if (engine.planned_retained != nullptr) {
                (void)eden_room_m3b_pairs_remove(engine.planned_retained, m.data());
            }
        }
        std::optional<M3b::Boundary> BoundaryOf(std::span<const M3b::Id> members) const override {
            std::vector<const eden_room_m2_pair*> handles;
            for (const auto& m : members) {
                if (!Has(m)) {
                    return std::nullopt;
                }
                handles.push_back(Handle(m));
            }
            M3b::Boundary out{};
            if (eden_room_m3b_shadow_boundary(engine.planned_retained, handles.empty() ? nullptr : handles.data(),
                                              handles.size(), out.data()) != EDEN_DHT_OK) {
                return std::nullopt;
            }
            return out;
        }

    private:
        eden_room_m2_pair* Handle(const M3b::Id& m) const {
            const auto it = engine.pairs.find(m);
            return it == engine.pairs.end() ? nullptr : it->second.handle;
        }
        GuestPairs& engine;
    };

    /// After a verified Prepare with other survivors: the candidate gets a leg (shadow, side 1) to each follower and
    /// a standby server; a follower its one leg (side 2) to the candidate and a standby client. Every pair with
    /// another survivor drains; a pair of two followers through the candidate. A leg needs the pair's proved
    /// route. No partial stage: anything missing means no stage and no report (the room is kept).
    void BuildStage() {
        MemberId candidate_id{};
        std::copy_n(planned_plan.candidate, candidate_id.size(), candidate_id.begin());
        const bool candidate = candidate_id == self_id;
        std::vector<std::pair<M3b::Id, std::unique_ptr<M3b::Leg>>> legs;
        std::vector<M3b::Stage::PairSpec> specs;
        std::vector<Network::StandbyPeer> peers;
        std::map<MemberId, const eden_room_m3b_shadow*> shadows;
        for (std::size_t i = 0; i < roster_count; ++i) {
            MemberId id{};
            std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
            if (id == self_id || std::equal(id.begin(), id.end(), roster.coordinator)) {
                continue;
            }
            const auto it = pairs.find(id);
            if (it == pairs.end() || it->second.handle == nullptr) {
                Trace("stage refused: a survivor has no pair");
                return;
            }
            const bool leg = candidate || id == candidate_id;
            if (leg) {
                // A fallback keeps the last route and only marks the pair ended (Fallback): that leg is stale (E-P1).
                if (!it->second.route || it->second.ended) {
                    Trace("stage refused: a leg's pair has no direct route");
                    return;
                }
                eden_room_m3b_shadow* shadow = nullptr;
                const std::uint8_t* member = candidate ? id.data() : self_id.data();
                if (eden_room_m3b_shadow_prepare(planned_snapshot.get(), &planned_plan, planned_prepared.data(),
                                                 member, candidate ? 1u : 2u, it->second.handle,
                                                 &shadow) != EDEN_DHT_OK ||
                    shadow == nullptr) {
                    eden_room_m3b_shadow_stop(shadow);
                    Trace("stage refused: shadow");
                    return;
                }
                shadows[id] = shadow;
                legs.emplace_back(id, std::make_unique<ShadowLeg>(shadow));
                peers.push_back({id, {it->second.route->ip, it->second.route->port}});
            }
            specs.push_back({id, !candidate && id != candidate_id});
        }
        if (legs.empty() || (!candidate && legs.size() != 1)) {
            Trace("stage refused: legs=" + std::to_string(legs.size()));
            return;
        }
        if (!sink.standby) {
            Trace("stage refused: no standby transport");
            return;
        }
        standby = sink.standby(candidate, std::move(peers));
        if (!standby) {
            Trace("stage refused: standby leg");
            return;
        }
        stage = std::make_unique<M3b::Stage>(std::move(legs), std::make_unique<PairKeep>(*this), specs);
        planned_shadows = std::move(shadows);
        Trace(std::string{"stage built role="} + (candidate ? "candidate" : "follower") +
              " legs=" + std::to_string(stage->Peers().size()) + " pairs=" + std::to_string(specs.size()));
    }

    /// Rollback before Retire: begun pairs back to their old term, legs and standby closed, held data sent on.
    /// After a verified Retire nothing is rolled back: the stage stays until it commits.
    void CancelStage(const char* why) {
        if (stage && stage->Retired()) {
            return;
        }
        const bool had = stage != nullptr;
        // Installed was sealed on an empty outbox. A local cancellation must
        // invalidate that head before Tick's Flush can hand it to the creator.
        if (stage && stage->reported && planned_report_pending) {
            if (!outbox.empty()) {
                outbox.pop_front();
            }
            planned_report_pending = false;
            planned_installed_sent = false;
        }
        planned_shadows.clear(); // owned by the stage's legs
        if (stage) {
            stage->Cancel();
            stage.reset();
        }
        if (standby) {
            standby->Close();
            standby.reset();
        }
        ReleaseHeld();
        if (had) {
            Trace(std::string{"stage cancelled "} + why);
        }
    }

    /// Held game data goes on in order, now that its pair no longer drains.
    void ReleaseHeld() {
        auto waiting = std::move(held);
        held.clear();
        for (auto& [id, message] : waiting) {
            const auto it = pairs.find(id);
            if (it == pairs.end()) {
                ++counters.refused; // the pair went with its member
                continue;
            }
            if (stage && stage->Draining(id)) {
                held.emplace_back(id, std::move(message));
                continue;
            }
            Send(it->first, it->second, message);
        }
    }

    /// The member's service pass (SSC carry): the standby leg, the drain, Ready, then Installed on every leg and the
    /// report (EDAE 13: prepared[32..64] || the boundary over all this member's pairs). After the Retire: commit
    /// once every leg confirmed Installed, or at the attempt's window with the data boundary alone.
    void CarryStage(std::uint64_t now) {
        if (!stage) {
            return;
        }
        if (standby) {
            standby->Service([this](const Network::StandbyMember& from, std::span<const std::uint8_t> frame) {
                OnStandbyFrame(from, frame);
            });
        }
        if (!stage) {
            return;
        }
        if (stage->Retired()) {
            // E-P1 part 5: the survivors' lease runs on the pairs' old-term authority keys, and a follower follows
            // on its pair as it was at Retire (follow_staged binds the pair's old identity). So the commit, and the
            // held game data with it, waits until this member holds the lease (its certificate is sealed by then),
            // follows, or the room ended. The attempt's window still bounds it. The successor's staged legs do not
            // depend on the pairs' term, so it opens its room after its commit.
            const bool succeeded = view.leased || view.followed || view.ended;
            if (!stage->committed && ((stage->Confirmed() && succeeded) || now >= planned_until)) {
                const bool confirmed = stage->Confirmed();
                const auto lost = stage->KeepData();
                // Never send held traffic under a retired key or leave an
                // unusable pair intercepting the replacement room's traffic.
                for (const auto& id : lost) {
                    if (const auto it = pairs.find(id); it != pairs.end()) {
                        eden_room_m2_pair_stop(it->second.handle);
                        pairs.erase(it);
                        carried_marks.erase(id);
                    }
                }
                Trace(std::string{"stage committed confirmed="} + (confirmed ? "1" : "0") +
                      " room_route=" + std::to_string(lost.size()));
                ReleaseHeld();
            }
            return;
        }
        if (stage->Declined()) {
            return;
        }
        for (const auto& peer : stage->Peers()) {
            if (standby->State(peer) == Network::StandbyLeg::LegState::Failed) {
                // A report already accepted by the old control cannot be recalled.
                // Keep the exact boundary for a possible in-flight Retire. Only
                // Abort, replacement or expiry can release this attempt locally.
                if (!stage->reported || planned_report_pending) {
                    CancelStage("standby leg failed");
                }
                return;
            }
        }
        if (!stage->Start()) {
            CancelStage("drain refused");
            return;
        }
        const M3b::Send send = [this](const M3b::Carrier& carrier, std::span<const std::uint8_t> frame) {
            return carrier.relay ? standby->SendRelay(carrier.to, frame) : standby->SendLeg(carrier.to, frame);
        };
        bool incomplete = false;
        if (!stage->Pump(send)) {
            DeclineStage();
            return;
        }
        if (stage->reported || !stage->Drained()) {
            return;
        }
        const auto all = stage->ReportBoundary(incomplete);
        if (incomplete) {
            DeclineStage();
            return;
        }
        if (!all || !stage->Install(send, incomplete)) {
            if (incomplete) {
                DeclineStage();
            }
            return;
        }
        std::array<std::uint8_t, 64> body{};
        std::copy(planned_prepared.begin() + 32, planned_prepared.begin() + 64, body.begin());
        std::copy(all->begin(), all->end(), body.begin() + 32);
        if (!outbox.empty() || !Queue(EDEN_ROOM_M3B_PLANNED_INSTALLED, body)) {
            return; // offered again on the next pass, after the queue drained
        }
        planned_report_pending = !outbox.empty();
        planned_installed_sent = true;
        stage->reported = true;
        Trace("installed report queued pairs=" + std::to_string(stage->Peers().size()));
    }

    void DeclineStage() {
        if (stage && stage->Decline()) {
            Trace("stage declined: inventory");
            ReleaseHeld();
        }
    }

    /// A frame of the standby leg from `from` (a leg's peer, or a follower's drain through the candidate).
    void OnStandbyFrame(const Network::StandbyMember& from, std::span<const std::uint8_t> frame) {
        if (!stage || frame.empty() || frame.size() > M3b::Carried || !pairs.contains(from)) {
            return;
        }
        if (!stage->Retired() && !stage->Start()) {
            return;
        }
        std::optional<M3b::Boundary> at;
        if (stage->HasLeg(from)) {
            bool incomplete = false;
            at = stage->LegBoundary(from, incomplete);
            if (incomplete) {
                DeclineStage();
                return;
            }
        }
        (void)stage->Heard(from, frame, at);
    }

    /// The incumbent's Retire (EDAE 14, the 144 B receipt): verified with Prepare against our snapshot and plan,
    /// then our pair retention is marked retired. From here the attempt is never rolled back.
    void OnRetire(std::span<const std::uint8_t> body) {
        if (!PlannedCurrent(SteadyMs()) || !planned_verified || !planned_installed_sent ||
            planned_report_pending || planned_retired ||
            body.size() != EDEN_ROOM_M3B_RECEIPT_BYTES) {
            Trace("retire ignored");
            return;
        }
        std::copy(body.begin(), body.end(), planned_retire.begin());
        verifying_retire = true;
    }

    void VerifyRetire(std::unique_lock<std::mutex>& lock) {
        // Reserve the attempt under the same mutex as expiry, Leave and control replacement.
        // The member loop owns it through completion. Route can still service game packets.
        lock.unlock();
        const bool verified = eden_room_m3b_verify_receipts(planned_snapshot.get(), &planned_plan,
                                                           planned_prepared.data(), planned_retire.data()) == EDEN_DHT_OK;
        const bool installed = verified &&
            eden_room_m3b_pairs_retire(planned_retained, planned_snapshot.get(), &planned_plan,
                                       planned_retire.data()) == EDEN_DHT_OK;
        lock.lock();
        verifying_retire = false;
        if (!verified) {
            crypto_wipe(planned_retire.data(), planned_retire.size());
            Trace("retire refused");
            return;
        }
        // Even if local pair installation fails, a valid Retire is irreversible.
        planned_retired = true;
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        StopHandOverAsk();
#endif
        if (stage) {
            (void)stage->Retire(installed);
        }
        Trace(installed ? "retire verified" : "retire fenced: pair retirement failed");
    }
#endif

#ifdef EDEN_ROOM_M3B_PLANNED_ABORT
    /// The incumbent's authenticated rollback (EDAE 18). The adapter opened it only from the coordinator, once, and
    /// a collection nonce only when it is this control's current freeze anchor; applying it is ours, and only to the
    /// current attempt before a verified Retire (after one, every Abort is refused). A manifest digest matches only the
    /// plan this survivor verified; any other digest (stale, or with no verified plan) leaves the attempt as it is,
    /// to its local expiry. Rollback drops everything this attempt holds: plan, Prepare, report, snapshot, cohort.
    void OnAbort(std::span<const std::uint8_t> body) {
        if (PlannedFenced()) {
            Trace("abort ignored: retired");
            return;
        }
        if (!PlannedCurrent(SteadyMs())) {
            Trace("abort ignored: no attempt");
            return;
        }
        bool matched = body.size() == 17 && body[0] == 0;
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (body.size() == 1 + EDEN_ROOM_M3B_MANIFEST_BYTES && body[0] == 1 && planned_verified) {
            matched = crypto_verify32(body.data() + 1, planned_plan.manifest) == 0;
        }
#endif
        if (!matched) {
            Trace("abort ignored: not this attempt");
            return;
        }
        ClearPlanned();
        Trace("planned attempt aborted");
    }
#endif
#endif

    void OnAuthority(std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        // The incumbent's kind-19 ask opens before the general handler, which refuses that kind without spending
        // the control's sequence; any other frame of the same size falls through.
        if (frame.size() == EDEN_ROOM_M3B_HANDOVER_ASK_BYTES && OnHandOverAsk(frame)) {
            return;
        }
#endif
        std::uint8_t plain[EDEN_ROOM_M3_AUTHORITY_MAX]{};
        std::size_t length = 0;
        if (eden_room_m3_control_open(control, frame.data(), frame.size(), plain, &length) != EDEN_DHT_OK ||
            length < EDEN_ROOM_M3_AUTHORITY_HEADER) {
            Trace("authority frame refused");
            return;
        }
        const auto kind = eden_room_m3_authority_kind(plain, length);
        const std::span<const std::uint8_t> body{plain + EDEN_ROOM_M3_AUTHORITY_HEADER,
                                                 length - EDEN_ROOM_M3_AUTHORITY_HEADER};
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        // After a verified Retire only the planned joint removal goes on (E-P1 part 4); an Abort is refused there.
        const bool removal = kind == EDEN_ROOM_M3_TRANSITION_PROPOSAL || kind == EDEN_ROOM_M3_TRANSITION_CERTIFICATE;
        if (PlannedFenced() && kind != EDEN_ROOM_M3B_PLANNED_ABORT && !(removal && PlannedSuccession())) {
            crypto_wipe(plain, sizeof(plain));
            return;
        }
#endif
        switch (kind) {
        case EDEN_ROOM_M3_REQUEST:
            VoteLease(body);
            break;
        case EDEN_ROOM_M3_TRANSITION_PROPOSAL:
            OnRemovalProposal(body);
            break;
        case EDEN_ROOM_M3_TRANSITION_CERTIFICATE:
            OnRemovalHalf(body);
            break;
#ifdef EDEN_P2P_ROOM_PLANNED
        case EDEN_ROOM_M3B_REACHABILITY_COLLECTION:
            OnCollection(body);
            break;
        case EDEN_ROOM_M3B_PLANNED_PREPARE:
            OnPrepare(body);
            break;
#ifdef EDEN_ROOM_M3B_PLANNED_ABORT
        case EDEN_ROOM_M3B_PLANNED_ABORT:
            OnAbort(body);
            break;
#endif
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        case EDEN_ROOM_M3B_PLANNED_RETIRE:
            OnRetire(body);
            break;
#endif
#endif
        default:
            Trace("authority message ignored kind=" + std::to_string(kind));
            break;
        }
        crypto_wipe(plain, sizeof(plain));
    }

    /// One EDAE reply on this member's control, queued in order behind any earlier one.
    bool Queue(std::uint8_t kind, std::span<const std::uint8_t> body) {
        std::uint8_t message[EDEN_ROOM_M3_AUTHORITY_MAX]{};
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3_AUTHORITY_MAX + 32);
        std::size_t length = 0;
        std::size_t sealed = 0;
        const bool ok =
            eden_room_m3_authority_encode(kind, body.data(), body.size(), message, &length) == EDEN_DHT_OK &&
            eden_room_m3_control_seal(control, message, length, frame.data(), &sealed) == EDEN_DHT_OK;
        crypto_wipe(message, sizeof(message));
        if (!ok) {
            Trace("authority reply not sealed");
            return false;
        }
        frame.resize(sealed);
        outbox.push_back(std::move(frame));
        Flush();
        return true;
    }

    /// A follower back at the successor, greeted with its roster and map on the follower control: its voting key (the
    /// ordinary answer to a first roster), then EDAE 7 with the request it followed, both before its Join.
    void ReportReturn() {
        if (!returning || report_queued || voter == nullptr || roster_count == 0) {
            return;
        }
        std::array<std::uint8_t, EDEN_ROOM_M3_VOTER_KEY_LEN> key{};
        if (eden_room_m3_seal_voter_key(control, voter, key.data()) != EDEN_DHT_OK) {
            Trace("voting key not sealed for the successor");
            return;
        }
        voter_key = key;
        OfferVoterKey();
        report_queued = Queue(EDEN_ROOM_M3_SUCCESSOR_ATTACHED, followed_digest);
        if (report_queued) {
            Trace("reported the followed lease to the successor");
        }
    }

    // EDAE 1 authenticates a candidate, not the carrier. Also bind the
    // candidate and term to the particular channel and election in progress.
    static bool RequestFrom(std::span<const std::uint8_t> request, const std::uint8_t* sender,
                            std::uint64_t expected) {
        if (request.size() != EDEN_ROOM_M3_LEASE_REQUEST_LEN ||
            !std::equal(request.begin() + 72, request.begin() + 88, sender)) {
            return false;
        }
        std::uint64_t term = 0;
        for (const auto byte : request.subspan(88, 8)) {
            term = (term << 8) | byte;
        }
        return term == expected;
    }

    void VoteLease(std::span<const std::uint8_t> request) {
        if (cohort == nullptr || !RequestFrom(request, roster.coordinator, grant.coordinator_generation)) {
            Trace("lease request ignored");
            return;
        }
        std::array<std::uint8_t, 32 + EDEN_ROOM_M3_BALLOT_LEN> reply{};
        if (eden_room_m3_lease_reference(request.data(), reply.data()) != EDEN_DHT_OK ||
            eden_room_m3_lease_vote(voter, cohort, SteadyMs(), request.data(), reply.data() + 32) != EDEN_DHT_OK) {
            Trace("lease vote refused");
            return;
        }
        view.voted = Queue(EDEN_ROOM_M3_LEASE_VOTE, reply) || view.voted;
    }

    /// The removal's two cohorts: the leased flow's pinned cohort and proposed one, or the planned flow's live
    /// cohort and the verified plan's survivors.
    eden_room_m3_roster* RemovalFrom() const {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (planned_removal) {
            return planned_live.get();
        }
#endif
        return cohort;
    }
    eden_room_m3_roster* RemovalTo() const {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (planned_removal) {
            return planned_survivors;
        }
#endif
        return next_cohort;
    }
    const eden_room_m3_snapshot* SuccessionSnapshot() const {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (planned_removal) {
            return planned_snapshot.get();
        }
#endif
        return snapshot;
    }

    void OnRemovalProposal(std::span<const std::uint8_t> body) {
        bool planned = false;
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        // After a verified Retire the incumbent proposes the plan's survivors from the planned live cohort.
        planned = PlannedSuccession();
#endif
        // Only from a creator that was leased (this member pinned its cohort and holds its live snapshot), or that
        // retired a verified plan.
        const bool pinned = planned ? !planned_removal : (cohort != nullptr && snapshot != nullptr);
        if (!pinned || next_cohort != nullptr || !next_members.empty() || body.size() < 9) {
            Trace("removal proposal ignored");
            return;
        }
        std::uint64_t prior = 0;
        for (int i = 0; i < 8; ++i) {
            prior = (prior << 8) | body[i];
        }
        const std::size_t count = body[8];
        const std::uint64_t expected = planned ? roster.generation : cohort_generation;
        if (prior != expected || count + 1 != roster_count || count == 0 || count > 8 ||
            body.size() != 9 + 48 * count) {
            Trace("removal proposal refused");
            return;
        }
        // The proposed cohort: members of the current roster other than the creator, this member among them.
        std::vector<eden_room_m3_voter_info> next(count);
        std::vector<MemberId> proposed;
        bool self_listed = false;
        for (std::size_t i = 0; i < count; ++i) {
            const auto* entry = body.data() + 9 + 48 * i;
            std::copy_n(entry, 16, next[i].member);
            std::copy_n(entry + 16, 32, next[i].verification_key);
            MemberId id{};
            std::copy_n(entry, 16, id.begin());
            if (!Listed(id) || std::equal(id.begin(), id.end(), roster.coordinator)) {
                Trace("removal proposal refused");
                return;
            }
            self_listed = self_listed || id == self_id;
            proposed.push_back(id);
        }
        std::sort(proposed.begin(), proposed.end());
        if (planned) {
            // The plan's survivors are already this member's verified roster: the proposal must name exactly them
            // (every guest, distinct); the joint removal is then between the two rosters the plan binds.
            // The verified plan's survivors roster itself: RemovalTo() names it only once `planned_removal` is set.
            bool matches = false;
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            eden_room_m3_roster* announced = nullptr;
            std::array<std::uint8_t, 32> expected_transition{}, announced_transition{};
            if (planned_survivors && self_listed &&
                eden_room_m3_roster_open(grant.room, prior + 1, next.data(), next.size(), &announced) == EDEN_DHT_OK) {
                matches = eden_room_m3_transition_reference(planned_live.get(), planned_survivors,
                                                           expected_transition.data()) == EDEN_DHT_OK &&
                          eden_room_m3_transition_reference(planned_live.get(), announced,
                                                           announced_transition.data()) == EDEN_DHT_OK &&
                          expected_transition == announced_transition;
            }
            eden_room_m3_roster_stop(announced);
#endif
            if (!matches) {
                Trace("planned removal proposal refused");
                return;
            }
            planned_removal = true;
            Trace("planned removal proposed survivors=" + std::to_string(count));
        } else if (!self_listed ||
                   eden_room_m3_roster_open(grant.room, prior + 1, next.data(), next.size(), &next_cohort) !=
                       EDEN_DHT_OK) {
            next_cohort = nullptr;
            Trace("removal proposal refused");
            return;
        }
        next_members = std::move(proposed);
        removal_pending = true;
        removal_until = SteadyMs() + RemovalWaitMs;
        TrySignRemoval(SteadyMs());
    }

    /// The adapter refuses while this member's lease vote is held; retried on each pass until it signs.
    void TrySignRemoval(std::uint64_t now) {
        if (!removal_pending) {
            return;
        }
        std::array<std::uint8_t, 32 + EDEN_ROOM_M3_BALLOT_LEN> reply{};
        if (eden_room_m3_transition_vote(voter, RemovalFrom(), RemovalTo(), now, reply.data() + 32) != EDEN_DHT_OK) {
            if (now >= removal_until) {
                removal_pending = false;
                Trace("removal not signed");
            }
            return;
        }
        removal_pending = false;
        if (eden_room_m3_transition_reference(RemovalFrom(), RemovalTo(), removal_digest.data()) != EDEN_DHT_OK) {
            Trace("removal has no reference");
            return;
        }
        std::copy(removal_digest.begin(), removal_digest.end(), reply.begin());
        view.removal_voted = Queue(EDEN_ROOM_M3_TRANSITION_VOTE, reply);
    }

    void OnRemovalHalf(std::span<const std::uint8_t> body) {
        if (!view.removal_voted || view.removal_committed || body.size() < 34 ||
            !std::equal(removal_digest.begin(), removal_digest.end(), body.begin())) {
            Trace("removal certificate ignored");
            return;
        }
        const std::uint8_t which = body[32];
        const std::size_t count = body[33];
        if (which > 1 || count == 0 || count > 5 || body.size() != 34 + EDEN_ROOM_M3_BALLOT_LEN * count) {
            Trace("removal certificate refused");
            return;
        }
        auto& half = which == 0 ? removal_old : removal_new;
        half.assign(count, Ballot{});
        for (std::size_t i = 0; i < count; ++i) {
            std::copy_n(body.data() + 34 + EDEN_ROOM_M3_BALLOT_LEN * i, EDEN_ROOM_M3_BALLOT_LEN, half[i].begin());
        }
        if (removal_old.empty() || removal_new.empty()) {
            return;
        }
        if (eden_room_m3_transition_commit(voter, RemovalFrom(), RemovalTo(),
                                           reinterpret_cast<Ballots>(removal_old.data()), removal_old.size(),
                                           reinterpret_cast<Ballots>(removal_new.data()),
                                           removal_new.size()) == EDEN_DHT_OK) {
            view.removal_committed = true;
            StartSuccession(SteadyMs());
        } else {
            Trace("removal certificate refused");
        }
    }

    // --- succession: the next term among the guests that stay ----------------------------------------------------
    //
    // The turn rule both products share: place = this member's index in the new cohort's ascending order; with a
    // proved direct route to every other staying guest it asks (EDAE 1 on EDMT 6, each pair's proved route or the
    // hub relay) at installed + place x 1 s; a voter answers the first valid request (EDAE 2) and the adapter then
    // holds it; without a majority after 2 s the asker asks again with the next sequence of the same term; the
    // certificate (EDAE 3) goes to every staying guest in the pass that closes the vote, and each follower follows on
    // its pair within its 5 s hold. A lone survivor's lease needs only its own vote and passes no routes.

    void StartSuccession(std::uint64_t now) {
        installed_ms = now;
        next_term = grant.coordinator_generation + 1;
        place = static_cast<std::size_t>(std::find(next_members.begin(), next_members.end(), self_id) -
                                         next_members.begin());
        staying.clear();
        for (const auto& id : next_members) {
            if (id != self_id) {
                staying.push_back(id);
            }
        }
        if (early_request) {
            const auto early = *early_request;
            early_request.reset();
            VoteNext(early.first, early.second);
        }
    }

    std::size_t SuccessionQuorum() const {
        return (staying.size() + 1) / 2 + 1;
    }

    bool RoutesToAllStaying() const {
        return std::all_of(staying.begin(), staying.end(), [this](const MemberId& id) {
            const auto it = pairs.find(id);
            return it != pairs.end() && it->second.route && !it->second.ended;
        });
    }

    void Succession(std::uint64_t now) {
        if (!view.removal_committed || view.leased || view.followed || view.ended) {
            return;
        }
        if (now >= installed_ms + SuccessionMs) {
            view.ended = true;
            eden_room_m3_lease_attempt_stop(asking);
            asking = nullptr;
            Trace("no successor: the room ends");
            return;
        }
        if (asking != nullptr) {
            // Who has not voted for this request cannot follow it: wait a second for the others. Everybody's vote is
            // there in milliseconds (as SSC).
            if (ask_ballots.size() > staying.size() ||
                (ask_ballots.size() >= SuccessionQuorum() && now >= ask_started + 1000)) {
                CloseAsk(now);
            } else if (now >= ask_started + timing.successor_ask_again_ms) {
                eden_room_m3_lease_attempt_stop(asking);
                asking = nullptr;
                if (planned_removal || RoutesToAllStaying()) {
                    Ask(now);
                }
            }
            return;
        }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        if (planned_removal) {
            // The plan named its one successor (the direct Leave qualifier's candidate, sealed before Retire): only
            // it asks, with no turn order, once each staged leg confirmed Installed (a sole survivor has none).
            const bool staged = stage ? stage->Confirmed() : staying.empty();
            if (!PlannedCandidate() || !staged ||
                (view.asked && now < ask_started + timing.successor_ask_again_ms)) {
                return;
            }
            Ask(now);
            return;
        }
#endif
        // A member that voted for another asker stays quiet; the adapter would refuse it anyway.
        if (voted_for || now < installed_ms + place * timing.successor_turn_ms ||
            (view.asked && now < ask_started + timing.successor_ask_again_ms) || !RoutesToAllStaying()) {
            return;
        }
        Ask(now);
    }

    void Ask(std::uint64_t now) {
        const auto sequence = ask_sequence + 1;
        std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN> own{};
        if (eden_room_m3_lease_begin(voter, RemovalTo(), next_term, sequence, now, &RoomAbi::OsEntropy, nullptr,
                                     &asking, ask_request.data()) != EDEN_DHT_OK ||
            asking == nullptr) {
            asking = nullptr; // still held by an earlier vote: eligible again on a later pass
            return;
        }
        if (eden_room_m3_lease_reference(ask_request.data(), ask_digest.data()) != EDEN_DHT_OK ||
            eden_room_m3_lease_vote(voter, RemovalTo(), now, ask_request.data(), own.data()) != EDEN_DHT_OK) {
            eden_room_m3_lease_attempt_stop(asking);
            asking = nullptr;
            return;
        }
        ask_sequence = sequence;
        ask_started = now;
        ask_ballots.clear();
        ask_ballots[self_id] = own;
        view.asked = true;
        for (const auto& id : staying) {
            SendPairAuthority(id, EDEN_ROOM_M3_REQUEST, ask_request);
        }
        Trace("asked for the next term sequence=" + std::to_string(sequence));
        if (ask_ballots.size() >= SuccessionQuorum()) {
            CloseAsk(now); // a lone survivor
        }
    }

    void CloseAsk(std::uint64_t now) {
        std::vector<std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN>> ballots;
        for (const auto& [id, ballot] : ask_ballots) {
            if (ballots.size() < SuccessionQuorum()) {
                ballots.push_back(ballot); // no more than a majority: the certificate's size
            }
        }
        if (eden_room_m3_lease_finish(&asking, RemovalTo(), now, reinterpret_cast<Ballots>(ballots.data()),
                                      ballots.size(), &successor_lease) != EDEN_DHT_OK ||
            successor_lease == nullptr) {
            asking = nullptr; // consumed; asked again with the next sequence after the re-ask delay
            successor_lease = nullptr;
            ask_started = now;
            Trace("next term lease refused");
            return;
        }
        // EDAE 3: the request digest, the count, then a majority of ballots in member order.
        const std::size_t count = std::min<std::size_t>(SuccessionQuorum(), 5);
        std::vector<std::uint8_t> certificate(ask_digest.begin(), ask_digest.end());
        certificate.push_back(static_cast<std::uint8_t>(count));
        for (std::size_t i = 0; i < count; ++i) {
            certificate.insert(certificate.end(), ballots[i].begin(), ballots[i].end());
        }
        for (const auto& id : staying) {
            SendPairAuthority(id, EDEN_ROOM_M3_LEASE_CERTIFICATE, certificate);
        }
        view.leased = true;
        Trace("holds the next term");
        // The old creator learns the next term's request digest (EDAE 7) once this member's room is up.
    }

    /// One EDAE message to a staying guest on their pair: the proved direct route, or the hub relay.
    bool SendPairAuthority(const MemberId& to, std::uint8_t kind, std::span<const std::uint8_t> body) {
        const auto it = pairs.find(to);
        if (it == pairs.end()) {
            return false;
        }
        std::uint8_t message[EDEN_ROOM_M3_AUTHORITY_MAX];
        std::array<std::uint8_t, FrameMax> frame{};
        std::size_t length = 0;
        eden_room_m2_result result{};
        const bool sealed =
            eden_room_m3_authority_encode(kind, body.data(), body.size(), message, &length) == EDEN_DHT_OK &&
            // The adapter takes a capacity of at most the overhead plus 512: give it exactly this message's.
            eden_room_m3_pair_seal(it->second.handle, message, length, frame.data(),
                                   length + EDEN_ROOM_M2_PAIR_OVERHEAD, &result) == EDEN_DHT_OK;
        crypto_wipe(message, sizeof(message));
        if (!sealed) {
            Trace("pair authority not sealed");
            return false;
        }
        if (result.kind == 1) {
            Datagram(FromAbi(result.endpoint), frame.data(), result.bytes, &it->second);
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            // R851: after a planned Retire the pairs carry no game data while they hand over, so nothing observes a
            // direct path that was lost since the collection, and the lease authority on it would be lost silently.
            // The same sealed frame also goes through the old hub's relay (it relays between its controls, fenced or
            // not); the pair opens an authority frame from either transport, once (its sequence).
            if (planned_removal && !Relay(to, frame.data(), result.bytes)) {
                Trace("pair authority not queued on the hub");
            }
#endif
            return true;
        }
        if (!Relay(to, frame.data(), result.bytes)) {
            Trace("pair authority not queued");
            return false;
        }
        return true;
    }

    /// An EDAE message from a staying guest on our pair (EDMT 6, authenticated by the pair).
    /// A staying guest asks for the next term: vote if the adapter lets us, and answer on the same pair.
    void VoteNext(const MemberId& from, std::span<const std::uint8_t> request) {
        std::array<std::uint8_t, 32 + EDEN_ROOM_M3_BALLOT_LEN> reply{};
        bool named = true;
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        named = !planned_removal || from == PlannedCandidateId(); // only the plan's successor is voted for
#endif
        if (!named || !RequestFrom(request, from.data(), next_term) ||
            eden_room_m3_lease_reference(request.data(), reply.data()) != EDEN_DHT_OK ||
            eden_room_m3_lease_vote(voter, RemovalTo(), SteadyMs(), request.data(), reply.data() + 32) !=
                EDEN_DHT_OK) {
            Trace("next term vote refused");
            return;
        }
        auto& voted = voted_for.emplace();
        voted.first = from;
        std::copy(request.begin(), request.end(), voted.second.begin());
        view.voted_next = true;
        SendPairAuthority(from, EDEN_ROOM_M3_LEASE_VOTE, reply);
    }

    void OnPairAuthority(const MemberId& from, Pair& pair, std::span<const std::uint8_t> message) {
#ifdef EDEN_P2P_ROOM_PLANNED
        if (PlannedFenced() && !PlannedSuccession()) {
            return;
        }
#endif
        if (message.size() < EDEN_ROOM_M3_AUTHORITY_HEADER) {
            return;
        }
        const auto kind = eden_room_m3_authority_kind(message.data(), message.size());
        const auto body = message.subspan(EDEN_ROOM_M3_AUTHORITY_HEADER);
        if (view.ended || view.leased || view.followed) {
            return;
        }
        if (!view.removal_committed) {
            // An asker whose removal committed first: keep its latest request until ours commits.
            if (kind == EDEN_ROOM_M3_REQUEST && RemovalTo() != nullptr && !next_members.empty() &&
                RequestFrom(body, from.data(), grant.coordinator_generation + 1) &&
                std::find(next_members.begin(), next_members.end(), from) != next_members.end()) {
                auto& early = early_request.emplace();
                early.first = from;
                std::copy(body.begin(), body.end(), early.second.begin());
            } else {
                Trace("pair authority ignored");
            }
            return;
        }
        if (std::find(staying.begin(), staying.end(), from) == staying.end()) {
            Trace("pair authority ignored");
            return;
        }
        const auto now = SteadyMs();
        switch (kind) {
        case EDEN_ROOM_M3_REQUEST:
            VoteNext(from, body);
            break;
        case EDEN_ROOM_M3_LEASE_VOTE: // a ballot for our open request, signed by the guest that sent it
            if (asking != nullptr && body.size() == 32 + EDEN_ROOM_M3_BALLOT_LEN &&
                std::equal(ask_digest.begin(), ask_digest.end(), body.begin()) &&
                std::equal(from.begin(), from.end(), body.begin() + 32) && !ask_ballots.contains(from)) {
                std::copy(body.begin() + 32, body.end(), ask_ballots[from].begin());
            }
            break;
        case EDEN_ROOM_M3_LEASE_CERTIFICATE: { // the successor we voted for has its majority: follow it here
            std::array<std::uint8_t, 32> digest{};
            const std::size_t count = body.size() > 32 ? body[32] : 0;
            if (!voted_for || voted_for->first != from || count == 0 || count > 5 ||
                body.size() != 33 + EDEN_ROOM_M3_BALLOT_LEN * count ||
                eden_room_m3_lease_reference(voted_for->second.data(), digest.data()) != EDEN_DHT_OK ||
                !std::equal(digest.begin(), digest.end(), body.begin()) || follow_control != nullptr) {
                Trace("next term certificate ignored");
                return;
            }
            std::uint32_t followed = EDEN_DHT_INVALID;
            if (!planned_removal) {
                followed = eden_room_m3_follow(snapshot, voter, next_cohort, pair.handle, now,
                                               voted_for->second.data(), reinterpret_cast<Ballots>(body.data() + 33),
                                               count, &follow_control);
            }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            // Part 5: a follower follows the staged successor on its one leg, before its stage commits (the pair
            // still has the identity that leg was staged on).
            else if (const auto leg = planned_shadows.find(from); leg != planned_shadows.end() && stage &&
                                                                  !stage->committed) {
                followed = eden_room_m3b_follow_staged(
                    planned_snapshot.get(), voter, pair.handle, &planned_plan, planned_prepared.data(),
                    planned_retire.data(), leg->second, now, voted_for->second.data(),
                    reinterpret_cast<Ballots>(body.data() + 33), count, &follow_control);
            }
#endif
            if (followed != EDEN_DHT_OK || follow_control == nullptr) {
                follow_control = nullptr;
                Trace("next term certificate refused");
                return;
            }
            view.followed = true;
            successor_route = pair.route; // proved: follow refuses a pair without one
            followed_digest = digest;
            Trace("follows the successor");
            break;
        }
        default:
            Trace("pair authority ignored kind=" + std::to_string(kind));
            break;
        }
    }
#endif

#ifdef EDEN_P2P_ROOM_RELAY
    // --- participant-relay consent (Ruling 797, E-R2) --------------------------------------------------------------
    //
    // The player's setting rides this member's control as EDMI 12, sealed by the adapter (no framing here) and queued
    // behind any earlier reply. The coordinator's pool is built per roster generation and starts with nobody
    // consenting, so an On is sent once for each generation, and an Off only to withdraw an On sent for the current
    // one. Default Off therefore sends nothing at all. The hub records it in its pool (E-R3).

    void OfferRelayIntent(std::uint64_t now) {
        if (!relay_source || control == nullptr || roster_count == 0 || failed || departing || returning || moved ||
            planned_live || PlannedFenced() || now < relay_retry_ms || voter_key || !outbox.empty()) {
            return;
        }
        const bool want = relay_source();
        const bool on_here = relay_on_for && *relay_on_for == roster.generation;
        if (want == on_here) {
            return;
        }
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3B_RELAY_INTENT);
        if (eden_room_m3b_relay_intent(control, want ? 1u : 0u, frame.data()) != EDEN_DHT_OK) {
            relay_retry_ms = now + RelayRetryMs;
            if (!relay_refusal_traced) {
                relay_refusal_traced = true;
                Trace("relay intent not sealed");
            }
            return;
        }
        relay_refusal_traced = false;
        // Only seal onto an empty queue. One blocked head can never accumulate toggles.
        relay_pending = RelayPending{roster.generation, want};
        outbox.push_back(std::move(frame));
        Trace(std::string{"relay intent queued permit="} + (want ? "1" : "0"));
    }

    // --- participant relay, the member (R797, R801, R804, R806; E-R3) ---------------------------------------------
    //
    // The coordinator's consent snapshot (EDMI 13) is opened on this member's control and kept for the current roster
    // only. With it, this member offers its ROUTE REPORT (EDMI 15) on the control on each pass: per roster member
    // the core's frozen direct-proof turnaround of their pair (eden_room_m3b_relay_leg_rtt_ms; 0 = no sample, then
    // the coordinator ranks by reachability alone) and its spare forwarding (zero at once when the player's setting
    // is Off; the core clamps it and zeroes it unless the snapshot allows this member). The core decides when one
    // is due (2 s minimum interval, 5 ms / 1 KiB/s thresholds): nothing is sealed otherwise. Advisory ranking only:
    // never shown, never latency in a row. Grant material (EDMI 14) is installed by the endpoint path and the
    // forwarder (E-R4, E-R5); here it is only counted.

    /// `pool_gone`: the snapshot's pool went with it (a new roster, a hand-over, the engine's end), and with it every
    /// room grant. False for a later snapshot of the same pool (a consent change): the pool keeps its room grants
    /// through that (only consent-scoped grants go), so this member keeps its room routes, room grants and chair
    /// streams, and a failed one keeps the release it still owes.
    void ClearRelayConsent(bool pool_gone = true) {
        StopForwarder("consent"); // its grant belongs to this snapshot
        eden_room_m3b_relay_consent_stop(relay_consent);
        relay_consent = nullptr;
        if (!pool_gone) {
            return;
        }
#ifdef EDEN_P2P_ROOM_ROUTING
        ClearRoomGrants("snapshot"); // room grants belong to this pool (roster change included)
#endif
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        StopChairStreams("snapshot"); // a chair grant is of that pool too
#endif
    }

    void OnRelayConsent(std::span<const std::uint8_t> frame) {
        eden_room_m3b_relay_consent* opened = nullptr;
        if (frame.size() != EDEN_ROOM_M3B_RELAY_CONSENT ||
            (opened = eden_room_m3b_relay_open_consent(control, frame.data())) == nullptr) {
            Trace("relay consent refused");
            return;
        }
        // A later snapshot supersedes an earlier one. A new roster cleared everything of its old pool before this
        // (OnRoster), so what is held here is of this snapshot's own pool.
        ClearRelayConsent(false);
        DiscardRelayQueued();
        // The coordinator tells a snapshot only for a new pool or a changed consent: the core dropped every
        // consent-scoped grant of the old one with it (S7), and a pair relayed by one is on the hub from here. Room
        // grants are not consent-scoped and stay (0.3.2).
        DropRelayRoutes("consent", true);
        relay_consent = opened;
        ++counters.relay_consents;
    }

    void OnRelayGrant(std::span<const std::uint8_t> frame) {
        if (frame.size() != EDEN_ROOM_M3B_RELAY_GRANT) {
            Trace("relay grant refused");
            return;
        }
        ++counters.relay_grants;
        if (relay_consent == nullptr || RelayFenced()) {
            Trace("relay grant not installed (no consent snapshot, or fenced)");
            return;
        }
        bool refuse = false;
#ifdef EDEN_P2P_PLANNED_FIXTURES
        refuse = refuse_for_test && refuse_for_test();
        if (refuse && forwarder == nullptr) {
            (void)EnsureForwarder(); // with the peaks; normally already there since the join
        }
#endif
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        if (!refuse && InstallChairStream(frame)) {
            return; // a grant naming the creator: the stream detour over the room carrier
        }
#endif
        if (!refuse && InstallRelayRoute(frame)) {
            return;
        }
#ifdef EDEN_P2P_ROOM_ROUTING
        if (!refuse && InstallRoomForwarder(frame)) {
            return; // a room route through this member: automatic, whatever the volunteer setting
        }
#endif
        if (!refuse && InstallForwarder(frame)) {
            return;
        }
        Trace("relay grant not installed (not for this member, or its consent is off)");
        // Ruling 1343: a grant naming this member as relay that no path took goes back at once with the existing
        // release (EDMI 16), so the coordinator frees the pair's slot and tries the next way. The core seals it once
        // per grant and nothing for a grant that is not this member's to carry.
        std::vector<std::uint8_t> release(EDEN_ROOM_M3B_RELAY_RELEASE);
        if (forwarder != nullptr &&
            eden_room_m3b_relay_forwarder_refusal_seal(forwarder, control, relay_consent, frame.data(), SteadyMs(),
                                                       release.data()) == EDEN_DHT_OK) {
            outbox.push_back(std::move(release));
            Trace("relay grant refused: release sent");
        }
    }

    // --- participant relay, the endpoint path (R797 item 4, R808; E-R4; SSC S4) ------------------------------------
    //
    // Grant material for one of this member's pairs installs the core's endpoint path on that pair, and its EDMR nonce
    // is read at install (R808): a routing hint for the raw intercept, available before proof, that authenticates
    // nothing. Every envelope still opens only through the core on the leg it came from. One current route is held;
    // the standby slot (EDMI 14 standby scope) belongs with E-M1.
    //
    // Path choice: a pair uses the route only while it is on the hub path (it fell back and its own frames do not go
    // direct) and the route is proved; the hub stays beneath it. While unproved, the route's proof goes out at the
    // pairs' existing probe interval (the core bounds the flight and its window). Once proved, each room message is
    // sealed once for the relay (relay_stage) and kept by the pair until acknowledged, wrapped for the hop and put on
    // the member's raw queue (the room's existing allowance; a refused send is not committed as queued). A lost route,
    // or no higher delivery watermark through it for the stall time, rewinds what it carried (relay_lost) onto the
    // hub in order, and the receiver's watermark drops what already arrived. The roster, consent and pairs given to
    // the core are always the current ones. Returning to direct is the existing recovery; once a pair is direct both
    // ways its grant is released (EDMI 16, exact release, notices before replacements; E-R6 below), and nothing here
    // takes a visible switch for an authenticated two-way return.

    struct RelayRoute {
        eden_room_m3b_relay_path* path = nullptr;
        MemberId far{};                ///< The relayed pair's other member.
        std::optional<MemberId> relay; ///< The member whose leg the core accepted for this grant.
        std::array<std::uint8_t, 16> nonce{};
        /// Frames handed to the relay and not acknowledged: since when, and the delivery watermark then.
        std::optional<std::pair<std::uint64_t, std::uint64_t>> waiting;
        std::uint64_t next_proof_ms = 0;
        bool proved = false;
        bool release_refused = false; ///< The core's release window refused a seal once (traced once).
        bool receive_only = false;    ///< R1011 B2: a planned hand-over fences it; class 4 still opens here.
        /// 0.3.2: the grant is a room route (eden_room_m3b_relay_path_is_room_route). On a pair that is still direct
        /// (a measured detour) it carries the gameplay stream only, once proved; the direct path stays up beneath.
        /// On a stranded pair it carries like any route.
        bool room = false;
        /// 0.3.2: the core called this room route failed (never proved before its expiry, or its stream stalled). It
        /// carries nothing of ours from then on and stays only until its release is sealed (RelayTurnOne).
        bool dead = false;
        /// R1250 B: a healthy return (EDMI 21). Nothing of ours goes on the route from the notice on; the handle stays
        /// for the peer's copies in flight until this time (engine ms), then it ends as returned. 0: not draining.
        std::uint64_t drain_until = 0;
    };

    bool RelayFenced() const {
        return failed || departing || returning || moved || !Seated() || roster_count == 0 || planned_live ||
               PlannedFenced() || creator_handover;
    }

    /// R1011 B2: fenced by a planned hand-over alone (no leave, failure, return or missing control/roster). Only the
    /// endpoint's receive of class 4 passes this part of the fence; sending, feedback and forwarding stay fenced.
    bool OnlyHandOverFenced() const {
        return !(failed || departing || returning || moved || !Seated() || roster_count == 0) &&
               (planned_live || PlannedFenced());
    }

    eden_room_m3b_relay_state RelayState() const {
        return eden_room_m3b_relay_state{&roster, relay_consent};
    }

    static bool OnHubPath(const Pair& pair) {
        return pair.ended && !pair.recovery.activated;
    }

    /// One relay datagram onto the member's raw queue. False when the queue refused it at once; a later socket failure
    /// shows as no delivery progress.
    bool RelayDatagram(const eden_dht_endpoint& to, const std::uint8_t* bytes, std::size_t size,
                       bool transit = false) {
        const auto target = FromAbi(to);
        if (!sink.datagram || size == 0 || target.port == 0 || SyntheticCarried(target)) {
            return false;
        }
        std::function<bool()> allow;
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
        if (local_pair_lan) {
            for (const auto& [id, leg] : pairs) {
                if (leg.route == target && IsLocalHint(leg, target)) {
                    if (!leg.proved_local) {
                        return false;
                    }
                    allow = LocalSendGuard(leg, target);
                    break;
                }
            }
        }
#endif
#ifdef EDEN_P2P_ROOM_ROUTING
        if (transit && room_transit) {
            // 0.3.2: a room grant's datagram is automatic. At the drain only its exact grant is rechecked; the
            // volunteer setting and the volunteer grant never gate it.
            allow = [grant = std::weak_ptr{room_transit}, local = std::move(allow)] {
                return !grant.expired() && (!local || local());
            };
        } else
#endif
        if (transit) {
            // RoomMember drains its raw queue later. Recheck the player's setting and the exact
            // grant at that boundary without keeping the engine or a retired grant alive.
            allow = [grant = std::weak_ptr{forwarding}, permit = relay_source, local = std::move(allow)] {
                return !grant.expired() && permit && permit() && (!local || local());
            };
        }
        auto refused = std::make_shared<std::atomic<bool>>(false);
        sink.datagram(target, std::vector<std::uint8_t>(bytes, bytes + size),
                      [refused] { refused->store(true); }, std::move(allow));
        return !refused->load();
    }

    bool InstallRelayRoute(std::span<const std::uint8_t> frame) {
        const auto now = SteadyMs();
        for (auto& [id, pair] : pairs) {
            // The core installs it only on the pair the grant names, for this member, on the current roster and
            // consent; it commits the material only then, so trying each pair is safe.
            auto* path = eden_room_m3b_relay_path_new(pair.handle, control, relay_consent, frame.data(), nullptr, now,
                                                      &RoomAbi::OsEntropy, nullptr);
            if (path == nullptr) {
                continue;
            }
            AdoptRelayPath(id, path);
            return true;
        }
        return false;
    }

    /// An endpoint path the core opened for this member's pair with `id`: it becomes the pair's route. Shared by
    /// every way an engine obtains an endpoint path.
    void AdoptRelayPath(const MemberId& id, eden_room_m3b_relay_path* path) {
        {
            std::array<std::uint8_t, 16> nonce{};
            if (eden_room_m3b_relay_path_nonce(path, nonce.data()) != EDEN_DHT_OK ||
                std::all_of(nonce.begin(), nonce.end(), [](std::uint8_t b) { return b == 0; })) {
                eden_room_m3b_relay_path_stop(path);
                Trace("relay route refused: no nonce at install");
                return;
            }
            bool room_route = false;
#ifdef EDEN_P2P_ROOM_ROUTING
            // From the verified grant itself: a capable control can carry a legacy consent grant too (contract e52fd07).
            room_route = eden_room_m3b_relay_path_is_room_route(path) == EDEN_DHT_OK;
#endif
            // Replacement only after the new material authenticated: this pair's old route goes (its frames to the hub).
            // Routes are per pair (EndpointPath is one pair incarnation, p2p-dht-libs 23:42:56Z item 5); a legacy
            // consent grant still replaces any other legacy route, as the core gives one of those at a time.
            DropRelayRoute(id, "replaced");
            if (!room_route) {
                std::vector<MemberId> legacy;
                for (const auto& [far, route] : relay_routes) {
                    if (!route.room) {
                        legacy.push_back(far);
                    }
                }
                for (const auto& far : legacy) {
                    DropRelayRoute(far, "replaced");
                }
            }
            auto& route = relay_routes[id];
            route.path = path;
            route.far = id;
            route.nonce = nonce;
            route.room = room_route;
            ++counters.relay_routes;
            Trace(room_route ? "relay route installed (room route)" : "relay route installed");
        }
    }

    /// Ends one pair's route without touching its pairs (they end too, or the engine does).
    void StopRelayRoute(const MemberId& far) {
        if (const auto it = relay_routes.find(far); it != relay_routes.end()) {
            eden_room_m3b_relay_path_stop(it->second.path);
            relay_routes.erase(it);
        }
    }

    /// Every route is lost at once (its snapshot or pool went): each pair as at DropRelayRoute. With `keep_room` (a
    /// consent change inside one pool) a room route stays: the pool keeps room grants through a consent change, so
    /// it still carries, and one that failed still owes its release.
    void DropRelayRoutes(const char* why, bool keep_room = false) {
        std::vector<MemberId> fars;
        for (const auto& [far, route] : relay_routes) {
            if (keep_room && route.room) {
                continue;
            }
            fars.push_back(far);
        }
        for (const auto& far : fars) {
            DropRelayRoute(far, why);
        }
    }

    /// Ends every route (engine end, hand-over).
    void StopRelayRoute() {
        for (auto& [far, route] : relay_routes) {
            eden_room_m3b_relay_path_stop(route.path);
        }
        relay_routes.clear();
    }

    /// The pair's route is gone: what the pair handed to it and has no acknowledgement for goes on the hub now, as
    /// sealed and in order.
    void DropRelayRoute(const MemberId& far, const char* why) {
        const auto found = relay_routes.find(far);
        if (found == relay_routes.end()) {
            return;
        }
        const bool was_room = found->second.room;
        StopRelayRoute(far);
        if (const auto it = pairs.find(far); it != pairs.end()) {
            if (was_room && !OnHubPath(it->second)) {
                // 0.3.2, a lost measured detour: only the stream went that way and nothing reliable was retained
                // there, so the route goes and the stream resumes on the still-proved direct lane with its next
                // frame (the first direct seal resets the stream wait). No rewind, no hub (p2p-dht-libs item 2).
                ++counters.relay_lost;
                Trace(std::string{"room route lost: "} + why + "; stream back on the direct lane");
                return;
            }
            eden_room_m3b_relay_lost(it->second.handle);
            DrainRelay(far, it->second);
        }
        ++counters.relay_lost;
        Trace(std::string{"relay route lost: "} + why);
    }

    // --- participant relay, the release (E-R6, R816) ---------------------------------------------------------------
    //
    // An unused grant never holds the coordinator's pool slot. A pair direct both ways again does not need its route:
    // this member seals the core's exact release (EDMI 16) on its control, in order behind anything older, and ends the
    // route; frames the relay holds unacknowledged stay the pair's oldest and resend first on a later fallback. The
    // core's release window can refuse a seal: the route then stays and the next pass tries again. The coordinator
    // releases with notices what is otherwise unused (a party left, evidence lapsed, the pair is no longer stranded):
    // a notice for this member's route ends it here as a lost route.

    /// The route's exact release (EDMI 16) is on its way to the coordinator; false while the core's release window
    /// refuses it. Shared by every way an engine ends its own end of a route.
    bool SealRouteRelease(const RelayRoute& route, std::uint64_t now) {
        if (creator_role) {
            // The creator holds no control to seal on: the hub frees its grant in the pool (release_own; a dead
            // route bars its carrier) and tells the other participants (TakeOwnReleases).
            own_releases.emplace_back(route.far, route.dead);
            return true;
        }
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3B_RELAY_RELEASE);
        if (eden_room_m3b_relay_path_release_seal(route.path, control, now, frame.data()) != EDEN_DHT_OK) {
            return false;
        }
        outbox.push_back(std::move(frame));
        return true;
    }

    void ReleaseRelayRoute(RelayRoute& route, std::uint64_t now) {
        if (!SealRouteRelease(route, now)) {
            if (!route.release_refused) {
                route.release_refused = true;
                Trace("relay release not sealed yet");
            }
            return;
        }
        ++counters.relay_released;
        const MemberId far_id = route.far;
        if (route.waiting) {
            const auto far = pairs.find(far_id);
            if (far != pairs.end()) {
                eden_room_m3b_relay_lost(far->second.handle);
            }
        }
        StopRelayRoute(far_id); // `route` is gone from here on
        Trace("relay route released: direct both ways");
    }

    void OnRelayReleaseNotice(std::span<const std::uint8_t> frame) {
        if (frame.size() != EDEN_ROOM_M3B_RELAY_RELEASE || control == nullptr) {
            Trace("relay release notice refused");
            return;
        }
        // This member's routes in one open: bit i is route i, bit 8 the forwarder. The opener takes at most six paths
        // (eden_room_v3.h; more is refused before the notice is read). A member of a room of eight can hold seven: a
        // route past the sixth is matched by the released nonce below.
        std::vector<const eden_room_m3b_relay_path*> paths;
        std::vector<MemberId> path_owner;
        for (const auto& [far, route] : relay_routes) {
            if (paths.size() == 6) {
                break;
            }
            paths.push_back(route.path);
            path_owner.push_back(far);
        }
        std::uint32_t matched = 0;
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        // 0.3.2 (R1235, f995703): one open for everything this member holds. Bit i is route i; bit 8 the member's one
        // forwarder, whichever of its grants the notice names (the volunteer grant or a room grant: ForwarderReleased
        // reads both back). No second forwarder is passed, so bit 9 never sets. `released` is the grant nonce the
        // notice names, which ends exactly the chair stream holding that nonce.
        std::array<std::uint8_t, 16> released{};
        if (eden_room_m3b_relay_release_notice_open_v2(control, frame.data(), paths.empty() ? nullptr : paths.data(),
                                                        paths.size(), forwarder, nullptr, &matched,
                                                        released.data()) != EDEN_DHT_OK) {
            Trace("relay release notice refused");
            return;
        }
        ++counters.relay_notices;
        if (std::any_of(released.begin(), released.end(), [](std::uint8_t b) { return b != 0; })) {
            std::vector<MemberId> ended;
            for (const auto& [far, handle] : chair_streams) {
                std::array<std::uint8_t, 16> nonce{};
                if (eden_room_m3b_chair_stream_nonce(handle, nonce.data()) == EDEN_DHT_OK && nonce == released) {
                    ended.push_back(far);
                }
            }
            for (const auto& far : ended) {
                StopChairStream(far, nullptr);
                Trace("chair stream released: stream back on the direct lane");
            }
        }
        for (std::size_t i = 0; i < path_owner.size(); ++i) {
            if ((matched & (1u << i)) != 0) {
                DropRelayRoute(path_owner[i], "released by the coordinator");
            }
        }
        if (relay_routes.size() > path_owner.size() &&
            std::any_of(released.begin(), released.end(), [](std::uint8_t b) { return b != 0; })) {
            // A route that was not among the six paths: the authenticated notice names its grant nonce.
            std::vector<MemberId> beyond;
            for (const auto& [far, route] : relay_routes) {
                if (route.nonce == released &&
                    std::find(path_owner.begin(), path_owner.end(), far) == path_owner.end()) {
                    beyond.push_back(far);
                }
            }
            for (const auto& far : beyond) {
                DropRelayRoute(far, "released by the coordinator");
            }
        }
        if ((matched & (1u << 8)) != 0) {
            ForwarderReleased();
        }
#else
        if (eden_room_m3b_relay_release_notice_open(control, frame.data(), paths.empty() ? nullptr : paths.data(),
                                                     paths.size(), forwarder, &matched) != EDEN_DHT_OK) {
            Trace("relay release notice refused");
            return;
        }
        ++counters.relay_notices;
        for (std::size_t i = 0; i < path_owner.size(); ++i) {
            if ((matched & (1u << i)) != 0) {
                DropRelayRoute(path_owner[i], "released by the coordinator");
            }
        }
        if ((matched & (1u << 8)) != 0) {
            ForwarderReleased();
        }
#endif
    }

    /// R1250 B: the route to `far` is returned healthy and drains until `drain_until`. Shared by a member's notice
    /// (EDMI 21) and the creator's own end (return_own).
    void BeginReturnDrain(const MemberId& far, RelayRoute& route, std::uint64_t drain_until) {
        route.drain_until = drain_until;
        if (route.waiting) {
            // Reliable frames are never drained: those the route holds unacknowledged go again on the pair's own
            // path, oldest first, as at a lost route.
            route.waiting.reset();
            if (const auto it = pairs.find(far); it != pairs.end()) {
                eden_room_m3b_relay_lost(it->second.handle);
                DrainRelay(far, it->second);
            }
        }
        Trace("relay route returned: stream back on the direct lane, draining");
    }

#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
    /// R1250 B: the coordinator returned a healthy detour to direct (EDMI 21). The core marks the matching handle read
    /// only until `drain_until`: as an endpoint nothing of ours goes on that route or chair stream from now on (the
    /// stream is back on the direct lane at once) while the peer's copies in flight still open; as the carrier the
    /// core forwards only that scope's remaining frames. At the drain's end the handle ends as returned (RelayTurnOne,
    /// ChairStreamTurn, RoomForwarderTurn). An EDMI 16 or any loss of authorization still ends it at once.
    void OnRelayReturnNotice(std::span<const std::uint8_t> frame) {
        if (frame.size() != EDEN_ROOM_M3B_RELAY_RELEASE || control == nullptr) {
            Trace("relay return notice refused");
            return;
        }
        std::vector<eden_room_m3b_relay_path*> paths;
        for (auto& [far, route] : relay_routes) {
            paths.push_back(route.path);
        }
        std::vector<eden_room_m3b_chair_stream*> chairs;
        for (auto& [far, handle] : chair_streams) {
            chairs.push_back(handle);
        }
        std::array<std::uint8_t, 16> nonce{};
        std::uint64_t drain_until = 0;
        const auto now = SteadyMs();
        if (eden_room_m3b_relay_return_notice_open(control, frame.data(), now, paths.empty() ? nullptr : paths.data(),
                                                   paths.size(), chairs.empty() ? nullptr : chairs.data(),
                                                   chairs.size(), forwarder, nonce.data(), &drain_until) !=
                EDEN_DHT_OK ||
            drain_until == 0) {
            Trace("relay return notice refused");
            return;
        }
        ++counters.relay_notices;
        for (auto& [far, route] : relay_routes) {
            if (route.nonce != nonce || route.drain_until != 0) {
                continue;
            }
            BeginReturnDrain(far, route, drain_until);
        }
        for (const auto& [far, handle] : chair_streams) {
            std::array<std::uint8_t, 16> chair_nonce{};
            if (eden_room_m3b_chair_stream_nonce(handle, chair_nonce.data()) == EDEN_DHT_OK && chair_nonce == nonce &&
                !chair_draining.contains(far)) {
                chair_draining.emplace(far, drain_until);
                Trace("chair stream released (return): stream back on the direct lane, draining");
            }
        }
        for (auto& entry : room_grants) {
            if (entry.nonce == nonce && entry.drain_until == 0) {
                entry.drain_until = drain_until;
                Trace("room route forwarder draining: returned");
            }
        }
    }
#endif

    /// Bit 8 of an opened release notice: the core cleared one grant of this member's forwarder and its queued
    /// frames. With in-room routing that is the volunteer grant or one room grant; each kind is read back from the
    /// core, and only what it no longer holds ends here.
    void ForwarderReleased() {
#ifdef EDEN_P2P_ROOM_ROUTING
        RevalidateRoomGrants("released");
        std::array<std::uint8_t, 16> nonce{};
        if (!forwarding || eden_room_m3b_relay_forwarder_nonce(forwarder, 0, nonce.data()) == EDEN_DHT_OK) {
            return; // no volunteer grant was held, or it is still installed
        }
#endif
        StopForwarder("released"); // the core cleared the volunteer grant and its queue
    }

    /// A member's pair ends (it left, or a new introduction replaces it): a route through it or to it ends first.
    void ForgetRelayMember(const MemberId& member) {
        if (relay_routes.contains(member)) {
            StopRelayRoute(member); // the relayed pair itself ends: nothing of it is carried any more
            ++counters.relay_lost;
            Trace("relay route lost: pair");
        }
        std::vector<MemberId> through;
        for (const auto& [far, route] : relay_routes) {
            if (route.relay == member) {
                through.push_back(far);
            }
        }
        for (const auto& far : through) {
            DropRelayRoute(far, "leg");
        }
        if (forwarding && ((*forwarding)[0] == member || (*forwarding)[1] == member)) {
            StopForwarder("member"); // an endpoint of the forwarded pair left or was re-introduced
        }
#ifdef EDEN_P2P_ROOM_ROUTING
        for (std::size_t i = room_grants.size(); i-- > 0;) {
            if (room_grants[i].members[0] == member || room_grants[i].members[1] == member) {
                ClearRoomGrant(i, "member");
            }
        }
#endif
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        EndChairStream(member, nullptr, false); // the pair itself ends: its release once, then the handle
#endif
    }

    /// The leg the core accepted for the route, while it is still on its direct path; null otherwise.
    Pair* RelayLeg(const RelayRoute& route) {
        if (!route.relay) {
            return nullptr;
        }
        const auto it = pairs.find(*route.relay);
        return it == pairs.end() || it->second.ended || !it->second.route ? nullptr : &it->second;
    }

    /// The pair's route, if it has one.
    RelayRoute* RouteOf(const MemberId& far) {
        const auto it = relay_routes.find(far);
        return it == relay_routes.end() ? nullptr : &it->second;
    }

    /// The leg when the route carries `member`'s pair now: proved, current, and the pair on the hub path. A 0.3.2 room
    /// route on a pair that is still direct (a measured detour) carries the gameplay stream only (`stream`): reliable
    /// DATA, its delivery ACKs and control stay on the proved direct lane (p2p-dht-libs 23:42:56Z item 1).
    Pair* RelayCarrying(const MemberId& member, const Pair& pair, bool stream = false) {
        const RelayRoute* route = RouteOf(member);
        if (route == nullptr || !route->proved || route->dead || route->drain_until != 0 || relay_consent == nullptr ||
            RelayFenced() ||
            (!OnHubPath(pair) && !(route->room && stream))) {
            return nullptr; // a dead room route carries nothing more of ours while its release waits to be sealed
        }
        return RelayLeg(*route);
    }

    /// 0.3.2: a proved room route carries `member`'s gameplay stream while the pair stays direct.
    bool DetourCarriesStream(const MemberId& member) {
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        if (ChairCarries(member)) {
            return true; // the creator carries it
        }
#endif
        const auto it = pairs.find(member);
        return it != pairs.end() && !OnHubPath(it->second) && RelayCarrying(member, it->second, true) != nullptr;
    }

    /// A room message for a pair on the hub path whose route is proved (SSC `via`). nullopt leaves it to the hub.
    std::optional<bool> SendByRelay(const MemberId& other, Pair& pair, std::span<const std::uint8_t> message) {
        Pair* leg = RelayCarrying(other, pair);
        std::uint64_t sequence = 0;
        if (leg && eden_room_m3b_relay_stage(pair.handle, message.data(), message.size(), &sequence) == EDEN_DHT_OK) {
            RelayFlush(other, pair, *leg, SteadyMs());
            return true;
        }
        // A leg can fall back between two sends, before RelayTurn runs. A new hub frame isn't
        // retained, so put its entire missing prefix on that same ordered queue first.
        RelayRoute* route = RouteOf(other);
        if (OnHubPath(pair) && route != nullptr && (leg || route->waiting)) {
            if (route->waiting) {
                route->waiting.reset();
                eden_room_m3b_relay_lost(pair.handle);
            }
            DrainRelay(other, pair);
            if (pair.relay_blocked) {
                return false;
            }
        }
        return std::nullopt;
    }

    /// The pair's frames sealed for the relay and not handed on yet, oldest first, through the relay (SSC
    /// relay_flush). A frame the core will not wrap ends the route; one the queue refuses sends the unacknowledged
    /// prefix to the hub at once.
    void RelayFlush(const MemberId& other, Pair& pair, Pair& leg, std::uint64_t now) {
        RelayRoute* route = RouteOf(other);
        if (route == nullptr) {
            return;
        }
        const auto state = RelayState();
        std::array<std::uint8_t, FrameMax> inner{};
        std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_FRAME> frame{};
        eden_room_m2_result result{};
        while (eden_room_m2_relay_peek(pair.handle, inner.data(), inner.size(), &result) == EDEN_DHT_OK) {
            eden_room_m3b_relay_output out{};
            if (eden_room_m3b_relay_wrap(route->path, pair.handle, leg.handle, &state, EDEN_ROOM_M3B_RELAY_DATA,
                                         inner.data(), result.bytes, frame.data(), &out) != EDEN_DHT_OK) {
                DropRelayRoute(other, "wrap refused");
                return;
            }
            if (!RelayDatagram(out.endpoint, frame.data(), out.size)) {
                route->waiting.reset();
                eden_room_m3b_relay_lost(pair.handle);
                DrainRelay(other, pair);
                return;
            }
            if (eden_room_m2_relay_queued(pair.handle, result.first_sequence) != EDEN_DHT_OK) {
                break;
            }
            ++counters.sent_relay;
            if (!route->waiting) {
                route->waiting = std::pair{now, pair.watermark};
            }
        }
    }

    /// A sealed delivery acknowledgement for `member` on the hub path, through its proved route when it has one.
    bool CarryAckByRelay(const MemberId& member, Pair& pair, const std::uint8_t* ack, std::size_t size) {
        Pair* leg = RelayCarrying(member, pair);
        if (leg == nullptr) {
            return false;
        }
        const RelayRoute* route = RouteOf(member);
        if (route == nullptr) {
            return false;
        }
        const auto state = RelayState();
        std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_FRAME> frame{};
        eden_room_m3b_relay_output out{};
        return eden_room_m3b_relay_wrap(route->path, pair.handle, leg->handle, &state,
                                        EDEN_ROOM_M3B_RELAY_CONTROL, ack, size, frame.data(), &out) == EDEN_DHT_OK &&
               RelayDatagram(out.endpoint, frame.data(), out.size);
    }

    /// Every route's part of the pass, after the pairs' own sends (SSC relay_turn). Routes are per pair; a turn may
    /// end its own route, so the pairs are read first.
    void RelayTurn(std::uint64_t now) {
        std::vector<MemberId> fars;
        fars.reserve(relay_routes.size());
        for (const auto& [far, route] : relay_routes) {
            fars.push_back(far);
        }
        for (const auto& far : fars) {
            if (relay_routes.contains(far)) {
                RelayTurnOne(far, now);
            }
        }
    }

    void RelayTurnOne(const MemberId& far_id, std::uint64_t now) {
        auto& route = relay_routes.at(far_id);
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        if (relay_consent != nullptr && OnlyHandOverFenced()) {
            // R1011 B2: a planned hand-over stops everything this route sends (its reliable frames go to the hub as
            // at a loss), but keeps the route so that gameplay frames in flight to this endpoint still open once.
            if (!route.receive_only) {
                route.receive_only = true;
                route.waiting.reset();
                if (const auto it = pairs.find(route.far); it != pairs.end()) {
                    eden_room_m3b_relay_lost(it->second.handle);
                    DrainRelay(route.far, it->second);
                }
                Trace("relay route receive only: hand-over");
            }
            return;
        }
#endif
        if (relay_consent == nullptr || RelayFenced()) {
            DropRelayRoute(far_id, "fenced");
            return;
        }
        if (route.drain_until != 0) {
            // R1250 B: a draining return sends nothing on the route (no data, feedback, proof or probe); the handle
            // only opens the peer's copies in flight, and ends as returned at the drain's end.
            if (now >= route.drain_until) {
                StopRelayRoute(far_id); // `route` is gone from here on
                ++counters.relay_returned;
                Trace("relay route returned: drain ended");
            }
            return;
        }
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        route.receive_only = false; // the hand-over was cancelled: the route carries again
#endif
        const auto far = pairs.find(route.far);
        if (far == pairs.end()) {
            StopRelayRoute(far_id);
            return;
        }
        auto& pair = far->second;
        const auto state = RelayState();
        // E-R6: a pair direct both ways again (both cutovers complete) does not use its route, proved or not (direct
        // recovery can beat the relay proof): its grant is released before anything else.
        // 0.3.2: not a room route. A detour runs beside a direct path by design; the chair's route step returns the
        // pair (RETURN_DIRECT, release with notices), and a lost room route rewinds onto that direct path.
        bool dead = false;
#ifdef EDEN_P2P_ROOM_ROUTING
        // 0.3.2 (core dc4a1e0): a room grant whose route never proved before its expiry, or whose gameplay stream
        // stalled, is released here too, with the same exact sealed release (ReleaseRelayRoute keeps the route and
        // retries next pass while the release window refuses; the route stops once the release is sealed). Read-only
        // in the core; no timer of ours.
        dead = route.dead || (route.room && eden_room_m3b_relay_room_route_failed(route.path, now) != 0);
#endif
        if (dead && !route.dead) {
            // Once: everything of this pair leaves the dead route for its ordinary path now, whether or not the
            // release can be sealed in this pass. The stream takes the direct lane or the hub with its next copy
            // (RelayCarrying); on a pair without a direct path the reliable frames the relay holds unacknowledged go
            // to the hub at once, oldest first, as at a lost route.
            route.dead = true;
            if (OnHubPath(pair)) {
                route.waiting.reset();
                eden_room_m3b_relay_lost(pair.handle);
                DrainRelay(far_id, pair);
            }
        }
        if ((!pair.ended && pair.direct && !route.room) || dead) {
            ReleaseRelayRoute(route, now);
            return;
        }
        if (!route.proved) {
            if (now < route.next_proof_ms) {
                return;
            }
            route.next_proof_ms = now + timing.probe_interval_ms; // the pairs' existing probe interval
            std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_FRAME> frame{};
            // The core takes the proof only on the grant's relay leg, and only while that leg is direct both ways.
            for (auto& [id, leg] : pairs) {
                if (id == route.far || (route.relay && *route.relay != id) || !leg.route || leg.ended) {
                    continue;
                }
                eden_room_m3b_relay_output out{};
                if (eden_room_m3b_relay_prove(route.path, leg.handle, &state, now, frame.data(), &out) ==
                    EDEN_DHT_OK) {
                    route.relay = id;
                    (void)RelayDatagram(out.endpoint, frame.data(), out.size);
                    break;
                }
            }
            return;
        }
        Pair* leg = RelayLeg(route);
        if (leg == nullptr) {
            DropRelayRoute(far_id, "leg");
            return;
        }
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        {
            // R1006/R1007 6c: feedback for copies that came by the volunteer goes back by it, and the held route's
            // probes; the core paces both and returns nothing until one is due. Every pass, after the sends.
            eden_room_m3b_relay_output out{};
            if (eden_room_m3b_relay_stream_ack(route.path, pair.handle, leg->handle, &state, now, relay_outer.data(),
                                               &out) == EDEN_DHT_OK &&
                out.size != 0 && out.size <= relay_outer.size()) {
                (void)RelayDatagram(out.endpoint, relay_outer.data(), out.size);
                ++pair.stream_acks;
                ++counters.stream_acks;
            }
        }
#endif
        if (!OnHubPath(pair) || eden_room_m2_awaiting_delivery(pair.handle) == 0) {
            // Frames handed to the relay and not acknowledged stay the pair's oldest: a pair that leaves the hub path
            // resends them first on its next fallback.
            if (route.waiting) {
                route.waiting.reset();
                eden_room_m3b_relay_lost(pair.handle);
            }
        } else if (route.waiting) {
            if (pair.watermark > route.waiting->second) {
                route.waiting = std::pair{now, pair.watermark};
            } else if (now >= route.waiting->first && now - route.waiting->first >= timing.ack_wait_ms) {
                route.waiting.reset();
                eden_room_m3b_relay_lost(pair.handle);
                DrainRelay(route.far, pair);
                ++counters.relay_rewound;
                Trace("relay no progress: unacknowledged frames to the hub");
                return;
            }
        }
        if (OnHubPath(pair) && !pair.relay_blocked) {
            RelayFlush(route.far, pair, *leg, now);
        }
    }

    /// A relay envelope (classified before the room transport). Under this member's route nonce it is the endpoint
    /// path's: a proof (answered on the same leg) or a pair frame the pair opens as one from the hub. A nonce hit
    /// alone authenticates nothing.
    void OnRelayDatagram(const Endpoint& from, std::span<const std::uint8_t> bytes,
                         std::vector<std::vector<std::uint8_t>>& deliveries) {
        bool fenced = RelayFenced();
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        // R1011 B2: only class 4, only this endpoint's receive, passes the hand-over part of the fence.
        if (fenced && bytes.size() > 6 && bytes[6] == EDEN_ROOM_M3B_RELAY_STREAM && OnlyHandOverFenced()) {
            fenced = false;
        }
#endif
        // The pair whose route carries this nonce (routes are per pair).
        auto owner = relay_routes.end();
        if (bytes.size() >= 24) {
            owner = std::find_if(relay_routes.begin(), relay_routes.end(), [&](const auto& entry) {
                return std::equal(entry.second.nonce.begin(), entry.second.nonce.end(), bytes.begin() + 8);
            });
        }
        if (owner == relay_routes.end() || relay_consent == nullptr || fenced) {
#ifdef EDEN_P2P_ROOM_ROUTING
            if (!fenced && RoomForwarderReceive(from, bytes)) {
                return; // a room route's envelope through this member
            }
#endif
            ForwarderReceive(from, bytes); // another grant's envelope: this member may be its relay
            return;
        }
        auto& route = owner->second;
        const auto far = pairs.find(route.far);
        // The leg is the pair whose proved tuple sent it; the core checks that it is the grant's relay.
        auto leg = std::find_if(pairs.begin(), pairs.end(), [&](const auto& entry) {
            return entry.first != route.far && (!route.relay || entry.first == *route.relay) &&
                   entry.second.route && *entry.second.route == from;
        });
        if (far == pairs.end() || leg == pairs.end()) {
            ++counters.relay_rejected;
            return;
        }
        const auto state = RelayState();
        const auto source = ToAbi(from);
        const auto now = SteadyMs();
        eden_room_m3b_relay_output out{};
        if (bytes[6] == EDEN_ROOM_M3B_RELAY_PROOF) {
            // 0.3.2: not a room route. A measured detour is proved beside the live direct path by design, and never
            // carries before that proof.
            if (!route.room && !far->second.ended && far->second.direct) {
                return; // No proof replies after the return, including delayed first flights.
            }
            std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_FRAME> reply{};
            if (eden_room_m3b_relay_receive_proof(route.path, leg->second.handle, &state, source, bytes.data(),
                                                  bytes.size(), now, reply.data(), &out) != EDEN_DHT_OK) {
                // The core does not distinguish a late proof flight from a failed authentication here.
                ++counters.relay_rejected;
                ++counters.relay_proof_rejected;
                return;
            }
            route.relay = leg->first;
            if (out.size != 0) {
                (void)RelayDatagram(out.endpoint, reply.data(), out.size);
            }
            if (!route.proved && eden_room_m3b_relay_proved(route.path) != 0) {
                route.proved = true;
                ++counters.relay_proved;
                Trace("relay route proved");
            }
            return;
        }
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        if (bytes[6] == EDEN_ROOM_M3B_RELAY_STREAM) {
            // R1006 B3: a gameplay copy (or its feedback) through the volunteer; the core authenticates both layers and
            // consumes the inner on the clocked pair. Never direct evidence.
            std::array<std::uint8_t, FrameMax> inner{};
            std::array<std::uint8_t, PayloadMax> plain{};
            eden_room_m2_result result{};
            if (eden_room_m3b_relay_stream_open(route.path, far->second.handle, leg->second.handle, &state, source,
                                                bytes.data(), bytes.size(), now, inner.data(), plain.data(),
                                                plain.size(), &result) != EDEN_DHT_OK ||
                result.kind != StreamOpened || result.bytes > plain.size()) {
                ++counters.relay_rejected;
                ++counters.relay_stream_rejected; // Ruling 1356: an announcement before this end proved is dropped
                return;
            }
            const auto received = counters.stream_received;
            OnStream(route.far, far->second, result, plain, deliveries);
            if (counters.stream_received != received) {
                ++counters.stream_received_relay;
                ++far->second.stream_received_relay;
            }
            crypto_wipe(plain.data(), plain.size());
            return;
        }
#endif
        std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_INNER> inner{};
        if (eden_room_m3b_relay_open(route.path, far->second.handle, leg->second.handle, &state, source, bytes.data(),
                                     bytes.size(), inner.data(), &out) != EDEN_DHT_OK) {
            ++counters.relay_rejected;
            return;
        }
        const MemberId other = route.far;
        const auto before = counters.delivered;
        OnPairFrame(other, nullptr, std::span<const std::uint8_t>{inner.data(), out.size}, deliveries);
        counters.delivered_relay += counters.delivered - before;
        crypto_wipe(inner.data(), inner.size());
    }

    // --- participant relay, the forwarder (E-R5, R889) -------------------------------------------------------------
    //
    // A member whose player consents forwards for a grant that names it as the relay, over the core's own forwarder.
    // The consent is the player's setting, read on every use: a local Off ends forwarding at once. Every bound and
    // all forwarding state are the core's (95b8933), nothing of our own:
    // - Grants: one RelayForwarder per engine, "the one consenting seat" (adapter/src/secure/relay.rs:1226-1238),
    //   with one current grant and one standby slot (relay.rs:1232-1233); a newer grant replaces the current one
    //   (relay.rs:1271-1277). The pool never gives one relay two pairs at once (relay_available, relay.rs:720-726;
    //   "One held allocation per relay", eden_room_v3.h:640-641), and holds at most (capacity - 1) / 2 grants for the
    //   room (relay.rs:617). The standby slot belongs to the planned hand-over (E-M1): this forwarder uses the current
    //   grant only (standby 0).
    // - Replay: each grant keeps one replay window per direction (RelayCarrier::rx, relay.rs:365, 398, 410), so an
    //   envelope seen before is refused (forward_refused).
    // - Budget: what it forwards spends the forwarder's own byte window, FORWARD_LIMIT (16 KiB) over 17 ticks of 63 ms
    //   (relay.rs:34, 43-44, 321-347), shared by its grants (relay.rs:356-361) and apart from this member's own
    //   traffic. A full window keeps the frame in the core's queue (at most 7, 4 per direction, relay.rs:45-46) for a
    //   later pass (forward_window_full); nothing ends a grant for it. Each forwarded datagram goes once onto the
    //   member's raw queue under the room's existing allowance (RelayDatagram), as before.
    // The forwarder ends with the consent (local Off, a new snapshot, a roster change), with either endpoint's pair
    // (ForgetRelayMember), when the core drops the grant on its own checks (roster, consent, legs), on the
    // coordinator's release notice (E-R6), and at every fence (RelayFenced: a leave, a return, and a planned hand-over
    // from its freeze on): nothing is forwarded across a hand-over. The coordinator never relays: the pool refuses its
    // intent (relay.rs:631), and it runs no guest engine.

    bool ForwarderPermit() const {
        return relay_source && relay_source();
    }

    /// Withdraw permission and purge the grant and its queue. The seat keeps its byte window and grant high-water mark.
    /// The member's one forwarder (FFI-CHANGES-batch1.md rows 3a and 3c). Created at the member's join (OnControl's
    /// first control frame; the creator's engine at SetRoom), before its first route report, so the report carries
    /// the measured headroom from the start; every later use finds it. It takes the application's peaks
    /// (relay_peaks.h) when it is created. False: the core refused one.
    bool EnsureForwarder() {
        if (forwarder == nullptr) {
            forwarder = eden_room_m3b_relay_forwarder_new(self_id.data());
            if (forwarder == nullptr) {
                return false;
            }
            const auto peaks = GetRelayPeaks();
            if (eden_room_m3b_relay_forwarder_set_peaks(forwarder, peaks.pair_bytes, peaks.tunnel_bytes_per_member) !=
                EDEN_DHT_OK) {
                ++counters.forward_peaks_refused;
            }
        }
        return true;
    }

    void StopForwarder(const char* why) {
        if (forwarder == nullptr) {
            return;
        }
        eden_room_m3b_relay_forwarder_consent(forwarder, 0);
        forward_pending = 0;
        relaying.store(0);
        if (forwarding) {
            forwarding.reset();
            ++counters.forward_ended;
            Trace(std::string{"relay forwarder ended why="} + why +
                  " forwarded=" + std::to_string(counters.forwarded) +
                  " bytes=" + std::to_string(counters.forwarded_bytes) +
                  " refused=" + std::to_string(counters.forward_refused) +
                  " window_full=" + std::to_string(counters.forward_window_full));
        }
#ifdef EDEN_P2P_ROOM_ROUTING
        UpdateRelaying(); // room grants still count
#endif
    }

    /// Grant material naming this member as the relay (not an endpoint of it).
    bool InstallForwarder(std::span<const std::uint8_t> frame) {
        if (!ForwarderPermit()) {
            return false;
        }
        if (forwarder == nullptr) {
            (void)EnsureForwarder(); // with the peaks; normally already there since the join
            if (forwarder == nullptr) {
                return false;
            }
        }
        eden_room_m3b_relay_forwarder_consent(forwarder, 1);
        std::uint8_t members[2][16]{};
        if (eden_room_m3b_relay_forwarder_install(forwarder, control, relay_consent, frame.data(), nullptr, members) !=
            EDEN_DHT_OK) {
            if (!forwarding) {
                StopForwarder("refused"); // nothing installed
            }
            return false;
        }
        const bool replaced = forwarding != nullptr;
        std::array<MemberId, 2> ends{};
        for (std::size_t i = 0; i < 2; ++i) {
            std::copy(std::begin(members[i]), std::end(members[i]), ends[i].begin());
        }
        forwarding = std::make_shared<const std::array<MemberId, 2>>(ends);
        forward_pending = 0; // the core purged the replaced grant's queue
        relaying.store(2);
#ifdef EDEN_P2P_ROOM_ROUTING
        UpdateRelaying();
#endif
        ++counters.forward_grants;
        Trace(replaced ? "relay forwarder installed (replaced the current grant)" : "relay forwarder installed");
#ifdef EDEN_P2P_VOLUNTEER
        // 0.3.2 reclaim (Ruling 1292, a11f's question): a consent grant is allocated only for a pair the hub saw
        // stranded (hub.cpp ServiceRelay: consent_stranded, then relay_allocate_reported*; older hubs the same), so it
        // always serves a blocked pair of this room. Its install sets the same reclaim as a marked room grant; it
        // carries no marker to read. In product every member consents (p2p_room.cpp, p2p_jni.cpp), so this is the
        // path a blocked pair takes whenever the hub's consent pool is not empty.
        volunteer_reclaim.store(true);
        ++counters.volunteer_reclaims;
        Trace("relay forwarder serves a stranded pair: outside route reclaimed");
#endif
        return true;
    }

    /// Both legs of the forwarding grant, in the grant's member order.
    std::optional<std::pair<Pair*, Pair*>> ForwarderLegs() {
        if (!forwarding) {
            return std::nullopt;
        }
        const auto a = pairs.find((*forwarding)[0]);
        const auto b = pairs.find((*forwarding)[1]);
        if (a == pairs.end() || b == pairs.end() || a == b) {
            return std::nullopt;
        }
        return std::pair{&a->second, &b->second};
    }

    /// Ends the forwarder when it may no longer run; true when it still may.
    bool ForwarderLive() {
        if (!forwarding) {
            return false;
        }
        if (RelayFenced()) {
            StopForwarder("fenced");
            return false;
        }
        if (!ForwarderPermit() || relay_consent == nullptr) {
            StopForwarder("consent");
            return false;
        }
        return true;
    }

    /// An envelope not for this member's own route: under the current grant's nonce it is offered to the core, which
    /// checks roster, consent, legs, sender, hop, replay and its queue.
    void ForwarderReceive(const Endpoint& from, std::span<const std::uint8_t> bytes) {
        if (!ForwarderLive() || bytes.size() < 24) {
            return;
        }
        std::array<std::uint8_t, 16> nonce{};
        if (eden_room_m3b_relay_forwarder_nonce(forwarder, 0, nonce.data()) != EDEN_DHT_OK ||
            !std::equal(nonce.begin(), nonce.end(), bytes.begin() + 8)) {
            return; // not this grant's: authenticates nothing
        }
        const auto legs = ForwarderLegs();
        if (!legs) {
            return;
        }
        const auto state = RelayState();
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        if (bytes.size() > 6 && bytes[6] == EDEN_ROOM_M3B_RELAY_STREAM) {
            // R1006 B7: gameplay is never queued. The core authenticates, charges its own per-direction allowance and
            // hands exactly one datagram to the submit in this call, or drops and counts it.
            (void)eden_room_m3b_relay_forwarder_stream(forwarder, legs->first->handle, legs->second->handle, &state,
                                                       ToAbi(from), bytes.data(), bytes.size(), SteadyMs(),
                                                       relay_outer.data(), &GuestPairs::ForwarderSubmit, this);
            return;
        }
#endif
        if (eden_room_m3b_relay_forwarder_receive(forwarder, legs->first->handle, legs->second->handle, &state,
                                                  ToAbi(from), bytes.data(), bytes.size(), 0) == EDEN_DHT_OK) {
            ++counters.forward_queued;
            ++forward_pending;
        } else {
            ++counters.forward_refused;
        }
    }

    static std::uint32_t ForwarderSubmit(void* context, eden_dht_endpoint to, const std::uint8_t* bytes,
                                         std::size_t size) {
        auto* self = static_cast<GuestPairs*>(context);
        // Carried traffic never displaces this member's own: past the pass's share it is refused here, as a full
        // queue would refuse it (a queued frame stays in the core, a gameplay frame is dropped and counted there).
        if (self->forward_in_pass >= ForwardPerPass) {
            self->submit_outcome = SubmitOutcome::ShareFull;
            self->forward_backpressure = true;
            return 0;
        }
        if (!self->RelayDatagram(to, bytes, size, true)) {
            self->submit_outcome = SubmitOutcome::QueueRefused;
            self->forward_backpressure = true;
            return 0;
        }
        self->submit_outcome = SubmitOutcome::Queued;
        ++self->forward_in_pass;
        ++self->counters.forwarded;
        self->counters.forwarded_bytes += size;
        return 1;
    }

    /// After the pass's own sends: what the core queued goes out while its byte window allows.
    void ForwarderTurn(std::uint64_t now) {
        if (!ForwarderLive()) {
            return;
        }
        const auto legs = ForwarderLegs();
        if (!legs) {
            StopForwarder("pair");
            return;
        }
        const auto state = RelayState();
        std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_FRAME> frame{};
        forward_backpressure = false;
        while (ForwarderLive() &&
               eden_room_m3b_relay_forwarder_dispatch(forwarder, legs->first->handle, legs->second->handle, &state,
                                                      now, frame.data(), 0, &GuestPairs::ForwarderSubmit, this) == EDEN_DHT_OK) {
            if (forward_pending != 0) {
                --forward_pending;
            }
        }
        if (!forwarding) {
            return; // opt-out during this batch purged the rest
        }
        std::array<std::uint8_t, 16> nonce{};
        if (eden_room_m3b_relay_forwarder_nonce(forwarder, 0, nonce.data()) != EDEN_DHT_OK) {
            StopForwarder("checks"); // the core dropped the grant (roster, consent or a leg)
            return;
        }
        if (forward_pending != 0 && !forward_backpressure) {
            ++counters.forward_window_full; // held for a later pass: the byte window is full
        }
    }

#ifdef EDEN_P2P_ROOM_ROUTING
    // --- 0.3.2 in-room routing, the intermediary (R1224, R1230) -------------------------------------------------
    //
    // A room grant naming this member as the intermediary is installed on the member's one forwarder, beside the
    // opt-in volunteer grant (relay.rs: install, install_room_grant): in-room routing is automatic and the volunteer
    // setting never touches it, and volunteer and room grants spend one queue and one byte window together.
    // The core holds at most two grants per member (its constant); all of them share that forwarder's queues
    // and allowances, after this member's own gameplay (the same per-pass share of the raw queue, ForwardPerPass).
    // Each grant's two legs are this member's pairs with the grant's members, passed in grant member order.

    struct RoomGrant {
        std::array<std::uint8_t, 16> nonce{};
        std::array<MemberId, 2> members{};
        /// Held by this entry only: a datagram of this grant still on the raw queue is dropped once the grant ended.
        std::shared_ptr<const bool> live = std::make_shared<const bool>(true);
        /// R1250 B: a healthy return (EDMI 21): the core services only this scope's remaining frames until this time
        /// (engine ms); then the grant is cleared here. 0: not draining.
        std::uint64_t drain_until = 0;
    };

    void UpdateRelaying() {
        // The status line's N ("Routing for N players in this room"): the distinct players of the grants held. Two
        // grants that share a player (0-1 and 0-3) are three players, not four.
        std::set<MemberId> players;
        if (forwarding) {
            players.insert(forwarding->begin(), forwarding->end());
        }
        for (const auto& grant_held : room_grants) {
            players.insert(grant_held.members.begin(), grant_held.members.end());
        }
        relaying.store(static_cast<std::uint32_t>(players.size()));
    }

    bool InstallRoomForwarder(std::span<const std::uint8_t> frame) {
        if (control == nullptr || eden_room_m3b_relay_control_capable(control) == 0) {
            return false; // an older room: only the volunteer path applies
        }
        if (forwarder == nullptr) {
            // The member's one forwarder. Its permit is the volunteer setting's alone (InstallForwarder, StopForwarder):
            // the core installs and forwards a room grant without it, and withdrawing it purges the volunteer grant only.
            (void)EnsureForwarder(); // with the peaks; normally already there since the join
            if (forwarder == nullptr) {
                return false;
            }
        }
        eden_room_m3b_relay_room_grant out{};
        if (eden_room_m3b_relay_forwarder_install_room(forwarder, control, relay_consent, frame.data(), &out) !=
            EDEN_DHT_OK) {
            return false; // not a room grant for this member, or over the core's limit
        }
        RoomGrant entry;
        std::copy(std::begin(out.nonce), std::end(out.nonce), entry.nonce.begin());
        for (std::size_t i = 0; i < 2; ++i) {
            std::copy(std::begin(out.members[i]), std::end(out.members[i]), entry.members[i].begin());
        }
#if defined(EDEN_P2P_VOLUNTEER_RECLAIM) && defined(EDEN_P2P_ROOM_RELAY)
        // 0.3.2 reclaim (Ruling 1292, CONTRACT-volunteer.md line 45): asked right after this install returned OK, with
        // this grant's own nonce. OK = the live grant serves a blocked pair of this room: the volunteer's next pass
        // releases the outside route through the core's close path. NO_RESULT = latency detour, unspecified or stale:
        // no reclaim. Any other result is counted.
        switch (const auto reclaims = eden_room_m3b_relay_forwarder_room_reclaims(forwarder, control, relay_consent,
                                                                                  out.nonce)) {
        case EDEN_DHT_OK:
            volunteer_reclaim.store(true);
            ++counters.volunteer_reclaims;
            Trace("room route forwarder serves a blocked pair: outside route reclaimed");
            break;
        case EDEN_ROOM_V3_NO_RESULT:
            break;
        default:
            (void)reclaims;
            ++counters.volunteer_reclaim_refused;
            break;
        }
#endif
        const auto same = std::find_if(room_grants.begin(), room_grants.end(),
                                       [&](const RoomGrant& g) { return g.members == entry.members; });
        if (same != room_grants.end()) {
            *same = entry; // a newer grant for the same pair replaces the older one in the core
        } else {
            room_grants.push_back(entry);
        }
        ++counters.forward_grants;
        UpdateRelaying();
        Trace("room route forwarder installed grants=" + std::to_string(room_grants.size()));
        return true;
    }

    void ClearRoomGrant(std::size_t index, const char* why) {
        if (index >= room_grants.size()) {
            return;
        }
        if (forwarder != nullptr) {
            (void)eden_room_m3b_relay_forwarder_clear_room(forwarder, room_grants[index].nonce.data());
        }
        room_grants.erase(room_grants.begin() + static_cast<std::ptrdiff_t>(index));
        ++counters.forward_ended;
        UpdateRelaying();
        Trace(std::string{"room route forwarder ended why="} + why);
    }

    void ClearRoomGrants(const char* why) {
        while (!room_grants.empty()) {
            ClearRoomGrant(room_grants.size() - 1, why);
        }
    }

    /// After a release notice opened on the room forwarder (bit 8): the core already cleared exactly the noticed
    /// allocation. Each local entry is read back by nonce (eden_room_m3b_relay_forwarder_has_room, contract e52fd07);
    /// the one the core no longer holds is dropped here without another clear, the other stays.
    void RevalidateRoomGrants(const char* why) {
        for (std::size_t i = room_grants.size(); i-- > 0;) {
            if (eden_room_m3b_relay_forwarder_has_room(forwarder, room_grants[i].nonce.data()) == EDEN_DHT_OK) {
                continue;
            }
            room_grants.erase(room_grants.begin() + static_cast<std::ptrdiff_t>(i));
            ++counters.forward_ended;
            Trace(std::string{"room route forwarder ended why="} + why);
        }
        UpdateRelaying();
    }

    std::optional<std::pair<Pair*, Pair*>> RoomLegs(const RoomGrant& entry) {
        const auto a = pairs.find(entry.members[0]);
        const auto b = pairs.find(entry.members[1]);
        if (a == pairs.end() || b == pairs.end() || a == b || a->second.handle == nullptr ||
            b->second.handle == nullptr) {
            return std::nullopt;
        }
        return std::pair{&a->second, &b->second};
    }

    /// An envelope under one of this member's room grant nonces: the core checks roster, legs, sender, hop, replay
    /// and its queue. True when it was a room grant's (handled or refused), false when no room grant matches.
    bool RoomForwarderReceive(const Endpoint& from, std::span<const std::uint8_t> bytes) {
        if (forwarder == nullptr || room_grants.empty() || bytes.size() < 24) {
            return false;
        }
        const auto match = std::find_if(room_grants.begin(), room_grants.end(), [&](const RoomGrant& g) {
            return std::equal(g.nonce.begin(), g.nonce.end(), bytes.begin() + 8);
        });
        if (match == room_grants.end()) {
            return false;
        }
        if (relay_consent == nullptr) {
            ++counters.room_stream_no_consent; // R1334: a room grant's envelope while no consent snapshot is held
            return false;
        }
        const auto legs = RoomLegs(*match);
        if (!legs) {
            ClearRoomGrant(static_cast<std::size_t>(match - room_grants.begin()), "pair");
            return true;
        }
        const auto state = RelayState();
        if (bytes.size() > 6 && bytes[6] == EDEN_ROOM_M3B_RELAY_STREAM) {
            // Gameplay is never queued: one datagram handed to the submit in this call, or dropped and counted.
            // R1334: per direction (0 from the grant's first leg, 1 from its second) and per step, counts only.
            const std::size_t dir = legs->first->route && *legs->first->route == from ? 0 : 1;
            ++counters.room_stream_in[dir];
            submit_outcome = SubmitOutcome::None;
            room_transit = match->live;
            const auto rc = eden_room_m3b_relay_forwarder_stream_room(
                forwarder, legs->first->handle, legs->second->handle, &state, ToAbi(from), bytes.data(), bytes.size(),
                SteadyMs(), relay_outer.data(), &GuestPairs::ForwarderSubmit, this);
            room_transit.reset();
            switch (submit_outcome) {
            case SubmitOutcome::Queued:
                ++counters.room_stream_forwarded[dir];
                break;
            case SubmitOutcome::ShareFull:
                ++counters.room_stream_share_refused[dir];
                break;
            case SubmitOutcome::QueueRefused:
                ++counters.room_stream_queue_refused[dir];
                break;
            case SubmitOutcome::None:
                // The core handed nothing to the submit: its own check or allowance dropped it.
                ++(rc == EDEN_DHT_OK ? counters.room_stream_core_none[dir] : counters.room_stream_core_refused[dir]);
                break;
            }
            return true;
        }
        if (eden_room_m3b_relay_forwarder_receive_room(forwarder, legs->first->handle, legs->second->handle,
                                                       &state, ToAbi(from), bytes.data(), bytes.size()) ==
            EDEN_DHT_OK) {
            ++counters.forward_queued;
            ++room_pending;
        } else {
            ++counters.forward_refused;
        }
        return true;
    }

    /// After the pass's own sends and the volunteer forwarder's: each room grant's queued frames go out while the
    /// shared allowance and this pass's share of the raw queue allow.
    void RoomForwarderTurn(std::uint64_t now) {
        if (forwarder == nullptr || room_grants.empty()) {
            return;
        }
        if (RelayFenced() || relay_consent == nullptr) {
            ClearRoomGrants("fenced");
            return;
        }
        const auto state = RelayState();
        std::array<std::uint8_t, EDEN_ROOM_M3B_RELAY_FRAME> frame{};
        forward_backpressure = false;
        for (std::size_t i = room_grants.size(); i-- > 0;) {
            if (room_grants[i].drain_until != 0 && now >= room_grants[i].drain_until) {
                ClearRoomGrant(i, "returned"); // R1250 B: the healthy return's drain ended
                continue;
            }
            const auto legs = RoomLegs(room_grants[i]);
            if (!legs) {
                ClearRoomGrant(i, "pair");
                continue;
            }
            room_transit = room_grants[i].live;
            while (!forward_backpressure &&
                   eden_room_m3b_relay_forwarder_dispatch_room(forwarder, legs->first->handle,
                                                               legs->second->handle, &state,
                                                               room_grants[i].nonce.data(), now, frame.data(),
                                                               &GuestPairs::ForwarderSubmit, this) == EDEN_DHT_OK) {
                if (room_pending != 0) {
                    --room_pending;
                }
            }
            room_transit.reset();
        }
        if (room_pending != 0 && !forward_backpressure) {
            ++counters.forward_window_full; // held for a later pass: the shared window is full
        }
    }
#endif

#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
    // --- 0.3.2 the creator as intermediary, the endpoint (R1234, contract 00:14:15Z) ----------------------------
    //
    // The coordinator sends the same sealed room grant to both endpoints. A grant naming the creator opens, on the
    // pair it is for, into a chair stream handle (eden_room_m3b_chair_grant_open); the ordinary openers leave it
    // untouched. While held, this pair's gameplay STREAM copies are pair-sealed by the handle and sent as the
    // existing carried pair message over the room connection; reliable DATA, ACKs and control stay on the direct
    // lane, and there is never a plain hub copy as the detour. A handle the core refuses (release, roster, peer or
    // term change, or a lost carriage) is stopped and the stream resumes on the proved direct lane.

    bool InstallChairStream(std::span<const std::uint8_t> frame) {
        if (control == nullptr || relay_consent == nullptr || eden_room_m3b_relay_control_capable(control) == 0) {
            return false;
        }
        for (auto& [id, pair] : pairs) {
            auto* handle = eden_room_m3b_chair_grant_open(pair.handle, control, relay_consent, frame.data());
            if (handle == nullptr) {
                continue; // not a chair grant for this pair
            }
            StopChairStream(id, nullptr); // a newer grant for the same pair replaces the older handle
            chair_streams.emplace(id, handle);
            ++counters.relay_routes;
            Trace("chair stream installed");
            return true;
        }
        return false;
    }

    /// `why` null: replaced or ended with its pair (not counted as lost).
    void StopChairStream(const MemberId& far, const char* why) {
        const auto it = chair_streams.find(far);
        if (it == chair_streams.end()) {
            return;
        }
        eden_room_m3b_chair_stream_stop(it->second);
        chair_streams.erase(it);
        chair_ending.erase(far);
        chair_draining.erase(far);
        if (why != nullptr) {
            ++counters.relay_lost;
            Trace(std::string{"chair stream lost: "} + why + "; stream back on the direct lane");
        }
    }

    void StopChairStreams(const char* why) {
        while (!chair_streams.empty()) {
            StopChairStream(chair_streams.begin()->first, why);
        }
    }

    /// The creator carries `far`'s gameplay stream now: a held chair stream that this member has not ended.
    bool ChairCarries(const MemberId& far) const {
        return chair_streams.contains(far) && !chair_ending.contains(far) && !chair_draining.contains(far);
    }

    /// A local end that no received release caused (a stall, the pair fell back or ended): the stream is back on the
    /// direct lane at once, and the core's exact release (EDMI 16) is sealed once on the control, so that the
    /// coordinator frees the grant, tells the other endpoint and evaluates the pair again. The core's release window
    /// can refuse the seal: with `retry` the handle is then kept, carrying nothing of ours and still opening the
    /// peer's copies in flight, and the next pass seals it (ChairStreamTurn). `why` null: not counted as lost.
    void EndChairStream(const MemberId& far, const char* why, bool retry) {
        const auto it = chair_streams.find(far);
        if (it == chair_streams.end()) {
            return;
        }
        if (why != nullptr && !chair_ending.contains(far)) {
            ++counters.relay_lost;
            Trace(std::string{"chair stream lost: "} + why + "; stream back on the direct lane");
        }
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3B_RELAY_RELEASE);
        if (control != nullptr &&
            eden_room_m3b_chair_stream_release_seal(it->second, control, SteadyMs(), frame.data()) == EDEN_DHT_OK) {
            outbox.push_back(std::move(frame));
            ++counters.relay_released;
            StopChairStream(far, nullptr);
            Trace("chair stream release sealed");
            return;
        }
        if (!retry || control == nullptr) {
            StopChairStream(far, nullptr);
            return;
        }
        chair_ending.insert(far);
    }

    /// One gameplay copy for `to` by the creator; false when the core seals nothing for this copy (its hold, or its
    /// allowance for this window): that copy goes on the direct lane and the detour stays. A lost carriage ends it
    /// through the core's stall (ChairStreamTurn), never a single refused copy.
    bool SendChairCopy(const MemberId& to, Pair& pair, std::span<const std::uint8_t> message, std::uint64_t now) {
        const auto it = chair_streams.find(to);
        if (it == chair_streams.end() || chair_ending.contains(to)) {
            return false;
        }
        std::size_t written = 0;
        if (eden_room_m3b_chair_stream_seal(it->second, pair.handle, control, message.data(), message.size(), now,
                                            chair_frame.data(), &written) != EDEN_DHT_OK ||
            written == 0 || written > chair_frame.size()) {
            return false;
        }
        if (!Relay(to, chair_frame.data(), written)) {
            return false; // the carrier refused it now: a stream datagram the game may lose; the handle stays
        }
        ++counters.stream_sent;
        ++counters.stream_sent_relay;
        ++pair.stream_sent;
        ++pair.stream_sent_relay;
        return true;
    }

    /// A carried STREAM frame from `from` on a held chair stream; true when it was one (opened or refused).
    bool OnChairStream(const MemberId& from, Pair& pair, std::span<const std::uint8_t> frame,
                       std::vector<std::vector<std::uint8_t>>& deliveries) {
        const auto it = chair_streams.find(from);
        if (it == chair_streams.end() || frame.size() <= 5 || frame[5] != StreamFrameKind) {
            return false;
        }
        std::array<std::uint8_t, 1024> plain{}; // the header's open output: uint8_t[1024]
        std::size_t written = 0;
        if (eden_room_m3b_chair_stream_open(it->second, pair.handle, control, frame.data(), frame.size(), SteadyMs(),
                                            plain.data(), &written) != EDEN_DHT_OK ||
            written > plain.size()) {
            ++counters.relay_rejected;
            return true;
        }
        // The pair's one stream sequence space: what the chair carried is accounted with the direct lane's frames.
        if (pair.stream_seen) {
            StreamAccepted(pair, 0);
        } else {
            ++pair.stream_carried_unseen;
        }
        if (written == 0) {
            return true; // the stream's own paced feedback
        }
        deliveries.emplace_back(plain.begin(), plain.begin() + static_cast<std::ptrdiff_t>(written));
        ++counters.stream_received;
        ++pair.stream_received;
        return true;
    }

    /// Each pass: the chair streams' paced feedback, when the core says one is due (a zero-length seal).
    void ChairStreamTurn(std::uint64_t now) {
        std::vector<MemberId> fars;
        for (const auto& [far, handle] : chair_streams) {
            fars.push_back(far);
        }
        for (const auto& far : fars) {
            const auto pair = pairs.find(far);
            if (pair == pairs.end() || RelayFenced()) {
                StopChairStream(far, pair == pairs.end() ? nullptr : "fenced");
                continue;
            }
            if (const auto draining = chair_draining.find(far); draining != chair_draining.end()) {
                // R1250 B: a draining return carries nothing of ours and seals nothing; it only opens the peer's
                // copies in flight until the drain ends.
                if (now >= draining->second) {
                    StopChairStream(far, nullptr);
                    ++counters.relay_returned;
                    Trace("chair stream returned: drain ended");
                }
                continue;
            }
            if (chair_ending.contains(far)) {
                EndChairStream(far, nullptr, true); // its release was not sealed yet
                continue;
            }
            // A lost carriage (the core's read of no stream progress on the chair route): the stream goes back to the
            // proved direct lane at once; never delayed by the per-pair switching limit.
            if (eden_room_m3b_chair_stream_stalled(chair_streams.at(far), now) != 0) {
                EndChairStream(far, "stalled", true);
                continue;
            }
            if (pair->second.ended) {
                // The pair fell back: a chair stream runs beside a direct pair only, and the core seals nothing on it.
                EndChairStream(far, "pair fell back", true);
                continue;
            }
            std::size_t written = 0;
            if (eden_room_m3b_chair_stream_seal(chair_streams.at(far), pair->second.handle, control, nullptr, 0, now,
                                                chair_frame.data(), &written) == EDEN_DHT_OK &&
                written != 0 && written <= chair_frame.size()) {
                (void)Relay(far, chair_frame.data(), written); // empty input: the paced stream feedback, when due
            }
        }
    }
#endif

    void OfferRouteReport(std::uint64_t now) {
        if (relay_consent == nullptr || control == nullptr || roster_count == 0 || failed || departing || returning || moved ||
            planned_live || PlannedFenced() || voter_key || !outbox.empty()) {
            return;
        }
#ifdef EDEN_P2P_ROOM_ROUTING
        // 0.3.2 (R1224): on a routing-capable control the report is v2: per roster member the live timing of the
        // direct leg, read from the core after this turn's gameplay ACKs (no probe of our own). In-room routing is
        // automatic, so the spare forwarding offered does not depend on the volunteer setting; the core clamps it.
        if (eden_room_m3b_relay_control_capable(control) != 0) {
            OfferRouteReportV2(now);
            return;
        }
#endif
        std::uint16_t rtt[8]{};
        for (std::size_t i = 0; i < roster_count; ++i) {
            MemberId id{};
            std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
            const auto it = pairs.find(id);
            if (id != self_id && it != pairs.end() && it->second.handle != nullptr) {
                rtt[i] = eden_room_m3b_relay_leg_rtt_ms(it->second.handle);
            }
        }
        const std::uint16_t spare = relay_source && relay_source() ? 0xFFFF : 0;
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3B_ROUTE_REPORT);
        // FFI batch 1 row 1: with this member's forwarder a non-zero spare means "willing" and the core reports the
        // forwarder's measured headroom (a null forwarder passes the product's value as before).
        if (eden_room_m3b_relay_report_seal(control, relay_consent, forwarder, rtt, spare, now, frame.data()) !=
            EDEN_DHT_OK) {
            return; // not due: unchanged, or inside the 2 s interval
        }
        // Sealed: it keeps its control order whatever the sink does (the core counts it as said).
        relay_report_queued = frame;
        outbox.push_back(std::move(frame));
        ++counters.route_reports;
    }

#ifdef EDEN_P2P_ROOM_ROUTING
    /// This member's live leg samples, one place per roster member (zero for itself and for a member without a live
    /// direct leg), their mean ACK delay and the newest sampled_at (0: none). Shared by every report this engine
    /// gives the core.
    struct LegSamples {
        eden_room_m3b_relay_leg_sample legs[8]{};
        std::uint16_t ack_delay = EDEN_ROOM_M3B_ACK_DELAY_UNKNOWN;
        std::uint64_t sampled_at = 0;
    };
    LegSamples SampleLegs(std::uint64_t now) {
        LegSamples out;
        std::uint32_t ack_delay_sum = 0;
        std::uint32_t ack_delay_count = 0;
        for (std::size_t i = 0; i < roster_count && i < 8; ++i) {
            MemberId id{};
            std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
            const auto it = pairs.find(id);
            if (id == self_id || it == pairs.end() || it->second.handle == nullptr) {
                continue;
            }
            NoteStreamSent(it->second);
            eden_room_m3b_relay_stream_timing sample{};
            if (eden_room_m3b_relay_stream_sample(it->second.handle, now, &sample) != EDEN_DHT_OK) {
                continue; // no live direct leg: the place stays zero ("no sample")
            }
            out.legs[i] = sample.leg;
            if (sample.mean_ack_delay_ms != EDEN_ROOM_M3B_ACK_DELAY_UNKNOWN) {
                ack_delay_sum += sample.mean_ack_delay_ms;
                ++ack_delay_count;
            }
            out.sampled_at = std::max(out.sampled_at, sample.sampled_at_ms);
        }
        if (ack_delay_count != 0) {
            out.ack_delay = static_cast<std::uint16_t>(ack_delay_sum / ack_delay_count);
        }
        return out;
    }

    /// Route report v2 (R1224, R1228): one leg sample per roster place (zeroed for ourselves and for a member without
    /// a live direct leg), the mean ACK delay of the sampled legs (so the chair compares like with like, R1224 change
    /// 4), and the local time of the newest gameplay observation. The core decides whether one is due.
    void OfferRouteReportV2(std::uint64_t now) {
        auto [legs, ack_delay, sampled_at] = SampleLegs(now);
        if (sampled_at == 0) {
            ++counters.route_unsampled;
        } else if (sampled_at > counters.route_sampled_at) {
            counters.route_sampled_moved = now;
        }
        counters.route_sampled_at = std::max(counters.route_sampled_at, sampled_at);
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3B_ROUTE_REPORT_V2);
        // FFI batch 1 row 2: the same, the forwarder's measured headroom instead of a fixed spare.
        if (eden_room_m3b_relay_report_v2_seal(control, relay_consent, forwarder, legs, 0xFFFF, ack_delay, sampled_at,
                                               now, frame.data()) != EDEN_DHT_OK) {
            ++counters.route_report_skips;
            return; // not due
        }
        relay_report_queued = frame;
        outbox.push_back(std::move(frame));
        ++counters.route_reports;
#ifdef EDEN_P2P_PLANNED_FIXTURES
        // Test builds only (Ruling 1263 B): the row this member handed the coordinator, in roster order
        // (srtt/rttvar/loss bp; "s" marks itself, "c" the creator), for the hub's route-step trace.
        std::string row = "route row report v2 sealed sample_age_ms=" +
                          (sampled_at == 0 ? std::string{"none"} : std::to_string(now - sampled_at)) +
                          " ack_delay=" + std::to_string(ack_delay);
        for (std::size_t i = 0; i < roster_count && i < 8; ++i) {
            const bool self = std::equal(self_id.begin(), self_id.end(), std::begin(roster.members[i]));
            const bool creator = std::equal(std::begin(roster.coordinator), std::end(roster.coordinator),
                                            std::begin(roster.members[i]));
            row += " " + std::to_string(i) + (self ? "s" : "") + (creator ? "c" : "") + "=" +
                   std::to_string(legs[i].srtt_ms) + "/" + std::to_string(legs[i].rttvar_ms) + "/" +
                   std::to_string(legs[i].loss_basis_points);
        }
        Trace(row);
#endif
    }
#endif

    // --- the coordinator's reachability collection, the member (R812 ii, R820; SSC S6c) ---------------------------
    //
    // Outside a hand-over, a collection (EDAE 9 on this member's control) is the coordinator asking for this member's
    // own pairs' direct evidence. The answer is the core's report (EDAE 10), sealed on the control and queued in
    // order behind anything older. Only the newest collection can still take a report, so an unsent earlier answer
    // is dropped for it: a blocked sink holds one answer, never one per superseded collection. No unsent report or
    // answer crosses a roster, consent or hand-over boundary (EDMI permits the sequence gap).

    /// Drop `queued` from the outbox if it is still unsent.
    void Unqueue(std::optional<std::vector<std::uint8_t>>& queued) {
        if (queued) {
            if (const auto it = std::find(outbox.begin(), outbox.end(), *queued); it != outbox.end()) {
                outbox.erase(it);
            }
            queued.reset();
        }
    }

    void DiscardRelayQueued() {
        Unqueue(relay_report_queued);
        Unqueue(relay_answer_queued);
    }

    void AnswerRelayCollection(std::span<const std::uint8_t> context) {
        if (control == nullptr || roster_count == 0 || failed || departing || returning || moved || planned_live ||
            PlannedFenced() || context.size() != EDEN_ROOM_M3B_COLLECTION_LEN) {
            Trace("collection ignored");
            return;
        }
        // Direct evidence from this member's pairs (at most seven), in no particular order.
        std::vector<const eden_room_m2_pair*> handles;
        for (const auto& [id, pair] : pairs) {
            if (pair.handle != nullptr && handles.size() < 7) {
                handles.push_back(pair.handle);
            }
        }
        std::array<std::uint8_t, EDEN_ROOM_M3B_REPORT_LEN> report{};
        std::uint8_t message[EDEN_ROOM_M3_AUTHORITY_MAX]{};
        std::vector<std::uint8_t> frame(EDEN_ROOM_M3_AUTHORITY_MAX + 32);
        std::size_t length = 0;
        std::size_t sealed = 0;
        const bool built = eden_room_m3b_collect_report(context.data(), &roster, self_id.data(),
                                                        handles.empty() ? nullptr : handles.data(), handles.size(),
                                                        SteadyMs(), report.data()) == EDEN_DHT_OK;
        const bool ok = built &&
                        eden_room_m3_authority_encode(EDEN_ROOM_M3B_REACHABILITY_REPORT, report.data(), report.size(),
                                                      message, &length) == EDEN_DHT_OK &&
                        eden_room_m3_control_seal(control, message, length, frame.data(), &sealed) == EDEN_DHT_OK;
        crypto_wipe(message, sizeof(message));
        if (!ok) {
            Trace(built ? "relay reachability report not sealed" : "relay reachability report not built");
            return;
        }
        frame.resize(sealed);
        Unqueue(relay_answer_queued);
        relay_answer_queued = frame;
        outbox.push_back(std::move(frame));
        ++counters.relay_answers;
        Flush();
    }
#endif

    void Flush() {
        if (voter_key) {
            return; // the voting key goes first
        }
        while (!outbox.empty() && sink.control) {
#ifdef EDEN_P2P_ROOM_RELAY
            // A local enqueue failure did not transmit anything. Discard superseded
            // intent before retry, including a revoked On. EDMI permits sequence gaps.
            if (relay_pending && (relay_pending->generation != roster.generation ||
                                  !relay_source || relay_source() != relay_pending->permit ||
                                  PlannedFenced())) {
                relay_pending.reset();
                outbox.pop_front();
                continue;
            }
#endif
            if (!sink.control(outbox.front())) {
                return; // offered again on the next pass
            }
#ifdef EDEN_P2P_ROOM_PLANNED
            planned_report_pending = false;
#endif
#ifdef EDEN_P2P_ROOM_RELAY
            if (relay_pending) {
                relay_on_for = relay_pending->permit ? std::optional{relay_pending->generation} : std::nullopt;
                relay_pending.reset();
            }
#endif
            outbox.pop_front();
        }
    }

    // --- voting key (planned hand-over) ----------------------------------------------------------------------------

    /// Enrolment in an unarmed room: one ephemeral voting key per visit, sealed once on this member's control and
    /// offered to the hub until its queue takes it. Nothing waits on it and a refusal never ends the visit.
    void OpenVoter() {
#ifdef EDEN_P2P_ROOM_M3
        eden_room_m3_voter_info info{};
        if (eden_room_m3_voter_open(grant.room, grant.member, &RoomAbi::OsEntropy, nullptr, &voter, &info) !=
                EDEN_DHT_OK ||
            voter == nullptr) {
            voter = nullptr;
            Trace("voter not opened; this member cannot take part in a hand-over");
            return;
        }
        crypto_wipe(&info, sizeof(info));
        std::array<std::uint8_t, EDEN_ROOM_M3_VOTER_KEY_LEN> frame{};
        if (eden_room_m3_seal_voter_key(control, voter, frame.data()) != EDEN_DHT_OK) {
            Trace("voting key not sealed");
            return;
        }
        voter_key = frame;
        OfferVoterKey();
#endif
    }

    void OfferVoterKey() {
        if (!voter_key || !sink.control) {
            return;
        }
        if (sink.control(std::span<const std::uint8_t>{voter_key->data(), voter_key->size()})) {
            voter_key.reset();
            voter_key_sent = true;
        }
    }

    void OnRoster(std::span<const std::uint8_t> frame) {
        eden_room_m2_roster_info opened{};
        if (eden_room_m2_open_roster(control, frame.data(), frame.size(), &opened) != EDEN_DHT_OK) {
            Trace("roster refused");
            return;
        }
        ApplyRoster(opened);
    }

    /// A new authenticated roster: the room's members and their order (a guest's from its control, the creator's
    /// from the hub). Members that left take their address, pair and routes with them.
    void ApplyRoster(const eden_room_m2_roster_info& opened) {
#ifdef EDEN_P2P_ROOM_PLANNED
        if (roster.generation != opened.generation && !PlannedFenced()) {
            ClearPlanned();
        }
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        if (roster.generation != opened.generation) {
            StopForwarder("roster"); // its grant left with the old pool
            ClearRelayConsent(); // a snapshot belongs to one roster; the new pool tells its own
            DiscardRelayQueued();
            DropRelayRoutes("roster"); // its grant left with the old pool; a surviving pair is never re-routed by it
        }
#endif
        const auto before = roster;
        roster = opened;
        roster_count = 0;
        while (roster_count < 8 && !std::all_of(std::begin(roster.members[roster_count]),
                                                std::end(roster.members[roster_count]),
                                                [](std::uint8_t b) { return b == 0; })) {
            ++roster_count;
        }
        // Who is not in the roster yet may be in the next one, which is on its way.
        for (const auto& member : before.members) {
            MemberId id{};
            std::copy(std::begin(member), std::end(member), id.begin());
            if (!Listed(id)) {
                early_frames.Left(id);
            }
        }
        // A member that left takes its address and its pair with it; the others keep theirs until the new map.
        std::erase_if(addresses, [this](const auto& entry) { return !Listed(entry.first); });
        std::size_t ordinal = 0;
        for (auto it = pairs.begin(); it != pairs.end();) {
            ++ordinal;
            if (Listed(it->first)) {
                ++it;
                continue;
            }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            if (stage) {
                if (stage->Retired()) {
                    stage->Removed(it->first); // its pairs are revoked in the retained set (SSC left)
                } else {
                    CancelStage("member left");
                }
            }
#endif
            TracePair(ordinal, it->second, "left");
#ifdef EDEN_P2P_ROOM_RELAY
            ForgetRelayMember(it->first);
#endif
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            // Ruling 856 c: an authenticated removal after the hand-over revokes the member in the carried set first,
            // so no next-term link of it outlives the removal (a recycled address then reaches nothing).
            if (retained_pairs != nullptr) {
                (void)eden_room_m3b_pairs_remove(retained_pairs, it->first.data());
            }
#endif
            carried_marks.erase(it->first);
            eden_room_m2_pair_stop(it->second.handle);
            it = pairs.erase(it);
        }
    }

    void OnIntroduction(std::span<const std::uint8_t> frame) {
        std::uint8_t challenge[16]{};
        if (!OsRandomBytes(challenge, sizeof(challenge))) {
            Trace("introduction: no randomness");
            return;
        }
        eden_room_m2_intro_info info{};
        eden_room_m2_pair* handle = nullptr;
        const auto opened_ms = SteadyMs();
        const auto rc = eden_room_m2_open_intro(control, frame.data(), frame.size(), opened_ms, challenge, &info,
                                                &handle);
        crypto_wipe(challenge, sizeof(challenge));
        if (rc != EDEN_DHT_OK || handle == nullptr) {
            Trace("introduction refused rc=" + std::to_string(rc));
            return;
        }
        AdoptPair(handle, info, opened_ms);
    }

    /// A pair session the core opened for this member from an introduction (`info`, wiped here): it replaces any
    /// older pair with the same member. Shared by every way an engine obtains its pair sessions.
    void AdoptPair(eden_room_m2_pair* handle, eden_room_m2_intro_info& info, std::uint64_t opened_ms) {
        MemberId other{};
        const bool first = std::equal(self_id.begin(), self_id.end(), info.members[0]);
        std::copy(std::begin(info.members[first ? 1 : 0]), std::end(info.members[first ? 1 : 0]), other.begin());
        // R1250 A: a pair with the creator. The guest's only candidate is its room connection's remote address (the
        // introduction carries none); the creator's own engine set the seat's observed address (AdoptOwnPair).
        const bool creator_link =
            creator_role || std::equal(other.begin(), other.end(), std::begin(roster.coordinator));
        if (creator_link && !creator_role) {
            info.candidates[0] = ToAbi(room);
            std::size_t given = 1;
#ifdef EDEN_P2P_MEMBER_ADMISSION
            if (admission && admission->Carried()) {
                // FFI-CHANGES-paths R6 (row 7 for the guest): this guest reached the room through a member or a
                // volunteer. Its creator pair's direct candidates are the creator's room endpoints from the record of
                // the room it joined, never `room` (its carrier's tuple). The existing offer/accept/acknowledge proves
                // one; none answering leaves the pair on the hub as before. None known: no candidate (today).
                given = 0;
                for (const auto& endpoint : admission->CreatorRoom()) {
                    if (given == std::size(info.candidates)) {
                        break;
                    }
                    info.candidates[given++] = ToAbi(endpoint);
                }
            }
#endif
            for (std::size_t i = given; i < std::size(info.candidates); ++i) {
                info.candidates[i] = {};
            }
        }
        if (const auto old = pairs.find(other); old != pairs.end()) {
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            if (stage) {
                // A staged pair is replaced: its drain cannot finish. Before Retire the stage is cancelled; after it
                // the pair is revoked in the retained set.
                if (stage->Retired()) {
                    stage->Removed(other);
                } else {
                    CancelStage("pair replaced");
                }
            }
#endif
            if (const auto mark = carried_marks.find(other); mark != carried_marks.end()) {
                // The carried pair as it is when the successor's introduction replaces it: equality with the pair kept
                // at PrepareReturn only (no IDs or serials).
                Trace(std::string{"carried pair replaced by its introduction same_instance="} +
                      (old->second.instance == mark->second.first ? "1" : "0") +
                      " same_incarnation=" + (old->second.incarnation == mark->second.second ? "1" : "0") +
                      " retained=" + (old->second.retained ? "1" : "0"));
                carried_marks.erase(mark);
            }
            TracePair(static_cast<std::size_t>(std::distance(pairs.begin(), old)) + 1, old->second, "replaced");
#ifdef EDEN_P2P_ROOM_RELAY
            ForgetRelayMember(other);
#endif
            eden_room_m2_pair_stop(old->second.handle);
            pairs.erase(old);
        }
        Pair pair;
        pair.handle = handle;
        pair.instance = ++pair_instances;
        std::copy(std::begin(info.pair), std::end(info.pair), pair.introduction_id.begin());
        // The core wrote lifetime_ms = the introduction's until_ms - opened_ms: the RouteProof deadline it keeps.
        pair.proof_until_ms = opened_ms + info.lifetime_ms;
        std::copy(std::begin(info.candidates), std::end(info.candidates), pair.candidates.begin());
        pair.creator_link = creator_link;
        crypto_wipe(&info, sizeof(info));
        pairs.emplace(other, pair);
    }

    // --- pair traffic --------------------------------------------------------------------------------------------

    void Send(const MemberId& other, Pair& pair, std::span<const std::uint8_t> message) {
        std::array<std::uint8_t, FrameMax> frame{};
        eden_room_m2_result result{};
        if (pair.relay_blocked) {
            DrainRelay(other, pair);
            if (pair.relay_blocked) {
                ++counters.refused;
                return;
            }
        }
#ifdef EDEN_P2P_ROOM_RELAY
        // On the hub path with a proved relay route: the relay before the hub (direct, relay, hub).
        if (const auto carried = SendByRelay(other, pair, message)) {
            if (!*carried) {
                ++counters.refused;
            }
            return;
        }
#endif
        // Sampled before the seal: a first frame after idle starts the stall clock.
        const bool was_waiting = eden_room_m2_awaiting_delivery(pair.handle) != 0;
        auto rc = eden_room_m2_seal_data(pair.handle, message.data(), message.size(), frame.data(),
                                         message.size() + EDEN_ROOM_M2_PAIR_OVERHEAD, &result);
#ifdef EDEN_P2P_ROOM_STREAM
        if (rc == EDEN_ROOM_M2_RELAY_REQUIRED && pair.direct && !pair.ended) {
            // R1004 B (R1003 B4 changed): with eight unacknowledged on a direct path, the ninth and later one-to-one
            // packets go sealed on the pair's stream lane, straight and once, with no order promise; the path stays
            // direct. When the lane seals nothing (hold, stall, over 1,016 bytes) the packet is dropped and counted,
            // as a UDP packet may be: no fallback and no plain copy.
            eden_room_m2_result streamed{};
            NoteStreamSent(pair); // the previous frame's send, before this seal
            if (message.size() <= StreamPayloadMax &&
                eden_room_m3b_pair_stream_seal(pair.handle, message.data(), message.size(), frame.data(), frame.size(),
                                               &streamed, SteadyMs()) == EDEN_DHT_OK &&
                streamed.kind == 1 && streamed.bytes != 0 && streamed.bytes <= frame.size()) {
                StreamDatagram(FromAbi(streamed.endpoint), frame.data(), streamed.bytes, pair);
                ++counters.window_streamed;
                ++pair.window_streamed;
            } else {
                ++counters.window_dropped;
                ++pair.window_dropped;
            }
            return;
        }
#endif
        if (rc == EDEN_ROOM_M2_RELAY_REQUIRED) {
            Fallback(other, pair, "window");
            if (pair.relay_blocked) {
                ++counters.refused; // queue failure ends the visit, never bypass the unsent head
                return;
            }
            rc = eden_room_m2_seal_data(pair.handle, message.data(), message.size(), frame.data(),
                                        message.size() + EDEN_ROOM_M2_PAIR_OVERHEAD, &result);
        }
        if (rc != EDEN_DHT_OK) {
            ++counters.refused;
            Trace("seal refused rc=" + std::to_string(rc));
            return;
        }
        if (result.kind == 1) {
            if (!was_waiting && pair.strikes == 0) {
                pair.progress_ms = SteadyMs();
                pair.stall_seen = false;
            } else if (pair.strikes != 0 && pair.straight_ms == 0) {
                pair.straight_ms = SteadyMs(); // R1003 B2: this frame goes only straight, after the hold
                pair.stall_seen = false;
            }
            Datagram(FromAbi(result.endpoint), frame.data(), result.bytes, &pair);
            ++counters.sent_direct;
            ++pair.sent_direct;
            if (pair.unacked.size() == timing.direct_window) {
                pair.unacked.pop_front(); // unreachable while the core keeps its window: never more than it retains
            }
            pair.unacked.emplace_back(frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(result.bytes));
        } else if (CarryFallback(other, frame.data(), result.bytes)) {
            ++counters.sent_hub;
            ++pair.sent_hub;
        } else {
            ++counters.refused;
            Trace("hub frame not queued");
        }
    }

#ifdef EDEN_P2P_ROOM_STREAM
    /// One addressed copy for `to` (a broadcast's copy, or R1248 a one-to-one packet) by the route that carries the
    /// pair's stream: the creator's chair stream when `chair` (R1234), else the carrying leg `leg` of the pair's route
    /// (R1006 A2; a room route's detour, or a stranded pair's volunteer), each sealed end to end for the far member.
    /// True when it was sent that way (once, counted). False when nothing was sent: no such route, or the route sealed
    /// nothing for this copy (the creator's hold or allowance, the sender's allowance, a route that just ended); then
    /// `try_direct` says whether the pair's own direct lane may take it (false only for a pair on the hub path).
    bool SendRouteCopy(const MemberId& to, Pair& pair, Pair* leg, bool chair, std::span<const std::uint8_t> copy,
                       std::uint64_t now, bool& try_direct) {
        try_direct = true;
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        if (chair && SendChairCopy(to, pair, copy, now)) {
            return true; // a copy the creator seals nothing for goes the caller's way
        }
#else
        (void)chair;
#endif
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        const RelayRoute* via = leg != nullptr ? RouteOf(to) : nullptr;
        if (via != nullptr) {
            // R1006 A2: sealed end to end for the far member, wrapped for the one hop; the core's sender allowance and
            // hold may give nothing, and then the copy takes the hub (a stranded pair) or, on a 0.3.2 detour, the
            // pair's still-proved direct lane.
            const auto state = RelayState();
            const auto budget = eden_room_m3b_relay_stream_budget_dropped(via->path);
            eden_room_m3b_relay_output out{};
            if (eden_room_m3b_relay_stream_seal(via->path, pair.handle, leg->handle, &state, copy.data(), copy.size(),
                                                now, relay_outer.data(), &out) == EDEN_DHT_OK &&
                out.size != 0 && out.size <= relay_outer.size()) {
                if (!RelayDatagram(out.endpoint, relay_outer.data(), out.size)) {
                    ++counters.stream_relay_refused; // sent once: a refused copy is lost, never resent
                }
                ++counters.stream_sent;
                ++counters.stream_sent_relay;
                ++pair.stream_sent;
                ++pair.stream_sent_relay;
                return true;
            }
            if (eden_room_m3b_relay_stream_budget_dropped(via->path) != budget) {
                ++counters.stream_budget_hub; // the allowance, apart from a hold
            }
            try_direct = !OnHubPath(pair);
        }
#else
        (void)leg;
#endif
        (void)now;
        return false;
    }

#if defined(EDEN_P2P_ROOM_ROUTING)
    /// R1248: a one-to-one packet to a member whose direct pair a detour carries (a room route's carrier, or the
    /// creator's chair stream) goes the way that member's broadcast copies go, by the same helper: sealed on the
    /// pair's stream lane, once, with no order promise (as R1004 B). False when no detour carries this pair now, the
    /// packet is over the stream payload, or the detour seals nothing for it: then nothing was sent and the caller's
    /// path (Send) runs unchanged, never both. A pair on the hub path (stranded, a volunteer's route) and a draining
    /// pair keep today's code; frames already on the reliable lane finish there.
    bool SendOnDetour(const MemberId& to, Pair& pair, std::span<const std::uint8_t> message) {
        if (message.size() > StreamPayloadMax || !pair.direct || pair.ended || pair.relay_blocked || OnHubPath(pair)) {
            return false;
        }
        bool chair = false;
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        chair = ChairCarries(to); // as RouteBroadcast's candidate for a direct pair
#endif
        Pair* leg = nullptr;
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
        if (const RelayRoute* route = RouteOf(to); route != nullptr && route->room) {
            leg = RelayCarrying(to, pair, true); // as RouteBroadcast's detour candidate
        }
#endif
        if (!chair && leg == nullptr) {
            return false;
        }
        bool try_direct = true;
        if (!SendRouteCopy(to, pair, leg, chair, message, SteadyMs(), try_direct)) {
            return false;
        }
        ++counters.unicast_detoured;
        return true;
    }
#endif

    /// R1002 C1/C2: one game broadcast as one addressed copy per other member, each by exactly one route, or false
    /// for the one room broadcast (nothing was sent then). On the sending thread under the engine lock, as Route:
    /// every call below only queues (the socket and ENet sends run on the member's loop, outside this lock).
    bool RouteBroadcast(std::span<const std::uint8_t> message) {
        std::lock_guard lock{mutex};
        if (departing || failed || !Seated() || roster_count == 0) {
            return false;
        }
        const auto single = [this] {
            ++counters.single_broadcasts;
            return false;
        };
        if ((std::equal(self_id.begin(), self_id.end(), std::begin(roster.coordinator)) && !creator_role) || !sink.room ||
            !sink.datagram || message.size() > StreamPayloadMax || !AddressOf(self_id)) {
            return single(); // the creator as sender is unchanged (C3); an oversized packet stays whole (C2)
        }
        // Every other member on the roster, each with its mapped room address: all or none (C2).
        stream_to.clear();
        for (std::size_t i = 0; i < roster_count; ++i) {
            MemberId id{};
            std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
            if (id == self_id) {
                continue;
            }
            const auto address = AddressOf(id);
            if (!address) {
                return single();
            }
            stream_to.push_back({id, *address, nullptr, {}});
        }
        if (stream_to.empty()) {
            return single();
        }
        // The copy: the same proxy packet, its destination the member's room address, the broadcast flag clear.
        std::array<std::uint8_t, StreamPayloadMax> copy{};
        std::copy(message.begin(), message.end(), copy.begin());
        copy[ProxyBroadcast] = 0;
        const auto address_copy = [&copy](const std::array<std::uint8_t, 4>& to) {
            std::copy(to.begin(), to.end(), copy.begin() + ProxyRemoteIp);
        };
        const auto addressed = [&] { return std::span<const std::uint8_t>{copy.data(), message.size()}; };
        if (stream_frames.size() < stream_to.size()) {
            stream_frames.resize(stream_to.size());
        }
        // The direct candidates: a pair whose outgoing direct path is active (the creator never is one). No pair
        // direct: the one room broadcast (C2).
        std::size_t candidates = 0;
        for (auto& to : stream_to) {
            const auto it = pairs.find(to.id);
            const bool creator = std::equal(to.id.begin(), to.id.end(), std::begin(roster.coordinator));
            // R1250 A: the creator is a candidate once it is a pair member (its pair with this guest is direct).
            const bool member = it != pairs.end() && (!creator || it->second.creator_link);
            to.pair = member && (it->second.direct || it->second.recovery.activated)
                          ? &it->second
                          : nullptr;
            to.leg = nullptr;
            to.chair = false;
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
            // R1234: a direct pair whose stream the creator carries (the chair grant chose it).
            to.chair = to.pair != nullptr && ChairCarries(to.id);
#endif
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
            // R1006 A2: otherwise the pair's existing volunteer route, when it is proved, carrying and not fenced.
            // 0.3.2: a room route (a detour) takes the copy even while the pair is direct.
            bool detour = false;
#ifdef EDEN_P2P_ROOM_ROUTING
            if (const RelayRoute* route = RouteOf(to.id)) {
                detour = route->room;
            }
#endif
            if ((to.pair == nullptr || detour) && member) {
                if (Pair* leg = RelayCarrying(to.id, it->second, true)) {
                    to.pair = &it->second;
                    to.leg = leg;
                }
            }
#endif
            candidates += to.pair != nullptr ? 1 : 0;
        }
        if (candidates == 0) {
            return single();
        }
        // R1005 A: the hub part first, all or none, under the member's send-list lock and only while the list stays
        // at its half mark; refused, the whole frame is the one room broadcast and nothing is sealed.
        std::size_t hub = 0;
        for (const auto& to : stream_to) {
            if (to.pair == nullptr) {
                address_copy(to.address);
                if (stream_hub.size() <= hub) {
                    stream_hub.emplace_back();
                }
                stream_hub[hub++].assign(copy.begin(), copy.begin() + static_cast<std::ptrdiff_t>(message.size()));
            }
        }
        // The half mark is tested for one copy per other member, the worst case (every candidate may come back
        // unsealed), before anything is queued or sealed (review 22:07Z item 2).
        if (!sink.room(std::span<const std::vector<std::uint8_t>>{stream_hub.data(), hub}, stream_to.size())) {
            ++counters.single_for_reserve;
            if (!reserve_traced) {
                reserve_traced = true;
                Trace("stream frame kept whole: the send list is at its half mark");
            }
            return single();
        }
        reserve_traced = false;
        for (const auto& to : stream_to) {
            if (to.pair == nullptr) {
                ++counters.hub_copies;
                if (const auto it = pairs.find(to.id); it != pairs.end()) {
                    ++it->second.hub_copies;
                }
            }
        }
        // Then the seals: the core seals only on a committed outgoing direct path, never on a relay or the hub. A
        // candidate it does not seal (a hold, or a path that just ended) gets its plain hub copy (mandatory, as the
        // broadcast this frame replaces): exactly one copy each, never none.
        const auto now = SteadyMs();
        for (std::size_t r = 0; r < stream_to.size(); ++r) {
            auto& to = stream_to[r];
            if (to.pair == nullptr) {
                continue;
            }
            address_copy(to.address);
            bool try_direct = true;
            if (SendRouteCopy(to.id, *to.pair, to.leg, to.chair, addressed(), now, try_direct)) {
                continue; // carried by the creator or the route's carrier
            }
            if (try_direct) {
                NoteStreamSent(*to.pair); // the previous frame's send, before this seal
            }
            if (try_direct &&
                eden_room_m3b_pair_stream_seal(to.pair->handle, copy.data(), message.size(), stream_frames[r].data(),
                                               stream_frames[r].size(), &to.sealed, now) == EDEN_DHT_OK &&
                to.sealed.kind == 1 && to.sealed.bytes != 0 && to.sealed.bytes <= stream_frames[r].size()) {
                // Sent once: a copy the socket refuses is lost like any stream datagram (never resent on the hub).
                // 0.3.2: the socket send happens later on the room loop's thread; it stamps the send there and the
                // core gets the note before this pair's next seal (StreamDatagram, NoteStreamSent).
                StreamDatagram(FromAbi(to.sealed.endpoint), stream_frames[r].data(), to.sealed.bytes, *to.pair);
                ++counters.stream_sent;
                ++to.pair->stream_sent;
                continue;
            }
            const std::vector<std::uint8_t> late(addressed().begin(), addressed().end());
            if (sink.room(std::span<const std::vector<std::uint8_t>>{&late, 1}, 0)) { // within the reserve tested
                ++counters.hub_copies;
                ++to.pair->hub_copies;
            }
        }
        return true;
    }

    /// One accepted frame of the pair's stream in its current term (C6): missing = highest accepted sequence - frames
    /// accepted, never below zero. `sequence` 0: a frame whose sequence the opener does not give (one the creator's
    /// chair carried); it shares the pair's one sequence space, so it counts as accepted, and a later direct frame's
    /// higher sequence then shows no gap for it.
    void StreamAccepted(Pair& pair, std::uint64_t sequence) {
        ++pair.stream_accepted;
        pair.stream_high = std::max(pair.stream_high, sequence);
        const std::uint64_t now_missing =
            pair.stream_high > pair.stream_accepted ? pair.stream_high - pair.stream_accepted : 0;
        // The running sums move by this term's change (modular, as before; they never go below zero overall).
        pair.stream_missing = pair.stream_missing + now_missing - pair.stream_missing_now;
        counters.stream_missing = counters.stream_missing + now_missing - pair.stream_missing_now;
        pair.stream_missing_now = now_missing;
    }

    /// R1002 C5/C6: a stream frame the core opened from the pair's proved tuple (result kind 7).
    void OnStream(const MemberId& from, Pair& pair, const eden_room_m2_result& result,
                  std::span<const std::uint8_t> plain, std::vector<std::vector<std::uint8_t>>& deliveries) {
        // C6 as the review defines it (21:39Z item 14): missing = highest accepted sequence - frames accepted, per
        // term, summed; bare acknowledgements share the sequence and count as accepted; a late frame lowers it.
        if (pair.stream_seen && result.incarnation < pair.stream_term) {
            // Terms only rise. A frame of an older term (both open in the gap after a verified Retire) filled a gap
            // of that term: late, and one fewer missing; the current term's figures stay (review 22:07Z item 3).
            if (pair.stream_missing != 0) {
                --pair.stream_missing;
            }
            if (counters.stream_missing != 0) {
                --counters.stream_missing;
            }
            if (result.bytes != 0) {
                ++pair.stream_late;
                ++counters.stream_late;
            }
        } else {
            if (!pair.stream_seen || result.incarnation > pair.stream_term) {
                // A new term: new keys, its sequence starts at 1. Frames the chair carried before the first term was
                // seen here belong to it (the chair opens no term); a later term starts empty.
                pair.stream_accepted = pair.stream_seen ? 0 : std::exchange(pair.stream_carried_unseen, 0);
                pair.stream_seen = true;
                pair.stream_term = result.incarnation;
                pair.stream_high = 0;
                pair.stream_missing_now = 0;
            }
            const bool late = result.first_sequence < pair.stream_high;
            StreamAccepted(pair, result.first_sequence);
            if (late && result.bytes != 0) {
                ++pair.stream_late;
                ++counters.stream_late;
            }
        }
        if (result.bytes == 0) {
            return; // feedback only: the core took it, no game wake
        }
        const auto message = plain.first(result.bytes);
        const auto address = AddressOf(from);
        const auto mine = AddressOf(self_id);
        // An addressed copy from the pair's member as mapped, to this member (C5).
        if (!IsUnicastMessage(message) || !address || !mine ||
            !std::equal(address->begin(), address->end(), message.begin() + ProxyLocalIp) ||
            !std::equal(mine->begin(), mine->end(), message.begin() + ProxyRemoteIp)) {
            ++counters.refused;
            return;
        }
        // R1004 C: delivered as the addressed packet it is (the flag clear), like a hub copy; a receiver cannot tell
        // a hub copy from a one-to-one packet, so the socket's broadcast option applies to neither route.
        deliveries.emplace_back(message.begin(), message.end());
        ++counters.stream_received;
        ++pair.stream_received;
    }
#endif

    /// The hub carrier of a pair's data frames while its direct path is not active: frames sealed for the hub, and the
    /// retained frames a fallback or a lost relay route puts back on it. A proved relay route carries the pair's new
    /// frames ahead of it (SendByRelay); the hub stays the last resort. Control frames (offer, accept, fallback) never
    /// go through here.
    bool CarryFallback(const MemberId& other, const std::uint8_t* frame, std::size_t size) {
        return Relay(other, frame, size);
    }

    /// True when the core wrote an offer (queued or not: it keeps that one as pending until its route fails).
    bool Offer(const MemberId& other, Pair& pair) {
        std::uint8_t offer[512];
        const auto n = eden_room_m2_switch(pair.handle, 0, 0, 0, offer, sizeof(offer));
        if (n != 0 && !Relay(other, offer, n)) {
            Trace("offer not queued");
        }
        return n != 0;
    }

    /// Ends the direct path: tells the peer, then queues every unacknowledged frame on the hub in order. A pair that
    /// already fell back and told its peer is not told again: a second control would end the recovery under way.
    void Fallback(const MemberId& other, Pair& pair, const char* why) {
        Unstrike(pair); // the core's drain below carries every unacknowledged frame now
        if (pair.ended && pair.fallback_told && !pair.recovery.activated && !pair.recovery.accepted) {
            DrainRelay(other, pair);
            return;
        }
        std::uint8_t control_frame[512];
        const auto n = eden_room_m2_switch(pair.handle, 2, 0, 0, control_frame, sizeof(control_frame));
        if (n != 0 && !Relay(other, control_frame, n)) {
            Trace("fallback control not queued");
        } else if (n != 0) {
            pair.fallback_told = true;
        }
        DrainRelay(other, pair);
        pair.direct = false;
        pair.recovery = {};
        pair.early_offer.reset();
        if (!pair.ended) {
            pair.ended = true;
            ++counters.fallbacks;
            Trace(std::string{"fallback "} + why);
        }
    }

    void DrainRelay(const MemberId& other, Pair& pair) {
        std::array<std::uint8_t, FrameMax> frame{};
        eden_room_m2_result result{};
        while (eden_room_m2_relay_peek(pair.handle, frame.data(), frame.size(), &result) == EDEN_DHT_OK) {
            if (!CarryFallback(other, frame.data(), result.bytes)) {
                pair.relay_blocked = true; // reported queued only once it is; retried from this frame
                return;
            }
            if (eden_room_m2_relay_queued(pair.handle, result.first_sequence) != EDEN_DHT_OK) {
                break;
            }
            ++counters.sent_hub;
            ++pair.sent_hub;
        }
        pair.relay_blocked = false;
    }

    // --- the direct-path hold (R828 item 1a, mirrored from SSC 1732284) ------------------------------------------
    //
    // The first ACK timeout of a direct path does not end it: the frames it still waits for go once more, the same
    // sealed bytes, on the hub, oldest first, and the route stays direct. Only an acknowledgement past what the hub
    // also carried, or a repeat at the full copied prefix (a duplicate or gap), is
    // evidence that the direct path delivers and clears the strike: data the peer sends direct is not, since it
    // says nothing of this direction. A second consecutive timeout falls back exactly as before. A copy can never
    // be delivered twice or out of order: the receiver takes only the next sequence after its contiguous watermark
    // (pair_delivery.rs receive) and acknowledges a duplicate without data. Its cost: at most direct_window copies
    // per timeout, and one hold between two fallbacks or two pieces of evidence.
    //
    // Ruling 1003 B2/B3 (loss and delay must not end a healthy path): the second strike needs a frame that went ONLY
    // straight, sent after the hold, and itself unanswered for the ACK wait (`straight_ms`); with nothing of the kind
    // outstanding the timer stops and the strike stays until the next straight frame decides. Stream progress since
    // the wait began (the core's stream_last_progress) is evidence for the pair and clears the strike too.

    static std::uint64_t SequenceOf(const std::vector<std::uint8_t>& frame) {
        std::uint64_t value = 0;
        for (std::size_t i = 24; i < 32 && i < frame.size(); ++i) { // EDMT 2: sequence (BE64) in the clear header
            value = (value << 8) | frame[i];
        }
        return value;
    }

    static void Unstrike(Pair& pair) {
        pair.strikes = 0;
        pair.hedged = 0;
        pair.straight_ms = 0;
        pair.unacked.clear();
    }

    /// The first ACK timeout: copy every frame past the watermark on the hub, stopping at the first the hub queue
    /// refuses (the core still retains it for the fallback). The second strike waits for a straight-only frame (B2).
    void Hold(const MemberId& other, Pair& pair) {
        ++pair.strikes;
        // A round copies only what no earlier round of this return to direct carried (review of R1003, b): the hub
        // is ordered and reliable, a second copy buys nothing.
        const auto carried = std::max(pair.hedged, pair.watermark);
        pair.hedged = carried;
        pair.straight_ms = 0;
        pair.hold_ms = SteadyMs();
        pair.stall_seen = false;
        std::size_t copied = 0;
        for (const auto& copy : pair.unacked) {
            if (SequenceOf(copy) <= carried) {
                continue;
            }
            if (!CarryFallback(other, copy.data(), copy.size())) {
                break;
            }
            pair.hedged = SequenceOf(copy);
            ++copied;
        }
        ++counters.holds;
        counters.sent_hold += copied;
        Trace("hold ack timeout copies=" + std::to_string(copied));
    }

#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    /// During a hand-over's drain: what went direct and is unacknowledged also goes on the hub, once, in order.
    /// Nothing new is sealed then, so a frame that was lost would be missing for good, and the drain, which ends with
    /// the last frame, would never end. The route stays and no strike counts. What the hub refuses is tried again.
    void DrainRest(const MemberId& other, Pair& pair, std::uint64_t now) {
        if (!pair.direct || eden_room_m2_awaiting_delivery(pair.handle) == 0) {
            pair.drain_ms = 0;
            return;
        }
        if (pair.drain_ms == 0) {
            pair.drain_ms = now;
        }
        if (now - pair.drain_ms < timing.ack_wait_ms) {
            return;
        }
        pair.drain_ms = now;
        std::size_t copied = 0;
        for (const auto& copy : pair.unacked) {
            if (SequenceOf(copy) <= std::max(pair.drain_sent, pair.watermark)) {
                continue;
            }
            if (!CarryFallback(other, copy.data(), copy.size())) {
                break;
            }
            pair.drain_sent = SequenceOf(copy);
            ++copied;
        }
        if (copied != 0) {
            counters.sent_hold += copied;
            Trace("drain ack timeout copies=" + std::to_string(copied));
        }
    }
#endif

    /// Whether `pair` is the number of the pair that this member has with `from` now.
    bool KnowsPair(const MemberId& from, const MemberId& pair) const {
        const auto it = pairs.find(from);
        return it != pairs.end() && it->second.introduction_id == pair;
    }

    /// A game packet through the host on a pair it has yet to introduce to this member waits for the introduction,
    /// which comes on the other ENet channel. Whether it does; what does not fit is dropped as ever.
    bool KeepEarly(const MemberId& from, std::span<const std::uint8_t> frame) {
        if (creator_role || failed || frame.size() > FrameMax) {
            return false; // the creator has its end of a pair before the member does
        }
        const auto pair = EarlyFrames::PairOf(frame);
        return pair && (!KnowsPair(from, *pair) || early_frames.Holds(from, *pair)) && early_frames.Keep(from, frame, SteadyMs());
    }

    /// Opens what waited for an introduction that is there now, in order, like fresh frames.
    void OpenEarly(std::vector<std::vector<std::uint8_t>>& deliveries) {
        std::size_t count = 0;
        while (const auto next = early_frames.Next(
                   [this](const MemberId& from, const MemberId& pair) { return KnowsPair(from, pair); })) {
            OnPairFrame(next->member, nullptr, next->bytes, deliveries);
            ++count;
        }
        if (count != 0) {
            Trace("pair: " + std::to_string(count) + " packets came before the introduction");
        }
    }

    /// A pair frame from the hub (direct == nullptr) or from the proved direct tuple.
    void OnPairFrame(const MemberId& from, const Endpoint* direct, std::span<const std::uint8_t> frame,
                     std::vector<std::vector<std::uint8_t>>& deliveries) {
        const auto it = pairs.find(from);
        if (it == pairs.end() || frame.size() > FrameMax || !StartsWith(frame, "EDMT\x02")) { // pair frame v2 (M3b adapter 4ba9a9e)
            return;
        }
        auto& pair = it->second;
        NoteStreamSent(pair); // before the peer's feedback for that frame can open
        if (!direct && !pair.route && !pair.ended && frame.size() == EDEN_ROOM_M2_PAIR_OVERHEAD + 16 &&
            frame[5] == 2) {
            auto& pending = pair.early_offer.emplace();
            std::copy(frame.begin(), frame.end(), pending.begin());
            return;
        }
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        if (direct == nullptr && OnChairStream(from, pair, frame, deliveries)) {
            return; // a chair detour's carried STREAM copy or its feedback (R1234)
        }
#endif
#ifdef EDEN_P2P_ROOM_STREAM
        // The stream lane has its own feedback (stream_ack); it owes no delivery acknowledgement of the data lane.
        if (frame.size() > 5 && frame[5] != StreamFrameKind)
#endif
        pair.ack_due = true; // also after a duplicate or a gap, which the adapter acknowledges without data
        std::array<std::uint8_t, PayloadMax> plain{};
        eden_room_m2_result result{};
        eden_dht_endpoint source{};
        if (direct != nullptr) {
            source = ToAbi(*direct);
        }
#ifdef EDEN_P2P_ROOM_RECOVERY
        const auto opened = eden_room_m3b_open_pair_packet(pair.handle, direct != nullptr ? &source : nullptr,
                                                          frame.data(), frame.size(), plain.data(), plain.size(),
                                                          &result, SteadyMs());
#else
        const auto opened = eden_room_m2_open_packet(pair.handle, direct != nullptr ? &source : nullptr,
                                                    frame.data(), frame.size(), plain.data(), plain.size(), &result);
#endif
        if (opened != EDEN_DHT_OK) {
#ifdef EDEN_P2P_ROOM_RECOVERY
            // The peer's offer for the returning route can pass its last recovery flight on the hub. The core
            // refuses it until this end has proved the route and keeps no copy: hold one and retry it on the next
            // recovery progress (RecoveryStep).
            if (!direct && pair.ended && frame.size() == EDEN_ROOM_M2_PAIR_OVERHEAD + 16 && frame[5] == 2) {
                auto& pending = pair.early_offer.emplace();
                std::copy(frame.begin(), frame.end(), pending.begin());
            }
#endif
            return;
        }
        const auto now = SteadyMs();
        switch (result.kind) {
        case 1: { // data: one room message from this member
            const std::span<const std::uint8_t> message{plain.data(), result.bytes};
            const auto address = AddressOf(from);
            const auto mine = AddressOf(self_id);
            // From the pair's member as mapped, to this member, unicast.
            if (!IsUnicastMessage(message) || !address || !mine ||
                !std::equal(address->begin(), address->end(), message.begin() + ProxyLocalIp) ||
                !std::equal(mine->begin(), mine->end(), message.begin() + ProxyRemoteIp)) {
                ++counters.refused;
                break;
            }
            // The old ACCEPT could be in flight at install. Only new-term data proves the peer
            // has installed too. The core still rejects a pending or already active cutover.
            if (std::exchange(pair.offer_after_install, false) && pair.route && !pair.ended && !pair.direct) {
                Offer(from, pair);
            }
            deliveries.emplace_back(message.begin(), message.end());
            ++counters.delivered;
            ++pair.delivered;
            if (direct != nullptr) {
                ++pair.delivered_direct;
            }
            if (pair.last_delivery_ms != 0) {
                pair.max_gap_ms = std::max(pair.max_gap_ms, now - pair.last_delivery_ms);
            }
            pair.last_delivery_ms = now;
            break;
        }
        case 2: { // the peer offers its direct path: accept on the hub
            std::uint8_t reply[512];
            const auto n = eden_room_m2_switch(pair.handle, 1, result.incarnation, result.first_sequence, reply,
                                               sizeof(reply));
            Relay(from, reply, n);
            if (n != 0) {
                pair.incarnation = result.incarnation;
            }
            if (pair.offer_deferred) {
                pair.offer_deferred = false; // the peer has proved the route: our offer can no longer arrive early
                Offer(from, pair);
            }
#ifdef EDEN_P2P_ROOM_RECOVERY
            if (pair.ended && n != 0) {
                pair.recovery.accepted = true; // the core sealed the accept: the peer's frames may come direct
                RecoveryStep(from, pair, deliveries, false);
                RecoveryComplete(pair);
            }
#endif
            break;
        }
        case 3: // our offer was accepted: our next frames go direct
#ifdef EDEN_P2P_ROOM_RECOVERY
            if (pair.ended) {
                pair.progress_ms = now;
                pair.stall_seen = false;
                pair.recovery.activated = true; // a returning route: the fallback ends with the peer's side too
#ifdef EDEN_P2P_ROOM_RELAY
                // A fallback can also precede the next RelayTurn. Preserve the prefix immediately.
                if (RelayRoute* route = RouteOf(from); route != nullptr && route->waiting) {
                    route->waiting.reset();
                    eden_room_m3b_relay_lost(pair.handle);
                }
#endif
                RecoveryComplete(pair);
                break;
            }
#endif
            pair.direct = true;
            NoteCreatorDirect(pair);
            pair.progress_ms = now;
            pair.stall_seen = false;
            ++counters.direct;
            break;
        case 4: // the peer fell back: so do we, and our unacknowledged frames follow on the hub
            pair.direct = false;
            Unstrike(pair);
            DrainRelay(from, pair);
            pair.recovery = {}; // a recovery under way ended with the peer's route
            pair.early_offer.reset();
            pair.fallback_told = true; // the peer knows
            if (!pair.ended) {
                pair.ended = true;
                ++counters.fallbacks;
            }
            break;
        case 5: // only a strictly higher watermark is progress; an equal (repeated) one is evidence, not progress
            if (result.first_sequence > pair.watermark) {
                pair.watermark = result.first_sequence;
                while (!pair.unacked.empty() && SequenceOf(pair.unacked.front()) <= pair.watermark) {
                    pair.unacked.pop_front();
                }
                if (pair.watermark > pair.hedged) {
                    pair.strikes = 0; // past what the hub also carried: the direct path delivered (R828 item 1a)
                    pair.straight_ms = 0;
                }
                // A hub-only ACK retires copies but cannot move the second deadline,
                // even if it empties the window and no new game data follows.
                if (pair.strikes == 0) {
                    pair.progress_ms = now;
                    pair.stall_seen = false;
                }
            } else if (pair.strikes != 0 && result.first_sequence == pair.watermark &&
                       pair.watermark == pair.hedged) {
                pair.strikes = 0; // the peer acknowledged a duplicate or a gap: our direct frames reach it
                pair.straight_ms = 0;
            }
            break;
#ifdef EDEN_P2P_ROOM_M3
        case 6: // authority data between the guests that stay after a hand-over
            OnPairAuthority(from, pair, std::span<const std::uint8_t>{plain.data(), result.bytes});
            break;
#endif
#ifdef EDEN_P2P_ROOM_STREAM
        case StreamOpened: // a copy of the peer's game broadcast, or its bare stream feedback
            if (direct != nullptr && result.bytes <= plain.size()) {
                OnStream(from, pair, result, plain, deliveries);
#ifdef EDEN_P2P_DIRECT_ACTIVE_TAKE
                // FFI-CHANGES-batch1.md row 5: this frame finished the cutover in the core (the peer's ACCEPT was
                // lost or is late). Told once; mark the pair as case 3 does, or it stays on the hub by our count.
                if (pair.ended && eden_room_m2_direct_active_take(pair.handle) != 0) {
                    pair.progress_ms = now;
                    pair.stall_seen = false;
                    pair.recovery.activated = true;
#ifdef EDEN_P2P_ROOM_RELAY
                    // As case 3: a fallback can also precede the next RelayTurn. Preserve the prefix immediately.
                    if (RelayRoute* route = RouteOf(from); route != nullptr && route->waiting) {
                        route->waiting.reset();
                        eden_room_m3b_relay_lost(pair.handle);
                    }
#endif
                    RecoveryComplete(pair);
                }
#endif
            }
            break;
#endif
        default:
            break;
        }
        crypto_wipe(plain.data(), plain.size());
    }

    void Deliver(std::vector<std::vector<std::uint8_t>>& deliveries) {
        // Outside the engine's lock: a receiver may send at once, which routes through this engine again.
        decltype(Sink::deliver) deliver;
        {
            std::lock_guard lock{mutex};
            deliver = sink.deliver;
        }
        for (const auto& message : deliveries) {
            if (deliver) {
                (void)deliver(message);
            }
        }
    }

    // --- the member's socket -------------------------------------------------------------------------------------

    static bool OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t**, std::size_t*) noexcept {
        auto* self = static_cast<GuestPairs*>(context);
        const Endpoint from{ip, port};
        const std::span<const std::uint8_t> bytes{data, size};
        std::vector<std::vector<std::uint8_t>> deliveries;
        bool consumed = true;
        {
            std::lock_guard lock{self->mutex};
            if (self->departing && !self->FromRoomConnection(from)) {
                return true; // no probes, pair data or authority over a departed member
            }
#ifdef EDEN_P2P_MEMBER_ADMISSION
            if (self->carrier_begun && size >= 5 && std::memcmp(data, "EDRA\x01", 5) == 0) {
                self->OnCarrierDatagram(from, bytes); // a carried join's handshake or a bound route's datagram
                return true;
            }
            if (!self->FromRoomConnection(from) && self->IngestForWorker(from, data, size)) {
                return true; // the worker's DHT reply while this member's nomination is live
            }
#endif
#ifdef EDEN_P2P_ROOM_RECOVERY
            if (size == EDEN_ROOM_M2_PROBE_BYTES && eden_room_m3b_recovery_frame(data, size) != 0) {
                // Ruling 1264: the creator recovers its pair from the room's own tuple; taken from there only while
                // this member's introduced creator pair lives at that address.
                if (!self->FromRoomConnection(from) || self->HasOwnPairAt(from)) {
                    self->OnRecovery(from, data);
                }
                return true;
            }
#endif
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
            if (size == EDEN_ROOM_M2_PROBE_BYTES && StartsWith(bytes, "EDMP\x03")) {
                if (!self->FromRoomConnection(from)) {
                    self->OnHandOverCheck(from, data);
                }
                return true;
            }
#endif
#ifdef EDEN_P2P_ROOM_RELAY
            // Relay envelopes (`EDMR\x01`) never reach the room transport, whoever sent them.
            if (eden_room_m3b_relay_frame(data, size) != 0) {
                // R1250 A: the creator's own pair shares the room's tuple, so its envelopes come from there: a route
                // with the creator as an endpoint through this member, or one this member holds through the creator's
                // pair. Without such a pair the room never sends one, as before.
                if (!self->FromRoomConnection(from) || self->HasOwnPairAt(from)) {
                    self->OnRelayDatagram(from, bytes, deliveries);
                }
            } else
#endif
            if (self->FromRoomConnection(from) && !(self->HasOwnPairAt(from) &&
                                         ((size == EDEN_ROOM_M2_PROBE_BYTES && StartsWith(bytes, "EDMP\x01")) ||
                                          StartsWith(bytes, "EDMT\x02")))) {
                // The guest demux: late rendezvous (EDP3, EDMC) and KRPC never reach ENet. R1250 A: the pair with
                // the creator shares the room's tuple; its probes and pair frames (never an ENet header) go on below.
                consumed = (size >= 4 && (std::memcmp(data, "EDP3", 4) == 0 || std::memcmp(data, "EDMC", 4) == 0)) ||
                           (size > 0 && data[0] == 'd');
            } else if (size == EDEN_ROOM_M2_PROBE_BYTES && StartsWith(bytes, "EDMP\x01")) {
                self->OnProbe(from, data, deliveries);
            } else if (StartsWith(bytes, "EDMT\x02")) {
                for (auto& [id, pair] : self->pairs) {
                    if (pair.route && *pair.route == from) {
                        const MemberId other = id;
                        self->OnPairFrame(other, &from, bytes, deliveries);
                        break;
                    }
                }
            }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            // Part 3b: a datagram from a standby leg's proved tuple that is not pair traffic is the leg's ENet
            // (no ENet header of these hosts starts like EDMP or EDMT). The room's own tuple never reaches here.
            else if (self->standby) {
                (void)self->standby->Offer({from.ip, from.port}, data, size);
            }
#endif
        }
        self->Deliver(deliveries);
        return consumed;
    }

    /// Whether `from` is this guest's room connection on its raw socket. R25: a guest carried through a member has
    /// its room connection in that member's tunnel (EDRA, taken by on_tunnel before on_datagram); its `room` is the
    /// carrier's tuple, which is also that member's own pair tuple (one socket), so nothing from it is the room's:
    /// the carrier's probes, pair frames and relay envelopes belong to its pair with this guest. Nothing raw from
    /// that tuple reaches ENet either. Only while the tunnel is the room connection (MakeIntercept): after a return
    /// to a successor the room is on the raw socket again.
    bool FromRoomConnection(const Endpoint& from) const {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        if (room_in_tunnel) {
            return false;
        }
#endif
        return from == room;
    }

    /// A guest's room address is its creator pair's address and nobody else's: a probe or recovery datagram from
    /// there is offered to that pair only, never to a pair with another guest (before creator links nothing from
    /// the room's address reached a pair at all). The creator's own engine has no room address: never true there.
    bool RoomTupleNotThisPairs(const Pair& pair, const Endpoint& from) const {
        return !creator_role && FromRoomConnection(from) && !pair.creator_link;
    }

    void OnProbe(const Endpoint& from, const std::uint8_t* data,
                 std::vector<std::vector<std::uint8_t>>& deliveries) {
        // Match introduction scope, but permit a different authenticated NAT mapping. R1250 A: a pair with the creator
        // has exactly one address, the room connection's own, whatever its scope (HasOwnPairAt), and accepts no other.
        const auto first = from.ip >> 24;
        if (!HasOwnPairAt(from) &&
            (from.port == 0 || first == 0 || first == 127 || first >= 224 || (from.ip >> 16) == 0xA9FEu)) {
            return;
        }
        const auto now = SteadyMs();
        std::uint8_t reply[EDEN_ROOM_M2_PROBE_BYTES];
        for (auto& [id, pair] : pairs) {
            eden_room_m2_result result{};
            if (RoomTupleNotThisPairs(pair, from) || !AllowPairDestination(pair, from, false) ||
                eden_room_m2_receive_probe(pair.handle, ToAbi(from), data, now, reply, &result) != EDEN_DHT_OK) {
                continue;
            }
            if (result.bytes != 0) {
                Datagram(from, reply, sizeof(reply), &pair, true);
            }
            if (result.kind == 1 && IsLocalHint(pair, FromAbi(result.endpoint))) {
                pair.proved_local = true;
            }
            if (result.kind == 1 && !pair.route) {
                pair.route = FromAbi(result.endpoint);
                pair.proved_direct = true;
                if (!creator_role && std::equal(id.begin(), id.end(), std::begin(roster.coordinator))) {
                    direct_to_prove = pair.route; // R5: the seat proves it for its room connection on its next pass
                }
                ++counters.proved;
                if (result.bytes != 0) {
                    pair.offer_deferred = true; // our Confirmed is the peer's last proof flight
                } else {
                    Offer(id, pair);
                }
                if (pair.early_offer) {
                    const auto pending = *pair.early_offer;
                    pair.early_offer.reset();
                    OnPairFrame(id, nullptr, pending, deliveries);
                }
            }
            return; // a probe authenticates for one pair only
        }
    }

#ifdef EDEN_P2P_ROOM_RECOVERY
    // --- direct-path recovery (the core's; this engine adds no schedule, timer or framing) ------------------------

    /// The one recovery owner of this member's physical socket, opened on first use and kept for as long as the
    /// engine (and, after a hand-over, the successor's room) lives.
    eden_room_m3b_recovery* RecoveryOwner() {
        if (!recovery_owner) {
            eden_room_m3b_recovery* opened = nullptr;
            if (eden_room_m3b_recovery_open(&opened) != EDEN_DHT_OK || opened == nullptr) {
                return nullptr;
            }
            recovery_owner = std::shared_ptr<eden_room_m3b_recovery>{
                opened, [](eden_room_m3b_recovery* owner) { eden_room_m3b_recovery_stop(owner); }};
        }
        return recovery_owner.get();
    }

    /// A recovery datagram from a peer. The core authenticates it on the matching pair (a frame is for one pair
    /// only); receiving never sends: any answer is the pair's next poll in the idle pass.
    void OnRecovery(const Endpoint& from, const std::uint8_t* data) {
        if (creator_handover) {
            return; // contract 4.8: the creator's pairs stay on the hub path through a hand-over
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        if (planned_live || PlannedFenced()) {
            return;
        }
#endif
        const auto first = from.ip >> 24;
        // Ruling 1264: a creator pair's one address (its room connection) is exempt, whatever its scope.
        if (!HasOwnPairAt(from) &&
            (from.port == 0 || first == 0 || first == 127 || first >= 224 || (from.ip >> 16) == 0xA9FEu)) {
            return; // the same source scope as the first proof
        }
        const auto now = SteadyMs();
        for (auto& [id, pair] : pairs) {
            if (!pair.ended || RoomTupleNotThisPairs(pair, from) || !AllowPairDestination(pair, from, true) ||
                eden_room_m3b_recovery_receive(pair.handle, ToAbi(from), data, now, &RoomAbi::OsEntropy, nullptr) !=
                    EDEN_DHT_OK) {
                continue;
            }
            ++counters.recovery_received;
            pair.route = from; // the tuple its direct frames will come from; the core checks it again
            pair.recovery.armed = true;
            pair.recovery.replay_due = true; // even switch controls wait for the service pass
            return;
        }
    }

    /// After recovery progress or a switch event on a fallen-back pair: retry a held offer (replay) and offer our own
    /// path. The core refuses the offer until it holds a proved route and, for the second side, our accept, so
    /// calling this is always safe; an offer it already wrote stays pending and is not written twice.
    void RecoveryStep(const MemberId& id, Pair& pair, std::vector<std::vector<std::uint8_t>>& deliveries,
                      bool replay) {
        if (!pair.ended) {
            return;
        }
        if (replay && pair.early_offer) {
            const auto pending = *pair.early_offer;
            pair.early_offer.reset();
            OnPairFrame(id, nullptr, pending, deliveries); // holds it again when the core still refuses
        }
        if (pair.ended && !pair.recovery.activated) {
            (void)Offer(id, pair);
        }
    }

    /// Both cutovers happened (the core ended the fallback on the second): the pair is direct again.
    void RecoveryComplete(Pair& pair) {
        if (!pair.ended || !pair.recovery.accepted || !pair.recovery.activated) {
            return;
        }
        pair.ended = false;
        pair.direct = true;
        pair.proved_direct = true; // the core keeps this route as the pair's last direct endpoint
        pair.fallback_told = false;
        pair.recovery = {};
        pair.early_offer.reset();
        // Our send leg went direct at acceptance of our offer. Completing the reverse
        // cutover is not delivery evidence and must preserve its copies and deadline.
        ++counters.recovered;
        Trace("recovery returned to direct");
        NoteCreatorDirect(pair);
    }

    /// R5 (co11): this guest's pair with the creator went direct: its seat proves that tuple for the room connection
    /// on its next pass (the tunnel then carries nothing more for it). Under the engine lock.
    void NoteCreatorDirect(const Pair& pair) {
        if (!creator_role && pair.creator_link && pair.route) {
            direct_to_prove = pair.route;
        }
    }

    /// The idle pass, after the pairs' own sends: offers a pair still owes, then one recovery poll in a fair order
    /// (starting after the pair that last used the slot). The core grants at most one physical send per slot across
    /// all pairs; the datagram is attempted at once and a refused one still spends it.
    static void OnSpare(void* context, Network::RawIntercept::Spare& send) noexcept {
        auto* self = static_cast<GuestPairs*>(context);
        std::lock_guard lock{self->mutex};
        if (self->departing) {
            return;
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        if (self->planned_live || self->PlannedFenced()) {
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
            self->HandOverCheckTick(SteadyMs(), send); // the attempt's check only; no recovery during it
#endif
            return;
        }
#endif
        self->RecoveryTick(SteadyMs(), send);
    }

    void RecoveryTick(std::uint64_t now, Network::RawIntercept::Spare& send) {
        if (failed || !sink.datagram || std::none_of(pairs.begin(), pairs.end(), [](const auto& entry) {
                return entry.second.ended;
            })) {
            return;
        }
        auto* owner = RecoveryOwner();
        if (owner == nullptr) {
            return;
        }
        std::vector<std::vector<std::uint8_t>> none;
        for (auto& [id, pair] : pairs) {
            if (pair.ended && pair.recovery.armed) {
                const bool replay = pair.recovery.replay_due;
                pair.recovery.replay_due = false;
                RecoveryStep(id, pair, none, replay);
            }
        }
        const auto count = pairs.size();
        for (std::size_t n = 0; n < count; ++n) {
            auto it = pairs.begin();
            std::advance(it, static_cast<std::ptrdiff_t>((recovery_cursor + n) % count));
            auto& [id, pair] = *it;
            if (!pair.ended) {
                continue;
            }
            // A never-direct pair recovers against slot 0 only. If direct once worked, let the core use its
            // authenticated endpoint unless the local tuple's interface ceased to qualify.
            const bool use_observed = !pair.proved_direct ||
                                      (pair.route && !AllowPairDestination(pair, *pair.route, true));
            const auto* candidate = use_observed && FromAbi(pair.candidates[0]).port != 0
                                        ? &pair.candidates[0]
                                        : nullptr;
            eden_dht_endpoint endpoint{};
            std::uint8_t out[EDEN_ROOM_M2_PROBE_BYTES];
            if (eden_room_m3b_recovery_poll(pair.handle, owner, candidate, now, &RoomAbi::OsEntropy, nullptr,
                                            &endpoint, out) != EDEN_DHT_OK) {
                continue;
            }
            static_assert(sizeof(out) <= std::tuple_size_v<decltype(send.bytes)>);
            const auto to = FromAbi(endpoint);
            if (!AllowPairDestination(pair, to, true)) {
                return; // This poll spent the core's slot. Do not poll a second pair in its place.
            }
            send.ip = to.ip;
            send.port = to.port;
            std::memcpy(send.bytes.data(), out, sizeof(out));
            send.size = sizeof(out);
            ++counters.recovery_sent;
            ++pair.recovery.sent;
            pair.recovery.armed = true;
            RecoveryStep(id, pair, none, true);
            recovery_cursor = (recovery_cursor + n + 1) % count;
            return;
        }
    }

#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
    // --- the planned collection's on-demand check (kind 19, pin 692daa4, Ruling 854) ------------------------------
    //
    // The incumbent asks right after the planned cohort (EDMI 10). This member then arms the core's check on every
    // pair it has with another survivor (the candidate is chosen from the reports, so every proved leg may be its
    // leg). A leg whose direct evidence is fresh only answers its peer; a stale one sends one challenge on the same
    // physical allowance as recovery, and the report waits for its echo. The core takes the echo as this
    // collection's direct evidence, so an idle room's proved legs qualify again (the idle-Leave cancel). No figure,
    // timer or framing of Eden's: the ask's window and the send slots are the core's.

    bool OnHandOverAsk(std::span<const std::uint8_t> frame) {
        if (control == nullptr || PlannedFenced()) {
            return false;
        }
        const auto now = SteadyMs();
        std::uint8_t collection[EDEN_ROOM_M3B_COLLECTION_LEN]{};
        eden_room_m3b_handover_ask* opened = nullptr;
        if (eden_room_m3b_handover_ask_open(control, frame.data(), frame.size(), now, collection, &opened) !=
                EDEN_DHT_OK ||
            opened == nullptr) {
            return false;
        }
        StopHandOverAsk();
        handover_ask = opened;
        std::copy(std::begin(collection), std::end(collection), handover_collection.begin());
        // Stop waiting for an echo one probe interval before the collection window measured from this ask.
        // Transport and worker delays also use that margin.
        handover_file_by_ms = now + RoomAbi::PlannedCollectWaitMs - timing.probe_interval_ms;
        std::size_t armed = 0;
        for (auto& [id, pair] : pairs) {
            const auto early = std::exchange(pair.early_check, std::nullopt);
            if (pair.handle == nullptr ||
                eden_room_m3b_handover_check_arm(pair.handle, handover_ask, now, &RoomAbi::OsEntropy, nullptr) !=
                    EDEN_DHT_OK) {
                continue;
            }
            ++armed;
            if (early && pair.route == early->first &&
                eden_room_m3b_handover_check_receive(pair.handle, ToAbi(early->first), early->second.data(),
                                                     early->second.size(), now) == EDEN_DHT_OK) {
                ++handover_check_received;
            }
        }
        Trace("hand-over check armed pairs=" + std::to_string(armed));
        return true;
    }

    /// Whether the report still waits: a checked leg waits for its echo, and the filing deadline has not come.
    bool HandOverCheckPending(std::uint64_t now) const {
        if (handover_ask == nullptr || now >= handover_file_by_ms) {
            return false;
        }
        return std::any_of(pairs.begin(), pairs.end(), [&](const auto& entry) {
            return entry.second.handle != nullptr &&
                   eden_room_m3b_handover_check_pending(entry.second.handle, handover_ask, now) == EDEN_DHT_OK;
        });
    }

    /// Ends the ask: on a matched Abort, at the Prepare (the collection is over), at Retire, before the old control
    /// ends, and with the attempt. Dropping it disarms every check opened for it.
    void StopHandOverAsk() {
        eden_room_m3b_handover_ask_stop(handover_ask);
        handover_ask = nullptr;
        collection_waiting.reset();
    }

    /// A check datagram (EDMP 3) from a pair's proved tuple: the core authenticates and queues; nothing is sent here.
    void OnHandOverCheck(const Endpoint& from, const std::uint8_t* data) {
        eden_room_wire_fields fields{};
        if (eden_room_wire_view(data, EDEN_ROOM_M2_PROBE_BYTES, &fields) != EDEN_DHT_OK ||
            fields.family != EDEN_ROOM_WIRE_HANDOVER_REACHABILITY) {
            return;
        }
        for (auto& [id, pair] : pairs) {
            if (pair.route != from || !AllowPairDestination(pair, from, true) ||
                !std::equal(pair.introduction_id.begin(), pair.introduction_id.end(), fields.pair)) {
                continue;
            }
            if (handover_ask && eden_room_m3b_handover_check_receive(pair.handle, ToAbi(from), data,
                                                                     EDEN_ROOM_M2_PROBE_BYTES, SteadyMs()) == EDEN_DHT_OK) {
                ++handover_check_received;
            } else if (fields.kind == EDEN_ROOM_WIRE_PROBE_PROBE && fields.term == grant.coordinator_generation) {
                // The next ask may still be on the ordered control. The wire view selects storage only.
                // That ask must authenticate the held challenge on this handle and source before it has any effect.
                auto& slot = pair.early_check.emplace();
                slot.first = from;
                std::copy_n(data, slot.second.size(), slot.second.begin());
            }
            return;
        }
    }

    /// The spare slot during a planned attempt: one check datagram, fair across pairs, attempted once.
    void HandOverCheckTick(std::uint64_t now, Network::RawIntercept::Spare& send) {
        if (handover_ask == nullptr || pairs.empty() || !sink.datagram) {
            return;
        }
        auto* owner = RecoveryOwner();
        if (owner == nullptr) {
            return;
        }
        const auto count = pairs.size();
        for (std::size_t n = 0; n < count; ++n) {
            auto it = pairs.begin();
            std::advance(it, static_cast<std::ptrdiff_t>((recovery_cursor + n) % count));
            eden_dht_endpoint endpoint{};
            std::uint8_t out[EDEN_ROOM_M2_PROBE_BYTES];
            if (it->second.handle == nullptr ||
                eden_room_m3b_handover_check_poll(it->second.handle, owner, now, &endpoint, out) != EDEN_DHT_OK) {
                continue;
            }
            const auto to = FromAbi(endpoint);
            if (!AllowPairDestination(it->second, to, true)) {
                return;
            }
            send.ip = to.ip;
            send.port = to.port;
            std::memcpy(send.bytes.data(), out, sizeof(out));
            send.size = sizeof(out);
            ++handover_check_sent;
            recovery_cursor = (recovery_cursor + n + 1) % count;
            return;
        }
    }

    /// Files a report that waited for the check, once no checked leg waits any more.
    void FileWaitingReport(std::uint64_t now) {
        if (!collection_waiting || !outbox.empty() || HandOverCheckPending(now)) {
            return;
        }
        const auto context = *collection_waiting;
        collection_waiting.reset();
        Trace("hand-over check done sent=" + std::to_string(handover_check_sent) +
              " received=" + std::to_string(handover_check_received) +
              " by_deadline=" + (now >= handover_file_by_ms ? "1" : "0"));
        OnCollection(context);
    }
#endif
#endif

    static void OnIdle(void* context) noexcept {
        auto* self = static_cast<GuestPairs*>(context);
#ifdef EDEN_P2P_MEMBER_ADMISSION
        // R1284 3: the carrier's publications under the engine lock (they use its forwarder and control), then its
        // worker's tick outside it: the servicing thread owns the worker; the game's send path takes the engine lock.
        bool tick = false;
        {
            std::lock_guard lock{self->mutex};
            if (!self->departing) {
                tick = self->ServiceCarrier(SteadyMs());
            }
        }
        if (tick) {
            self->TickWorker(SteadyMs());
        }
#endif
#ifdef EDEN_P2P_VOLUNTEER
        // 0.3.2: a guest whose room connection runs through an outside volunteer keeps that route's lease (the core
        // spaces the renewal and its two repeats); a member-carried or direct guest sends nothing here. It sends, so
        // outside the engine lock; `admission` is set before the intercept exists and never changes.
        if (self->admission) {
            self->admission->Renew();
        }
#endif
        std::lock_guard lock{self->mutex};
#ifdef EDEN_P2P_ROOM_RELAY
        self->forward_in_pass = 0; // the member's loop drained its raw queue since the last pass
        self->volunteer_in_pass = 0;
#endif
        if (self->departing) {
            self->Flush(); // retry only the same sealed departure reply
            return;
        }
        self->Tick(SteadyMs());
    }

    void Tick(std::uint64_t now) {
        if (now >= next_counts_ms) {
            if (next_counts_ms != 0) {
                TraceCounts("periodic");
            }
            next_counts_ms = now + CountsEveryMs;
        }
        early_frames.Expire(now);
        OfferVoterKey();
#ifdef EDEN_P2P_ROOM_PLANNED
        PlannedCurrent(now);
#endif
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        FileWaitingReport(now);
#endif
#ifdef EDEN_P2P_ROOM_M3
#ifdef EDEN_P2P_ROOM_PLANNED
        if (!PlannedFenced() || PlannedSuccession())
#endif
        {
            TrySignRemoval(now);
            Succession(now);
        }
#endif
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
        CarryStage(now);
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        OfferRelayIntent(now);
        OfferRouteReport(now); // only onto an empty queue: never ahead of the intent
#endif
        Flush();
#if defined(EDEN_P2P_ROOM_RECOVERY) && defined(EDEN_P2P_ROOM_RELAY)
        // The same fence as the recovery pass (OnSpare): no new fallback while a planned hand-over holds it.
        bool recovery_held = creator_handover;
#ifdef EDEN_P2P_ROOM_PLANNED
        recovery_held = recovery_held || planned_live || PlannedFenced();
#endif
#endif
        for (auto& [id, pair] : pairs) {
            if (!pair.route && !pair.ended && now >= pair.next_probe_ms) {
                pair.next_probe_ms = now + timing.probe_interval_ms;
                std::uint8_t probe[EDEN_ROOM_M2_PROBE_BYTES];
                if (eden_room_m2_probe(pair.handle, now, probe) == EDEN_DHT_OK) {
                    for (const auto& candidate : pair.candidates) {
                        Datagram(FromAbi(candidate), probe, sizeof(probe), &pair, true);
                    }
                }
            }
#if defined(EDEN_P2P_ROOM_RECOVERY) && defined(EDEN_P2P_ROOM_RELAY)
            // R835 (never-direct pairs, as SSC 14ead90): a pair whose first proof has not completed by its deadline
            // can no longer complete it (the core takes no first flight from then on). It gives the direct route up
            // as a route that failed does: the same FALLBACK on the hub, whose observation strands the pair, so it is
            // collected and relayed like a fallen pair under the existing consent and budgets, while the core's
            // recovery schedule keeps trying the direct path. A proof that completed in time never comes here.
            if (!recovery_held && !pair.proved_direct && !pair.ended && now >= pair.proof_until_ms) {
                Fallback(id, pair, "never direct");
            }
#endif
            if (pair.relay_blocked) {
                DrainRelay(id, pair);
            }
            if (pair.send_failed->exchange(false) && (pair.direct || pair.recovery.activated)) {
                pair.direct = false;
                Fallback(id, pair, "send");
            }
#ifdef EDEN_P2P_ROOM_STREAM_HOLD
            // R1003 B3: stream progress since this wait began is evidence for the pair: it clears the strike (the
            // hold's hub copies already went). The next ACK interval starts now.
            if (pair.strikes != 0) {
                std::uint64_t progressed = 0;
                if (eden_room_m3b_pair_stream_last_progress(pair.handle, &progressed) == EDEN_DHT_OK &&
                    progressed >= pair.progress_ms) {
                    pair.strikes = 0;
                    pair.straight_ms = 0;
                    pair.progress_ms = now;
                    pair.stall_seen = false;
                    ++counters.stream_unstrikes;
                }
            }
#endif
            // Wait for progress, then for direct evidence during a hold. The idle hook runs before the socket is
            // read: decide on the pass after the deadline, so an advancing ACK already queued wins. After a hold
            // (R1003 B2) only a straight-only frame sent since then, unanswered for the wait, makes the next strike.
            // A window still full the wait after the hold is a strike too (review of R1003, a): on a dead path no
            // frame of the reliable lane goes straight any more once its window is full.
            const auto waited = [&](std::uint64_t since) {
                return since != 0 && now >= since && now - since >= timing.ack_wait_ms;
            };
            bool stalled = (pair.direct || pair.recovery.activated) &&
                           (pair.strikes == 0
                                ? eden_room_m2_awaiting_delivery(pair.handle) != 0 && now >= pair.progress_ms &&
                                      now - pair.progress_ms >= timing.ack_wait_ms
                                : waited(pair.straight_ms) ||
                                      (pair.unacked.size() >= timing.direct_window && waited(pair.hold_ms)));
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
            // The drain owns delivery progress until install or cancellation (SSC): no stall fallback meanwhile, and
            // no strike crosses it (review of R1003, d).
            if (stage && stage->Draining(id)) {
                stalled = false;
                pair.strikes = 0;
                pair.hedged = 0;
                pair.straight_ms = 0;
                DrainRest(id, pair, now);
            } else {
                pair.drain_ms = 0;
                pair.drain_sent = 0;
            }
#endif
            if (!stalled) {
                pair.stall_seen = false;
            } else if (!pair.stall_seen) {
                pair.stall_seen = true;
            } else if (pair.strikes + 1u < timing.ack_strikes) {
                Hold(id, pair); // a timeout before the last strike: copies on the hub, the route stays (R828 1a)
            } else {
                pair.direct = false;
                Fallback(id, pair, "stall");
            }
#ifdef EDEN_P2P_ROOM_STREAM
            // R1002 C4: the stream's stall is the core's read of the existing no-progress interval; it takes the
            // pair's existing fallback once (the same fence as the data lane: none while a drain owns the pair).
            if ((pair.direct || pair.recovery.activated)
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
                && !(stage && stage->Draining(id))
#endif
#ifdef EDEN_P2P_ROOM_ROUTING
                // 0.3.2: while a proved room route carries this pair's stream, the direct lane carries no stream
                // frames by design; its health is the reliable lane's (stall above) and the stream ACK below.
                && !DetourCarriesStream(id)
#endif
                && eden_room_m3b_pair_stream_stalled(pair.handle, now) != 0) {
                pair.direct = false;
                ++pair.stream_stalls;
                ++counters.stream_stalls;
                Fallback(id, pair, "stream stall");
            }
            {
                // Bare feedback, only when the core says it is due (new data, nothing of ours went out meanwhile).
                std::array<std::uint8_t, FrameMax> feedback{};
                eden_room_m2_result result{};
                NoteStreamSent(pair); // the previous frame's send, before this seal
                if (eden_room_m3b_pair_stream_ack(pair.handle, feedback.data(), feedback.size(), &result, now) ==
                        EDEN_DHT_OK &&
                    result.kind == 1 && result.bytes != 0 && result.bytes <= feedback.size()) {
                    StreamDatagram(FromAbi(result.endpoint), feedback.data(), result.bytes, pair);
                    ++pair.stream_acks;
                    ++counters.stream_acks;
                }
            }
#endif
            if (pair.ack_due) {
                pair.ack_due = false;
                std::uint8_t ack[EDEN_ROOM_M2_DELIVERY_ACK_LEN];
                eden_room_m2_result result{};
                if (eden_room_m2_delivery_ack(pair.handle, ack, &result) == EDEN_DHT_OK) {
#ifdef EDEN_P2P_ROOM_RELAY
                    // On the hub path, through the pair's proved relay route when it has one; the hub otherwise.
                    const bool by_relay = result.kind != 1 && CarryAckByRelay(id, pair, ack, result.bytes);
#else
                    const bool by_relay = false;
#endif
                    if (result.kind == 1) {
                        Datagram(FromAbi(result.endpoint), ack, result.bytes, &pair);
                    } else if (!by_relay) {
                        Relay(id, ack, result.bytes);
                    }
                }
            }
        }
#ifdef EDEN_P2P_ROOM_RELAY
        // After the pairs' own sends, acknowledgements included: the endpoint route, then the forwarder.
        RelayTurn(now);
        ForwarderTurn(now);
#ifdef EDEN_P2P_ROOM_ROUTING
        RoomForwarderTurn(now);
#endif
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
        ChairStreamTurn(now);
#endif
#if defined(EDEN_P2P_VOLUNTEER_RECLAIM) && defined(EDEN_P2P_VOLUNTEER)
        OwnRoomFirst(now);
#endif
#endif
    }

#if defined(EDEN_P2P_VOLUNTEER_RECLAIM) && defined(EDEN_P2P_VOLUNTEER) && defined(EDEN_P2P_ROOM_RELAY)
    /// Own room first (FFI-CHANGES-batch1.md row 3): OK when a join of this member's own room, within the last Join
    /// window, found no room beside the outside route this forwarder carries. The volunteer's next pass then gives the
    /// outside route back through the existing close path (the same Reclaim as a blocked pair's grant), once per such
    /// window. NO_RESULT: no such join. Any other result is counted.
    void OwnRoomFirst(std::uint64_t now) {
        if (forwarder == nullptr) {
            return;
        }
        switch (const auto asked = eden_room_m3b_relay_forwarder_join_reclaims_outside(forwarder, now)) {
        case EDEN_DHT_OK:
            if (!join_reclaim_latched) {
                join_reclaim_latched = true;
                volunteer_reclaim.store(true);
                ++counters.volunteer_join_reclaims;
                Trace("a join of this room needs the place: outside route reclaimed");
            }
            break;
        case EDEN_ROOM_V3_NO_RESULT:
            join_reclaim_latched = false;
            break;
        default:
            (void)asked;
            ++counters.volunteer_reclaim_refused;
            break;
        }
    }
#endif

    TakeGuestControl take;
    std::function<void(const std::string&)> trace;
    /// 0.3.1 (R1250 A): the room creator's own engine (no member control; the hub feeds it). False: a guest's.
    bool creator_role = false;
#ifdef EDEN_P2P_MEMBER_ADMISSION
    /// 0.3.2: this guest's room connection in a member's tunnel (set once, before MakeIntercept); null otherwise.
    std::shared_ptr<AdmissionGuest> admission;
    /// The current room connection runs in that tunnel (set by MakeIntercept, under the lock): no raw room tuple.
    bool room_in_tunnel = false;
    WithGuestWorker worker;        ///< The guest's own room handle (its DHT worker), or empty.
    std::optional<Endpoint> direct_to_prove; ///< R5: the creator pair's new direct tuple, for the seat's proof.
    bool carrier_begun = false;    ///< The core took this member's forwarder as a possible carrier.
    bool nomination_live = false;  ///< The worker publishes a nomination now (eden_room_m3b_admission_publishing).
    std::atomic<bool> seat_volunteer{false}; ///< Ruling 1407: a seat looks up its own volunteer on the worker.
    bool carrier_sync_traced = false; ///< R1311 A: the first sync's answer is on the trace (once).
#endif
    /// The creator's own routes it gave up (far member, dead), for the hub to free (TakeOwnReleases).
    std::vector<std::pair<MemberId, bool>> own_releases;
    bool creator_handover = false; ///< The hub's hand-over is under way: creator pairs stay on the hub path.
    std::optional<InterfaceInfo> local_pair_lan;

    mutable std::mutex mutex;
    Sink sink;
    Endpoint room{};
    eden_room_m2_control* control = nullptr;
    eden_room_m2_member_info grant{};
    bool failed = false;
    eden_room_timing timing{}; ///< The core's timing (PairTiming); unused once `failed` without it.
    std::uint64_t pair_instances = 0; ///< Serial of the last introduction opened (Pair::instance).
    /// Each pair carried past the last planned hand-over, as kept at PrepareReturn (instance, incarnation), until an
    /// introduction replaces it or the carried set ends. Read only for the replacement's equality trace.
    std::map<MemberId, std::pair<std::uint64_t, std::uint64_t>> carried_marks;
#ifdef EDEN_P2P_ROOM_M3
    eden_room_m3_voter* voter = nullptr;
    eden_room_m3_roster* cohort = nullptr;      ///< The creator's live cohort, pinned at a hand-over.
    eden_room_m3_roster* next_cohort = nullptr; ///< The proposed cohort without the creator.
    eden_room_m3_snapshot* snapshot = nullptr;  ///< The latest live snapshot.
#ifdef EDEN_P2P_ROOM_PLANNED
    std::shared_ptr<eden_room_m3_roster> planned_live; ///< The planned flow's live cohort (EDMI 10), latest attempt.
    /// The planned flow's Prepare (EDAE 11): manifest then receipt, held for the survivor's part (R760 b, part 2).
    std::optional<std::array<std::uint8_t, EDEN_ROOM_M3B_PREPARE_MESSAGE_LEN>> prepare_message;
    std::shared_ptr<eden_room_m3_snapshot> planned_snapshot;
    std::uint64_t planned_until = 0;
    bool planned_reported = false;
    bool planned_report_pending = false;
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    /// The survivors roster derived from `planned_live`; the verified plan borrows it and `planned_live`.
    eden_room_m3_roster* planned_survivors = nullptr;
    eden_room_m3b_plan planned_plan{}; ///< Meaningful only while `planned_verified`.
    std::array<std::uint8_t, EDEN_ROOM_M3B_RECEIPT_BYTES> planned_prepared{};
    bool verifying_prepare = false;
    bool planned_verified = false; ///< manifest_open accepted the held Prepare.
    eden_room_m3b_retained_pairs* planned_retained = nullptr; ///< pairs_prepare's owner for this attempt.
    /// The owner of the pairs carried past a planned hand-over (Ruling 856 b): stopping it, or removing a member
    /// from it, revokes their next-term links. Engine lifetime; replaced at the next attempt's prepare.
    eden_room_m3b_retained_pairs* retained_pairs = nullptr;
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
    eden_room_m3b_handover_ask* handover_ask = nullptr; ///< The incumbent's kind-19 ask, until the collection ends.
    /// A planned collection whose report waits for the check's echoes (filed by Tick).
    std::optional<std::array<std::uint8_t, EDEN_ROOM_M3B_COLLECTION_LEN>> collection_waiting;
    /// Authenticated collection bound to the current ask.
    std::array<std::uint8_t, EDEN_ROOM_M3B_COLLECTION_LEN> handover_collection{};
    /// The ask's filing deadline (Ruling 864 item 5): armed + the collection window - one probe interval.
    std::uint64_t handover_file_by_ms = 0;
    std::uint32_t handover_check_sent = 0;     ///< Log only.
    std::uint32_t handover_check_received = 0; ///< Log only.
#endif
    bool planned_installed_sent = false;                     ///< Our Installed report (EDAE 13) is queued.
    /// Retire (EDAE 14) verified against our snapshot and plan: from here nothing rolls this attempt back.
    bool verifying_retire = false;
    bool planned_retired = false;
    std::array<std::uint8_t, EDEN_ROOM_M3B_RECEIPT_BYTES> planned_retire{};
    // Part 3b. ClearPlanned (also in the destructor) cancels and drops the stage before the retained set.
    std::unique_ptr<Network::StandbyLeg> standby; ///< This member's standby leg on its room socket while it stages.
    std::unique_ptr<M3b::Stage> stage;            ///< Its make-before-break with other survivors.
    std::deque<std::pair<MemberId, std::vector<std::uint8_t>>> held; ///< Game data for draining pairs, in order.
    std::uint64_t held_dropped = 0;
    /// Each staged leg's shadow, by its peer (borrowed from `stage`): the successor opens on them, a follower
    /// follows on its one leg (E-P1 part 5).
    std::map<MemberId, const eden_room_m3b_shadow*> planned_shadows;
#endif
    std::uint64_t reports_queued = 0;
#endif
    std::uint64_t cohort_generation = 0;
    /// The proposal is the planned joint removal after a verified Retire: from the planned live cohort to the
    /// plan's survivors (both held since the Prepare), not from a leased cohort (E-P1 part 4).
    bool planned_removal = false;
    bool removal_pending = false; ///< A proposal awaits this member's signature.
    std::uint64_t removal_until = 0;
    std::array<std::uint8_t, 32> removal_digest{};
    std::vector<std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN>> removal_old;
    std::vector<std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN>> removal_new;
    std::vector<MemberId> next_members; ///< The proposed cohort, ascending.
    // Succession, once the removal is committed.
    std::uint64_t installed_ms = 0;
    std::size_t place = 0;
    std::vector<MemberId> staying; ///< The other members of the new cohort.
    std::uint64_t next_term = 0;
    std::uint64_t ask_sequence = 0;
    eden_room_m3_lease_attempt* asking = nullptr;
    std::array<std::uint8_t, EDEN_ROOM_M3_LEASE_REQUEST_LEN> ask_request{};
    std::array<std::uint8_t, 32> ask_digest{};
    std::uint64_t ask_started = 0;
    std::map<MemberId, std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN>> ask_ballots;
    eden_room_m3_lease* successor_lease = nullptr; ///< Kept for the successor's room.
    /// The successor request this member voted for, and its sender.
    std::optional<std::pair<MemberId, std::array<std::uint8_t, EDEN_ROOM_M3_LEASE_REQUEST_LEN>>> voted_for;
    eden_room_m2_control* follow_control = nullptr; ///< The follower control on the pair with the successor.
    /// A request that arrived before this member's own removal commit (voted on at the commit).
    std::optional<std::pair<MemberId, std::array<std::uint8_t, EDEN_ROOM_M3_LEASE_REQUEST_LEN>>> early_request;
    // The swap: a follower's way back to the successor.
    std::optional<Endpoint> successor_route;   ///< The successor's proved tuple.
    std::array<std::uint8_t, 32> followed_digest{}; ///< Of the request this member followed.
    bool install_reported = false;
    bool returning = false;                    ///< On the follower control, on its way into the successor's room.
    /// This member followed a new host at least once. Its own join's tunnel is over for good, and it uses no other
    /// player's route until it joins again.
    bool moved = false;
    bool report_queued = false;                ///< Its key and EDAE 7 are sealed for the successor.
#ifdef EDEN_P2P_ROOM_CERTIFY
    eden_room_m3b_cert_member* certification = nullptr; ///< This member's part on its current control.
    std::unique_ptr<eden_room_m3b_cert_buffers> certification_work; ///< Off the stack, reused.
    std::uint64_t certification_heard = 0;
    std::uint64_t certification_sent = 0;
    std::uint64_t certification_refused = 0;
#endif
#endif
#ifdef EDEN_P2P_ROOM_RELAY
    static constexpr std::uint64_t RelayRetryMs = 1'000; ///< After the adapter refused to seal an intent.
    std::function<bool()> relay_source;                  ///< The player's consent; unset: never asked, never sent.
    struct RelayPending {
        std::uint64_t generation;
        bool permit;
    };
    std::optional<RelayPending> relay_pending; ///< If present, always the first control in the queue.
    std::optional<std::uint64_t> relay_on_for; ///< Generation for which the sink accepted On.
    std::uint64_t relay_retry_ms = 0;
    bool relay_refusal_traced = false;
    eden_room_m3b_relay_consent* relay_consent = nullptr; ///< The coordinator's snapshot for the current roster.
    std::optional<std::vector<std::uint8_t>> relay_report_queued; ///< The last route report queued (maybe sent).
    std::optional<std::vector<std::uint8_t>> relay_answer_queued; ///< The last collection answer queued (maybe sent).
    /// The endpoint paths' routes, one per far member (EndpointPath is one pair incarnation; 0.3.2 item 5). A legacy
    /// consent grant still gives at most one; room routes may give one per peer. Standby is E-M1's.
    std::map<MemberId, RelayRoute> relay_routes;
    eden_room_m3b_relay_forwarder* forwarder = nullptr;      ///< E-R5: the core's one forwarder for this seat.
#ifdef EDEN_P2P_PLANNED_FIXTURES
    std::function<bool()> refuse_for_test; ///< SetRelayRefusalForTest; test builds only.
    std::vector<std::pair<Endpoint, Endpoint>> member_tuple_for_test; ///< SetMemberTupleForTest; test builds only.
#endif
    std::shared_ptr<const std::array<MemberId, 2>> forwarding;      ///< Its current grant's members, in the grant's order.
    std::uint64_t forward_pending = 0;  ///< Frames the core queued for forwarding and not yet dispatched (a count).
    bool forward_backpressure = false;  ///< This pass's raw queue refused a forwarded datagram.
    std::size_t forward_in_pass = 0;    ///< Forwarded datagrams put on the raw queue since the last idle pass.
    /// R1334: what the last ForwarderSubmit call did (counts only; set and read under the engine lock).
    enum class SubmitOutcome { None, Queued, ShareFull, QueueRefused };
    SubmitOutcome submit_outcome = SubmitOutcome::None;
    std::size_t volunteer_in_pass = 0;  ///< ... of them, an outside route's (0.3.2 volunteering; Ruling 1295 C).
    /// 0.3.2 volunteering: a blocked pair of this room needs the forwarding place (Reclaim). Set when an installed room
    /// grant carries the core's blocked-pair marker (Ruling 1292); taken once by the volunteer's next pass.
    std::atomic<bool> volunteer_reclaim{false};
    /// FFI-CHANGES-batch1.md row 3: the last answer to "does a join of this room need the outside route's place" was
    /// OK; one reclaim per such window, not one per pass.
    bool join_reclaim_latched = false;
#endif
#ifdef EDEN_P2P_ROOM_ROUTING
    std::vector<RoomGrant> room_grants;                     ///< At most the core's per-member limit (two).
    std::uint64_t room_pending = 0;                          ///< Room frames queued in the core, not yet dispatched.
    std::shared_ptr<const bool> room_transit; ///< Set only around a room forwarder call: the grant being submitted.
#endif
    std::atomic<std::uint32_t> relaying{0}; ///< Players relayed for now (2 while a grant is installed, else 0).
    std::optional<std::array<std::uint8_t, 64>> voter_key; ///< Sealed EDMI kind 5, not yet taken by the queue.
    bool voter_key_sent = false;
    bool departing = false;       ///< Graceful leave: this member carries its departure vote (BeginDeparture).
    bool departure_voted = false; ///< That vote went into the outbox.
    std::deque<std::vector<std::uint8_t>> outbox; ///< Sealed control replies, in order, until the queue takes them.
    HandOverView view;
    MemberId self_id{};
    eden_room_m2_roster_info roster{};
    std::size_t roster_count = 0;
    std::map<MemberId, std::array<std::uint8_t, 4>> addresses; ///< From the latest map, members on the roster.
    std::map<MemberId, Pair> pairs;
    EarlyFrames early_frames; ///< What came through the host on a pair it has yet to introduce to this member.
#ifdef EDEN_P2P_ROOM_RECOVERY
    std::shared_ptr<eden_room_m3b_recovery> recovery_owner; ///< One per physical room socket, across role changes.
    std::size_t recovery_cursor = 0;                        ///< Fair polling: the next pair to try first.
#endif
    Counters counters;
    std::uint64_t next_counts_ms = 0; ///< Log only: when the next periodic counts lines are due.
#ifdef EDEN_P2P_ROOM_STREAM
    /// RouteBroadcast's scratch, reused under the lock (grows to the roster once; no per-frame allocation).
    struct StreamTo {
        MemberId id;
        std::array<std::uint8_t, 4> address;
        Pair* pair; ///< A candidate: the pair's direct path is active, or (with `leg`) its volunteer route carries.
        eden_room_m2_result sealed;
        Pair* leg = nullptr; ///< R1006: the proved volunteer leg that carries this member's copy.
        bool chair = false;  ///< 0.3.2 (R1234): the creator carries this direct pair's copy (chair stream).
    };
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
    /// 0.3.2 (R1234): chair detours, one per far member: the core's handle from the sealed grant naming the creator.
    /// Only the gameplay STREAM rides it (pair-sealed, in the existing carried pair message); DATA, ACKs and control
    /// stay on the direct lane. No relay path, no forwarder.
    std::map<MemberId, eden_room_m3b_chair_stream*> chair_streams;
    std::set<MemberId> chair_ending; ///< Of chair_streams: ended here, its release not sealed yet (receive only).
    /// Of chair_streams: R1250 B, returned healthy (EDMI 21); receive only until the time (engine ms), then it ends.
    std::map<MemberId, std::uint64_t> chair_draining;
    std::array<std::uint8_t, 1080> chair_frame{}; ///< One carried chair copy or feedback (the header's seal output).
#endif
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
    std::array<std::uint8_t, 1144> relay_outer{}; ///< One relayed stream datagram (the contract's outer[1144]).
#endif
    std::vector<StreamTo> stream_to;
    std::vector<std::array<std::uint8_t, FrameMax>> stream_frames;
    std::vector<std::vector<std::uint8_t>> stream_hub; ///< One frame's hub copies (capacity kept).
    bool reserve_traced = false; ///< The half-mark line is written once per run of whole frames.
#endif
};

} // namespace

std::shared_ptr<CodeRoomPairs> MakeGuestPairs(TakeGuestControl take, std::function<void(const std::string&)> trace,
                                             std::optional<InterfaceInfo> local_pair_lan, WithGuestWorker worker) {
    return std::make_shared<GuestPairs>(std::move(take), std::move(trace), local_pair_lan, std::move(worker));
}

std::shared_ptr<CreatorPairs> MakeCreatorPairs(std::function<void(const std::string&)> trace) {
    return std::make_shared<GuestPairs>(GuestPairs::CreatorRole{}, std::move(trace));
}

} // namespace Network::P2P

#endif // EDEN_P2P_ROOM_M2
