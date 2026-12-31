// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.2 admission through a room member (CONTRACT-admission-through-member): a guest that reached the room only
// through a member keeps its room connection in that member's tunnel. ENet still runs end to end with the creator;
// every ENet datagram to the creator is sealed for the tunnel (ENet's outgoing hook, .patch/enet/0003) and every
// tunnel datagram from the member is opened and fed to ENet as if the creator had sent it (enet_host_inject on the
// receive intercept, on the member's servicing thread: RawIntercept::on_tunnel). The room member sees only this
// interface for its sends and its Join; the p2p library implements it.
//
// Plain header (not part of the network module) so the p2p library can implement it without importing the module.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace Network {

class AdmissionTunnel {
public:
    /// ENet's MTU on the tunnel (the contract's 1,024 B; ordinary peers keep ENet's 1,392 B).
    static constexpr std::uint32_t Mtu = 1024;

    virtual ~AdmissionTunnel() = default;

    /// The ENet peer the tunnel carries: the room's address as the member's ENet connects to it (host order).
    virtual std::uint32_t PeerIp() const = 0;
    virtual std::uint16_t PeerPort() const = 0;

    /// The room connection never runs on the raw socket: raw datagrams from the peer's address are not the room's but
    /// the carrier's own (false for a direct seat, whose peer is the room itself).
    virtual bool Carried() const {
        return true;
    }

    /// One outgoing ENet datagram to the peer: sealed and sent on the member's socket (`native`), to the destination
    /// the tunnel names. Returns as enet_socket_send does: the bytes sent, 0 when nothing was sent (ENet treats it
    /// as lost and resends reliable data), negative for a socket error. On the member's servicing thread; never
    /// blocks and never calls into ENet.
    virtual int Send(std::uintptr_t native, const std::uint8_t* data, std::size_t size) noexcept = 0;

    /// The room accepted this member's Join. The one-time transition (until it, the tunnel ends 5 s after the
    /// confirmation): call exactly once, when the room's Join result says accepted.
    virtual void Attached() noexcept = 0;

    /// R25: whether a room game copy (a proxy packet of `bytes`) may be handed to ENet now. False: the room member
    /// drops it before ENet takes it, so that the tunnel's window keeps room for control (tunnel_budget.h). Any
    /// thread; never blocks on the network.
    virtual bool AdmitGameCopy(std::size_t bytes) noexcept {
        (void)bytes;
        return true;
    }

    /// 0.3.2 one path system (FFI-CHANGES-paths R3): once per servicing pass. `unacked_since_ms` is the steady time
    /// of the oldest reliable data the room has not acknowledged (0: everything acknowledged). True: the seat's room
    /// connection moved to a new lane (a resume); the member then resends its pending reliable data at once. On the
    /// member's servicing thread; never calls into ENet.
    virtual bool ServicePass(std::uint64_t now_ms, std::uint64_t unacked_since_ms) noexcept {
        (void)now_ms;
        (void)unacked_since_ms;
        return false;
    }
};

} // namespace Network
