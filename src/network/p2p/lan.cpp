// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/lan.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#endif

namespace Network::P2P {

#ifdef _WIN32
std::vector<InterfaceInfo> ListInterfaces() {
    std::vector<InterfaceInfo> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        rc = GetAdaptersAddresses(AF_INET,
                                  GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (rc != NO_ERROR) {
        return out;
    }
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
        const bool lan_type = a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211;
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
            out.push_back(info);
        }
    }
    return out;
}
#else
std::vector<InterfaceInfo> ListInterfaces() {
    std::vector<InterfaceInfo> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return out;
    }
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask) {
            continue;
        }
        InterfaceInfo info;
        info.ip = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr);
        info.mask = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr);
        info.up = (i->ifa_flags & IFF_UP) != 0 && (i->ifa_flags & IFF_RUNNING) != 0;
        info.broadcast = (i->ifa_flags & IFF_BROADCAST) != 0;
        info.point_to_point = (i->ifa_flags & IFF_POINTOPOINT) != 0;
        info.loopback = (i->ifa_flags & IFF_LOOPBACK) != 0;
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
