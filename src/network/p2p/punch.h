// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Simultaneous UDP hole punching between the two peers. Pure logic with an injected clock, so it can be
// tested without sockets.
//
// Both sides send authenticated PROBEs to every candidate endpoint of the other side every interval. The first
// outbound probe opens our NAT mapping and filter for that endpoint; the peer's probes then get through.
// Authentic datagrams from an unknown source (a symmetric NAT on the other side picks a new port) are added as
// candidates. Once the handshake completes, the machine lingers briefly so the peer also completes, then reports
// Connected. If the deadline passes first, it reports TimedOut. There is no relay.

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
    std::size_t max_tried = 64;          ///< Expired unverified hints remembered so they are not probed again.
    bool accept_private = true;   ///< Private/shared-space peers (the same-NAT path); off in hairpin tests.
    bool accept_loopback = false; ///< Offline tests only.
    /// R576: report Connected as soon as the handshake completes (no linger); the caller must then install a
    /// DirectPathResponder on the room socket. Off for a bare machine; SessionOptions ships it on
    /// (EDEN_P2P_HANDOFF=linger turns it off).
    bool handoff_on_complete = false;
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
};

} // namespace Network::P2P
