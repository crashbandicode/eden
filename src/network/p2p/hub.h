// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The multi-member code room's host side (the hub): one bound UDP socket that Eden's room owns from the start,
// shared by the room's ENet transport and the adapter's admission (DHT publication, SPAKE2 handshakes, Grant).
//
// Life cycle. Open (on the session worker) binds the socket and opens the adapter host with eden_room_m1_open_host,
// whose first code derivation runs there. The frontend then creates the room on that socket with the hub as its
// CodeRoomGate and raw intercept, and joins it locally with CreatorPassword() over loopback. From then on every
// adapter call happens on the room's service thread: the intercept hands each datagram to the adapter's ingest
// before any tuple check, and the idle hook ticks the adapter, drains its marks and seat events, and publishes
// the code display and seat counts. Code rotation and an explicit reopen derive on a helper thread and commit
// back on the service thread. The adapter keeps admitting while a seat is free; members are never affected by
// admission ending (expiry or close).
//
// Privacy: logs, traces and marks never carry a code, address, port, key or member identity.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "network/adopted_socket.h"
#include "network/code_room_gate.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/session.h"
#include "network/raw_intercept.h"

// Adapter types a successor's seed borrows (network_p2p only; opaque everywhere else).
struct eden_room_m2_pair;
struct eden_room_m3_lease;
struct eden_room_m3_roster;
struct eden_room_m3_snapshot;
struct eden_room_m3_voter;
struct eden_room_m3b_plan;
struct eden_room_m3b_shadow;

namespace Network::P2P {

/// What a guest that holds the next term hands to its own room (M3). The snapshot, roster and pairs stay the
/// guest's and must outlive Restore; the lease is consumed. The socket is the guest's bound member socket, which the
/// room only sends on until the room adopts it.
struct SuccessorSeed {
    const eden_room_m3_snapshot* snapshot = nullptr;
    /// The guest's voting key. A planned successor keeps it for its own hand-over later: null once Restore took it.
    eden_room_m3_voter* voter = nullptr;
    const eden_room_m3_roster* roster = nullptr; ///< The cohort without the old creator.
    eden_room_m3_lease** lease = nullptr;
    std::uint64_t term = 0;
    /// The room's own size, from the creator's authenticated Grant: four for a room made on a Switch. It stays with the
    /// room; the core refuses any other.
    std::uint32_t capacity = 0;
    std::vector<eden_room_m2_pair*> pairs; ///< This guest's pair with each staying guest.
    std::array<std::uint8_t, 16> room{};
    std::array<std::uint8_t, 16> self{};          ///< This guest's member ID: the new coordinator.
    std::array<std::uint8_t, 4> self_address{};   ///< This guest's room address, kept.
    std::array<std::uint8_t, 32> request_digest{}; ///< Of the lease request the followers voted for.
    AdoptedSocket::Native socket = AdoptedSocket::Invalid;
    /// The guest's recovery owner (eden_room_m3b_recovery), one per physical socket: the new room keeps it so the
    /// socket's recovery send spacing survives the role change. Opaque here; null without recovery.
    std::shared_ptr<void> recovery;
    /// A planned Leave (M3b part 5, E-P1): the verified plan, both receipts and the candidate's staged legs (one
    /// per follower, confirmed Installed) take the place of `pairs`, which stays empty. All borrowed. Null plan: the
    /// leased flow (tests only).
    const eden_room_m3b_plan* plan = nullptr;
    const std::uint8_t* prepared = nullptr; ///< The Prepare receipt (EDEN_ROOM_M3B_RECEIPT_BYTES).
    const std::uint8_t* retired = nullptr;  ///< The Retire receipt (EDEN_ROOM_M3B_RECEIPT_BYTES).
    std::vector<const eden_room_m3b_shadow*> shadows;
};

/// True when this build links the multi-member code room (an adapter with the eden_room_m1 calls).
bool HubAvailable();

class CodeRoomHub;
/// The hub of the room this process hosts, if any (the room keeps it alive; it expires when the room closes).
/// Frontends read the code and seat counts from it after the create dialog is gone.
std::shared_ptr<CodeRoomHub> ActiveHub();
/// Records the hub of a room just created (any thread).
void SetActiveHub(const std::shared_ptr<CodeRoomHub>& hub);

/// A multi-member guest's raw intercept on its socket once the adapter has handed it over: late rendezvous
/// traffic (EDP3 and EDMC frames, KRPC dictionaries) and every datagram not from the room's exact tuple are
/// dropped before ENet parses them. Eden's ENet never sends a datagram starting with those bytes (its first byte
/// would set the unused compression flag).
Network::RawIntercept MakeGuestDemux(const Endpoint& room);

/// The most members of an Eden hub, the host included (the adapter enforces it as the room's capacity).
inline constexpr std::uint32_t HubCapacity = 8;

/// Seat counts of a hub, the host included (eden_room_m1_occupancy).
struct HubSeats {
    std::uint32_t capacity = 0;
    std::uint32_t reserved = 0;  ///< Handshakes holding a seat.
    std::uint32_t attaching = 0; ///< Granted, not yet joined.
    std::uint32_t members = 0;   ///< In the room.
};

/// Whether the hub still admits players.
enum class HubAdmission : std::uint8_t {
    Open,    ///< Publishing a code and admitting while a seat is free.
    Ended,   ///< The code expired or admission closed; members stay. A present host may reopen.
    Stopped, ///< The hub is gone (the room closed).
};

/// The creator's planned hand-over (M3), as far as the hub has taken it.
enum class HubHandOver : std::uint8_t {
    None,     ///< Ordinary room: unarmed, no cohort, no lease, nothing waits for a vote.
    Checking, ///< The service thread owns the precheck.
    Refused,  ///< The precheck failed before anything froze; the room carries on as before.
    Leasing,  ///< Admission and attach commits are frozen, the cohort is sealed and the lease requested.
    Retired,  ///< Leased, the live snapshot is queued on every member's control, and this term is retired.
    Removing, ///< The creator signed its removal; the guests' transition votes are awaited.
    Removed,  ///< Both halves of the removal certificate are queued for every guest.
    Attached, ///< A staying guest reported the successor's lease (EDAE 7): the old connections may go.
    Failed,   ///< Stopped after the freeze, or no successor within 20 s (fenced: no admission).
    // The M3b planned flow (R760 b). Before Retire every failure cancels: the room is kept and admits again.
    Collecting, ///< Frozen; planned roster, snapshot and collection context (EDAE 9) sent; reports awaited.
    Prepared,   ///< Manifest sealed and Prepare (EDAE 11) sent to every survivor; Installed reports awaited.
    Cancelled,  ///< A planned attempt was cancelled before Retire; the room carries on as before.
    /// Every survivor's Installed report accepted and Retire (EDAE 14) sent: the creator is fenced and the attempt
    /// can no longer cancel. The joint removal and the successor's lease follow (parts 4 and 5).
    PlannedRetired,
};

/// 0.3.4: who may take a room over, in the order they are tried (bit i: roster place i): `listed` are the guests who
/// stay, `hosts_eight` those who said in their join that they can host eight. Eden keeps the room open whatever the
/// game shows, so it comes first. A Switch (or an older Eden, which cannot say it) holds four: when more stay and only
/// such players could take over, nobody does, and the room closes for everyone (PLAN-034, decision 2; the operator has
/// not confirmed it yet: SwitchHostsUpTo is the only number to change).
inline constexpr std::size_t SwitchHostsUpTo = 4;
constexpr std::array<std::uint8_t, 2> HandOverPasses(std::uint8_t listed, std::uint8_t hosts_eight,
                                                     std::size_t staying) {
    const auto eden = static_cast<std::uint8_t>(listed & hosts_eight);
    const auto others = static_cast<std::uint8_t>(listed & ~hosts_eight);
    return {eden, staying <= SwitchHostsUpTo ? others : std::uint8_t{0}};
}

/// 0.3.2 host change (Rulings 1285 4 B, 1289 C6), the creator's side: once a transfer has started (any stage but
/// None, Refused or Cancelled) the creator nominates no member as a carrier.
constexpr bool NominatesDuring(HubHandOver stage) {
    return stage == HubHandOver::None || stage == HubHandOver::Refused || stage == HubHandOver::Cancelled;
}

/// 0.3.2 host change, the successor's side: a restored room offers no member admission (and so no outside admission);
/// a carried or outside guest of the predecessor joins again.
inline SessionOptions SuccessorOptions(SessionOptions options) {
    options.member_admission = false;
    options.outside_admission = false;
    // The frontends leave the list empty for the built-in nodes and a Session fills it in for itself. Without it a
    // player that took a room over had no node to ask, unless its stored ones answered: no code, nobody could join.
    if (options.bootstrap_nodes.empty()) {
        options.bootstrap_nodes = DefaultBootstrapNodes();
    }
    return options;
}

class CodeRoomHub final : public Network::CodeRoomGate, public std::enable_shared_from_this<CodeRoomHub> {
public:
    /// What Open hands the frontend for Room::Create.
    struct Opened {
        std::shared_ptr<CodeRoomHub> hub;
        Network::AdoptedSocket socket; ///< The bound socket; the room adopts it (closed here if never adopted).
        std::uint16_t local_port = 0;
    };

    /// Session worker: binds the socket, opens the adapter host (the first derivation runs here) and starts
    /// bootstrap name resolution. On failure `failure` says why.
    static std::optional<Opened> Open(const SessionOptions& options, std::shared_ptr<StepTimeline> timeline,
                                      Failure& failure);
    /// The successor of a planned hand-over (M3): restores the room from the live snapshot on the guest's own socket
    /// (eden_room_m3_open_successor), with a held seat and address for each staying guest. The caller then creates
    /// the room on that socket with this hub as its gate and joins it locally with CreatorPassword() and
    /// seed.self_address. Each staying guest is greeted, reports the lease it followed, and only then joins; a seat
    /// nobody returns to within 20 s is released.
    static std::shared_ptr<CodeRoomHub> Restore(const SessionOptions& options, std::shared_ptr<StepTimeline> timeline,
                                                SuccessorSeed& seed, Failure& failure);

    ~CodeRoomHub() override;
    CodeRoomHub(const CodeRoomHub&) = delete;
    CodeRoomHub& operator=(const CodeRoomHub&) = delete;

    /// The room's raw-datagram hook; keeps the hub alive while installed.
    Network::RawIntercept MakeIntercept();

    /// The local creator's room password (random, in-process only; never shown or logged).
    const std::string& CreatorPassword() const {
        return creator_password;
    }
    std::uint32_t Capacity() const {
        return capacity;
    }
    /// The room socket's bound port (a successor's: its member socket's).
    std::uint16_t LocalPort() const {
        return local_port;
    }

    /// Any thread: the code as the host screen shows it now (Inactive once admission has ended, Refreshing from the
    /// request for a fresh one on).
    CodeDisplay Display() const;
    /// Any thread: the latest seat counts.
    HubSeats Seats() const;
    /// Any thread: whether the hub is still admitting.
    HubAdmission Admission() const {
        return admission.load();
    }
    /// Any thread: asks for a fresh code (the host's explicit action), after admission ended or while a code is valid
    /// (0.3.4). The service thread starts it on its next pass, or once nobody is joining with the shown code. Ignored
    /// unless CanRequestCode() (a planned successor asks as any coordinator, Ruling 851).
    void RequestReopen() {
        if (CanRequestCode()) {
            reopen_requested.store(true);
        }
    }
    /// Any thread: whether RequestReopen() starts a fresh code now. False while a renewal runs, for 10 s after a code
    /// appeared (the core's limit), and always in a leased successor's room.
    bool CanRequestCode() const;
    /// Any thread: false in a room handed over by the leased flow (Ruling 710, tests only). It keeps the members that
    /// return and admits nobody new: no code, no fresh code, no new seat. A planned successor admits (Ruling 851).
    bool AdmitsNewPlayers() const {
        return !successor_room;
    }

    // Only the creator's bound socket can enter ENet before password Join.
    bool BindCreator(std::uint16_t port) {
        std::uint64_t empty = 0;
        const auto tuple = (std::uint64_t{1} << 48) | (std::uint64_t{0x7F000001u} << 16) | port;
        return port != 0 && creator_tuple.compare_exchange_strong(empty, tuple);
    }

    // CodeRoomGate (room service thread).
    bool RouteAllowed(const Network::CodeRoomTuple& tuple) override;
    std::optional<std::uint64_t> VerifyJoin(const Network::CodeRoomTuple& tuple,
                                            const Network::CodeRoomChallenge& challenge,
                                            std::span<const std::uint8_t> join_fields,
                                            const Network::CodeRoomProof& proof) override;
    std::optional<std::uint64_t> VerifyJoinWithReport(const Network::CodeRoomTuple& tuple,
                                                      const Network::CodeRoomChallenge& challenge,
                                                      std::span<const std::uint8_t> join_fields,
                                                      const Network::CodeRoomProof& proof,
                                                      std::size_t report_size) override;
    bool Commit(std::uint64_t seat) override;
    void Release(std::uint64_t seat) override;
    bool Departing(std::uint64_t seat) override;
    void CreatorBound(const Network::CodeRoomTuple& tuple) override;
    // M2 (room service thread): each member's control channel, rosters with their address maps, introductions of
    // each new pair of guests, and the hub's forwarding of pair frames between members.
    void Linked(Network::CodeRoomLink* link) override;
    void Joined(std::uint64_t seat) override;
    std::optional<std::uint64_t> RelayTarget(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                                             std::array<std::uint8_t, 16>& from) override;
    /// R1250 A: a member's hub-path frame for the creator's own pairs (creator links): the hub opens it.
    bool RelayToCreator(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                        std::span<const std::uint8_t> frame) override;
    /// R1250 A: the creator's own pair engine, once a seat agreed creator links (null before and without them). The
    /// creator's room member attaches to it as a guest's member attaches to its engine (Route for its messages);
    /// `deliver` and `room` take what the engine delivers and the broadcast copies it puts through the room. Any
    /// thread; the engine itself is serviced on the room's thread.
    std::shared_ptr<CodeRoomPairs> CreatorEngine() const;
    void AttachCreatorMember(std::function<bool(std::span<const std::uint8_t>)> deliver,
                             std::function<bool(std::span<const std::vector<std::uint8_t>>, std::size_t)> room);
    /// Sends what the creator's engine queued (its datagrams), outside the engine's lock. Called by whoever called
    /// into the engine, right after: the creator member's router on its sending thread, the room's thread otherwise.
    void FlushCreatorDatagrams();
    /// Tests only (with SessionOptions::test_creator_datagram): a datagram for the creator's pairs that the test's
    /// wire delivered instead of the room socket. On the room's thread or the test's.
    void CreatorDatagram(const Endpoint& from, std::span<const std::uint8_t> data);
    void RelayFailed(std::uint64_t seat) override;
    /// Participant relay (E-R3): the hub's own observation of a pair frame it carried, by its plain pair header.
    void RelayCarried(std::uint64_t from_seat, std::uint64_t to_seat, std::span<const std::uint8_t> frame) override;
    /// 0.3.2 (R1234): a carried pair STREAM frame passes only as a chair copy the core authorizes and charges.
    bool RelayAdmit(std::uint64_t from_seat, std::uint64_t to_seat, const std::array<std::uint8_t, 16>& from_word,
                    std::span<const std::uint8_t> frame) override;
    // M3 (room service thread): a member's own control frame; the hub records its voting key (enrolment only:
    // an ordinary room seals no cohort, takes no lease and waits for no vote).
    void ControlFrom(std::uint64_t seat, std::span<const std::uint8_t> frame) override;
    /// Any thread: live seats whose voting key the hub has recorded.
    std::size_t VoterKeys() const {
        return voter_keys.load();
    }
    /// Any thread: asks for the planned hand-over (the creator is leaving). The service thread prechecks the voting
    /// keys and maps of every live seat on its next pass; only then does it freeze admission and arm the room.
    /// False when this build has no hand-over or one was already asked for.
    bool CanHandOver() const {
        const auto stage = hand_over.load();
        return hands_on.load() &&
               (stage == HubHandOver::None || stage == HubHandOver::Refused || stage == HubHandOver::Cancelled);
    }
    /// `planned`: the M3b planned flow instead of the M3a lease (false until the planned rows pass, R760 b).
    bool BeginHandOver(bool planned = false);
    /// Any thread: asks the service thread to cancel a planned attempt that has not retired (kept room).
    void CancelHandOver() {
        cancel_requested.store(true);
    }
    /// Any thread: how far the hand-over has gone.
    /// Same steady-clock deadline the room service thread uses. Zero before the freeze.
    std::uint64_t PlannedDeadlineMs() const {
        return planned_deadline_ms.load();
    }

    HubHandOver HandOver() const {
        return hand_over.load();
    }
    /// Any thread: the last cancelled hand-over ended because nobody who stays can host a room of this size
    /// (HandOverPasses), so asking again does not help.
    bool NobodyFits() const {
        return nobody_fits.load();
    }
    // M3, a successor's room (room service thread): returning members are greeted, report, then join.
    std::vector<std::vector<std::uint8_t>> Greeting(const Network::CodeRoomTuple& tuple) override;
    std::optional<std::array<std::uint8_t, 4>> RestoredCreatorAddress() const override;
    void ControlBefore(const Network::CodeRoomTuple& tuple, const Network::CodeRoomChallenge& challenge, std::span<const std::uint8_t> frame) override;
    bool AddressReserved(const std::array<std::uint8_t, 4>& address, const Network::CodeRoomTuple& joining) override;
    /// 0.3.2 admission through a member: carried seats exist now; their ENet datagrams go through the tunnel.
    bool CarriedSeats() override;
    int CarriedSend(std::uintptr_t native, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                    std::size_t size) override;
    /// Counts only (R1265 D): the creator's side of admission through a member.
    struct MemberAdmissionCounts {
        std::uint64_t nominations = 0, nominations_refused = 0, flights = 0, flights_refused = 0, submitted = 0,
                      submit_refused = 0, carried_attachments = 0, carried_committed = 0, carried_refused = 0,
                      sealed = 0, seal_refused = 0, sent_bytes = 0, opened = 0, open_unmatched = 0,
                      received_bytes = 0, synthetic_swallowed = 0, open_consumed = 0, nomination_resent = 0,
                      nomination_held_over = 0; ///< Seats refused once after a transfer: their nomination is held.
        std::uint64_t service_refused = 0;      ///< admission_service calls the core did not answer with OK.
        /// 0.3.2 volunteering: outside seats (a newcomer carried by an outside volunteer; counts only).
        std::uint64_t outside_attachments = 0, outside_committed = 0, outside_refused = 0, outside_sealed = 0,
                      outside_seal_refused = 0, outside_opened = 0, outside_open_refused = 0,
                      outside_renewals_sent = 0, outside_renewal_refused = 0, outside_renewal_acks = 0,
                      outside_service_refused = 0;
        /// R25 (Ruling 1333): game copies to carried and outside seats, against each seat's down window (mirrored).
        std::uint64_t game_admitted = 0, game_dropped = 0, game_dropped_bytes = 0;
    };
    MemberAdmissionCounts MemberAdmission() const;
    /// R25: a game copy (a proxy packet of `bytes`) to the member at `to` (room service thread). False only for a
    /// carried or outside seat whose tunnel window has no game room left: the room drops that copy.
    bool AdmitGameCopy(const Network::CodeRoomTuple& to, std::size_t bytes) override;
    /// Any thread: staying guests of the predecessor this successor still waits for (zero in an ordinary room).
    std::size_t Returning() const {
        return returning.load();
    }

    /// The participant relay coordinator's counts (E-R3; all zero in a build without the relay). Counts only: never
    /// an ID, address, RTT or key, and nothing a player sees.
    struct RelayCounts {
        std::uint64_t intents = 0;          ///< EDMI 12 the pool recorded (changed or not).
        std::uint64_t intents_refused = 0;  ///< EDMI 12 of the wrong length or that the pool did not record.
        std::uint64_t consents_sent = 0;    ///< EDMI 13 snapshots queued for members.
        std::uint64_t reports = 0;          ///< EDMI 15 route reports the pool took.
        std::uint64_t reports_refused = 0;  ///< EDMI 15 of the wrong length, early, stale or malformed.
        std::uint64_t stranded = 0;         ///< New observations of a fallen pair's data carried on the hub.
        std::uint64_t allocations = 0;      ///< allocate_reported allocations.
        std::uint64_t grants_sent = 0;      ///< EDMI 14 grant material queued (endpoints and relay).
        std::uint64_t kept_on_hub = 0;      ///< Stranded pairs left on the hub: no candidate, or no allocation.
        std::uint64_t release_due = 0;      ///< Grants whose evidence lapsed (each is then released, E-R6).
        std::uint64_t collections = 0;      ///< Reachability collections opened (EDAE 9), one per new stranded need.
        std::uint64_t asked = 0;            ///< Members asked a collection (EDAE 9 on EDMI 7).
        std::uint64_t reached = 0;          ///< Reachability reports the open collection filed (EDAE 10).
        std::uint64_t proved = 0;           ///< Proved legs held now (from the core's collection graph).
        /// Of `collections`: re-collections for a pair still on the hub whose game data resumed (R828 item 6).
        std::uint64_t recollections = 0;
        /// E-R6: grants the hub released with notices (evidence lapsed, or the pair is no longer stranded).
        std::uint64_t released = 0;
        std::uint64_t releases_taken = 0;   ///< EDMI 16 from a member that freed its exact grant.
        std::uint64_t releases_refused = 0; ///< EDMI 16 of the wrong length, stale, repeated or throttled.
        std::uint64_t release_notices = 0;  ///< EDMI 16 notices queued for the other grant participants.
        std::uint64_t chair_forwarded = 0;  ///< 0.3.2: carried chair STREAM copies the core authorized.
        std::uint64_t chair_refused = 0;    ///< 0.3.2: carried STREAM frames refused (no chair allocation, allowance).
        std::uint64_t routing_capable = 0;  ///< 0.3.2: seats whose control agreed in-room routing (bit 2), now.
        /// 0.3.1 R1250 A: the creator's hub-path pair frames dropped (their member left or its seat is gone).
        std::uint64_t creator_dropped = 0;
    };
    RelayCounts Relay() const {
        RelayCounts c;
        c.intents = relay_counts.intents.load();
        c.intents_refused = relay_counts.intents_refused.load();
        c.consents_sent = relay_counts.consents_sent.load();
        c.reports = relay_counts.reports.load();
        c.reports_refused = relay_counts.reports_refused.load();
        c.stranded = relay_counts.stranded.load();
        c.allocations = relay_counts.allocations.load();
        c.grants_sent = relay_counts.grants_sent.load();
        c.kept_on_hub = relay_counts.kept_on_hub.load();
        c.release_due = relay_counts.release_due.load();
        c.collections = relay_counts.collections.load();
        c.asked = relay_counts.asked.load();
        c.reached = relay_counts.reached.load();
        c.proved = relay_counts.proved.load();
        c.recollections = relay_counts.recollections.load();
        c.released = relay_counts.released.load();
        c.releases_taken = relay_counts.releases_taken.load();
        c.releases_refused = relay_counts.releases_refused.load();
        c.release_notices = relay_counts.release_notices.load();
        c.chair_forwarded = relay_counts.chair_forwarded.load();
        c.chair_refused = relay_counts.chair_refused.load();
        c.routing_capable = relay_counts.routing_capable.load();
        c.creator_dropped = relay_counts.creator_dropped.load();
        return c;
    }

private:
    struct Impl;
    explicit CodeRoomHub(std::unique_ptr<Impl> impl);

    static bool OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t** reply, std::size_t* reply_size) noexcept;
    static void OnIdle(void* context) noexcept;
    /// 0.3.2: the receive intercept's tunnel step (RawIntercept::on_tunnel): a carried seat's ENet datagram.
    static int OnTunnel(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                        std::size_t size, std::uint8_t* out, std::size_t out_capacity, std::size_t* written,
                        std::uint32_t* from_ip, std::uint16_t* from_port) noexcept;
    /// R1250 A (Ruling 1264): the room's spare datagram, last in its pass: the creator's pair recovery.
    static void OnSpare(void* context, Network::RawIntercept::Spare& out) noexcept;

    std::unique_ptr<Impl> impl;
    std::string creator_password;
    std::uint32_t capacity = HubCapacity;
    std::uint16_t local_port = 0;
    std::atomic<HubAdmission> admission{HubAdmission::Open};
    std::atomic<bool> reopen_requested{false};
    /// The creator's exact loopback tuple once bound (1 << 48 | ip << 16 | port), 0 before (room service thread).
    std::atomic<std::uint64_t> creator_tuple{0};
    std::atomic<std::size_t> voter_keys{0};
    bool successor_room = false; // immutable after construction: the leased flow's successor (Ruling 710)
    /// 0.3.4: false while this room was taken over and somebody in it cannot move to a new host again (an older
    /// version; the service thread keeps it current), and always in the leased flow's successor.
    std::atomic<bool> hands_on{true};
    std::atomic<HubHandOver> hand_over{HubHandOver::None};
    std::mutex hand_over_request_mutex; ///< Publish mode and stage as one request across competing callers.
    std::atomic<std::uint64_t> planned_deadline_ms{0};
    std::atomic<bool> planned_requested{false};
    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> nobody_fits{false};
    std::atomic<std::size_t> returning{0};
    struct {
        std::atomic<std::uint64_t> intents{0}, intents_refused{0}, consents_sent{0}, reports{0}, reports_refused{0},
            stranded{0}, allocations{0}, grants_sent{0}, kept_on_hub{0}, release_due{0}, collections{0}, asked{0},
            reached{0}, proved{0}, recollections{0}, released{0}, releases_taken{0}, releases_refused{0},
            release_notices{0}, chair_forwarded{0}, chair_refused{0}, routing_capable{0}, creator_dropped{0};
    } relay_counts; ///< Written on the room service thread only.
    mutable std::mutex snapshot_mutex;
    CodeDisplay display;  ///< Guarded by snapshot_mutex.
    HubSeats seats;       ///< Guarded by snapshot_mutex.
};

} // namespace Network::P2P
