// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/punch.h"

#include <algorithm>
#include <optional>
#include <utility>

namespace Network::P2P {

PunchMachine::PunchMachine(Handshake& handshake_, PunchConfig config_)
    : handshake{handshake_}, config{config_} {
    first_bucket.milli = std::uint64_t{config.first_credits} * 1000;
    retry_bucket.milli = std::uint64_t{config.retry_credits} * 1000;
}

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
        if (config.v2) {
            (void)AddHint(ep, 1, now_ms);
        } else {
            AddCandidate(ep, now_ms, false);
        }
    }
}

std::vector<Outgoing> PunchMachine::Tick(std::uint64_t now_ms) {
    if (config.v2) {
        return TickV2(now_ms);
    }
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
    if (config.v2) {
        return OnDatagramV2(from, data, now_ms);
    }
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

// ---- V2 candidate validation (Ruling 570 item 2) ----
//
// Send priority on each pass: replies to authentic datagrams (bounded per source and in aggregate), probes on
// verified sources, first probes of queued hints (FIFO, corroborated first at most corroborated_burst in a row),
// then retries (+retry1_ms, +retry2_ms, expiry into tried at hint_life_ms), then the opening probes of hints a DHT
// re-report brought back from tried. First probes and retries (re-arm openings included) draw on two separate
// credit buckets. Only the room deadline ends punching; a lone PROBE verifies its source once but only a
// completed handshake (an ACK echoing our current nonce) hands off.

namespace {
template <typename List>
auto FindEp(List& list, const Endpoint& ep) {
    return std::find_if(list.begin(), list.end(), [&](const auto& item) { return item.ep == ep; });
}
} // namespace

void PunchMachine::Refill(Bucket& bucket, std::uint32_t cap, std::uint32_t per_s, std::uint64_t now_ms) {
    if (now_ms > bucket.last_ms) {
        bucket.milli = std::min<std::uint64_t>(std::uint64_t{cap} * 1000,
                                               bucket.milli + (now_ms - bucket.last_ms) * per_s);
    }
    bucket.last_ms = std::max(bucket.last_ms, now_ms);
}

void PunchMachine::RememberTried(const Endpoint& endpoint) {
    if (std::find(tried.begin(), tried.end(), endpoint) != tried.end()) {
        return;
    }
    if (tried.size() >= config.max_tried) {
        tried.erase(tried.begin());
    }
    tried.push_back(endpoint);
}

void PunchMachine::RemoveHint(const Endpoint& endpoint) {
    if (const auto it = FindEp(pending, endpoint); it != pending.end()) {
        pending.erase(it);
    }
    if (const auto it = FindEp(active, endpoint); it != active.end()) {
        active.erase(it);
    }
}

void PunchMachine::RebuildView() {
    candidates.clear();
    for (const auto& s : sources) {
        candidates.push_back(s.ep);
    }
    for (const auto& h : active) {
        candidates.push_back(h.ep);
    }
    for (const auto& h : pending) {
        candidates.push_back(h.ep);
    }
}

PunchMachine::InsertResult PunchMachine::AddHint(const Endpoint& endpoint, int reporters, std::uint64_t now_ms,
                                                 bool rereport) {
    if (!config.v2) {
        AddCandidate(endpoint, now_ms, false);
        return InsertResult::Inserted;
    }
    if (!endpoint.IsValid() || !InScope(endpoint)) {
        return InsertResult::OutOfScope;
    }
    if (FindEp(sources, endpoint) != sources.end()) {
        return InsertResult::Duplicate;
    }
    const bool corroborated = reporters >= 2;
    bool rearm = false;
    if (const auto t = std::find(tried.begin(), tried.end(), endpoint); t != tried.end()) {
        // R632: the peer's record is still being served. The other side may only now have found ours and opened
        // its own window, so this side must be probing again for the two windows to overlap. A mere repeat (the
        // same value offered again without a new DHT report) stays retired.
        if (!rereport) {
            return InsertResult::Tried;
        }
        tried.erase(t);
        rearm = true;
    }
    for (auto* list : {&pending, &active}) {
        if (const auto it = FindEp(*list, endpoint); it != list->end()) {
            if (corroborated && !it->corroborated) {
                it->corroborated = true; // keeps its arrival order among the corroborated
                return InsertResult::Upgraded;
            }
            return InsertResult::Duplicate; // a re-report of a live hint adds nothing: no burst
        }
    }
    if (pending.size() >= config.v2_pending_max && !pending.empty()) {
        // Fresh arrivals always get in: drop the oldest never-probed hint (it may come back on a later report),
        // or else the most-retried preempted one (it has been tried). A re-armed hint that never reopened goes
        // back to tried, so only a later re-report brings it back.
        auto victim = pending.end();
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (!it->probed && !it->rearm && (victim == pending.end() || it->seq < victim->seq)) {
                victim = it;
            }
        }
        if (victim == pending.end()) {
            victim = std::max_element(pending.begin(), pending.end(), [](const Hint& a, const Hint& b) {
                return a.retries != b.retries ? a.retries < b.retries : a.seq > b.seq;
            });
            RememberTried(victim->ep);
        } else {
            evicted.push_back(victim->ep);
        }
        pending.erase(victim);
        ++v2_stats.overload_drops;
    }
    pending.push_back(Hint{.ep = endpoint, .seq = next_seq++, .corroborated = corroborated, .rearm = rearm});
    if (state == State::Waiting) {
        state = State::Punching;
        if (started_ms == 0) {
            started_ms = now_ms;
        }
    }
    RebuildView();
    return rearm ? InsertResult::Rearmed : InsertResult::Inserted;
}

std::vector<Endpoint> PunchMachine::TakeEvicted() {
    return std::exchange(evicted, {});
}

bool PunchMachine::AllowReply(const Endpoint& to, std::uint64_t now_ms) {
    std::erase_if(reply_log, [&](const auto& entry) { return entry.second + 1000 <= now_ms; });
    const auto from_source = std::count_if(reply_log.begin(), reply_log.end(),
                                           [&](const auto& entry) { return entry.first == to; });
    // The first verified ACK needs one reply even when PROBEs saturate both buckets.
    const std::size_t reserve = handshake.Complete() ? 0 : 1;
    if (reply_log.size() + reserve >= config.replies_per_s ||
        static_cast<std::size_t>(from_source) + reserve >= config.replies_per_source_per_s) {
        ++v2_stats.replies_dropped;
        return false;
    }
    reply_log.emplace_back(to, now_ms);
    ++v2_stats.replies;
    return true;
}

void PunchMachine::Verify(const Endpoint& from, std::uint64_t now_ms) {
    RemoveHint(from);
    if (const auto t = std::find(tried.begin(), tried.end(), from); t != tried.end()) {
        tried.erase(t); // the peer itself proved this endpoint
    }
    if (const auto it = FindEp(sources, from); it != sources.end()) {
        it->since_ms = now_ms;
    } else {
        if (sources.size() >= config.v2_verified_slots && !sources.empty()) {
            const auto oldest = std::min_element(sources.begin(), sources.end(),
                                                 [](const auto& a, const auto& b) { return a.since_ms < b.since_ms; });
            RememberTried(oldest->ep);
            sources.erase(oldest);
        }
        sources.push_back(VerifiedSource{from, now_ms});
    }
    if (state == State::Waiting) {
        state = State::Punching;
        if (started_ms == 0) {
            started_ms = now_ms;
        }
    }
    next_probe_ms = std::min(next_probe_ms, now_ms + config.interval_ms);
    RebuildView();
}

std::vector<Outgoing> PunchMachine::TickV2(std::uint64_t now_ms) {
    std::vector<Outgoing> out;
    if (state == State::Connected || state == State::TimedOut) {
        return out;
    }
    if (now_ms >= room_deadline_ms) {
        state = State::TimedOut;
        return out;
    }
    if (state == State::Lingering) {
        if (now_ms >= std::max(complete_ms, last_peer_rx_ms) + config.linger_ms ||
            now_ms >= complete_ms + config.max_linger_ms) {
            state = State::Connected;
        }
        return out;
    }
    Refill(first_bucket, config.first_credits, config.first_refill_per_s, now_ms);
    Refill(retry_bucket, config.retry_credits, config.retry_refill_per_s, now_ms);
    std::optional<std::vector<std::uint8_t>> probe;
    const auto send = [&](const Endpoint& to, std::uint64_t& counter) {
        if (!probe) {
            probe = handshake.MakeProbe();
        }
        out.push_back({to, *probe});
        ++counter;
        ++v2_stats.probes_sent;
    };

    // Verified sources that did not complete within their window are tried; the rest are probed every interval.
    for (auto it = sources.begin(); it != sources.end();) {
        if (now_ms >= it->since_ms + config.verified_window_ms) {
            RememberTried(it->ep);
            it = sources.erase(it);
        } else {
            ++it;
        }
    }
    if (!sources.empty() && now_ms >= next_probe_ms) {
        for (const auto& s : sources) {
            send(s.ep, v2_stats.verified_probes);
        }
        next_probe_ms = now_ms + config.interval_ms;
    }

    // Hints past their life (active or preempted) expire into tried.
    for (auto* list : {&active, &pending}) {
        for (auto it = list->begin(); it != list->end();) {
            if (it->probed && now_ms >= it->first_ms + config.hint_life_ms) {
                RememberTried(it->ep);
                ++v2_stats.expired;
                ++expired_hints;
                it = list->erase(it);
            } else {
                ++it;
            }
        }
    }

    // First probes: never wait for a slot (the most-retried active hint is preempted back to the queue).
    while (first_bucket.milli >= 1000) {
        auto oldest = [&](bool want_corroborated) {
            auto best = pending.end();
            for (auto it = pending.begin(); it != pending.end(); ++it) {
                if (!it->probed && !it->rearm && it->corroborated == want_corroborated &&
                    (best == pending.end() || it->seq < best->seq)) {
                    best = it;
                }
            }
            return best;
        };
        auto corroborated = oldest(true);
        auto single = oldest(false);
        auto pick = pending.end();
        if (corroborated != pending.end() &&
            (single == pending.end() || corroborated_run < config.corroborated_burst)) {
            pick = corroborated;
            ++corroborated_run;
        } else if (single != pending.end()) {
            pick = single;
            corroborated_run = 0;
        }
        if (pick == pending.end()) {
            break;
        }
        Hint hint = *pick;
        pending.erase(pick);
        if (active.size() >= config.v2_active_slots && !active.empty()) {
            const auto victim = std::max_element(active.begin(), active.end(), [](const Hint& a, const Hint& b) {
                return a.retries != b.retries ? a.retries < b.retries : a.first_ms > b.first_ms;
            });
            pending.push_back(*victim);
            active.erase(victim);
            ++v2_stats.preempted;
        }
        hint.probed = true;
        hint.first_ms = now_ms;
        first_bucket.milli -= 1000;
        send(hint.ep, v2_stats.first_probes);
        active.push_back(hint);
    }
    // Preempted hints return to free slots, oldest first.
    while (active.size() < config.v2_active_slots) {
        auto back = pending.end();
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (it->probed && (back == pending.end() || it->seq < back->seq)) {
                back = it;
            }
        }
        if (back == pending.end()) {
            break;
        }
        active.push_back(*back);
        pending.erase(back);
    }
    // Retries, oldest first, from their own bucket.
    std::sort(active.begin(), active.end(), [](const Hint& a, const Hint& b) { return a.seq < b.seq; });
    for (auto& h : active) {
        const std::uint64_t due = h.first_ms + (h.retries == 0 ? config.retry1_ms : config.retry2_ms);
        if (h.retries < 2 && now_ms >= due && retry_bucket.milli >= 1000) {
            retry_bucket.milli -= 1000;
            ++h.retries;
            send(h.ep, v2_stats.retries);
        }
    }
    // Re-armed hints (R632): an expired hint the DHT reported again gets one more hint life (open, +retry1_ms,
    // +retry2_ms, expiry into tried). The opening probe is paid from the retry bucket after the retries above and
    // only into a free slot, oldest first: it never delays a fresh hint's first probe and never preempts one.
    while (active.size() < config.v2_active_slots && retry_bucket.milli >= 1000) {
        auto open = pending.end();
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (it->rearm && !it->probed && (open == pending.end() || it->seq < open->seq)) {
                open = it;
            }
        }
        if (open == pending.end()) {
            break;
        }
        Hint hint = *open;
        pending.erase(open);
        hint.probed = true;
        hint.first_ms = now_ms;
        retry_bucket.milli -= 1000;
        send(hint.ep, v2_stats.rearms);
        active.push_back(hint);
    }

    state = sources.empty() && active.empty() && pending.empty() ? State::Waiting : State::Punching;
    RebuildView();
    return out;
}

std::vector<Outgoing> PunchMachine::OnDatagramV2(const Endpoint& from, std::span<const std::uint8_t> data,
                                                 std::uint64_t now_ms) {
    std::vector<Outgoing> out;
    if (state == State::TimedOut || state == State::Connected || !InScope(from)) {
        return out;
    }
    if (now_ms >= room_deadline_ms) {
        state = State::TimedOut;
        return out;
    }
    auto outcome = handshake.OnDatagram(data);
    if (!outcome.authentic) {
        return out;
    }
    last_peer_rx_ms = now_ms;
    if (state != State::Lingering) {
        // An ACK echoing our current nonce proves the return path. A PROBE may be a replay: it verifies its
        // source only the first time this (source, nonce) pair is seen, and never extends a window.
        bool grant = outcome.type == MessageType::Ack;
        if (outcome.type == MessageType::Probe) {
            const bool known = std::any_of(seen.begin(), seen.end(), [&](const Seen& s) {
                return s.ep == from && s.nonce == outcome.sender_nonce;
            });
            // Never let churn evict replay history and buy another ten-second slot.
            // At capacity, keep answering under the reply budget. A fresh ACK
            // that echoes our nonce still completes immediately.
            if (!known && seen.size() < config.v2_seen_max) {
                seen.push_back(Seen{from, outcome.sender_nonce});
                grant = true;
            }
        }
        if (grant) {
            Verify(from, now_ms);
        }
        if (config.handoff_on_complete && handshake.GetRole() == Role::Guest && !handshake.PeerVerified() &&
            outcome.reply) {
            outcome.reply = handshake.MakeProbe(); // event ordering: the guest selects the route
        }
    }
    if (outcome.reply && AllowReply(from, now_ms)) {
        out.push_back({from, std::move(*outcome.reply)});
    }
    CheckComplete(from, now_ms);
    return out;
}

} // namespace Network::P2P
