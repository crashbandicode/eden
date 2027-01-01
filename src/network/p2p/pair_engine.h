// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A code-room guest's direct pairs (M2). The hub sends each guest its control frames (`0x1a || EDMI`): the roster,
// its address map and an introduction for each new pair of guests. For each introduced pair the guests prove a
// direct route with probes on their room sockets, switch to it with offers carried by the hub (`0x1b`), and then
// send each unicast room message for the other guest (one complete IdProxyPacket message of at most 1,024 bytes)
// sealed for the pair: directly once the route is active, through the hub before that or after a fallback. Oversized
// unicast messages, and messages for the host, stay on the room.
//
// The game's broadcast stream (R1002 C, adapters with eden_room_m3b_pair_stream_*): a guest sends each game broadcast
// as one addressed copy per other member (the same proxy packet, its destination that member's room address, the
// broadcast flag clear), each by exactly one route: on the pair's stream lane when the core seals it direct (kind 9:
// sent once, never retransmitted or queued, never through a participant relay), otherwise as an ordinary addressed
// packet through the hub (the creator always so). It keeps the one hub broadcast when no pair seals direct, when the
// packet is larger than the lane's payload, when the address map does not cover the roster, when it is the creator,
// and during a hand-over's swap (RoomMember). A stream stall (the core's read) takes the pair's existing fallback.
// Stream copies and hub copies arrive as addressed packets with the flag clear; the socket's broadcast option applies
// to neither (R1004 C), only to the single hub broadcast as today.
//
// Fallback: a hard send failure, or the second strike (R1003/R1004): after the first 250 ms timeout, a frame that went
// only straight since then and stayed unanswered for 250 ms, or a window still full 250 ms after that timeout. With
// nothing of the kind outstanding the timer stops and the strike stays. The pair then resends its unacknowledged
// frames in order through the hub. The first timeout holds the route (R828 item 1a, as SSC): the waiting frames that
// no earlier round carried go once more, the same sealed bytes, through the hub, and only direct evidence (an ACK past
// them, a repeat at their end, or stream progress since the wait began) clears the strike. With eight unacknowledged
// on a direct path the next one-to-one packets go sealed on the stream lane, or are dropped when it seals nothing; a
// full window never falls back by itself (R1004 B). No strike crosses a hand-over's drain.
// A pair that never proved direct (R835, adapters with recovery and the relay) falls back the same way at its first
// proof's deadline (the introduction's lifetime), so the hub can strand and relay it while recovery keeps trying;
// its recovery openings go to the introduction's candidate until it has a proved endpoint.
//
// Recovery (R797, adapters with eden_room_m3b_recovery): a pair that fell back returns to direct with the core's
// recovery, on the core's own schedule (1/3/7/15/31 s, then 30-60 s). One recovery owner serves the member's
// socket. Its datagrams (`EDMP\x02`) travel raw on that socket, are classified with eden_room_m3b_recovery_frame
// in the raw intercept and dispatched to their pair; they are sent only from the idle pass, after the pairs' own
// sends, one at a time as the core grants a slot. When a pair proves a route again the same reliable switch as the
// first time (offer and accept on the hub) carries the cutover, and the core keeps order and acknowledgement. The
// hub stays the carrier until then and the last resort after any later fallback.
//
// Participant relay, the endpoint (R797 item 4, R808; E-R4): a pair on the hub path whose two members hold a grant
// (EDMI 14) for a consenting third member proves the path through it and then carries its data there, before the
// hub: direct, then the consenting relay, then the creator's hub. The pair seals each frame end to end and keeps it
// until acknowledged (eden_room_m3b_relay_stage); the core wraps it for the one hop (relay_wrap) and opens what the
// relay forwards (relay_open). Relay datagrams (`EDMR\x01`) travel raw on the room socket and are classified with
// eden_room_m3b_relay_frame in the raw intercept, before the room transport. A lost route, or no delivery progress
// through it for the stall time, rewinds the unacknowledged frames (relay_lost) onto the hub in order.
//
// Privacy: traces carry counts and kinds only, never an ID, address, port or key.

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "network/p2p/hub.h"
#include "network/p2p/lan.h"
#include "network/p2p/types.h"
#include "network/p2p/volunteer.h"
#include "network/admission_tunnel.h"
#include "network/raw_intercept.h"
#include "network/standby_leg.h"

struct eden_room_m3c_seat; // eden_room_v3.h (the adapter's): the seat's session (0.3.2 one path system)

namespace Network::P2P {

class AdmissionGuest; // admission_guest.h (0.3.2)

/// True when this build links the pair calls (an adapter with eden_room_m2).
bool PairsAvailable();
/// True when this build also links the core's direct-path recovery (eden_room_m3b_recovery).
bool RecoveryAvailable();

class CodeRoomPairs {
public:
    /// What the engine sends through its room member. Each call only queues; any thread.
    struct Sink {
        /// `0x1b || member || frame` to the hub for that member; false when it was not queued.
        std::function<bool(std::span<const std::uint8_t, 16> member, std::span<const std::uint8_t> frame)> relay;
        /// A raw datagram from the member's room socket; failed runs if the socket refuses it.
        std::function<void(const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed,
                           std::function<bool()> allow)> datagram;
        /// 0.3.2: as `datagram`, and `sent` runs right after the socket accepted the datagram (never after a refusal;
        /// on the sending thread, without blocking). Only direct stream frames use it, for the core's timing sample.
        /// Unset: those frames go through `datagram` and give no sample.
        std::function<void(const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed,
                           std::function<bool()> allow, std::function<void()> sent)> datagram_sent;
        /// A room message that arrived over a pair, delivered as if the room had sent it.
        std::function<bool(std::span<const std::uint8_t> message)> deliver;
        /// R1002/R1005: addressed copies of one game broadcast through the room (the hub route), all or none; with a
        /// nonzero `reserve` (entries) only while the member's send list plus that many stays at its half mark.
        /// False when nothing was queued.
        /// Unset: every broadcast stays one room broadcast.
        std::function<bool(std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve)> room;
        /// `0x1a || frame` from this member to the hub (its voting key); false when not queued (offered again).
        std::function<bool(std::span<const std::uint8_t> frame)> control;
        /// M3b part 3b: a standby leg on the member's room socket (RoomMember::MakeStandbyLeg); null if none.
        std::function<std::unique_ptr<Network::StandbyLeg>(bool candidate, std::vector<Network::StandbyPeer> peers)>
            standby;
    };
    struct Counters {
        std::uint32_t pairs = 0;     ///< Introduced pairs alive now.
        std::size_t early_checks = 0; ///< Check datagrams held for the next ask.
        std::uint32_t proved = 0;    ///< Pairs with a proved direct route (ever).
        std::uint32_t direct = 0;    ///< Pairs whose outgoing direct path became active (ever).
        std::uint32_t fallbacks = 0; ///< Falls back to the hub (ever, each time).
        std::uint32_t recovered = 0; ///< Returns to the direct path after a fallback (ever, each time).
        /// R828 item 1a: ACK timeouts a direct path was held through (its unacknowledged frames copied on the hub).
        std::uint32_t holds = 0;
        std::uint64_t sent_hold = 0; ///< Copies of direct frames those holds put on the hub (not in sent_hub).
        /// R1004 B: one-to-one packets sent sealed on the stream lane because eight awaited acknowledgement on a
        /// direct path (the path stays direct), and those the lane did not seal (dropped, no fallback).
        std::uint64_t window_streamed = 0;
        std::uint64_t window_dropped = 0;
        /// R1248: one-to-one packets a pair's detour (a room route's carrier or the creator) carried sealed on the
        /// pair's stream lane, as its broadcast copies (so also counted in stream_sent and stream_sent_relay, never in
        /// sent_direct).
        std::uint64_t unicast_detoured = 0;
        std::uint32_t stream_unstrikes = 0; ///< R1003 B3: strikes cleared by stream progress.
        std::uint64_t stream_holds = 0;     ///< R1003 B1: the core's stream holds on the pairs alive now.
        std::uint64_t recovery_sent = 0;     ///< Recovery datagrams this engine put on the socket.
        std::uint64_t recovery_received = 0; ///< Recovery datagrams a pair authenticated.
        std::uint64_t sent_direct = 0;
        std::uint64_t sent_hub = 0;
        std::uint64_t delivered = 0;
        std::uint64_t refused = 0; ///< Pair payloads that were not a room message from the pair's member.
        std::uint32_t relay_consents = 0; ///< Relay consent snapshots (EDMI 13) opened on this member's control.
        std::uint32_t relay_grants = 0;   ///< Relay grant material (EDMI 14) received for installation (E-R4/E-R5).
        std::uint32_t route_reports = 0;  ///< Route reports (EDMI 15) sealed and queued for the coordinator.
        std::uint32_t room_routing = 0;   ///< 0.3.2: 1 when this member's control agreed in-room routing (bit 2).
        // 0.3.2 route timing, log and test output only (why a member reports or not):
        std::uint64_t route_notes = 0;         ///< Stream sends noted to the core (note_stream_dispatch accepted).
        std::uint64_t route_notes_refused = 0; ///< Notes the core refused (frame not the pair's current stream).
        std::uint64_t route_sampled_at = 0;    ///< The newest sampled_at_ms read for the last report attempt.
        std::uint64_t route_sampled_moved = 0; ///< When (engine ms) that value last advanced.
        std::uint64_t route_report_skips = 0;  ///< Report v2 attempts the core did not seal (not due).
        std::uint64_t route_unsampled = 0;     ///< Report v2 attempts with no live leg sample at all.
        std::uint32_t relay_answers = 0;  ///< Answers (EDAE 10) to the coordinator's relay collections, queued.
        /// E-R4, the endpoint path. Routes installed from grant material for one of this member's pairs, each only
        /// once the core gave its EDMR nonce at install (R808).
        std::uint32_t relay_routes = 0;
        std::uint32_t relay_proved = 0;  ///< Routes whose path proof through the relay completed.
        std::uint32_t relay_lost = 0;    ///< Routes dropped (leg, refusal, consent, roster, member, replacement).
        std::uint32_t relay_rewound = 0; ///< No progress through the relay: its unacknowledged frames went to the hub.
        std::uint32_t relay_returned = 0; ///< R1250 B: routes that ended after a healthy return's drain (EDMI 21).
        std::uint32_t relay_released = 0; ///< E-R6: routes this member released (EDMI 16) once direct both ways.
        std::uint32_t relay_notices = 0;  ///< E-R6: coordinator release notices (EDMI 16) opened on the control.
        std::uint64_t sent_relay = 0;      ///< Pair data frames handed to the socket for the relay.
        std::uint64_t delivered_relay = 0; ///< Room messages delivered that arrived through a relay.
        /// Failed opens under our route nonce, including proof declines (late flights and bad tags alike).
        std::uint64_t relay_rejected = 0;
        std::uint64_t relay_proof_rejected = 0; ///< Subset declined by the proof opener.
        std::uint64_t relay_stream_rejected = 0; ///< Subset: a relay Stream frame that did not open (R1356: early announce).
        /// E-R5, the forwarder (this member as the relay of another pair; core bounds, see pair_engine.cpp).
        std::uint32_t forward_grants = 0;       ///< Grants installed on this member's forwarder (replacements too).
        std::uint32_t forward_ended = 0;        ///< Forwarding grants ended (consent, roster, pair, fence, release...).
        std::uint64_t forward_queued = 0;       ///< Envelopes the core accepted for forwarding.
        std::uint64_t forward_refused = 0;      ///< Envelopes under the grant's nonce the core refused (replays too).
        std::uint64_t forwarded = 0;            ///< Envelopes dispatched onto the raw queue.
        std::uint64_t forwarded_bytes = 0;      ///< Their bytes, spent on the core's forwarder window, not ours.
        std::uint64_t forward_window_full = 0;  ///< Passes that left queued envelopes for the window to reopen.
        std::uint32_t forward_peaks_refused = 0; ///< The core refused the application's peaks on a new forwarder.
        /// R1002 C6, the game's broadcast stream (per pair in the counts lines; these are the sums).
        std::uint64_t stream_sent = 0;       ///< Copies sealed on a stream lane (a failed UDP send still counts).
        std::uint64_t stream_received = 0;   ///< Stream copies opened and delivered (bare acknowledgements excluded).
        /// Highest accepted sequence - frames accepted, per pair and term, summed (a lost bare ACK counts too; a late
        /// frame lowers it again).
        std::uint64_t stream_missing = 0;
        std::uint64_t stream_late = 0;       ///< Copies delivered below the highest accepted sequence at the time.
        std::uint64_t stream_acks = 0;       ///< Bare stream acknowledgements sent.
        std::uint64_t hub_copies = 0;        ///< Plain addressed copies queued for the hub, per recipient.
        std::uint64_t single_broadcasts = 0; ///< Broadcasts this guest left as one room broadcast (per frame).
        std::uint64_t single_for_reserve = 0; ///< Of those, because the hub copies would pass the half mark (R1005).
        std::uint32_t stream_stalls = 0;     ///< Fallbacks the stream's stall started.
        /// R1006 (G7): gameplay copies through a volunteer (DATA only; in stream_sent / stream_received too).
        std::uint64_t stream_sent_relay = 0;
        std::uint64_t stream_received_relay = 0;
        std::uint64_t stream_budget_hub = 0;    ///< Copies the sender's relay allowance sent by the hub instead.
        std::uint64_t stream_relay_refused = 0; ///< Relayed copies the raw queue refused (lost, never resent).
        /// R1006 B8, this member as a volunteer (the core's forwarder stream stats).
        std::uint64_t forward_stream = 0;
        std::uint64_t forward_stream_budget_dropped = 0;
        /// FFI batch 1 row 3b: stream copies this helper dropped because it holds no route for it (refused, released,
        /// never granted).
        std::uint64_t forward_stream_unrouted = 0;
        std::uint64_t forward_stream_send_dropped = 0;
        // 0.3.2, this member as an admission carrier (R1265 D; counts only).
        std::uint32_t carrier_begun = 0;              ///< 1 once the core took this member as a possible carrier.
        std::uint64_t carrier_controls = 0;           ///< Nominations, creator replies, route grants/closes applied
                                                      ///< (EDMI 22/23/24).
        std::uint64_t carrier_controls_refused = 0;   ///< ... refused.
        std::uint64_t carrier_replies = 0;            ///< Of carrier_controls: creator replies (EDMI 23) sent down.
        std::uint64_t control_unknown = 0;            ///< Control frames of a kind with no case here: dropped, counted.
        std::uint32_t control_unknown_kind = 0;       ///< ... the last such kind (EDMI byte 5).
        std::uint64_t carrier_datagrams = 0;          ///< EDRA datagrams the carrier took (handshake or tunnel).
        std::uint64_t carrier_datagrams_refused = 0;  ///< ... it did not take (forged, foreign, over budget).
        std::uint64_t carrier_udp_sent = 0;           ///< Datagrams it sent on (guest or creator leg).
        std::uint64_t carrier_udp_refused = 0;        ///< ... the socket queue refused.
        std::uint64_t carrier_udp_bytes = 0;          ///< UDP payload bytes of carrier_udp_sent.
        // R25 (Ruling 1332): the tunnel's forwarding by direction. "Down" is from the creator's room tuple toward the
        // carried guest, "up" everything else. Bytes are the received EDRA datagrams' UDP payload. A tunnel datagram
        // never waits in a queue (admission_tunnel.rs forward): one not forwarded was over the direction's byte
        // window or did not open (no reason split exists in the core's result).
        std::uint64_t carrier_down_forwarded = 0;
        std::uint64_t carrier_down_bytes = 0;
        std::uint64_t carrier_down_refused = 0;
        std::uint64_t carrier_down_refused_bytes = 0;
        std::uint64_t carrier_up_forwarded = 0;
        std::uint64_t carrier_up_bytes = 0;
        std::uint64_t carrier_up_refused = 0;
        std::uint64_t carrier_up_refused_bytes = 0;
        // R1334: this member as the relay of a room route's game stream, per direction ([0] from the grant's first
        // leg, [1] from its second) and per step. in = envelopes of a live room grant offered to the core.
        std::uint64_t room_stream_in[2] = {0, 0};
        std::uint64_t room_stream_forwarded[2] = {0, 0};     ///< Put on the raw queue toward the far leg.
        std::uint64_t room_stream_share_refused[2] = {0, 0}; ///< Past this pass's forwarding share (ForwardPerPass).
        std::uint64_t room_stream_queue_refused[2] = {0, 0}; ///< The member's raw queue refused it.
        std::uint64_t room_stream_core_none[2] = {0, 0};     ///< The core answered OK and submitted nothing.
        std::uint64_t room_stream_core_refused[2] = {0, 0};  ///< The core refused it (check, replay or allowance).
        std::uint64_t room_stream_no_consent = 0;            ///< A room grant's envelope with no consent snapshot.
        std::uint64_t carrier_flights = 0;            ///< Handshake flights put on the control (EDMI 23).
        std::uint64_t carrier_flights_refused = 0;    ///< ... the control queue refused: dropped, the seat stays.
        std::uint32_t carrier_ticks = 0;              ///< Worker ticks while a nomination was live (R1270).
        // 0.3.2 volunteering: an outside route on this member's forwarder (volunteer.h; counts only).
        std::uint64_t volunteer_forwarded = 0;     ///< Outside-route datagrams queued under this pass's share.
        std::uint64_t volunteer_share_closed = 0;  ///< Outside frames offered while the share was used up.
        std::uint64_t volunteer_share_refused = 0; ///< No forwarder could be made for the share.
        std::uint64_t volunteer_reclaims = 0;        ///< Room grants for a blocked pair (outside route reclaimed).
        std::uint64_t volunteer_join_reclaims = 0;   ///< Joins of this room that needed the place (route reclaimed).
        std::uint64_t volunteer_reclaim_refused = 0; ///< The core refused the marker read (result counted).
    };

    virtual ~CodeRoomPairs() = default;

    /// Before the Join: where the engine sends.
    virtual void Bind(Sink sink) = 0;
    /// The member's service thread: a control or relay frame from the room (body without the type byte).
    virtual void OnFrame(std::uint8_t type, std::span<const std::uint8_t> body) = 0;
    /// Any thread: offered each unicast room message; true when a pair carries it.
    virtual bool Route(std::span<const std::uint8_t> message) = 0;
    /// The member's raw intercept: the guest demux for the room's tuple, probes and direct frames of the pairs, and
    /// the engine's timers on the idle hook.
    virtual Network::RawIntercept MakeIntercept(const Endpoint& room) = 0;
    /// 0.3.2: this guest's room connection runs in a member's tunnel (admission through a member). Set before
    /// MakeIntercept: the intercept then opens the tunnel's datagrams for ENet. Null for everyone else.
    virtual void SetAdmission(std::shared_ptr<AdmissionGuest> admission) {
        (void)admission;
    }
    /// FFI-CHANGES-paths R3: the seat's session from the join (eden_room_m3c_seat_take), owned from here: the tunnel
    /// resumes the seat through the room's lanes when its path is lost. A direct seat's is stopped (no tunnel yet).
    virtual void InstallSeat(eden_room_m3c_seat* seat) {
        (void)seat; // only a guest's engine takes one (room_v3.cpp gives it to that engine alone)
    }
    /// The tunnel the room member's next Join runs in (AttachCodeRoomPairs stages it), or null.
    virtual std::shared_ptr<Network::AdmissionTunnel> Tunnel() const {
        return nullptr;
    }
    virtual Counters Count() const = 0;
    /// One pair as the engine holds it now (tests and diagnostics; no member id, key or handle address).
    struct PairView {
        std::uint64_t instance = 0;    ///< The engine's serial of the introduction that opened this pair's handle.
        std::uint64_t incarnation = 0; ///< The peer's last accepted switch offer (0: none).
        std::optional<Endpoint> route; ///< The proved direct tuple.
        bool direct = false;           ///< Our outgoing direct path is active.
        bool retained = false;         ///< Installed in the next term by a planned hand-over (carried past it).
    };
    virtual std::vector<PairView> PairsNow() const {
        return {};
    }
    /// True once this member's voting key is queued for the hub (planned hand-over builds only).
    virtual bool VoterKeySent() const {
        return false;
    }
    /// Participant-relay consent (Ruling 763, default off): where the engine reads the player's setting. The member's
    /// service thread asks on each pass and, once it has a roster, sends its relay intent (EDMI 12) on its control
    /// when the answer is on, and again when it changes after an on for the same roster. Never asked when unset.
    /// The function must be thread-safe and quick. Any thread; ignored by an engine without the relay calls.
    virtual void SetRelayConsentSource(std::function<bool()> source) {
        (void)source;
    }
    /// Test builds only (EDEN_P2P_PLANNED_FIXTURES): while it answers true, this member installs no grant that names
    /// it as relay, as a member whose places are taken would; the refusal (Ruling 1342 2) then goes out as in the
    /// product. Ignored by every other build.
    virtual void SetRelayRefusalForTest(std::function<bool()> refuse) {
        (void)refuse;
    }
    /// Test builds only (EDEN_P2P_PLANNED_FIXTURES): a member whose pair tuple is `wire_end` (the fixture's pair wire)
    /// is reached at `real` (its real socket) by this seat's member lanes. Ignored by every other build.
    virtual void SetMemberTupleForTest(const Endpoint& wire_end, const Endpoint& real) {
        (void)wire_end;
        (void)real;
    }
    /// Players this member currently relays for (its forwarder's grant, E-R5). Any thread.
    virtual std::uint32_t RelayingFor() const {
        return 0;
    }
    /// 0.3.2 volunteering (volunteer.h), own gameplay first: runs `forward` with this member's one forwarder under the
    /// engine's lock, after the member's own traffic and its room's grants took their share of this pass. `allow`
    /// tells `forward` whether the pass's share has room left; `forward` returns whether it queued a datagram (it
    /// must only queue: nothing is sent, waited for or ticked under the lock). -1 when this engine offers no share
    /// (not in a room, departing, no forwarder), else 1 when a datagram was queued and 0 when not. The volunteer's
    /// worker thread; never re-enters the engine.
    virtual int VolunteerForward(const std::function<bool(eden_room_m3b_relay_forwarder*, bool allow)>& forward) {
        (void)forward;
        return -1;
    }
    /// 0.3.2 volunteering: this member is in a live room (its own match for the volunteer: nothing new). Any thread.
    virtual bool InRoom() const {
        return false;
    }
    /// 0.3.2 volunteering: a blocked pair of this room needs the forwarding place back; taken once. Any thread.
    virtual bool TakeVolunteerReclaim() {
        return false;
    }
    /// Graceful leave, on the member's network thread under its lock: true when this member carries its departure
    /// vote on its current control (it certifies and no hand-over runs). From then on it answers only the
    /// electorate proposal, as a leaver; nothing else it sends matters any more.
    virtual bool BeginDeparture() {
        return false;
    }
    /// Graceful leave: the departure vote is with the member's queue (same thread as BeginDeparture).
    virtual bool DepartureVoted() const {
        return false;
    }
    /// A guest's part in a planned hand-over so far (all false in an ordinary room).
    struct HandOverView {
        bool cohort = false;   ///< The creator's live cohort (EDMI 6) is pinned.
        bool voted = false;    ///< This member's lease ballot (EDAE 2) is queued.
        bool snapshot = false; ///< The live snapshot (EDMI 3) is held.
        bool removal_voted = false;     ///< This member's transition ballot (EDAE 5) is queued.
        bool removal_committed = false; ///< Both certificate halves verified: the cohort is the guests alone.
        bool asked = false;    ///< This member asked for the next term's lease (its turn, with every route).
        bool leased = false;   ///< This member holds the next term's lease and sent its certificate.
        bool followed = false; ///< This member verified a successor's certificate and follows it on their pair.
        bool ended = false;    ///< No successor within 20 s of the removal: the room ends.
        bool voted_next = false; ///< This member voted for another member's next-term request (and is held to it).
        bool restored = false; ///< Successor: its adapter is restored. Transport installation follows.
        bool reported = false; ///< Follower: greeted by the successor; its key and EDAE 7 are queued.
    };
    virtual HandOverView HandOver() const {
        return {};
    }

    // The swap after a hand-over (M3). Call these off the member's network thread.

    /// Successor (HandOver().leased): restores the room from the live snapshot on this member's socket, still held
    /// by its member. No progress report until the transport has been installed. Null on failure.
    virtual std::shared_ptr<CodeRoomHub> OpenSuccessor(const SessionOptions& options,
                                                       std::shared_ptr<StepTimeline> timeline,
                                                       AdoptedSocket::Native socket, Failure& failure) {
        (void)options;
        (void)timeline;
        (void)socket;
        failure = Failure::BackendUnavailable;
        return nullptr;
    }
    /// Called once inside Room::Create after ENet installation, before the old connection drains.
    virtual bool ReportInstalled() {
        return false;
    }
    /// Follower (HandOver().followed): the successor's proved tuple, where this member returns from its own.
    virtual std::optional<Endpoint> SuccessorRoute() const {
        return std::nullopt;
    }
    /// Follower, after its member detached from the old room: switches to the follower control (the old one and
    /// every pair end here) for the return. Re-attach the engine and join the successor with ReturnGate as the gate.
    /// Follower, once the successor admitted it: this change is over, and the member is ready for the next one.
    virtual void SettleReturn() {}
    virtual bool PrepareReturn() {
        return false;
    }
};

/// A follower's join gate for its return: the Join may go once the successor's roster and map are open and this
/// member's voting key and its report of the followed lease (EDAE 7) are with the member's queue, ahead of the Join
/// on the same channel.
inline std::function<bool()> ReturnGate(const std::shared_ptr<CodeRoomPairs>& pairs) {
    return [pairs] { return pairs->HandOver().reported; };
}

/// True when this build links the planned hand-over calls (an adapter with eden_room_m3).
bool HandOverAvailable();
/// True when this build links the M3b planned-flow calls (freeze collection, manifest, Prepare; R760 b) and the
/// shared direct Leave qualifier (pin cb478e8, R838).
bool PlannedAvailable();
/// True when the planned flow also has the authenticated rollback (EDAE 18 Abort; adapter pin 0a13041d2 or later).
bool PlannedAbortAvailable();
/// True when a survivor verifies the Prepare (manifest_open with the derived survivors roster; pin 2358e7c2d).
bool PlannedVerifyAvailable();
/// True when the planned collection's on-demand check of each proved leg is built (kind 19, pin 692daa4, R854).
bool HandOverCheckAvailable();
/// True when volunteers also carry the gameplay stream (R1006 G7, eden_room_m3b_relay_stream_*).
bool RelayStreamAvailable();
/// True when this build links the participant-relay calls (intent, consent, grant, route report and the collection's
/// graph; API of df8d372; pin 95b8933).
bool RelayIntentAvailable();

/// The engine's outputs through `member` (held weakly). A hand-over's commit points the engine at the bound member
/// with this (RoomMember::CommitNext), after the shadow joined with AttachCodeRoomPairs.
template <typename Member>
CodeRoomPairs::Sink MemberSink(const std::shared_ptr<Member>& member) {
    std::weak_ptr<Member> weak = member;
    CodeRoomPairs::Sink sink;
    sink.relay = [weak](std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        return m && m->SendCodeRoomRelay(id, frame);
    };
    sink.datagram = [weak](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed,
                           std::function<bool()> allow) {
        if (auto m = weak.lock()) {
            const std::array<std::uint8_t, 4> ip{static_cast<std::uint8_t>(to.ip >> 24),
                                                 static_cast<std::uint8_t>(to.ip >> 16),
                                                 static_cast<std::uint8_t>(to.ip >> 8),
                                                 static_cast<std::uint8_t>(to.ip)};
            m->SendRawDatagram(ip, to.port, std::move(bytes), std::move(failed), std::move(allow));
        }
    };
    sink.datagram_sent = [weak](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed,
                                std::function<bool()> allow, std::function<void()> sent) {
        if (auto m = weak.lock()) {
            const std::array<std::uint8_t, 4> ip{static_cast<std::uint8_t>(to.ip >> 24),
                                                 static_cast<std::uint8_t>(to.ip >> 16),
                                                 static_cast<std::uint8_t>(to.ip >> 8),
                                                 static_cast<std::uint8_t>(to.ip)};
            m->SendRawDatagram(ip, to.port, std::move(bytes), std::move(failed), std::move(allow), std::move(sent));
        }
    };
    sink.deliver = [weak](std::span<const std::uint8_t> message) {
        auto m = weak.lock();
        return m && m->DeliverCodeRoomMessage(message);
    };
    sink.room = [weak](std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
        auto m = weak.lock();
        return m && m->SendCodeRoomProxies(copies, reserve);
    };
    sink.control = [weak](std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        return m && m->SendCodeRoomControl(frame);
    };
    sink.standby = [weak](bool candidate,
                          std::vector<Network::StandbyPeer> peers) -> std::unique_ptr<Network::StandbyLeg> {
        auto m = weak.lock();
        return m ? m->MakeStandbyLeg(candidate, std::move(peers)) : nullptr;
    };
    return sink;
}

/// Installs a guest's pairs on its room member before the Join (Member: Network::RoomMember). The member keeps the
/// engine alive through its hooks; the engine holds the member weakly. Leave clears the hooks.
template <typename Member>
void AttachCodeRoomPairs(const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                         const Endpoint& room) {
    pairs->Bind(MemberSink(member));
    member->SetNextCodeRoomHooks(
        [pairs](std::uint8_t type, std::span<const std::uint8_t> body) { pairs->OnFrame(type, body); },
        [pairs](std::span<const std::uint8_t> message) { return pairs->Route(message); }, pairs.get());
    member->SetNextCodeRoomDeparture({[pairs] { return pairs->BeginDeparture(); },
                                      [pairs] { return pairs->DepartureVoted(); }});
    member->SetRawIntercept(pairs->MakeIntercept(room));
    if (auto tunnel = pairs->Tunnel()) {
        member->SetNextAdmissionTunnel(std::move(tunnel)); // 0.3.2: the room connection in a member's tunnel
    }
    SetVolunteerShare(pairs); // 0.3.2: an outside route shares this member's forwarder while it is in the room
}

/// R1250 A: the room creator's own member (Member: Network::RoomMember) and the hub's creator pair engine. The member
/// offers each of its messages to the engine first (Route; false while the hub runs no such engine, so the room
/// carries it exactly as before) and takes what the engine delivers and the broadcast copies it puts through the
/// room. Each holds the other weakly. Install before the creator's Join.
template <typename Member>
void AttachCreatorPairs(const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomHub>& hub) {
    std::weak_ptr<Member> weak = member;
    hub->AttachCreatorMember(
        [weak](std::span<const std::uint8_t> message) {
            auto m = weak.lock();
            return m && m->DeliverCodeRoomMessage(message);
        },
        [weak](std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
            auto m = weak.lock();
            return m && m->SendCodeRoomProxies(copies, reserve);
        });
    member->SetCreatorRouter([weak_hub = std::weak_ptr<CodeRoomHub>{hub}](std::span<const std::uint8_t> message) {
        const auto h = weak_hub.lock();
        const auto engine = h ? h->CreatorEngine() : nullptr;
        if (!engine) {
            return false;
        }
        const bool routed = engine->Route(message);
        h->FlushCreatorDatagrams(); // its datagrams leave now, outside the engine's lock
        return routed;
    });
}

} // namespace Network::P2P

#ifdef EDEN_P2P_ROOM_M2
// network_p2p only: the guest engine over the adapter's control channel (taken with seat 0 after Join success).
struct eden_room_m2_control;
struct eden_room_v3_handle;
namespace Network::P2P {
/// take: called once, on the first control frame; returns the channel and fills its grant, or null.
using TakeGuestControl = std::function<eden_room_m2_control*(void* member_info)>;
/// 0.3.2: runs `use` with the guest's own room handle (the DHT worker it joined with), under that handle's lock;
/// empty when the guest kept none.
using WithGuestWorker = std::function<void(const std::function<void(eden_room_v3_handle*)>& use)>;
std::shared_ptr<CodeRoomPairs> MakeGuestPairs(TakeGuestControl take, std::function<void(const std::string&)> trace,
                                             std::optional<InterfaceInfo> local_pair_lan = {},
                                             WithGuestWorker worker = {});
} // namespace Network::P2P
#endif
