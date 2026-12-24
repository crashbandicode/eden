// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// An ENet host on an existing bound UDP socket (the P2P adapter's socket), without patching ENet. ENetHost is a
// public struct: the host is created without an address, its own never-bound socket is destroyed, and the adopted
// socket takes its place with the options enet_host_create applies (ENet 1.3.18 host.c: nonblocking, broadcast,
// 256 KiB receive and send buffers) and its bound address as host->address. Nothing is bound again, so datagrams
// already queued on the socket are read by the host's first service.
//
// Needs enet.h: for room.cpp, room_member.cpp and tests only.

#pragma once

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <enet/enet.h>

#include "network/adopted_socket.h"

namespace Network {

namespace EnetAdoptDetail {

/// The bound IPv4 datagram endpoint of `s` (network-order host, host-order port, as ENetAddress), or false.
inline bool BoundUdp4(ENetSocket s, ENetAddress& out) {
    int type = 0;
#ifdef _WIN32
    int type_size = sizeof(type);
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &type_size) != 0) {
        return false;
    }
    int address_size = sizeof(sockaddr_storage);
#else
    socklen_t type_size = sizeof(type);
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, &type, &type_size) != 0) {
        return false;
    }
    socklen_t address_size = sizeof(sockaddr_storage);
#endif
    if (type != SOCK_DGRAM) {
        return false;
    }
    sockaddr_storage address{};
    if (getsockname(s, reinterpret_cast<sockaddr*>(&address), &address_size) != 0 ||
        address.ss_family != AF_INET) {
        return false; // ENet sends and receives sockaddr_in only
    }
    sockaddr_in in{};
    std::memcpy(&in, &address, sizeof(in));
    out.host = static_cast<enet_uint32>(in.sin_addr.s_addr);
    out.port = ENET_NET_TO_HOST_16(in.sin_port);
    return out.port != 0; // bound
}

} // namespace EnetAdoptDetail

/// Prepare without taking ownership. Until the previous owner releases the socket, do not
/// service this host and clear its socket before destroying it on any failure.
inline ENetHost* PrepareEnetHost(AdoptedSocket::Native socket_value, std::uint16_t expected_port, std::size_t peer_count,
                               std::size_t channel_limit, enet_uint32 incoming_bandwidth,
                               enet_uint32 outgoing_bandwidth) {
    if (socket_value == AdoptedSocket::Invalid) {
        return nullptr;
    }
#ifndef _WIN32
    if (socket_value > static_cast<AdoptedSocket::Native>(INT_MAX)) {
        return nullptr; // not a file descriptor
    }
#endif
    // ENetSocket is SOCKET (UINT_PTR) on Windows and int elsewhere: the ABI's uintptr_t holds either exactly.
    const auto native = static_cast<ENetSocket>(socket_value);
    ENetAddress bound{};
    if (!EnetAdoptDetail::BoundUdp4(native, bound) || (expected_port != 0 && bound.port != expected_port)) {
        return nullptr;
    }
    // ENet services the socket without blocking; the rest is best effort, as in enet_host_create.
    if (enet_socket_set_option(native, ENET_SOCKOPT_NONBLOCK, 1) != 0) {
        return nullptr;
    }
    ENetHost* host = enet_host_create(nullptr, peer_count, channel_limit, incoming_bandwidth, outgoing_bandwidth);
    if (host == nullptr) {
        return nullptr;
    }
    // ENet's own socket was created but never bound or used.
    enet_socket_destroy(host->socket);
    host->socket = native;
    enet_socket_set_option(host->socket, ENET_SOCKOPT_BROADCAST, 1);
    enet_socket_set_option(host->socket, ENET_SOCKOPT_RCVBUF, ENET_HOST_RECEIVE_BUFFER_SIZE);
    enet_socket_set_option(host->socket, ENET_SOCKOPT_SNDBUF, ENET_HOST_SEND_BUFFER_SIZE);
    host->address = bound;
    return host;
}

/// Commit ownership immediately for ordinary adoption.
inline ENetHost* AdoptEnetHost(AdoptedSocket& owner, std::uint16_t expected_port, std::size_t peer_count,
                               std::size_t channel_limit, enet_uint32 incoming_bandwidth,
                               enet_uint32 outgoing_bandwidth) {
    auto* host = PrepareEnetHost(owner.Get(), expected_port, peer_count, channel_limit,
                                 incoming_bandwidth, outgoing_bandwidth);
    if (host) {
        (void)owner.Release();
    }
    return host;
}

} // namespace Network
