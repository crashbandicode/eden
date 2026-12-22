// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The DHT as the session sees it: one UDP socket shared by the mainline DHT, BEP 42 endpoint sampling and the
// punching handshake. Two implementations: DhtNode (jech/dht, the measured control) and MainlineDht (the Rust
// mainline crate behind a C ABI). Every call comes from the session thread.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "network/p2p/nat_probe.h"
#include "network/p2p/types.h"

namespace Network::P2P {

class DhtBackend {
public:
    using DatagramHandler =
        std::function<void(const Endpoint& from, std::span<const std::uint8_t> data)>;

    virtual ~DhtBackend() = default;

    /// Before Open: whether handshake datagrams may go to private, loopback and broadcast addresses (the
    /// same-NAT path and offline tests). Public DHT traffic is unaffected.
    virtual void SetLanMode(bool /*lan*/) {}
    /// Lookups and announces may start now. jech needs one answering node first; the mainline adapter takes
    /// them at once and starts each traversal as soon as a bootstrap contact arrives.
    virtual bool SearchReady() const {
        return GoodNodes() > 0;
    }

    /// Binds a UDP socket on all IPv4 interfaces (port 0 lets the OS choose) and starts the DHT.
    virtual bool Open(std::uint16_t local_port, bool allow_loopback, std::string& error) = 0;
    /// Releases the socket synchronously, so the caller can bind the same port right after.
    virtual void Close() = 0;
    virtual std::uint16_t LocalPort() const = 0;

    /// Pings already resolved bootstrap nodes (no DNS here). Returns how many were accepted.
    virtual int PingNodes(std::span<const Endpoint> nodes) = 0;

    /// Waits up to timeout_ms for traffic and runs DHT maintenance. Datagrams that are not DHT traffic go to
    /// the handler.
    virtual void Poll(int timeout_ms, const DatagramHandler& handler) = 0;

    /// Starts a get_peers lookup for the id; with announce, also publishes this socket on it. implied_port=false
    /// publishes `port` (default: the socket's local port) instead of the NAT mapping. A lookup already running
    /// for the id is not restarted.
    virtual bool Search(const Id20& id, bool announce, bool implied_port = true, std::uint16_t port = 0) = 0;

    /// Peer endpoints found for the id since the last call.
    virtual std::vector<Endpoint> TakePeers(const Id20& id) = 0;

    /// V2 candidate validation: a value with its count of distinct reporter IPs. A value is delivered once when
    /// admitted, once more when a second independent reporter corroborates it (an upgrade), and again as a
    /// re-report when a later lookup still finds it (see SetRereportMs and ValueDeliveries).
    struct PeerHint {
        Endpoint ep;
        int reporters = 1;
        bool rereport = false; ///< Delivered before; reported again at least the re-report interval later.
    };
    virtual std::vector<PeerHint> TakeHints(const Id20& id) {
        std::vector<PeerHint> out;
        for (const auto& ep : TakePeers(id)) {
            out.push_back(PeerHint{ep, 1}); // no reporter counts here: never treated as corroborated
        }
        return out;
    }
    /// V2: the session did not keep this value (evicted before any probe), so a later report may deliver it again.
    virtual void Release(const Id20& /*id*/, const Endpoint& /*endpoint*/) {}
    /// V2 (R632): a delivered value that DHT nodes report again at least `ms` after its last delivery is delivered
    /// once more, flagged as a re-report. 0 (the default) never re-delivers. Backends without re-reports ignore it.
    virtual void SetRereportMs(std::uint64_t /*ms*/) {}

    /// Announce acknowledgements for an id this socket publishes: matched store replies (refreshes included) and
    /// the distinct nodes currently holding a fresh copy. nullopt when the backend does not report them.
    struct PublicationCounts {
        std::uint32_t acks = 0;
        std::uint32_t published = 0;
    };
    virtual std::optional<PublicationCounts> Publication(const Id20& /*id*/) const {
        return std::nullopt;
    }

    virtual std::size_t RunningSearches() const = 0;
    /// Diagnostics (counts only): distinct raw values seen for `id`, and the most reporters any of them had.
    virtual std::pair<std::size_t, std::size_t> RawValueStats(const Id20& id) const = 0;
    /// Values count only once this many distinct DHT nodes reported them. 1 for a tiny test DHT.
    virtual void SetMinReporters(std::size_t n) = 0;
    virtual int GoodNodes() const = 0;
    virtual const NatObserver& Nat() const = 0;

    virtual bool SendTo(const Endpoint& to, std::span<const std::uint8_t> data) = 0;
    /// Sends one of our handshake datagrams to a private directed broadcast address (local discovery).
    virtual bool SendBroadcast(std::uint32_t broadcast_ip, std::uint16_t port,
                               std::span<const std::uint8_t> data) = 0;

    /// Diagnostics trace (tests only). Lines carry tags, never addresses: a tag is a 4-byte keyed hash of an
    /// endpoint under `tag_key`, the same in both peers' processes when both use the room secret.
    struct TraceConfig {
        std::function<void(const std::string&)> sink;
        Key32 tag_key{};
        std::vector<std::pair<Id20, std::string>> labels;
    };
    virtual void SetTrace(TraceConfig config) = 0;
    virtual std::string Tag(const Endpoint& endpoint) const = 0;
};

/// Which reports of one id's values reach the session (V2; the mainline backend's bookkeeping, pure so it can be
/// tested). A value is delivered when it is admitted (min_reporters distinct reporters), once more when a second
/// reporter corroborates a value admitted on one (Upgrade), and again (Rereport) when a report arrives at least
/// `rereport_ms` after the value's last delivery: the lookup that keeps running still finds the record, which is
/// the fresh evidence that lets an expired punch re-arm (R632). Reports in between are absorbed, so the burst of
/// reporters one lookup returns delivers a value at most once.
class ValueDeliveries {
public:
    enum class Kind { None, Admit, Upgrade, Rereport };
    Kind OnReport(std::uint64_t value, std::size_t reporters, std::size_t min_reporters, std::uint64_t rereport_ms,
                  std::uint64_t now_ms);
    /// Forget a value (released by the session, or dropped from bounded storage): its next report admits again.
    void Forget(std::uint64_t value) {
        sent.erase(value);
    }

private:
    struct Delivery {
        std::size_t reporters = 0; ///< Reporter count at the last delivery.
        std::uint64_t ms = 0;      ///< Time of the last delivery.
    };
    std::map<std::uint64_t, Delivery> sent;
};

/// The backend a request resolves to. "" (and any unknown name) means the default: "mainline" whenever it is
/// built in, which every build is unless it was configured with EDEN_P2P_ALLOW_JECH_ONLY=ON; only then "jech".
/// "jech" is the explicit opt-in to the old node (EDEN_P2P_DHT=jech). Returns "" when "mainline" is asked for
/// explicitly but this build lacks it: that is an error, never a silent switch to jech.
std::string_view ResolveDhtBackend(std::string_view requested);

/// Makes the backend ResolveDhtBackend picks and names it in `chosen`. nullptr when that backend is not in
/// this build (`chosen` is then empty) or memory ran out.
std::unique_ptr<DhtBackend> MakeDhtBackend(std::string_view name, std::string& chosen);

/// True when this build contains the mainline backend.
bool MainlineDhtAvailable();

} // namespace Network::P2P
