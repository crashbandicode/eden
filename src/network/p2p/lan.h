// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Local discovery for two peers on one LAN, without the DHT: authenticated PROBEs to the directed broadcast
// address of the one on-link LAN interface (PickLanSource): the one the internet route uses, or, when a VPN tunnel
// owns that route, the one physical LAN the OS still routes its own subnet through. Only a broadcast-capable,
// non-point-to-point, RFC 1918 interface qualifies, so nothing is ever broadcast into a VPN tunnel or a public
// network.

#pragma once

#include <cstdint>
#include <functional>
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

/// A contiguous prefix of /16 to /30, as the adapter's LanConfig requires.
bool AdapterLanMask(std::uint32_t mask);

/**
 * The address of the one LAN this machine uses for local discovery and same-house pairs (R1152), or 0 for none.
 * Every caller (room LAN configuration, same-router pairs, the DHT-learnt LAN endpoint) takes it from here.
 *
 * 1. The interface owning `route_source` (the address the OS uses towards the internet) qualifies as in
 *    PickBroadcast: `route_source`, unchanged.
 * 1b. (R1154) That interface qualifies but is not physical, as a VPN's TAP adapter that reports Ethernet: if rules 2
 *    and 3 name a physical LAN, that one; otherwise `route_source` as in rule 1. An interface on real hardware
 *    never gets here, and `towards` is not called for it.
 * 2. Otherwise (a tunnel owns the route, or there is none): a physical, up, broadcast-capable, not point-to-point
 *    interface with an RFC 1918 address (not 100.64/10) and a prefix the adapter accepts, but only while the OS itself
 *    sends that subnet's broadcast address and its hosts out of it: `towards(ip)` (the OS's source address for `ip`,
 *    a route lookup) must give that interface's own address for both. A VPN that captures local traffic fails this.
 * 3. Exactly one such interface; else the only one of them with a default gateway of its own; else none.
 *
 * Interfaces must be listed with ListInterfaces(true) (the physical flag and gateway). Nothing here binds, routes
 * or sends: what the internet needs keeps going through the system's route.
 */
std::uint32_t PickLanSource(std::span<const InterfaceInfo> interfaces, std::uint32_t route_source,
                            const std::function<std::uint32_t(std::uint32_t)>& towards);

/// PickLanSource with this machine's routing (LocalAddressTowards). `route_source` as the caller got it.
std::uint32_t SystemLanSource(std::span<const InterfaceInfo> interfaces, std::uint32_t route_source);

} // namespace Network::P2P
