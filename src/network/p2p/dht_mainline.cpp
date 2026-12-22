// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "monocypher.h"
#include "network/p2p/dht_mainline.h"

namespace Network::P2P {

namespace {

std::int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

eden_dht_endpoint ToAbi(const Endpoint& e) {
    eden_dht_endpoint out{};
    out.ip[0] = static_cast<std::uint8_t>(e.ip >> 24);
    out.ip[1] = static_cast<std::uint8_t>(e.ip >> 16);
    out.ip[2] = static_cast<std::uint8_t>(e.ip >> 8);
    out.ip[3] = static_cast<std::uint8_t>(e.ip);
    out.port_be[0] = static_cast<std::uint8_t>(e.port >> 8);
    out.port_be[1] = static_cast<std::uint8_t>(e.port);
    return out;
}

Endpoint FromAbi(const eden_dht_endpoint& e) {
    return Endpoint{(std::uint32_t{e.ip[0]} << 24) | (std::uint32_t{e.ip[1]} << 16) |
                        (std::uint32_t{e.ip[2]} << 8) | std::uint32_t{e.ip[3]},
                    static_cast<std::uint16_t>((e.port_be[0] << 8) | e.port_be[1])};
}

/// Common prefix bits of the event's node id and target (trace: how close the issuer is).
int Cpl(const eden_dht_event& event) {
    for (int i = 0; i < 20; ++i) {
        const int x = event.node_id[i] ^ event.target[i];
        if (x != 0) {
            int bits = 0;
            for (int b = 7; b >= 0 && !(x & (1 << b)); --b) {
                ++bits;
            }
            return i * 8 + bits;
        }
    }
    return 160;
}

std::uint64_t Key(const Endpoint& e) {
    return (std::uint64_t{e.ip} << 16) | e.port;
}

const char* StatusName(std::uint32_t status) {
    switch (status) {
    case EDEN_DHT_OK:
        return "ok";
    case EDEN_DHT_INVALID:
        return "invalid";
    case EDEN_DHT_IO_ERROR:
        return "io";
    case EDEN_DHT_FULL:
        return "full";
    case EDEN_DHT_SHORT:
        return "short";
    case EDEN_DHT_PANIC:
        return "panic";
    }
    return "?";
}

constexpr std::size_t StartEvents = 64;
constexpr std::size_t StartValues = 256;
constexpr std::size_t StartRaw = 512;
/// Upper bound on what the adapter may ask for (its queue holds 64 events; a peer batch is far smaller).
constexpr std::size_t MaxValues = 4096;
constexpr std::size_t MaxRaw = 64 * 1024;

} // namespace

MainlineDht::~MainlineDht() {
    Close();
}

bool MainlineDht::Open(std::uint16_t port, bool allow_loopback, std::string& error) {
    Close();
    eden_dht_config config{};
    config.version = EDEN_DHT_ABI_VERSION;
    config.size = sizeof(config);
    // All IPv4 interfaces; offline tests bind loopback, the only handles the adapter lets talk to loopback.
    config.bind = ToAbi(Endpoint{allow_loopback ? 0x7F000001u : 0u, port});
    // Loopback seeds and peers exist only in offline tests, which run in LAN mode.
    config.lan = (lan || allow_loopback) ? 1 : 0;
    offline_loopback = allow_loopback;
    const std::uint32_t rc = eden_dht_start(&config, nullptr, 0, &handle);
    if (rc != EDEN_DHT_OK || handle == nullptr) {
        handle = nullptr;
        error = rc == EDEN_DHT_IO_ERROR ? "could not bind the UDP port" : "could not start the DHT";
        Trace(std::string{"ml start rc="} + StatusName(rc));
        return false;
    }
    eden_dht_endpoint bound{};
    if (eden_dht_bound(handle, &bound) != EDEN_DHT_OK) {
        error = "could not read the bound port";
        Close();
        return false;
    }
    local_port = FromAbi(bound).port;
    events.assign(StartEvents, eden_dht_event{});
    value_bytes.assign(StartValues * sizeof(eden_dht_endpoint), 0);
    raw_bytes.assign(StartRaw, 0);
    open_ms = SteadyMs();
    Trace(std::string{"bind port="} + (port != 0 && local_port == port ? "requested" : "os") +
          " dht=mainline lan=" + std::to_string(config.lan));
    return true;
}

void MainlineDht::Close() {
    if (handle == nullptr) {
        return;
    }
    if (tracing) {
        std::string counts;
        for (const auto& [what, n] : trace_counts) {
            counts += " [" + what + "]=" + std::to_string(n);
        }
        Trace("ml close ms=" + std::to_string(SteadyMs() - open_ms) + counts +
              " deferred=" + std::to_string(last_send_failures) +
              " refusals=" + std::to_string(last_traversal_refusals));
    }
    eden_dht_stop(&handle); // synchronous: the socket is released on return
    handle = nullptr;
    trace_counts.clear();
    acks.clear();
    tokens.clear();
    announces_sent.clear();
    peer_batches.clear();
    generations.clear();
    found.clear();
    reports.clear();
    report_order.clear();
    delivered.clear();
    contacts = 0;
}

void MainlineDht::Poisoned(const char* where) {
    Trace(std::string{"ml panic in="} + where);
    eden_dht_stop(&handle);
    handle = nullptr;
    contacts = 0;
}

int MainlineDht::PingNodes(std::span<const Endpoint> nodes) {
    if (handle == nullptr || nodes.empty()) {
        return 0;
    }
    std::vector<eden_dht_endpoint> seeds;
    seeds.reserve(std::min<std::size_t>(nodes.size(), EDEN_DHT_MAX_CONTACTS));
    for (const auto& node : nodes) {
        if (seeds.size() == EDEN_DHT_MAX_CONTACTS) {
            break;
        }
        seeds.push_back(ToAbi(node));
    }
    const std::uint32_t rc = eden_dht_seed(handle, seeds.data(), static_cast<std::uint32_t>(seeds.size()));
    if (rc == EDEN_DHT_PANIC) {
        Poisoned("seed");
        return 0;
    }
    return rc == EDEN_DHT_OK ? static_cast<int>(seeds.size()) : 0;
}

bool MainlineDht::Search(const Id20& id, bool announce, bool implied_port, std::uint16_t port) {
    if (handle == nullptr) {
        return false;
    }
    auto [it, inserted] = generations.try_emplace(id, next_generation);
    if (inserted) {
        ++next_generation;
    }
    const std::uint64_t generation = it->second;
    std::uint32_t rc;
    if (announce) {
        const std::uint16_t explicit_port = implied_port ? 0 : (port != 0 ? port : local_port);
        rc = eden_dht_announce(handle, id.data(), generation, explicit_port, implied_port ? 1 : 0);
    } else {
        rc = eden_dht_lookup(handle, id.data(), generation);
    }
    if (rc == EDEN_DHT_PANIC) {
        Poisoned("search");
        return false;
    }
    if (rc != EDEN_DHT_OK) {
        if (inserted) {
            generations.erase(it);
        }
        ++trace_counts[std::string{"search-"} + StatusName(rc)];
        return false;
    }
    if (inserted && tracing) {
        Trace("ml search id=" + Label(id) + " announce=" + (announce ? "1" : "0") +
              " ms=" + std::to_string(SteadyMs() - open_ms));
    }
    return true;
}

void MainlineDht::Poll(int timeout_ms, const DatagramHandler& handler) {
    const std::int64_t deadline = SteadyMs() + std::max(0, timeout_ms);
    while (handle != nullptr) {
        eden_dht_poll_result_v2 result_v2{};
        const std::uint32_t value_cap =
            static_cast<std::uint32_t>(value_bytes.size() / sizeof(eden_dht_endpoint));
        const std::uint32_t rc = eden_dht_poll_v2(
            handle, events.data(), static_cast<std::uint32_t>(events.size()),
            reinterpret_cast<eden_dht_endpoint*>(value_bytes.data()), value_cap, raw_bytes.data(),
            static_cast<std::uint32_t>(raw_bytes.size()), &result_v2);
        const eden_dht_poll_result& result = result_v2.base;
        if (rc == EDEN_DHT_PANIC) {
            Poisoned("poll");
            return;
        }
        if (rc != EDEN_DHT_OK && rc != EDEN_DHT_SHORT) {
            ++trace_counts[std::string{"poll-"} + StatusName(rc)];
            return;
        }
        // Cumulative counters. Deferrals and traversal refusals change on most passes under load, so they are
        // traced only when an event is dropped (a loss) or at close, not on every change.
        if (tracing && (result.dropped_events != last_dropped || result.dropped_raw != last_dropped_raw)) {
            Trace("ml drops events=" + std::to_string(result.dropped_events) +
                  " raw=" + std::to_string(result.dropped_raw) +
                  " deferred=" + std::to_string(result.send_failures) +
                  " refusals=" + std::to_string(result_v2.traversal_refusals) + " ms=" +
                  std::to_string(SteadyMs() - open_ms));
        }
        last_dropped = result.dropped_events;
        last_dropped_raw = result.dropped_raw;
        last_send_failures = result.send_failures;
        last_traversal_refusals = result_v2.traversal_refusals;

        // Written events are valid even on SHORT; process them, then make room for the blocked one.
        values_scratch.resize(std::min<std::size_t>(result.value_count, value_cap));
        for (std::size_t i = 0; i < values_scratch.size(); ++i) {
            eden_dht_endpoint e;
            std::memcpy(&e, value_bytes.data() + i * sizeof(e), sizeof(e));
            values_scratch[i] = FromAbi(e);
        }
        bool yield = false;
        const std::uint32_t count = std::min<std::uint32_t>(result.event_count, static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t i = 0; i < count && handle != nullptr; ++i) {
            const auto& ev = events[i];
            std::span<const Endpoint> values;
            if (ev.value_count != 0 && std::size_t{ev.value_offset} + ev.value_count <= values_scratch.size()) {
                values = std::span<const Endpoint>{values_scratch}.subspan(ev.value_offset, ev.value_count);
            }
            std::span<const std::uint8_t> raw;
            if (ev.raw_count != 0 && std::size_t{ev.raw_offset} + ev.raw_count <= result.raw_count &&
                std::size_t{ev.raw_offset} + ev.raw_count <= raw_bytes.size()) {
                raw = std::span<const std::uint8_t>{raw_bytes}.subspan(ev.raw_offset, ev.raw_count);
            }
            yield = HandleEvent(ev, values, raw, handler) || yield;
        }
        if (rc == EDEN_DHT_SHORT) {
            if (result.need_values > value_cap) {
                value_bytes.resize(std::min<std::size_t>(result.need_values, MaxValues) *
                                   sizeof(eden_dht_endpoint));
            }
            if (result.need_raw > raw_bytes.size()) {
                raw_bytes.resize(std::min<std::size_t>(result.need_raw, MaxRaw));
            }
            if (result.need_values > MaxValues || result.need_raw > MaxRaw) {
                ++trace_counts["poll-oversize"];
                return; // never grows without bound; the event stays queued
            }
            continue; // drain again with room for the blocked event
        }
        if (SteadyMs() >= next_contact_count_ms) {
            std::uint32_t n = 0;
            const std::uint32_t erc = eden_dht_export(handle, nullptr, 0, &n);
            if (erc == EDEN_DHT_PANIC) {
                Poisoned("export");
                return;
            }
            if (erc == EDEN_DHT_OK || erc == EDEN_DHT_SHORT) {
                if (contacts == 0 && n != 0) {
                    Trace("ml first-contact ms=" + std::to_string(SteadyMs() - open_ms));
                }
                contacts = static_cast<int>(n);
            }
            next_contact_count_ms = SteadyMs() + ContactCountMs;
        }
        if (yield || count == events.size()) {
            return; // let the session answer, or drain a full batch on the next pass
        }
        const std::int64_t now = SteadyMs();
        if (now >= deadline) {
            return;
        }
        if (count == 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(std::min<std::int64_t>(IdleSleepMs, deadline - now)));
        }
    }
}

bool MainlineDht::HandleEvent(const eden_dht_event& event, std::span<const Endpoint> values,
                              std::span<const std::uint8_t> raw, const DatagramHandler& handler) {
    Id20 target;
    std::memcpy(target.data(), event.target, target.size());
    const Endpoint issuer = FromAbi(event.issuer);
    const auto ms = [&] { return std::to_string(SteadyMs() - open_ms); };
    switch (event.kind) {
    case EDEN_DHT_RAW:
        if (!raw.empty() && handler) {
            handler(issuer, raw);
        }
        return true;
    case EDEN_DHT_OBSERVED:
        nat.AddSample(issuer, FromAbi(event.observed));
        ++trace_counts["observed"];
        return false;
    case EDEN_DHT_PEERS:
        // Only targets of this generation; a cancelled or replaced lookup's values are dropped.
        if (const auto it = generations.find(target); it != generations.end() && it->second == event.generation) {
            if (tracing && ++peer_batches[target] <= 6) {
                Trace("ml peers id=" + Label(target) + " n=" + std::to_string(values.size()) + " cpl=" + std::to_string(Cpl(event)) +
                      " reporter=" + Tag(issuer) + " ms=" + ms());
            }
            OnPeers(target, issuer, values);
        } else {
            ++trace_counts["peers-stale"];
        }
        return false;
    case EDEN_DHT_TOKEN: {
        const int n = ++tokens[target];
        if (n == 1 && tracing) {
            Trace("ml first-token id=" + Label(target) + " ms=" + ms());
        }
        ++trace_counts["token"];
        return false;
    }
    case EDEN_DHT_ANNOUNCE_SENT:
        ++trace_counts["announce-sent"];
        if (tracing && ++announces_sent[target] <= 24) {
            Trace("ml announce id=" + Label(target) + " rank=" + std::to_string(event.detail) + " cpl=" + std::to_string(Cpl(event)) +
                  " to=" + Tag(issuer) + " ms=" + ms());
        }
        return false;
    case EDEN_DHT_ANNOUNCE_ACK: {
        const int n = ++acks[target];
        if (tracing && n <= 16) {
            Trace("ml ack id=" + Label(target) + " n=" + std::to_string(n) + " issuer=" + Tag(issuer) +
                  " ms=" + ms());
        }
        return false;
    }
    case EDEN_DHT_ANNOUNCE_ERROR:
        ++trace_counts["announce-error"];
        return false;
    default:
        ++trace_counts["unknown-event"];
        return false;
    }
}

void MainlineDht::OnPeers(const Id20& target, const Endpoint& reporter, std::span<const Endpoint> values) {
    auto& by_value = reports[target];
    auto& done = delivered[target];
    auto& order = report_order[target];
    for (const auto& ep : values) {
        // Even masked LAN words arrive under the issuer-observed public address.
        const auto scope = ScopeOf(ep.ip);
        if (!ep.IsValid() || !(scope == AddressScope::PublicUnicast ||
                               (offline_loopback && scope == AddressScope::Loopback))) {
            continue;
        }
        const auto key = Key(ep);
        if (!by_value.contains(key)) {
            // The cap bounds storage. It must not freeze admission for this room.
            if (order.size() >= MaxValuesPerId) {
                const auto oldest = order.front();
                order.pop_front();
                by_value.erase(oldest);
                done.Forget(oldest);
                if (auto it = found.find(target); it != found.end()) {
                    std::erase_if(it->second, [oldest](const PeerHint& h) { return Key(h.ep) == oldest; });
                }
            }
            order.push_back(key);
        }
        auto& reporters = by_value[Key(ep)];
        if (reporters.size() < MaxReportersPerValue) {
            reporters.insert(reporter.ip);
        }
        const std::size_t n = reporters.size();
        // Delivered when admitted, once more when a second independent reporter corroborates a value that was
        // admitted on one report (V2 priority upgrade), and again when a later lookup still reports it at least
        // rereport_ms after its last delivery (R632 re-arm evidence). Released values are delivered again on any
        // report.
        const auto kind = done.OnReport(Key(ep), n, min_reporters, rereport_ms,
                                        static_cast<std::uint64_t>(SteadyMs()));
        if (kind != ValueDeliveries::Kind::None) {
            const bool rereport = kind == ValueDeliveries::Kind::Rereport;
            found[target].push_back(PeerHint{ep, static_cast<int>(n), rereport});
            if (tracing) {
                const char* what = kind == ValueDeliveries::Kind::Admit     ? "admit"
                                   : kind == ValueDeliveries::Kind::Upgrade ? "upgrade"
                                                                            : "rereport";
                Trace(std::string{what} + " id=" + Label(target) + " value=" + Tag(ep) +
                      " reporters=" + std::to_string(n) + " ms=" + std::to_string(SteadyMs() - open_ms));
            }
        }
    }
}

std::vector<DhtBackend::PeerHint> MainlineDht::TakeHints(const Id20& id) {
    const auto it = found.find(id);
    if (it == found.end()) {
        return {};
    }
    auto out = std::move(it->second);
    found.erase(it);
    return out;
}

std::vector<Endpoint> MainlineDht::TakePeers(const Id20& id) {
    std::vector<Endpoint> out;
    for (const auto& hint : TakeHints(id)) {
        if (std::find(out.begin(), out.end(), hint.ep) == out.end()) {
            out.push_back(hint.ep);
        }
    }
    return out;
}

void MainlineDht::Release(const Id20& id, const Endpoint& endpoint) {
    if (const auto it = delivered.find(id); it != delivered.end()) {
        it->second.Forget(Key(endpoint));
    }
}

std::optional<DhtBackend::PublicationCounts> MainlineDht::Publication(const Id20& id) const {
    const auto it = generations.find(id);
    if (handle == nullptr || it == generations.end()) {
        return PublicationCounts{};
    }
    eden_dht_publication_counts counts{};
    if (eden_dht_publication_stats(handle, id.data(), it->second, &counts) != EDEN_DHT_OK) {
        return PublicationCounts{};
    }
    return PublicationCounts{counts.acks, counts.published};
}

std::pair<std::size_t, std::size_t> MainlineDht::RawValueStats(const Id20& id) const {
    const auto it = reports.find(id);
    if (it == reports.end()) {
        return {0, 0};
    }
    std::size_t most = 0;
    for (const auto& [value, nodes] : it->second) {
        most = std::max(most, nodes.size());
    }
    return {it->second.size(), most};
}

bool MainlineDht::SendTo(const Endpoint& to, std::span<const std::uint8_t> data) {
    // Probes never go to special addresses (0/8, link-local, documentation, multicast, broadcast, ...).
    if (handle == nullptr || ScopeOf(to.ip) == AddressScope::Special || data.size() > 0xFFFF) {
        return false;
    }
    const std::uint32_t rc =
        eden_dht_send_raw(handle, ToAbi(to), data.data(), static_cast<std::uint32_t>(data.size()));
    if (rc == EDEN_DHT_PANIC) {
        Poisoned("send");
        return false;
    }
    return rc == EDEN_DHT_OK;
}

bool MainlineDht::SendBroadcast(std::uint32_t broadcast_ip, std::uint16_t port,
                                std::span<const std::uint8_t> data) {
    // Only a private directed broadcast; the adapter refuses it unless the handle is in LAN mode.
    if (handle == nullptr || ScopeOf(broadcast_ip) != AddressScope::Private || data.size() > 0xFFFF) {
        return false;
    }
    const std::uint32_t rc = eden_dht_send_raw(handle, ToAbi(Endpoint{broadcast_ip, port}), data.data(),
                                               static_cast<std::uint32_t>(data.size()));
    if (rc == EDEN_DHT_PANIC) {
        Poisoned("broadcast");
        return false;
    }
    return rc == EDEN_DHT_OK;
}

void MainlineDht::SetTrace(TraceConfig config) {
    trace = std::move(config);
    tracing = static_cast<bool>(trace.sink);
}

std::string MainlineDht::Tag(const Endpoint& endpoint) const {
    // Same keyed tag as the jech node, so traces of both backends compare.
    const std::uint8_t in[6] = {static_cast<std::uint8_t>(endpoint.ip >> 24),
                                static_cast<std::uint8_t>(endpoint.ip >> 16),
                                static_cast<std::uint8_t>(endpoint.ip >> 8),
                                static_cast<std::uint8_t>(endpoint.ip),
                                static_cast<std::uint8_t>(endpoint.port >> 8),
                                static_cast<std::uint8_t>(endpoint.port)};
    std::uint8_t out[4];
    crypto_blake2b_keyed(out, sizeof(out), trace.tag_key.data(), trace.tag_key.size(), in, sizeof(in));
    static constexpr char Hex[] = "0123456789abcdef";
    std::string s;
    for (const std::uint8_t b : out) {
        s.push_back(Hex[b >> 4]);
        s.push_back(Hex[b & 15]);
    }
    return s;
}

void MainlineDht::Trace(const std::string& line) const {
    if (tracing) {
        trace.sink(line);
    }
}

std::string MainlineDht::Label(const Id20& id) const {
    for (const auto& [label_id, name] : trace.labels) {
        if (label_id == id) {
            return name;
        }
    }
    return "?";
}

} // namespace Network::P2P
