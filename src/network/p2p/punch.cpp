// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/punch.h"

#include <algorithm>

namespace Network::P2P {

PunchMachine::PunchMachine(Handshake& handshake_, PunchConfig config_)
    : handshake{handshake_}, config{config_} {}

bool PunchMachine::InScope(const Endpoint& endpoint) const {
    switch (ScopeOf(endpoint.ip)) {
    case AddressScope::PublicUnicast:
        return true;
    case AddressScope::Private:
        return config.accept_private;
    case AddressScope::Loopback:
        return config.accept_loopback;
    case AddressScope::Special:
        return false;
    }
    return false;
}

void PunchMachine::AddCandidate(const Endpoint& endpoint, std::uint64_t now_ms, bool verified_source) {
    if (!endpoint.IsValid() || !InScope(endpoint)) {
        return;
    }
    if (const auto t = std::find(tried.begin(), tried.end(), endpoint); t != tried.end()) {
        if (!verified_source) {
            return; // an expired hint is not probed again unless the peer proves it
        }
        tried.erase(t);
    }
    if (const auto it = std::find(candidates.begin(), candidates.end(), endpoint); it != candidates.end()) {
        if (verified_source) {
            verified[static_cast<std::size_t>(it - candidates.begin())] = true;
        }
        return;
    }
    if (candidates.size() >= config.max_candidates) {
        if (!verified_source) {
            return; // unverified hints never displace anything
        }
        // An authentic datagram proved this return path (e.g. a symmetric NAT's new port): it replaces the
        // oldest unverified candidate, or else the oldest verified one, so the list stays bounded.
        auto victim = std::find(verified.begin(), verified.end(), false);
        const std::size_t index =
            victim != verified.end() ? static_cast<std::size_t>(victim - verified.begin()) : 0;
        candidates.erase(candidates.begin() + static_cast<std::ptrdiff_t>(index));
        verified.erase(verified.begin() + static_cast<std::ptrdiff_t>(index));
    }
    candidates.push_back(endpoint);
    verified.push_back(verified_source);
    last_new_ms = now_ms;
    if (state == State::Waiting) {
        state = State::Punching;
        started_ms = now_ms;
        next_probe_ms = now_ms; // probe at once
    }
}

void PunchMachine::AddCandidates(std::span<const Endpoint> endpoints, std::uint64_t now_ms) {
    for (const auto& ep : endpoints) {
        AddCandidate(ep, now_ms, false);
    }
}

std::vector<Outgoing> PunchMachine::Tick(std::uint64_t now_ms) {
    std::vector<Outgoing> out;
    switch (state) {
    case State::Waiting:
    case State::Connected:
    case State::TimedOut:
        return out;
    case State::Lingering:
        // The peer probes until it has our ACK; OnDatagram answers each probe. Stay until the peer has been
        // quiet for linger_ms (so a lost final ACK is re-sent), but never past max_linger_ms.
        if (now_ms >= std::max(complete_ms, last_peer_rx_ms) + config.linger_ms ||
            now_ms >= complete_ms + config.max_linger_ms) {
            state = State::Connected;
        }
        return out;
    case State::Punching:
        break;
    }
    // A new path (a late DHT entry, a learned source) gets a full deadline of its own, and the deadline never
    // falls inside the discovery window: a first path that cannot work (e.g. the peer's public mapping behind
    // our own NAT, without hairpinning) must not end the session before the working one is found.
    const std::uint64_t deadline = std::max(last_new_ms + config.deadline_ms, discovery_open_until_ms);
    if (now_ms >= deadline || now_ms >= started_ms + config.max_ms) {
        if (last_peer_rx_ms == 0 && now_ms < hint_retry_until_ms) {
            // Nothing authentic ever arrived: these were only hints. Forget them and wait for the real peer.
            for (const auto& ep : candidates) {
                if (tried.size() >= config.max_tried) {
                    tried.erase(tried.begin());
                }
                tried.push_back(ep);
            }
            expired_hints += candidates.size();
            candidates.clear();
            verified.clear();
            state = State::Waiting;
            return out;
        }
        state = State::TimedOut;
        return out;
    }
    if (now_ms >= next_probe_ms) {
        const auto probe = handshake.MakeProbe();
        for (const auto& ep : candidates) {
            out.push_back({ep, probe});
        }
        next_probe_ms = now_ms + config.interval_ms;
    }
    return out;
}

void PunchMachine::CheckComplete(const Endpoint& from, std::uint64_t now_ms) {
    if (state == State::Punching && handshake.Complete()) {
        peer = from;
        complete_ms = now_ms;
        connect_ms = now_ms - started_ms;
        // Event-driven hand-off (R576): connected at once; a lost final ACK is answered by the responder on the
        // ENet socket instead of a quiet linger here. The final ACK of this datagram is still returned and sent.
        state = config.handoff_on_complete ? State::Connected : State::Lingering;
    }
}

std::vector<Outgoing> PunchMachine::OnDatagram(const Endpoint& from,
                                               std::span<const std::uint8_t> data,
                                               std::uint64_t now_ms) {
    std::vector<Outgoing> out;
    if (state == State::TimedOut || state == State::Connected || !InScope(from)) {
        return out; // out-of-scope sources are not answered (e.g. a LAN path while it is switched off)
    }
    auto outcome = handshake.OnDatagram(data);
    if (!outcome.authentic) {
        return out;
    }
    // An authentic peer reached us from this source, so it is a working path (it may be a new port chosen
    // by a symmetric NAT on the other side).
    last_peer_rx_ms = now_ms;
    if (state == State::Lingering) {
        // Only the verified path matters now; answer without changing the list.
        if (outcome.reply) {
            out.push_back({from, std::move(*outcome.reply)});
        }
        return out;
    }
    AddCandidate(from, now_ms, true);
    // Only the guest selects the event path. Returning an ACK to an opening
    // PROBE could let the host commit to a different route before our choice.
    // Send an authenticated PROBE instead. The first verified ACK still gets
    // its final ACK immediately, on exactly the selected route.
    if (config.handoff_on_complete && handshake.GetRole() == Role::Guest &&
        !handshake.PeerVerified() && outcome.reply) {
        outcome.reply = handshake.MakeProbe();
    }
    if (outcome.reply) {
        out.push_back({from, std::move(*outcome.reply)});
    }
    CheckComplete(from, now_ms);
    return out;
}

} // namespace Network::P2P
