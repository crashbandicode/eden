// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A decentralized two-peer room: the creator gets an 8-character code; the joiner enters it. Discovery, public
// endpoint detection and rendezvous use the BitTorrent mainline DHT only (no servers of ours, no public listing;
// in a room by code the creator's hub, or a consenting guest, carries what a pair cannot send directly). On
// success the caller hands the result to Eden's ordinary room transport:
//   host:  Room::Create on connection.local_port with connection.room_password, max 2 members, adopting
//          connection.socket, then join it locally;
//   guest: RoomMember::Join(peer address, peer port, client_port = connection.local_port, password, adopting
//          connection.socket).
//
// Privacy: creating or joining publishes this device's public IP address and port to DHT nodes and to anyone
// who looks up the code.
//
// Protocols: with the mainline backend (every product build) the session runs the secure room, EDP3
// through the adapter's eden_room_v3 API: SPAKE2 with mutual confirmation and a host code that rotates
// (the adapter owns the display window and the previous code's grace). There is no fallback to the old protocol. The EDP2 path below
// (Eden's own punch machine and MAC handshake) remains only for the explicit test switches EDEN_P2P_DHT=jech and
// EDEN_P2P_MODE=b0 and for builds configured without the adapter; it cannot talk to a secure room.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "network/adopted_socket.h"
#include "network/code_room_gate.h"
#include "network/p2p/direct_path.h"
#include "network/p2p/punch.h"
#include "network/p2p/room_code.h"
#include "network/p2p/routing_cache.h"
#include "network/p2p/types.h"

namespace Network::P2P {

class CodeRoomHub;
class CodeRoomPairs;
class AdmissionGuest;

struct SessionOptions {
    std::vector<std::string> bootstrap_nodes;     ///< Empty: DefaultBootstrapNodes().
    KdfParams kdf{};
    std::uint16_t local_port = 0;                 ///< 0: the OS picks.
    bool allow_loopback = false;                  ///< Tests only.
    /// DHT nodes that must report a peer entry before it becomes a candidate. One: a single reported endpoint is
    /// accepted as a candidate subject to direct handshake verification: the authenticated
    /// handshake gates every hand-off and V2 bounds what a stranger's entry can attract (first-probe and retry
    /// credits, one fresh slot, reply limits). A second independent reporter only raises the hint's priority.
    std::size_t min_value_reporters = 1;
    bool same_nat_path = true;                    ///< Publish/use the masked LAN endpoint (tests turn it off).
    /// Test mode B0 (opt-in only, never the default): ONE lookup target, B0Target(code) =
    /// SHA-1("EDEN-P2P-B0-v1:" + the canonical code), which both sides announce (implied_port) and look up in ONE
    /// traversal on the one socket; the first valid non-self public value becomes a punch candidate (one
    /// report). No role/class ids, no class switching or symmetric refusal, no LAN path. The handshake, its
    /// keys (Argon2id), the scope filter, probing and the room hand-off are unchanged: a DHT value is only ever
    /// a hint until the authenticated handshake completes. EDEN_P2P_MODE=b0 sets it.
    bool baseline_b0 = false;
    /// DHT implementation (ResolveDhtBackend): empty is the default, mainline, which every build
    /// links unless configured with EDEN_P2P_ALLOW_JECH_ONLY=ON. "jech" is the explicit opt-in to the old node;
    /// "mainline" on a build without it fails with BackendUnavailable. EDEN_P2P_DHT sets it.
    std::string dht_backend;
    /// Tests only (EDEN_P2P_TEST_DROP_FINAL_ACK=1): do not send the ACK that completes our handshake, so the peer
    /// must complete through a later PROBE (the linger, or the DirectPathResponder after hand-off).
    bool test_drop_final_ack = false;
    /// Bootstrap names resolve in parallel off the packet loop; a name not answered by then counts as failed.
    std::uint64_t bootstrap_dns_timeout_ms = 3'000;
    /// Step marks (see StepTimeline): step name, ms since the product accepted Create/Join, and where the
    /// mark came from ("adapter", "worker", "ui", "room"). Never a code, address, port or id. Empty: no marks
    /// (they still reach `trace` as "mark ..." lines when that is set).
    std::function<void(std::string_view step, std::uint64_t ms, std::string_view source)> on_mark;
    /// Tests only: the monotonic millisecond clock of the secure room (rotation and grace without real waiting).
    /// Empty: the steady clock.
    std::function<std::uint64_t()> clock_ms;
    /// Tests only, with allow_loopback: the hub's introduction candidate for a guest whose room tuple it sees on
    /// loopback (no direct candidate otherwise). Lets a fixture carry the guests' pair datagrams itself between two
    /// non-loopback test endpoints. Empty: loopback guests get no candidate.
    std::function<Endpoint(const Endpoint& seen)> test_pair_candidate;
    /// Tests only, with allow_loopback (M3): the inverse of test_pair_candidate for the swap after a hand-over. A
    /// pair route proved between two test endpoints names the member's room socket on loopback: where a follower
    /// returns, and the tuple a successor's restored seat expects. Empty: the proved tuple as it is.
    std::function<Endpoint(const Endpoint& proved)> test_room_tuple;
    /// Tests only (M3b planned flow): while it returns true, the creator's attempt stays collecting after every
    /// report has arrived, so a fixture can end it before the manifest is sealed (an Abort by the collection
    /// nonce). The collection deadline still applies. Empty: the manifest is sealed once every report is in.
    std::function<bool()> test_hold_collection;
    /// Tests only (M3b planned flow): sees, and may alter, each Abort body (tag, then nonce or manifest digest)
    /// before it is sealed, so a fixture can deliver a stale reference. Empty: the attempt's own reference.
    std::function<void(std::span<std::uint8_t> body)> test_abort_body;
    /// Tests only (M3b planned flow): when it returns true at Retire, the creator also sends an Abort by nonce and
    /// one by digest right after its Retire (a faulty incumbent), so a fixture proves survivors refuse both.
    std::function<bool()> test_abort_after_retire;
    /// Tests only (participant relay, E-R3), with allow_loopback: while it returns true, the coordinator opens no new
    /// reachability collection (a wanted one stays wanted), so a fixture can act while one is open. Empty: none held.
    std::function<bool()> test_hold_relay_collection;
    /// Tests only (participant relay, E-R3), with allow_loopback: while it returns true, the coordinator tells no
    /// consent snapshot (as when it cannot be sent yet). Empty: none held.
    std::function<bool()> test_hold_relay_consent;
    /// Tests only (0.3.2), with allow_loopback: this member (a guest, or the creator's hub: an older host) does not
    /// offer in-room routing (capability bit 2), as an older peer in a routing build. False: as built.
    bool test_without_room_routing = false;
    /// Tests only (R1250 A), with allow_loopback: this member (or the creator's hub) offers in-room routing but not
    /// creator links (capability bit 3), as a 0.3.1 build before them. False: as built.
    bool test_without_creator_links = false;
    /// Tests only (0.3.4), also without allow_loopback: this guest does not say that it can host eight, as a Switch or an
    /// older Eden. Builds with EDEN_P2P_PLANNED_FIXTURES only.
    bool test_without_hosts_eight = false;
    /// Tests only (0.3.4), also without allow_loopback: this guest does not say that it can move to a new host more than
    /// once, as a player on 0.3.3. Builds with EDEN_P2P_PLANNED_FIXTURES only.
    bool test_without_moves_again = false;
    /// Tests only (0.3.4), also without allow_loopback: the creator's room holds this many, as one made on a Switch holds
    /// four. 0: as built (HubCapacity). Builds with EDEN_P2P_PLANNED_FIXTURES only.
    std::uint32_t test_room_capacity = 0;
    /// Tests only (Ruling 1263 B), also without allow_loopback: the creator's hub traces each route step whose inputs or
    /// result changed ("route step ..."). Builds with EDEN_P2P_PLANNED_FIXTURES only.
    bool test_route_trace = false;
    /// 0.3.2: offer admission through a room member (capability bit 4). Off until the guest, creator, carrier and
    /// routing parts are all in; tests turn it on.
    bool member_admission = false;
    /// 0.3.2: with member_admission, also admit through an outside volunteer (CONTRACT-volunteer.md): a creator keeps
    /// a standby ticket with one volunteer and seats an outside guest; a guest tries a volunteer about 6 s into a
    /// silent Join (direct wins). Using a volunteer needs no setting; carrying for others is the separate, default-off
    /// volunteering setting (volunteer.h). Off: the exact calls and packets of member admission alone. Off until all
    /// parts are green; tests turn it on.
    bool outside_admission = false;

    /// 0.3.2 product (Ruling 1289 C2): every room by code offers admission through a member and through an outside
    /// volunteer, on the creator and the guest side. Only the frontends' room-by-code options call this; rooms by
    /// address never build SessionOptions, and tests set the two flags themselves.
    void OfferCodeRoomAdmission() {
        member_admission = true;
        outside_admission = true;
    }
    /// Tests only (0.3.2), with allow_loopback, on a host: datagrams from a peer this says yes to are dropped at the
    /// room socket and none is sent to it, so a joiner can reach the room only through a member.
    std::function<bool(const Endpoint& peer)> test_drop_peer;
    /// Tests only (R1250 A), with allow_loopback, on the creator: where the creator's own pair datagrams go instead of
    /// the room socket (a test wire); the test feeds what arrives back through CodeRoomHub::CreatorDatagram.
    std::function<void(const Endpoint& to, std::vector<std::uint8_t> bytes)> test_creator_datagram;
    /// Tests only (0.3.2), with allow_loopback, on the creator: the creator routes the room but is never an
    /// intermediary candidate (its loopback ENet legs would beat any delayed guest leg). False: as built.
    bool test_creator_not_intermediary = false;
    /// Tests only (R828 item 6), with allow_loopback, built with EDEN_P2P_PLANNED_FIXTURES: while it returns true,
    /// the coordinator's last reachability collection counts as a steady window (60 s) old, so a fixture need not
    /// wait for it in real time. Only that age: a re-collection still needs a collection before, fresh carried data
    /// and no grant. It ages every collection while set, the one a repeat just opened too, so a fixture clears it
    /// once its repeat opened. (clock_ms would move every room timer.) Empty: real time. Like every hook here the
    /// field stays in all builds (SessionOptions keeps one layout for every consumer); its effect is compiled out.
    std::function<bool()> test_relay_collection_aged;
    /// Tests only (E-P1), with allow_loopback, built with EDEN_P2P_PLANNED_FIXTURES: while it returns true, the
    /// planned hand-over does not record the survivor fallbacks the hub carries, as if it had not seen them, so a
    /// fixture can show a survivor refusing a stale leg itself. Empty: every carried fallback is recorded.
    std::function<bool()> test_blind_planned_witness;
    /// Loopback fixtures can reject a sealed Retire at enqueue and submit a malformed proposal before the real one.
    std::function<bool(std::uint64_t, std::span<const std::uint8_t>)> test_accept_retire;
    std::function<void(std::vector<std::uint8_t>&)> test_removal_proposal;

    /// Persistent routing state, default OFF. Set by a frontend whose own setting enables it: the process
    /// store over the private routing file (ProcessRoutingStore). Null: no startup call, no storage, no export.
    std::shared_ptr<RoutingStore> routing_store;
    /// The permanent cold switch (EDEN_P2P_COLD=1 also sets it): always wins over `routing_store`. No storage call
    /// at all, the adapter starts with the COLD flag and an empty payload, nothing is exported or written.
    bool routing_cold = false;
    /// Tests only: replaces the adapter's routing calls (null: the shipped ones).
    std::shared_ptr<RoutingAdapter> routing_adapter;

    /// Only the tool and legacy tests opt in, even when they share a library with the frontends.
    bool allow_legacy_for_tests = false;
    /// Product callers read only EDEN_P2P_LOCAL_PORT, EDEN_P2P_NO_LAN and EDEN_P2P_COLD.
    void ApplyTestEnvironment();

    // Nothing waits for anything else: local discovery starts at once, the DHT announces and looks up as soon
    // as one node has answered, and the NAT class settles alongside.
    std::uint64_t dht_join_timeout_ms = 30'000;   ///< No DHT node by then and no local path: DHT unreachable.
    std::uint64_t nat_wait_ms = 10'000;           ///< After the first DHT node: give up on a NAT class.
    std::uint64_t host_lifetime_ms = 15 * 60'000; ///< The code expires after this.
    std::uint64_t guest_find_timeout_ms = 90'000;
    std::uint64_t search_interval_ms = 2'000;     ///< Restart a finished lookup this often (never a running one).
    /// V2: a peer value the running lookup still reports is offered to the punch machine again at most this
    /// often, so a side whose punch window expired re-arms while the peer's record is served (0: never).
    std::uint64_t rereport_ms = 1'000;
    std::uint64_t announce_interval_ms = 30'000;
    std::uint64_t broadcast_interval_ms = 500;    ///< Local discovery PROBE to the LAN broadcast address.
    std::uint64_t symmetric_grace_ms = 10'000;    ///< Both symmetric: wait this long for another path.
    /// Shipped hand-off: event-driven. The punch closes as soon as the handshake completes and a bounded
    /// DirectPathResponder on the room socket answers a lost final ACK. EDEN_P2P_HANDOFF=linger restores the
    /// linger for recovery: hand off once the peer has been quiet for 300 ms (three of its 100 ms retransmit
    /// intervals, so two lost final ACKs are still answered; it was 1 s before).
    PunchConfig punch{.interval_ms = 100,
                      .deadline_ms = 30'000,
                      .max_ms = 120'000,
                      .linger_ms = 300,
                      .handoff_on_complete = true,
                      .v2 = true};
    /// Tests: called when a candidate source yields an endpoint ("public", "lan-words"). Never log the endpoint.
    std::function<void(const char* source, const Endpoint& endpoint)> on_candidate;
    /// Tests: timing trace lines (no addresses; endpoints appear only as tags keyed by the room secret, so both
    /// peers' traces can be matched without revealing them). Empty: no trace.
    std::function<void(const std::string& line)> trace;
};

enum class Phase : std::uint8_t {
    DerivingKey,
    JoiningDht,
    DetectingNat,
    WaitingForPeer,
    Punching,
    /// 0.3.2 (Ruling 1407): direct and members failed after the room was found; the join's own volunteer search
    /// runs (the core's window, 30 s). Same text in SSC.
    LookingForVolunteer,
    Connected,
    Failed,
};

enum class Failure : std::uint8_t {
    None,
    Busy,
    NoRandomness,
    InvalidCode,
    SocketError,
    DhtUnreachable,
    CodeNotFound,
    CodeExpired,
    BothSymmetric,
    PunchTimeout,
    Cancelled,
    NoMemory, ///< The key derivation's work area (4 MiB) could not be allocated.
    BackendUnavailable, ///< The requested DHT backend is not in this build.
    NoDirectRoute,
    /// No room answers to this code: a wrong code, or one whose display window and grace (both owned by the adapter) have passed.
    CodeInvalidOrExpired,
    /// Discovery returned an unverified hint. A self echo, stale record or unreachable peer
    /// cannot establish that a live room exists.
    NoSecureAnswer,
    /// The other side speaks an incompatible direct-connection protocol revision.
    IncompatibleVersion,
    /// The room answered, authenticated, that every seat is taken.
    RoomFull,
};

/// Waiting ended with a reachable DHT. Public records are hints, not proof of a live peer.
Failure DiscoveryTimeout(Role role, std::size_t punchable_values, std::size_t symmetric_values);

/// Whether the LAN-word ids may start: once our main record has an acknowledged copy, or at once when the
/// backend does not report acknowledgements (own_main_acks is empty).
bool LanWordsAdmitted(std::optional<std::uint32_t> own_main_acks);

/// Plain text for the user.
const char* Describe(Failure failure);
const char* Describe(Phase phase);

/// Progress without addresses, ports or the code, safe to log.
struct Progress {
    Phase phase = Phase::DerivingKey;
    NatClass local_nat = NatClass::Unknown;
    NatClass peer_nat = NatClass::Unknown;
    int dht_nodes = 0;
    int nat_samples = 0;
    int candidates = 0;
    int peer_values = 0;        ///< Diagnostics: distinct raw DHT values on the peer's punchable id.
    int peer_value_reports = 0; ///< Diagnostics: most DHT nodes reporting one of them.
    int searches = 0;           ///< Diagnostics: DHT searches still running.
    bool lan_broadcast = false; ///< Local discovery is active (a qualifying LAN interface was found).
};

/// What the host screen shows for its room code, one snapshot at a time. The UI renders the code AND
/// takes the copy value from the same snapshot, so it never copies a code it is not showing. The states and the
/// numbers mirror the adapter's eden_room_v3_display out struct {u32 state; u32 remaining_seconds; u8 code[8]}.
struct CodeDisplay {
    enum class State : std::uint32_t {
        Inactive = 0,   ///< No code: a guest, or the room ended (connected, failed, cancelled).
        Refreshing = 1, ///< The next code is not acknowledged yet: no code, copy disabled.
        Current = 2,    ///< `code` holds the canonical code; `shown` is what the screen shows and copies.
    };
    State state = State::Inactive;
    /// Current only: whole seconds left in the code's window, rounded up (at least 1). nullopt when the code does
    /// not rotate (the current scheme), which shows no countdown.
    std::optional<std::uint32_t> remaining_seconds;
    std::string code;  ///< Current only: the eight canonical symbols. Empty otherwise.
    std::string shown; ///< Current only: the adapter's display form "XXXX-XXXX" (shown and copied). Empty otherwise.

    bool HasCode() const {
        return state == State::Current && code.size() == RoomCodeLength && !shown.empty();
    }
};

/// Seconds left as an authenticator shows them: rounded up, so the last partial second shows 1, not 0.
std::uint32_t CeilSeconds(std::uint64_t remaining_ms);

/// The host countdown as minutes and seconds, "m:ss" (299 -> "4:59", 60 -> "1:00", 7 -> "0:07"). The
/// value always comes from the adapter's display snapshot; no caller holds the code's lifetime.
std::string CountdownText(std::uint32_t seconds);

/// Maps a worker snapshot laid out as the adapter's eden_room_v3_display (state, ceiling seconds, eight bytes) to
/// a CodeDisplay. Fails closed: an unknown state is Inactive, a Current snapshot whose bytes are not a canonical code
/// (adapter grammar) is Refreshing (never show or copy garbage), and only Current keeps the code and seconds (0
/// becomes 1).
CodeDisplay CodeDisplayFromWorker(std::uint32_t state, std::uint32_t remaining_seconds,
                                  std::span<const std::uint8_t, 8> code);

/// Product-clock step timing. The origin is the moment the product accepted Create or Join; every mark is a
/// step name and the milliseconds since then, on the product's own monotonic clock. Thread-safe; it outlives the
/// session (the room admission and first gameplay frame are marked after the hand-off).
class StepTimeline {
public:
    using Sink = std::function<void(std::string_view step, std::uint64_t ms, std::string_view source)>;
    using Clock = std::function<std::uint64_t()>;
    StepTimeline(Sink sink, Clock clock);

    std::uint64_t Now() const; ///< The clock (ms).
    std::uint64_t Elapsed() const;
    void Mark(std::string_view step, std::string_view source);
    void MarkAt(std::string_view step, std::uint64_t ms, std::string_view source);
    /// Marks a step at most once (room admission, first gameplay frame).
    void MarkOnce(std::string_view step, std::string_view source);

private:
    Sink sink;
    Clock clock;
    std::uint64_t origin = 0;
    std::mutex mutex;
    std::vector<std::string> once;
};

/// The "first gameplay frame": the first frame presented after the room admitted both players AND the game's LDN
/// session in that room connected (Network::LdnSessionHook, reported by core's LDN service). Marks
/// "first_gameplay_frame" once on the admitted session's timeline. Called by the frontends for every presented
/// frame: one relaxed atomic load unless armed.
void MarkFirstGameplayFrame();
/// Arms the mark on room admission with the session's timeline (nullptr disarms it).
void SetGameplayTimeline(std::shared_ptr<StepTimeline> timeline);
/// The LDN-connected step without core (tests); core reports through Network::LdnSessionHook.
void NoteLdnSessionConnected();

/// Move-only: a secure-room connection owns the adapter's socket until the room adopts it.
struct Connection {
    Role role = Role::Host;
    /// The punched local port. Secure room: the port `socket` is bound to (the room adopts the socket itself).
    /// Legacy path: bind Eden's room transport to this port (the session's socket is already closed).
    std::uint16_t local_port = 0;
    /// Secure room: the adapter's own bound, nonblocking UDP socket (DHT, punch and handshake), taken with
    /// eden_room_v3_take_socket. Hand it to Room::Create (host) or RoomMember::Join (guest), which adopt it into
    /// ENet: the port is never closed and bound again. Closed once here if it is never handed over. Empty on the
    /// legacy path.
    Network::AdoptedSocket socket;
    Endpoint peer;                ///< The peer's punched endpoint.
    /// The Eden room password, set by the session itself (secure room: the adapter's password exporter). Pass it to
    /// Room::Create and RoomMember::Join as is; never show or log it. WipeRoomPassword() once it is handed over.
    std::string room_password;
    void WipeRoomPassword() noexcept;
    NatClass local_nat = NatClass::Unknown;
    NatClass peer_nat = NatClass::Unknown;
    std::uint64_t punch_ms = 0;
    /// Event-driven hand-off only: install on the room socket before Create/Join
    /// (DirectPathResponder::MakeIntercept) and Retire() on admission. Null with the linger.
    std::shared_ptr<DirectPathResponder> responder;
    std::uint32_t send_failures = 0; ///< Handshake datagrams whose send failed (incl. the final ACK).
    std::shared_ptr<StepTimeline> timeline; ///< Mark "room_admitted" on it once both members are in.

    /// Multi-member host only: the room's admission. Set it as the room's CodeRoomGate and its MakeIntercept() as
    /// the raw intercept, allow only {"127.0.0.1", 0}, create the room on `socket` with HubCapacity slots and join
    /// it locally with room_password (the hub's creator password). Null for a guest and a two-player host.
    std::shared_ptr<CodeRoomHub> hub;
    /// Multi-member guest only: answers the room's challenge for the next Join (RoomMember::SetCodeRoomProver);
    /// room_password is then unused. Empty for a two-player connection.
    Network::CodeRoomProver prover;
    std::optional<Network::CodeRoomLocalReport> local_report;
    /// Multi-member guest only, with an adapter that has the pair calls: install with AttachCodeRoomPairs before the
    /// Join, in place of MakeGuestDemux. Null otherwise (every message then stays on the hub).
    std::shared_ptr<CodeRoomPairs> pairs;
    /// Multi-member guest only: the room's capacity from the host's authenticated Grant (host included).
    std::uint32_t capacity = 0;
    /// 0.3.2: a guest whose handshake the room accepted through a member: its room connection runs in that member's
    /// tunnel (the pair engine installs it with AttachCodeRoomPairs). Null for a direct guest and everyone else.
    std::shared_ptr<AdmissionGuest> admission;
};

class Session {
public:
    using ProgressFn = std::function<void(const Progress&)>;
    using DoneFn = std::function<void(std::optional<Connection>, Failure)>;

    /// Creates a room. Code() is available at once, even before the DHT is joined.
    static std::unique_ptr<Session> Host(SessionOptions options, ProgressFn on_progress,
                                         DoneFn on_done);
    /// Joins with a code (spaces and dashes allowed).
    static std::unique_ptr<Session> Join(std::string_view code, SessionOptions options,
                                         ProgressFn on_progress, DoneFn on_done);

    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    /// The guest's typed code, or the host's code on the legacy (EDP2) path. Empty for a secure-room host: its
    /// code rotates and only CodeDisplaySnapshot() shows it.
    const std::string& Code() const {
        return code;
    }
    /// The host's code as the screen should show it now; safe from any thread, poll it (a few times a
    /// second). Secure room: Refreshing until the adapter's first acknowledged code, then the current code with
    /// its ceiling seconds. Legacy path: the one code without a countdown. Inactive once the session has ended,
    /// and always for a guest.
    CodeDisplay CodeDisplaySnapshot() const;
    /// Step marks of this attempt (the UI marks "code_shown" on it when it presents a new code).
    const std::shared_ptr<StepTimeline>& Timeline() const {
        return timeline;
    }
    /// True when this session runs the secure room (EDP3 through the adapter).
    bool SecureRoom() const {
        return secure;
    }
    void Cancel() {
        cancelled = true;
    }

private:
    Session(Role role, std::string code, SessionOptions options, ProgressFn on_progress,
            DoneFn on_done);
    void Run();
    std::optional<Connection> RunInner(Failure& failure);
    /// The secure room (room_v3.cpp): the adapter does discovery, punching and the handshake.
    std::optional<Connection> RunSecure(Failure& failure);
    /// The multi-member host (hub.cpp): opens the hub; the room is created on its socket at once.
    std::optional<Connection> RunHub(Failure& failure);
    /// The worker publishes each new snapshot here (the rotating backend: from eden_room_v3_display each tick).
    void PublishCodeDisplay(CodeDisplay snapshot);

    Role role;
    bool secure = false;
    std::string code;
    std::shared_ptr<StepTimeline> timeline;
    mutable std::mutex display_mutex;
    CodeDisplay display; ///< Guarded by display_mutex.
    SessionOptions options;
    ProgressFn on_progress;
    DoneFn on_done;
    std::atomic<bool> cancelled{false};
    std::thread worker;
};

} // namespace Network::P2P
