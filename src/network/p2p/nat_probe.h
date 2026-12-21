// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// STUN-like public endpoint detection from DHT replies (BEP 42 "ip" field), without STUN servers.
//
// All DHT traffic goes out of the one UDP socket the game will use, so each responding node reports the NAT
// mapping of exactly that socket. Agreement across several nodes gives the public endpoint; a port that differs
// per destination shows a symmetric NAT before any punching is tried.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "network/p2p/types.h"

namespace Network::P2P {

/// Top-level fields of a bencoded KRPC message that sample validation needs.
struct KrpcMeta {
    std::optional<Endpoint> ip;          ///< BEP 42 "ip" (6-byte compact IPv4 + port), if present and valid.
    std::array<std::uint8_t, 8> tid{};   ///< "t", the transaction id (jech uses 4 bytes).
    std::uint8_t tid_size = 0;
    char type = 0;                       ///< "y": 'q' query, 'r' response, 'e' error.
};

/// Nullopt if the message is not a well-formed top-level bencoded dictionary.
std::optional<KrpcMeta> ParseKrpcMeta(std::span<const std::uint8_t> message);

/// More of a KRPC message, for diagnostics traces: the query name, the queried info_hash, and the compact IPv4
/// values of a get_peers response.
struct KrpcDetail {
    KrpcMeta meta;
    std::string query;                ///< "q" of a query ("get_peers", "announce_peer", ...).
    std::optional<Id20> info_hash;    ///< "a"."info_hash" of a query.
    std::vector<Endpoint> values;     ///< "r"."values" (6-byte entries only).
    bool has_nodes = false;           ///< "r"."nodes" present.
    int token_size = -1;              ///< Length of "r"."token" (or "a"."token"); -1 if absent. Never its bytes.
};
std::optional<KrpcDetail> ParseKrpcDetail(std::span<const std::uint8_t> message);

/// Reads the top-level "ip" key of a bencoded KRPC message (6-byte compact IPv4 + port, BEP 42).
std::optional<Endpoint> ParseBep42Ip(std::span<const std::uint8_t> message);

class NatObserver {
public:
    /// Records what a node saw. Only the first sample per node counts, and only the first MaxSamples nodes.
    void AddSample(const Endpoint& node, const Endpoint& observed);
    static constexpr std::size_t MaxSamples = 64;

    std::size_t DistinctNodes() const {
        return samples.size();
    }

    /// Classification once at least `min_nodes` distinct nodes have answered.
    NatClass Classify(std::size_t min_nodes = 3) const;

    /// The agreed public endpoint (endpoint-independent mapping only).
    std::optional<Endpoint> PublicEndpoint(std::size_t min_nodes = 3) const;
    /// True when any node reported this address for us (the peer is behind the same NAT).
    bool SawPublicIp(std::uint32_t ip) const {
        for (const auto& s : samples) {
            if (s.observed.ip == ip) {
                return true;
            }
        }
        return false;
    }

private:
    struct Sample {
        Endpoint node;
        Endpoint observed;
    };
    std::vector<Sample> samples;
};

} // namespace Network::P2P
