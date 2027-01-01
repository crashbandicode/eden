// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Helpers shared by the callers of the adapter's room API (the two-player secure room and the multi-member hub):
// clocks, OS entropy, endpoint conversion and the same-NAT (LAN) configuration. Include only in builds with the
// secure room (EDEN_P2P_ROOM_V3), after nothing else from the adapter.

#pragma once

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "eden_room_v3.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/lan.h"
#include "network/p2p/lan_follow.h"
#include "network/p2p/os_random.h"
#include "network/p2p/session.h"
#include "network/p2p/types.h"
#include "network/p2p/volunteer.h"

namespace Network::P2P::RoomAbi {

/// 0.3.4: a Join first lets the host speak, for this long from the moment it knows the host's address or until the host
/// is heard, and meanwhile opens only its own router with datagrams that die after this many routers (the adapter adds
/// some later, for a second router at home and a provider's). A router without a firewall of its own, or with an exposed host, that is spoken to first from outside moves
/// the host to another port, and the two never meet. Ordinary punching follows by itself and keeps its whole time.
inline constexpr std::uint32_t HostFirstMs = 6'000;
inline constexpr std::uint32_t OpeningHops = 2;

inline std::uint64_t SteadyMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

/// How long the incumbent's frozen collection waits for every survivor's report (R760 b). The hub's window, read by
/// the members too: a survivor's kind-19 check files its report one probe interval before it ends (Ruling 864).
inline constexpr std::uint64_t PlannedCollectWaitMs = 3'000;

#ifdef EDEN_P2P_ROOM_M2
/// The pairs' existing setup profile (a probe every 200 ms, introductions for 10 s) with the core's fixed caller
/// windows, as the core states them (Ruling 855). Empty when the core refuses the profile: there are no fallback
/// figures, and the pair engine and the hub's introductions do not run.
inline const std::optional<eden_room_timing>& PairTiming() {
    static const std::optional<eden_room_timing> timing = []() -> std::optional<eden_room_timing> {
        eden_room_timing out{};
        if (eden_room_timing_config(200, 10'000, &out) != EDEN_DHT_OK) {
            return std::nullopt;
        }
        return out;
    }();
    return timing;
}
#endif

/// The adapter's FULL decisions (eden_room_v3_next_room_full, pin 95b8933), copied out of the handle after a tick:
/// until NO_RESULT, and any other result ends the drain too. Counts only, never an ID or address. The worker drains
/// on its own thread; log the copies with LogRoomFull once it holds no lock.
inline void DrainRoomFull(eden_room_v3_handle* handle, std::vector<eden_room_v3_room_full>& out) {
    eden_room_v3_room_full record{};
    while (eden_room_v3_next_room_full(handle, &record) == EDEN_DHT_OK) {
        out.push_back(record);
    }
}

/// Eden's log (Network, info) for drained FULL records. A record with dropped != 0 logs the dropped count only.
void LogRoomFull(std::span<const eden_room_v3_room_full> records);

inline std::uint64_t UtcSeconds() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

/// OS entropy for the adapter (codes, nonces, PAKE scalars): getrandom, BCryptGenRandom or arc4random_buf through
/// OsRandomBytes. Zero is success.
inline std::uint32_t OsEntropy(void* /*context*/, std::uint8_t* out, std::size_t size) {
    return OsRandomBytes(out, size) ? 0 : 1;
}

inline eden_dht_endpoint ToAbi(const Endpoint& e) {
    eden_dht_endpoint out{};
    out.ip[0] = static_cast<std::uint8_t>(e.ip >> 24);
    out.ip[1] = static_cast<std::uint8_t>(e.ip >> 16);
    out.ip[2] = static_cast<std::uint8_t>(e.ip >> 8);
    out.ip[3] = static_cast<std::uint8_t>(e.ip);
    out.port_be[0] = static_cast<std::uint8_t>(e.port >> 8);
    out.port_be[1] = static_cast<std::uint8_t>(e.port);
    return out;
}

inline Endpoint FromAbi(const eden_dht_endpoint& e) {
    return Endpoint{(std::uint32_t{e.ip[0]} << 24) | (std::uint32_t{e.ip[1]} << 16) |
                        (std::uint32_t{e.ip[2]} << 8) | std::uint32_t{e.ip[3]},
                    static_cast<std::uint16_t>((e.port_be[0] << 8) | e.port_be[1])};
}

inline void PutIpv4(std::uint8_t (&out)[4], std::uint32_t ip) {
    out[0] = static_cast<std::uint8_t>(ip >> 24);
    out[1] = static_cast<std::uint8_t>(ip >> 16);
    out[2] = static_cast<std::uint8_t>(ip >> 8);
    out[3] = static_cast<std::uint8_t>(ip);
}

/// The address the OS uses towards the internet (a route lookup towards TEST-NET-2, nothing sent).
inline std::uint32_t InternetRouteSource() {
    return LocalAddressTowards(Endpoint{0xC6336401u /* TEST-NET-2 */, 9});
}

#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
static_assert(EDEN_ROOM_LOCAL_REPORT_BYTES == CodeRoomLocalReportSize);
/// Same-router pairs (SH1, Ruling 1034): product rooms negotiate the sealed local pair report.
inline constexpr bool LocalPairReportsEnabled = true;

/// The interface of `source` when it may carry same-router pairs: physical, with a private default gateway of
/// its own on its subnet. A VPN that removes the LAN's default route leaves the gateway unread (0): the rooms are
/// still found in the house (PickLanSource), and the pair goes through the room's creator instead (R1154 A3).
inline std::optional<InterfaceInfo> LocalPairInterface(std::span<const InterfaceInfo> interfaces,
                                                        std::uint32_t source) {
    if (!PickBroadcast(interfaces, source)) {
        return std::nullopt;
    }
    const auto it = std::ranges::find(interfaces, source, &InterfaceInfo::ip);
    if (!it->physical || !AdapterLanMask(it->mask) || !OnLanSubnet(interfaces, source, it->gateway) ||
        ScopeOf(it->gateway) != AddressScope::Private) {
        return std::nullopt;
    }
    return *it;
}

inline bool LocalPairAllowed(std::span<const InterfaceInfo> interfaces, const InterfaceInfo& admitted,
                             std::uint32_t source, const Endpoint& candidate) {
    const auto selected = LocalPairInterface(interfaces, source);
    if (!selected || selected->ip != admitted.ip || selected->mask != admitted.mask ||
        selected->gateway != admitted.gateway ||
        std::ranges::any_of(interfaces, [&](const auto& i) { return i.ip == candidate.ip; })) {
        return false;
    }
    std::uint8_t mask[4], gateway[4];
    PutIpv4(mask, selected->mask);
    PutIpv4(gateway, selected->gateway);
    return eden_room_local_pair_candidate_allowed(ToAbi({selected->ip, 0}), mask, gateway, ToAbi(candidate)) ==
           EDEN_DHT_OK;
}

/// The same LAN as ConfigureLan (PickLanSource, R1152). Route lookups only, nothing sent.
inline std::uint32_t LocalPairRouteSource(std::span<const InterfaceInfo> interfaces) {
    return SystemLanSource(interfaces, InternetRouteSource());
}

inline bool LocalPairAllowed(const InterfaceInfo& admitted, const Endpoint& candidate) {
    const auto interfaces = ListInterfaces(true);
    const auto source = LocalPairRouteSource(interfaces);
    return source != 0 && LocalPairAllowed(interfaces, admitted, source, candidate) &&
           LocalAddressTowards(candidate) == source;
}
#endif

/// The LAN that goes with the address the OS uses towards the internet (PickLanSource, lan.h: that route's interface,
/// or the one physical LAN the OS still routes when a tunnel owns that route), when its prefix is one the adapter
/// accepts.
inline std::optional<LanAddress> CurrentLan(std::uint32_t route_source) {
    const auto interfaces = ListInterfaces(true);
    const std::uint32_t lan_source = SystemLanSource(interfaces, route_source);
    if (lan_source == 0 || !PickBroadcast(interfaces, lan_source)) {
        return std::nullopt;
    }
    for (const auto& i : interfaces) {
        if (i.ip == lan_source && AdapterLanMask(i.mask)) {
            return LanAddress{i.ip, i.mask};
        }
    }
    return std::nullopt;
}

/**
 * Fills the LAN part of an adapter config and picks the port to bind.
 *
 * Offline tests (allow_loopback) get a loopback transport with a synthetic private LAN: the adapter lets only
 * such a handle use loopback seeds and peers, and accepts loopback seeds only in LAN mode. Otherwise, with the
 * same-NAT path on, the LAN is CurrentLan's. Its address goes, masked, into the room's records, and nothing is
 * broadcast (use_lan 2, since 0.3.4).
 * Returns the port to bind (0: the OS picks, as always unless the player configured one).
 */
inline std::uint16_t ConfigureLan(eden_room_v3_config& config, const SessionOptions& options, bool host) {
    (void)host;
    if (options.allow_loopback) {
        config.bind = ToAbi(Endpoint{0x7F000001u, 0});
        config.use_lan = 1;
        PutIpv4(config.lan_ipv4, 0x0AFFFF01u);
        PutIpv4(config.lan_mask, 0xFFFFFF00u);
    } else if (options.same_nat_path) {
        if (const auto lan = CurrentLan(InternetRouteSource())) {
            config.use_lan = 2;
            PutIpv4(config.lan_ipv4, lan->ip);
            PutIpv4(config.lan_mask, lan->mask);
        }
    }
    return options.local_port;
}

inline std::uint32_t GetIpv4(const std::uint8_t (&in)[4]) {
    return (std::uint32_t{in[0]} << 24) | (std::uint32_t{in[1]} << 16) | (std::uint32_t{in[2]} << 8) | in[3];
}

/// Follows this machine's address at home for a room or a search opened with `config`. None when the same-network
/// option is off, and in loopback tests.
inline std::optional<LanFollow> FollowLan(const eden_room_v3_config& config, const SessionOptions& options) {
    if (options.allow_loopback || !options.same_nat_path) {
        return std::nullopt;
    }
    const auto opened = config.use_lan == 0
                            ? std::optional<LanAddress>{}
                            : LanAddress{GetIpv4(config.lan_ipv4), GetIpv4(config.lan_mask)};
    return LanFollow{opened, InternetRouteSource, CurrentLan};
}

/// On the thread that ticks `handle`, before the tick. True when the adapter took a new address; it publishes it with
/// the next tick.
inline bool LookAtLan(eden_room_v3_handle* handle, std::optional<LanFollow>& follow, bool used) {
    const auto lan = follow ? follow->Look(SteadyMs(), used) : std::nullopt;
    if (!lan) {
        return false;
    }
    std::uint8_t ip[4], mask[4];
    PutIpv4(ip, lan->ip);
    PutIpv4(mask, lan->mask);
    return eden_room_v3_lan_now(handle, &ip, &mask) == EDEN_DHT_OK;
}

#ifdef EDEN_P2P_ROOM_ROUTING
/**
 * 0.3.2 (R1224): offers in-room routing (handshake capability bit 2, agreed by AND) on a handle just opened, before
 * its first tick. Every opener calls it: a guest and the two-player session (room_v3.cpp), the code-room hub and its
 * successor (hub.cpp). An older peer never agrees, and its pairs keep today's rules; a refusal only leaves this room
 * on today's rules too. SessionOptions::test_without_room_routing (loopback tests only) makes an older member or host.
 * Returns the trace line when routing is not offered, empty when it is.
 */
inline std::string OfferRoomRouting(eden_room_v3_handle* handle, const SessionOptions& options) {
    if (options.allow_loopback && options.test_without_room_routing) {
        return "room routing not offered (test: an older member)";
    }
    if (const auto enabled = eden_room_enable_room_routing(handle); enabled != EDEN_DHT_OK) {
        return "room routing not enabled rc=" + std::to_string(enabled);
    }
#ifdef EDEN_P2P_CREATOR_LINKS
    // R1250 A: the creator as an ordinary pair member (capability bit 3, effective only with bit 2). An older peer
    // never agrees: its pair with the creator stays the room connection, as today. Tests make an older 0.3.1 member
    // with test_without_creator_links.
    bool offer = true;
#ifdef EDEN_P2P_PLANNED_FIXTURES
    offer = !(options.allow_loopback && options.test_without_creator_links); // test builds only
#endif
    if (offer) {
        if (const auto enabled = eden_room_enable_creator_links(handle, 1); enabled != EDEN_DHT_OK) {
            return "creator links not enabled rc=" + std::to_string(enabled);
        }
    }
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
    // 0.3.2: admission through a room member (capability bit 4), only where the caller asks for it.
    if (options.member_admission) {
        if (const auto enabled = eden_room_m3b_member_admission_enable(handle, 1); enabled != EDEN_DHT_OK) {
            CountRefusedEnable(RefusedEnable::MemberAdmission); // Ruling 1288: counted, never silent
            return "member admission not enabled rc=" + std::to_string(enabled);
        }
        // FFI-CHANGES-paths.md row 1: session paths (a seat's own path, held seats and their resume) beside it, with
        // the same counted refusal.
        if (const auto enabled = eden_room_m3c_session_paths_enable(handle, 1); enabled != EDEN_DHT_OK) {
            CountRefusedEnable(RefusedEnable::SessionPaths); // Ruling 1288: counted, never silent
            return "session paths not enabled rc=" + std::to_string(enabled);
        }
    }
#endif
    return {};
}

#ifdef EDEN_P2P_VOLUNTEER
/// 0.3.2: outside admission (a volunteer for another room's newcomer), after OfferRoomRouting enabled member admission
/// and before the first tick. Empty when enabled or not asked for; else the trace line (the caller then runs member
/// admission alone, exactly as without this).
inline std::string OfferOutsideAdmission(eden_room_v3_handle* handle, const SessionOptions& options) {
    if (!options.member_admission || !options.outside_admission) {
        return {};
    }
    if (const auto enabled = eden_room_m3b_volunteer_admission_enable(handle, 1); enabled != EDEN_DHT_OK) {
        CountRefusedEnable(RefusedEnable::OutsideAdmission); // Ruling 1288: counted, never silent
        return "outside admission not enabled rc=" + std::to_string(enabled);
    }
    return {};
}
#endif
#endif

} // namespace Network::P2P::RoomAbi
