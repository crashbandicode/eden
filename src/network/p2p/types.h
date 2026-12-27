// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Decentralized two-peer rooms: shared types. This module does not depend on the room server code.

#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace Network::P2P {

using Id20 = std::array<std::uint8_t, 20>;
using Key32 = std::array<std::uint8_t, 32>;
using Nonce16 = std::array<std::uint8_t, 16>;

/// IPv4 endpoint in host byte order.
struct Endpoint {
    std::uint32_t ip = 0;
    std::uint16_t port = 0;

    bool operator==(const Endpoint&) const = default;
    bool IsValid() const {
        return ip != 0 && port != 0;
    }
};

/// Address scope, for deciding where probes may go.
enum class AddressScope : std::uint8_t {
    PublicUnicast,
    Private,  ///< RFC 1918 or RFC 6598 shared space (100.64/10): only for the same-NAT path.
    Loopback, ///< 127/8: only for the offline tests.
    Special,  ///< 0/8, link-local, documentation, benchmark, multicast, reserved, broadcast: never.
};

constexpr AddressScope ScopeOf(std::uint32_t ip) {
    const auto in = [ip](std::uint32_t net, int bits) {
        return bits == 0 || (ip >> (32 - bits)) == (net >> (32 - bits));
    };
    const auto v4 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        return (a << 24) | (b << 16) | (c << 8) | d;
    };
    if (in(v4(127, 0, 0, 0), 8)) {
        return AddressScope::Loopback;
    }
    if (in(v4(10, 0, 0, 0), 8) || in(v4(172, 16, 0, 0), 12) || in(v4(192, 168, 0, 0), 16) ||
        in(v4(100, 64, 0, 0), 10)) {
        return AddressScope::Private;
    }
    if (in(v4(0, 0, 0, 0), 8) || in(v4(169, 254, 0, 0), 16) || in(v4(192, 0, 0, 0), 24) ||
        in(v4(192, 0, 2, 0), 24) || in(v4(198, 18, 0, 0), 15) || in(v4(198, 51, 100, 0), 24) ||
        in(v4(203, 0, 113, 0), 24) || in(v4(224, 0, 0, 0), 4) || in(v4(240, 0, 0, 0), 4)) {
        return AddressScope::Special; // 240/4 includes 255.255.255.255
    }
    return AddressScope::PublicUnicast;
}

/// Formats an endpoint for the UI. Logs and test evidence must not use it (privacy rule).
std::string ToString(const Endpoint& endpoint);

/// Which side created the room. The creator hosts Eden's ordinary room.
enum class Role : std::uint8_t {
    Host = 0,
    Guest = 1,
};

/// NAT mapping behaviour learnt from the BEP 42 "ip" field of several DHT nodes.
enum class NatClass : std::uint8_t {
    Unknown = 0,             ///< Too few samples (fewer than three distinct nodes).
    EndpointIndependent = 1, ///< Every node saw the same address and port: punchable.
    EndpointDependent = 2,   ///< Same address, port differs per destination: symmetric NAT.
    Inconsistent = 3,        ///< Different public addresses (address pool / multi-homed).
};

const char* ToString(NatClass nat_class);

/// True when a direct connection cannot be made between NATs of these classes. In a room by code such a pair is
/// carried by the creator's hub or a consenting guest (pair_engine.h).
constexpr bool IsHopeless(NatClass local, NatClass peer) {
    // Inconsistent is mixed evidence, treated like Unknown: never hopeless.
    const auto bad = [](NatClass c) { return c == NatClass::EndpointDependent; };
    return bad(local) && bad(peer);
}

} // namespace Network::P2P
