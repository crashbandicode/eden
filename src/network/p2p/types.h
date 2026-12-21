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

/// True when a direct connection cannot be made between NATs of these classes (no relay by design).
constexpr bool IsHopeless(NatClass local, NatClass peer) {
    const auto bad = [](NatClass c) {
        return c == NatClass::EndpointDependent || c == NatClass::Inconsistent;
    };
    return bad(local) && bad(peer);
}

} // namespace Network::P2P
