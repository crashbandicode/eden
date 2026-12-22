// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A decentralized two-peer room: the creator gets an eight-digit code; the joiner enters it. Discovery, public
// endpoint detection and rendezvous use the BitTorrent mainline DHT only (no servers of ours, no relay, no
// public listing). On success the caller hands the result to Eden's ordinary room transport:
//   host:  Room::Create on connection.local_port with connection.room_password, max 2 members, then join it
//          locally;
//   guest: RoomMember::Join(peer address, peer port, client_port = connection.local_port, password).
//
// Privacy: creating or joining publishes this device's public IP address and port to DHT nodes and to anyone
// who looks up the code.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "network/p2p/direct_path.h"
#include "network/p2p/punch.h"
#include "network/p2p/room_code.h"
#include "network/p2p/types.h"

namespace Network::P2P {

struct SessionOptions {
    std::vector<std::string> bootstrap_nodes;     ///< Empty: DefaultBootstrapNodes().
    KdfParams kdf{};
    std::uint16_t local_port = 0;                 ///< 0: the OS picks.
    bool allow_loopback = false;                  ///< Tests only.
    /// DHT nodes that must report a peer entry before it becomes a candidate. One (Ruling 566: "acceptance of a
    /// single reported endpoint as a candidate subject to direct handshake verification"): the authenticated
    /// handshake gates every hand-off and V2 bounds what a stranger's entry can attract (first-probe and retry
    /// credits, one fresh slot, reply limits). A second independent reporter only raises the hint's priority.
    std::size_t min_value_reporters = 1;
    bool same_nat_path = true;                    ///< Publish/use the masked LAN endpoint (tests turn it off).
    /// Test mode B0 (Ruling 566, opt-in only, never the default): ONE lookup target, B0Target(code) =
    /// SHA-1("EDEN-P2P-B0-v1:" + the eight digits), which both sides announce (implied_port) and look up in ONE
    /// traversal on the one socket; the first valid non-self public value becomes a punch candidate (one
    /// report). No role/class ids, no class switching or symmetric refusal, no LAN path. The handshake, its
    /// keys (Argon2id), the scope filter, probing and the room hand-off are unchanged: a DHT value is only ever
    /// a hint until the authenticated handshake completes. EDEN_P2P_MODE=b0 sets it.
    bool baseline_b0 = false;
    /// DHT implementation (ResolveDhtBackend): empty is the default, mainline (Ruling 572), which every build
    /// links unless configured with EDEN_P2P_ALLOW_JECH_ONLY=ON. "jech" is the explicit opt-in to the old node;
    /// "mainline" on a build without it fails with BackendUnavailable. EDEN_P2P_DHT sets it.
    std::string dht_backend;
    /// Tests only (EDEN_P2P_TEST_DROP_FINAL_ACK=1): do not send the ACK that completes our handshake, so the peer
    /// must complete through a later PROBE (the linger, or the R576 responder after hand-off).
    bool test_drop_final_ack = false;
    /// Bootstrap names resolve in parallel off the packet loop; a name not answered by then counts as failed.
    std::uint64_t bootstrap_dns_timeout_ms = 3'000;

    /// Test switches from the environment: EDEN_P2P_LOCAL_PORT (fixed UDP port, so router rules can be scoped
    /// to one seat), EDEN_P2P_NO_LAN=1 (no same-NAT path, so two seats on one LAN must use hairpinning),
    /// EDEN_P2P_MODE=b0, EDEN_P2P_DHT=jech|mainline, EDEN_P2P_HANDOFF=event|linger (event is the default) and
    /// EDEN_P2P_V2=0 (the pre-V2 candidate machine, for recovery; V2 is the default).
    void ApplyTestEnvironment();

    // Nothing waits for anything else: local discovery starts at once, the DHT announces and looks up as soon
    // as one node has answered, and the NAT class settles alongside.
    std::uint64_t dht_join_timeout_ms = 30'000;   ///< No DHT node by then and no local path: DHT unreachable.
    std::uint64_t nat_wait_ms = 10'000;           ///< After the first DHT node: give up on a NAT class.
    std::uint64_t host_lifetime_ms = 15 * 60'000; ///< The code expires after this.
    std::uint64_t guest_find_timeout_ms = 90'000;
    std::uint64_t search_interval_ms = 2'000;     ///< Restart a finished lookup this often (never a running one).
    /// V2 (R632): a peer value the running lookup still reports is offered to the punch machine again at most this
    /// often, so a side whose punch window expired re-arms while the peer's record is served (0: never).
    std::uint64_t rereport_ms = 1'000;
    std::uint64_t announce_interval_ms = 30'000;
    std::uint64_t broadcast_interval_ms = 500;    ///< Local discovery PROBE to the LAN broadcast address.
    std::uint64_t symmetric_grace_ms = 10'000;    ///< Both symmetric: wait this long for another path.
    /// Shipped hand-off (R576): event-driven. The punch closes as soon as the handshake completes and a bounded
    /// DirectPathResponder on the room socket answers a lost final ACK. EDEN_P2P_HANDOFF=linger restores the
    /// linger for recovery: hand off once the peer has been quiet for 300 ms (three of its 100 ms retransmit
    /// intervals, so two lost final ACKs are still answered; it was 1 s, R575).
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
};

/// Waiting ended with a reachable DHT. Public records are hints, not proof of a live peer.
Failure DiscoveryTimeout(Role role, std::size_t punchable_values, std::size_t symmetric_values);

/// Whether the LAN-word ids may start: once our main record has an acknowledged copy (R600), or at once when the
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

struct Connection {
    Role role = Role::Host;
    std::uint16_t local_port = 0; ///< Bind Eden's room transport to this port (socket already closed).
    Endpoint peer;                ///< The peer's punched endpoint.
    std::string room_password;
    NatClass local_nat = NatClass::Unknown;
    NatClass peer_nat = NatClass::Unknown;
    std::uint64_t punch_ms = 0;
    /// R576 event-driven hand-off only: install on the room socket before Create/Join
    /// (DirectPathResponder::MakeIntercept) and Retire() on admission. Null with the linger.
    std::shared_ptr<DirectPathResponder> responder;
    std::uint32_t send_failures = 0; ///< Handshake datagrams whose send failed (incl. the final ACK).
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

    const std::string& Code() const {
        return code;
    }
    void Cancel() {
        cancelled = true;
    }

private:
    Session(Role role, std::string code, SessionOptions options, ProgressFn on_progress,
            DoneFn on_done);
    void Run();
    std::optional<Connection> RunInner(Failure& failure);

    Role role;
    std::string code;
    SessionOptions options;
    ProgressFn on_progress;
    DoneFn on_done;
    std::atomic<bool> cancelled{false};
    std::thread worker;
};

} // namespace Network::P2P
