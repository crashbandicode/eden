// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The mainline DHT (Rust mainline 8.0.1 with Eden's direct-Rpc patch, Ruling 572) behind the eden_dht C ABI.
// The adapter owns the one UDP socket and is driven only from the session thread: no actor thread, no held
// callbacks. Publication is incremental (an announce per token as it arrives, no reply quorum) and lookups start
// at once; bootstrap contacts are added as their names resolve. EDP2 datagrams on the same socket come back as
// raw events and go to the session's handler, which authenticates them. Close releases the socket synchronously so
// the room transport can bind the same port.

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "network/p2p/dht_backend.h"
#include "network/p2p/nat_probe.h"
#include "network/p2p/types.h"

#include "eden_dht.h" // the adapter's C ABI (pinned bundle)

namespace Network::P2P {

class MainlineDht final : public DhtBackend {
public:
    MainlineDht() = default;
    ~MainlineDht() override;
    MainlineDht(const MainlineDht&) = delete;
    MainlineDht& operator=(const MainlineDht&) = delete;

    void SetLanMode(bool lan_) override {
        lan = lan_;
    }
    bool SearchReady() const override {
        return handle != nullptr;
    }

    bool Open(std::uint16_t local_port, bool allow_loopback, std::string& error) override;
    void Close() override;
    std::uint16_t LocalPort() const override {
        return local_port;
    }
    int PingNodes(std::span<const Endpoint> nodes) override;
    void Poll(int timeout_ms, const DatagramHandler& handler) override;
    bool Search(const Id20& id, bool announce, bool implied_port = true, std::uint16_t port = 0) override;
    std::vector<Endpoint> TakePeers(const Id20& id) override;
    std::vector<PeerHint> TakeHints(const Id20& id) override;
    void Release(const Id20& id, const Endpoint& endpoint) override;
    void SetRereportMs(std::uint64_t ms) override {
        rereport_ms = ms;
    }
    std::optional<PublicationCounts> Publication(const Id20& id) const override;
    std::size_t RunningSearches() const override {
        return generations.size();
    }
    std::pair<std::size_t, std::size_t> RawValueStats(const Id20& id) const override;
    void SetMinReporters(std::size_t n) override {
        min_reporters = n == 0 ? 1 : n;
    }
    int GoodNodes() const override {
        return contacts;
    }
    const NatObserver& Nat() const override {
        return nat;
    }
    bool SendTo(const Endpoint& to, std::span<const std::uint8_t> data) override;
    bool SendBroadcast(std::uint32_t broadcast_ip, std::uint16_t port,
                       std::span<const std::uint8_t> data) override;
    void SetTrace(TraceConfig config) override;
    std::string Tag(const Endpoint& endpoint) const override;

private:
    static constexpr std::size_t MaxValuesPerId = 256;
    static constexpr std::size_t MaxReportersPerValue = 8;
    static constexpr std::int64_t ContactCountMs = 250;
    static constexpr int IdleSleepMs = 2;

    /// Returns true when the session loop should run before the next poll (an EDP2 datagram was handled).
    bool HandleEvent(const eden_dht_event& event, std::span<const Endpoint> values,
                     std::span<const std::uint8_t> raw, const DatagramHandler& handler);
    void OnPeers(const Id20& target, const Endpoint& reporter, std::span<const Endpoint> values);
    /// The adapter panicked: stop the poisoned handle (the only call it still allows) and go quiet.
    void Poisoned(const char* where);
    void Trace(const std::string& line) const;
    std::string Label(const Id20& id) const;

    eden_dht_handle* handle = nullptr;
    bool lan = false;
    bool offline_loopback = false;
    std::map<Id20, std::deque<std::uint64_t>> report_order;
    std::uint16_t local_port = 0;
    std::uint64_t next_generation = 1;
    std::map<Id20, std::uint64_t> generations; ///< One generation per id, shared by its lookup and announce.
    std::size_t min_reporters = 2;
    std::map<Id20, std::map<std::uint64_t, std::set<std::uint32_t>>> reports; ///< value -> reporting node IPs
    std::map<Id20, ValueDeliveries> delivered; ///< what the session has been given, per id
    std::uint64_t rereport_ms = 0;
    std::map<Id20, std::vector<PeerHint>> found;
    NatObserver nat;
    int contacts = 0;
    std::int64_t next_contact_count_ms = 0;

    // Caller-owned poll buffers; grown only to the size the adapter asks for.
    std::vector<eden_dht_event> events;
    std::vector<Endpoint> values_scratch;
    std::vector<std::uint8_t> value_bytes; ///< eden_dht_endpoint records (8 bytes each)
    std::vector<std::uint8_t> raw_bytes;

    // Diagnostics (counts, first times and tags only).
    TraceConfig trace;
    bool tracing = false;
    std::int64_t open_ms = 0;
    std::map<std::string, int> trace_counts;
    std::map<Id20, int> acks;          ///< ANNOUNCE_ACK per id
    std::map<Id20, int> tokens;        ///< TOKEN per id
    std::map<Id20, int> announces_sent; ///< ANNOUNCE_SENT per id (trace bound)
    std::map<Id20, int> peer_batches;   ///< PEERS events per id (trace bound)
    std::uint32_t last_dropped = 0;
    std::uint32_t last_dropped_raw = 0;
    std::uint32_t last_send_failures = 0;
    std::uint32_t last_traversal_refusals = 0;
};

} // namespace Network::P2P
