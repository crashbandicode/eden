// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/lan.h"

#if defined(__linux__)
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
// ws2tcpip.h before iphlpapi.h: netioapi.h declares MIB_IF_ROW2 and GetIfEntry2 only once ws2ipdef.h is in.
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#endif

namespace Network::P2P {

#ifdef _WIN32
std::vector<InterfaceInfo> ListInterfaces(bool include_local_pair_route) {
    std::vector<InterfaceInfo> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                            (include_local_pair_route ? GAA_FLAG_INCLUDE_GATEWAYS : 0);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                  reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (rc != NO_ERROR) {
        return out;
    }
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
        const bool lan_type = a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211;
        std::uint32_t gateway = 0;
        bool physical = false;
        if (include_local_pair_route && lan_type) {
            MIB_IF_ROW2 row{};
            row.InterfaceLuid = a->Luid;
            physical = GetIfEntry2(&row) == NO_ERROR && row.InterfaceAndOperStatusFlags.HardwareInterface;
            for (auto* g = a->FirstGatewayAddress; g; g = g->Next) {
                if (g->Address.lpSockaddr && g->Address.lpSockaddr->sa_family == AF_INET) {
                    const auto ip = ntohl(reinterpret_cast<const sockaddr_in*>(g->Address.lpSockaddr)->sin_addr.s_addr);
                    if (gateway != 0 && gateway != ip) {
                        gateway = 0;
                        break;
                    }
                    gateway = ip;
                }
            }
        }
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            InterfaceInfo info;
            info.ip = ntohl(sin->sin_addr.s_addr);
            const unsigned prefix = u->OnLinkPrefixLength;
            info.mask = prefix == 0 ? 0 : prefix >= 32 ? 0xffffffffu : ~((1u << (32 - prefix)) - 1);
            info.up = a->OperStatus == IfOperStatusUp;
            // Windows reports no flags; VPN adapters (PPP, tunnels, virtual) are not Ethernet/Wi-Fi types.
            info.broadcast = lan_type;
            info.point_to_point = !lan_type;
            info.loopback = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
            info.gateway = gateway;
            info.physical = physical;
            out.push_back(info);
        }
    }
    return out;
}
#else
#if defined(__linux__)
namespace {
std::uint32_t DefaultGateway(const char* name) {
    std::ifstream routes{"/proc/net/route"};
    std::uint32_t gateway = 0;
    while (routes) {
        std::string line;
        std::getline(routes, line);
        std::istringstream fields{line};
        std::string route_interface;
        std::uint32_t destination, next_hop, flags, ref, uses, metric, mask;
        if (!(fields >> route_interface >> std::hex >> destination >> next_hop >> flags >>
              std::dec >> ref >> uses >> metric >> std::hex >> mask) ||
            route_interface != name || destination != 0 || mask != 0 || (flags & 3u) != 3u) {
            continue;
        }
        // The IPv4 hex fields in /proc/net/route are in network byte order.
        const auto ip = ntohl(next_hop);
        if (gateway != 0 && gateway != ip) {
            return 0;
        }
        gateway = ip;
    }
    return gateway;
}
} // namespace
#endif

std::vector<InterfaceInfo> ListInterfaces([[maybe_unused]] bool include_local_pair_route) {
    std::vector<InterfaceInfo> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return out;
    }
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (!i->ifa_netmask && !include_local_pair_route)) {
            continue;
        }
        InterfaceInfo info;
        info.ip = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr);
        if (i->ifa_netmask) {
            info.mask = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr);
        }
        info.up = (i->ifa_flags & IFF_UP) != 0 && (i->ifa_flags & IFF_RUNNING) != 0;
        info.broadcast = (i->ifa_flags & IFF_BROADCAST) != 0;
        info.point_to_point = (i->ifa_flags & IFF_POINTOPOINT) != 0;
        info.loopback = (i->ifa_flags & IFF_LOOPBACK) != 0;
#if defined(__linux__)
        if (include_local_pair_route && i->ifa_name && info.broadcast && !info.point_to_point) {
            std::error_code error;
            info.physical = std::filesystem::exists(
                std::filesystem::path{"/sys/class/net"} / i->ifa_name / "device", error);
            if (info.physical) {
                info.gateway = DefaultGateway(i->ifa_name);
            }
        }
#endif
        out.push_back(info);
    }
    freeifaddrs(list);
    return out;
}
#endif

std::optional<std::uint32_t> PickBroadcast(std::span<const InterfaceInfo> interfaces, std::uint32_t route_source) {
    // RFC 1918 only: 100.64/10 is carrier space (CGNAT), not a LAN we may broadcast into.
    if (route_source == 0 || ScopeOf(route_source) != AddressScope::Private ||
        (route_source >> 22) == (0x64400000u >> 22)) {
        return std::nullopt;
    }
    for (const auto& i : interfaces) {
        if (i.ip != route_source) {
            continue;
        }
        if (!i.up || !i.broadcast || i.point_to_point || i.loopback) {
            return std::nullopt;
        }
        // Contiguous mask, /8 to /30.
        const std::uint32_t host = ~i.mask;
        if ((host & (host + 1)) != 0 || i.mask < 0xff000000u || i.mask > 0xfffffffcu) {
            return std::nullopt;
        }
        return i.ip | host;
    }
    return std::nullopt;
}

bool OnLanSubnet(std::span<const InterfaceInfo> interfaces, std::uint32_t route_source, std::uint32_t target) {
    const auto broadcast = PickBroadcast(interfaces, route_source);
    if (!broadcast) {
        return false; // same rules as local discovery: no qualifying LAN, no LAN probing at all
    }
    for (const auto& i : interfaces) {
        if (i.ip == route_source) {
            const std::uint32_t network = i.ip & i.mask;
            return (target & i.mask) == network && target != network && target != *broadcast &&
                   target != i.ip;
        }
    }
    return false;
}

} // namespace Network::P2P
