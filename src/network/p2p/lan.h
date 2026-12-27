// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Local discovery for two peers on one LAN, without the DHT: authenticated PROBEs to the directed broadcast
// address of the one on-link interface the internet route uses. Only a broadcast-capable, non-point-to-point,
// private (RFC 1918 / RFC 6598) interface qualifies, so nothing is ever broadcast into a VPN tunnel or a public
// network.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "network/p2p/types.h"

namespace Network::P2P {

struct InterfaceInfo {
    std::uint32_t ip = 0;   ///< Host byte order.
    std::uint32_t mask = 0; ///< Host byte order.
    bool up = false;
    bool broadcast = false;      ///< Broadcast-capable (Ethernet, Wi-Fi).
    bool point_to_point = false; ///< Tunnels, PPP, most VPNs.
    bool loopback = false;
    std::uint32_t gateway = 0; ///< Unambiguous IPv4 default gateway, if requested.
    bool physical = false;
};

/// IPv4 interfaces of this machine (empty when they cannot be listed).
std::vector<InterfaceInfo> ListInterfaces(bool include_local_pair_route = false);

/// The directed broadcast address of the interface that owns `route_source` (the address the OS uses towards
/// the internet), or nullopt if that interface does not qualify: RFC 1918 address (not 100.64/10), up,
/// broadcast-capable, not point-to-point or loopback, contiguous prefix /8 to /30.
std::optional<std::uint32_t> PickBroadcast(std::span<const InterfaceInfo> interfaces, std::uint32_t route_source);

/// True if `target` is another host on that same qualifying interface's subnet: not the network or broadcast
/// address and not ourselves. A LAN endpoint learnt from the DHT is probed only then, so shared public egress
/// never turns into probes towards arbitrary internal systems.
bool OnLanSubnet(std::span<const InterfaceInfo> interfaces, std::uint32_t route_source, std::uint32_t target);

} // namespace Network::P2P
