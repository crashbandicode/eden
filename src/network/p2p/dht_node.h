// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// One UDP socket shared by the BitTorrent mainline DHT (jech/dht), BEP 42 endpoint sampling and the punching
// handshake. After the peers connect, the socket is closed and Eden's room transport binds the same local port,
// so the NAT mapping the peer punched through stays the same.
//
// jech/dht keeps global state, so only one DhtNode can be open per process.

#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "network/p2p/nat_probe.h"
#include "network/p2p/types.h"

namespace Network::P2P {

/// The default BitTorrent bootstrap nodes ("host:port").
std::vector<std::string> DefaultBootstrapNodes();

class DhtNode {
public:
    using DatagramHandler =
        std::function<void(const Endpoint& from, std::span<const std::uint8_t> data)>;

    DhtNode();
    ~DhtNode();
    DhtNode(const DhtNode&) = delete;
    DhtNode& operator=(const DhtNode&) = delete;

    /// Binds a UDP socket on all IPv4 interfaces (port 0 lets the OS choose) and starts the DHT.
    bool Open(std::uint16_t local_port, bool allow_loopback, std::string& error);
    void Close();
    bool IsOpen() const;
    std::uint16_t LocalPort() const {
        return local_port;
    }

    /// Resolves "host:port" entries (IPv4) and pings them. Returns how many addresses were pinged.
    int Bootstrap(const std::vector<std::string>& nodes);
    /// One "host:port" entry; lets the caller keep its loop running between DNS lookups.
    int BootstrapOne(const std::string& entry);

    /// Waits up to timeout_ms for one datagram and runs DHT maintenance. Datagrams that are neither DHT nor
    /// from a blocked source go to the handler.
    void Poll(int timeout_ms, const DatagramHandler& handler);

    /// Starts a get_peers search for the id; with announce, also announces this socket on it.
    /// implied_port=false announces `port` (default: the socket's local port) instead of the NAT mapping.
    bool Search(const Id20& id, bool announce, bool implied_port = true, std::uint16_t port = 0);

    /// The local interface address the OS would use towards `remote` (0 when unknown). No packet is sent.
    static std::uint32_t LocalAddressTowards(const Endpoint& remote);

    /// Peer endpoints found for the id since the last call.
    std::vector<Endpoint> TakePeers(const Id20& id);

    std::size_t RunningSearches() const {
        return running.size();
    }

    /// Diagnostics (counts only): distinct raw values seen for `id`, and the most reporters any of them had.
    std::pair<std::size_t, std::size_t> RawValueStats(const Id20& id) const {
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

    /// Values count only once this many distinct DHT nodes reported them (spam filter). 1 for a tiny test DHT.
    void SetMinReporters(std::size_t n) {
        min_reporters = n == 0 ? 1 : n;
    }

    int GoodNodes() const;
    const NatObserver& Nat() const {
        return nat;
    }

    bool SendTo(const Endpoint& to, std::span<const std::uint8_t> data);
    /// Sends one of our handshake datagrams to a private directed broadcast address (local discovery).
    bool SendBroadcast(std::uint32_t broadcast_ip, std::uint16_t port, std::span<const std::uint8_t> data);

    /// Diagnostics trace (tests only). Lines carry tags, never addresses: a tag is a 4-byte keyed hash of an
    /// endpoint under `tag_key`, the same in both peers' processes when both use the room secret. Only DHT
    /// traffic on the labelled ids is traced one by one; everything else is counted.
    struct TraceConfig {
        std::function<void(const std::string&)> sink;
        Key32 tag_key{};
        std::vector<std::pair<Id20, std::string>> labels;
    };
    void SetTrace(TraceConfig config);
    std::string Tag(const Endpoint& endpoint) const;

    /// Called from the jech/dht callback.
    void OnValues(const std::uint8_t* info_hash, const void* data, std::size_t size);
    void OnSearchDone(const std::uint8_t* info_hash);
    /// Called from dht_sendto after the send (send_rc is its result): remembers each outgoing query so only its
    /// matching response yields a BEP 42 sample.
    void OnDhtSend(const Endpoint& to, std::span<const std::uint8_t> data, int send_rc);

private:

    static constexpr int DnsTimeoutMs = 3'000; ///< Per bootstrap name (BootstrapOne).
    static constexpr std::int64_t SearchStallMs = 90'000;
    static constexpr std::int64_t QueryLifetimeMs = 30'000;
    static constexpr std::size_t MaxOutstanding = 512;
    struct Query {
        std::uint64_t to;
        std::array<std::uint8_t, 8> tid;
        std::uint8_t tid_size;
        std::int64_t sent_ms;
        std::uint8_t kind;  ///< Trace: 0 other, 1 get_peers, 2 announce_peer.
        std::int16_t label; ///< Trace: index into trace.labels, -1 if none.
    };
    std::vector<Query> outstanding; ///< Bounded; oldest dropped first.
    /// Removes and returns the outstanding query this response answers, if any.
    std::optional<Query> MatchQuery(const Endpoint& from, const KrpcMeta& meta);
    void Trace(const std::string& line) const;
    int LabelOf(const Id20& id) const;
    static const char* TokenClass(int size);
    static std::string TidHex(const KrpcMeta& meta);
    /// Trace: the shortlist of each labelled running search (jech state), checked every InventoryTraceMs and
    /// logged on a blocker transition or every InventoryFullMs.
    void TraceInventory(std::int64_t now);
    static constexpr std::int64_t InventoryTraceMs = 1'000;
    static constexpr std::int64_t InventoryFullMs = 10'000;
    std::map<Id20, std::pair<std::string, std::int64_t>> inventory_last;
    TraceConfig trace;
    bool tracing = false;
    std::int64_t next_table_trace_ms = 0;
    std::int64_t next_inventory_trace_ms = 0;
    bool self_traced = false;
    bool in_dht_search = false; ///< Trace: SEARCH_DONE delivered synchronously from dht_search.
    std::map<std::string, int> trace_counts; ///< Untraced traffic, summarised on Close.
    std::set<std::uint64_t> edp2_seen;       ///< First EDP2 datagram per direction+endpoint.
    // Bounded memory. Values arrive only for our own searches (at most 9 ids).
    static constexpr std::size_t MaxValuesPerId = 256;
    static constexpr std::size_t MaxReportersPerValue = 8;
    std::size_t min_reporters = 2;
    Endpoint current_from{}; ///< Source of the DHT packet being processed.
    std::map<Id20, std::map<std::uint64_t, std::set<std::uint32_t>>> reports; ///< value -> reporting node IPs
    std::map<Id20, std::set<std::uint64_t>> delivered;
    std::map<Id20, std::int64_t> running; ///< Search start times until SEARCH_DONE.
    std::intptr_t socket_handle = -1;
    std::uint16_t local_port = 0;
    bool dht_started = false;
    NatObserver nat;
    std::map<Id20, std::vector<Endpoint>> found;
    std::int64_t sleep_until_ms = 0;
};

} // namespace Network::P2P
