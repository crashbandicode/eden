// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Simultaneous UDP hole punching between the two peers. Pure logic with an injected clock, so it can be
// tested without sockets.
//
// Both sides send authenticated PROBEs to every candidate endpoint of the other side every interval. The first
// outbound probe opens our NAT mapping and filter for that endpoint; the peer's probes then get through.
// Authentic datagrams from an unknown source (a symmetric NAT on the other side picks a new port) are added as
// candidates. Once the handshake completes, the machine lingers briefly so the peer also completes, then reports
// Connected. If the deadline passes first, it reports TimedOut. The punch itself relays nothing; in a room by code a
// pair that cannot go direct is carried by the creator's hub or a consenting guest (pair_engine.h).

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "network/p2p/auth.h"
#include "network/p2p/types.h"

namespace Network::P2P {

struct PunchConfig {
    std::uint64_t interval_ms = 100;
    std::uint64_t deadline_ms = 10'000; ///< From the first candidate, extended by each new candidate.
    std::uint64_t max_ms = 120'000;     ///< Hard cap from the first candidate.
    std::uint64_t linger_ms = 1'000;     ///< After our side completes, until the peer has been quiet this long.
    std::uint64_t max_linger_ms = 5'000; ///< Linger never lasts longer than this.
    std::size_t max_candidates = 8;      ///< A verified return path replaces the oldest unverified one when full.
    std::size_t max_tried = 64;          ///< Expired unverified hints remembered so a mere repeat is not probed again.
    bool accept_private = true;   ///< Private/shared-space peers (the same-NAT path); off in hairpin tests.
    bool accept_loopback = false; ///< Offline tests only.
    /// Report Connected as soon as the handshake completes (no linger); the caller must then install a
    /// DirectPathResponder on the room socket. Off for a bare machine; SessionOptions ships it on
    /// (EDEN_P2P_HANDOFF=linger turns it off).
    bool handoff_on_complete = false;

    /// V2 candidate validation. Off for a bare machine; SessionOptions ships it on
    /// (EDEN_P2P_V2=0 turns it off). Hints (DHT values) and verified sources live in separate lists; only the room
    /// deadline (SetRoomDeadline) ends punching.
    bool v2 = false;
    std::size_t v2_pending_max = 64;     ///< Queued hints; a fresh arrival evicts the oldest never-probed one.
    std::size_t v2_active_slots = 8;     ///< Hints being retried; a first probe preempts the most-retried one.
    std::size_t v2_verified_slots = 4;   ///< Sources proven by an authentic datagram, probed every interval.
    std::uint32_t first_credits = 8;      ///< First probes of hints: bucket size ...
    std::uint32_t first_refill_per_s = 2; ///< ... and refill.
    std::uint32_t retry_credits = 16;     ///< Retries: a separate bucket, never spent on first probes.
    std::uint32_t retry_refill_per_s = 1;
    std::uint64_t retry1_ms = 1'000;      ///< Retries after the first probe ...
    std::uint64_t retry2_ms = 3'000;
    std::uint64_t hint_life_ms = 5'000;   ///< ... then the hint expires into tried (a DHT re-report re-arms it).
    std::uint64_t verified_window_ms = 10'000; ///< A verified source that does not complete by then is tried.
    std::uint32_t replies_per_source_per_s = 10; ///< Replies to authentic datagrams (ACKs, or an event guest's
    std::uint32_t replies_per_s = 40;            ///< PROBE), per source and in aggregate, rolling one second.
    std::size_t corroborated_burst = 3;   ///< Corroborated hints overtake singles at most this many in a row.
    std::size_t v2_seen_max = 256;        ///< Remembered (source, nonce) pairs: a PROBE verifies its source once.
};

struct Outgoing {
    Endpoint to;
    std::vector<std::uint8_t> data;
};

class PunchMachine {
public:
    enum class State {
        Waiting,   ///< No candidate yet.
        Punching,  ///< Probing candidates.
        Lingering, ///< Our side is complete; keep answering for a moment.
        Connected,
        TimedOut,
    };

    PunchMachine(Handshake& handshake, PunchConfig config = {});

    /// Adds endpoints learnt from the DHT. The deadline starts with the first one.
    void AddCandidates(std::span<const Endpoint> endpoints, std::uint64_t now_ms);

    /// V2: the explicit result of offering a hint, so the DHT layer marks a value delivered only once it is in.
    enum class InsertResult {
        Inserted,   ///< Queued for a first probe.
        Upgraded,   ///< Already queued or active; a second independent report raised its priority.
        Duplicate,  ///< Already queued, active or verified.
        Tried,      ///< Expired before; only a DHT re-report or the peer itself (an authentic datagram) brings it back.
        OutOfScope, ///< Invalid or not an address we send to.
        Rearmed,    ///< Expired before and reported again by the DHT: queued for one more hint life.
    };
    /// `rereport`: the DHT layer saw this already delivered value again in a later lookup (fresh evidence that the
    /// record is still served). Only such a report re-arms an expired hint; any other repeat stays Tried.
    InsertResult AddHint(const Endpoint& endpoint, int reporters, std::uint64_t now_ms, bool rereport = false);
    /// V2: never-probed hints evicted by fresh arrivals since the last call. They were not tried, so the DHT layer
    /// may deliver them again on a later report.
    std::vector<Endpoint> TakeEvicted();
    /// V2: punching ends (TimedOut) at this time and at no other (room lifetime / guest find window).
    void SetRoomDeadline(std::uint64_t ms) {
        room_deadline_ms = ms;
    }
    struct V2Stats {
        std::uint64_t probes_sent = 0;
        std::uint64_t first_probes = 0;
        std::uint64_t retries = 0;
        std::uint64_t verified_probes = 0;
        std::uint64_t preempted = 0;
        std::uint64_t overload_drops = 0;
        std::uint64_t expired = 0;
        std::uint64_t rearms = 0; ///< Opening probes of re-armed hints (drawn from the retry bucket).
        std::uint64_t replies = 0;
        std::uint64_t replies_dropped = 0;
    };
    V2Stats GetV2Stats() const {
        return v2_stats;
    }

    /// Discovery (the DHT search) may still deliver a better path until this time, so the deadline does not
    /// end punching before it. The hard cap (max_ms) still applies.
    void SetDiscoveryOpenUntil(std::uint64_t ms) {
        discovery_open_until_ms = ms;
    }

    /// Until this time, punching that never received an authentic datagram (only unverified DHT hints, which
    /// may be stale or forged) goes back to Waiting when its deadline passes instead of ending in TimedOut.
    /// The expired hints are remembered and not probed again; a verified source is always accepted. The host
    /// sets this to its code lifetime so an early junk entry cannot end the room before the guest arrives.
    void SetHintRetryUntil(std::uint64_t ms) {
        hint_retry_until_ms = ms;
    }
    /// Unverified hints that expired and were dropped (for tracing).
    std::size_t ExpiredHints() const {
        return expired_hints;
    }

    std::vector<Outgoing> Tick(std::uint64_t now_ms);
    std::vector<Outgoing> OnDatagram(const Endpoint& from, std::span<const std::uint8_t> data,
                                     std::uint64_t now_ms);

    State GetState() const {
        return state;
    }
    /// The endpoint the verified peer used. Valid from Lingering on.
    std::optional<Endpoint> PeerEndpoint() const {
        return peer;
    }
    /// Milliseconds from the first candidate to completion (0 before).
    std::uint64_t TimeToConnectMs() const {
        return connect_ms;
    }
    const std::vector<Endpoint>& Candidates() const {
        return candidates;
    }

private:
    void AddCandidate(const Endpoint& endpoint, std::uint64_t now_ms, bool verified_source);
    bool InScope(const Endpoint& endpoint) const;
    void CheckComplete(const Endpoint& from, std::uint64_t now_ms);

    Handshake& handshake;
    PunchConfig config;
    State state = State::Waiting;
    std::vector<Endpoint> candidates;
    std::vector<bool> verified; ///< Parallel to candidates: learned from an authentic datagram.
    std::uint64_t last_peer_rx_ms = 0;
    std::optional<Endpoint> peer;
    std::uint64_t started_ms = 0;
    std::uint64_t last_new_ms = 0;
    std::uint64_t complete_ms = 0;
    std::uint64_t connect_ms = 0;
    std::uint64_t next_probe_ms = 0;
    std::uint64_t discovery_open_until_ms = 0;
    std::uint64_t hint_retry_until_ms = 0;
    std::vector<Endpoint> tried; ///< Expired unverified hints, oldest first, at most max_tried.
    std::size_t expired_hints = 0;

    // ---- V2 ----
    struct Hint {
        Endpoint ep;
        std::uint64_t seq = 0; ///< Arrival order (FIFO).
        bool corroborated = false;
        bool probed = false;
        bool rearm = false; ///< Back from tried on a DHT re-report: opens from the retry bucket, never preempts.
        int retries = 0;
        std::uint64_t first_ms = 0;
    };
    struct VerifiedSource {
        Endpoint ep;
        std::uint64_t since_ms = 0;
    };
    struct Seen {
        Endpoint ep;
        Nonce16 nonce;
    };
    struct Bucket {
        std::uint64_t milli = 0;
        std::uint64_t last_ms = 0;
    };
    std::vector<Outgoing> TickV2(std::uint64_t now_ms);
    std::vector<Outgoing> OnDatagramV2(const Endpoint& from, std::span<const std::uint8_t> data,
                                       std::uint64_t now_ms);
    void Refill(Bucket& bucket, std::uint32_t cap, std::uint32_t per_s, std::uint64_t now_ms);
    bool AllowReply(const Endpoint& to, std::uint64_t now_ms);
    void RememberTried(const Endpoint& endpoint);
    void RemoveHint(const Endpoint& endpoint);
    void Verify(const Endpoint& from, std::uint64_t now_ms);
    void RebuildView();

    std::vector<Hint> pending;
    std::vector<Hint> active;
    std::vector<VerifiedSource> sources;
    std::vector<Seen> seen;
    std::vector<std::pair<Endpoint, std::uint64_t>> reply_log;
    std::vector<Endpoint> evicted;
    Bucket first_bucket;
    Bucket retry_bucket;
    std::uint64_t next_seq = 0;
    std::size_t corroborated_run = 0;
    std::uint64_t room_deadline_ms = ~std::uint64_t{0};
    V2Stats v2_stats;
};

} // namespace Network::P2P
