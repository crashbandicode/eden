// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
namespace Service::LDN {
enum class SocketBackend { Host, Room, AutomaticLanOnline };
// Explicit LDN LAN uses the selected host interface even if a frontend room is joined.
constexpr SocketBackend SelectSocketBackend(bool mitm, bool automatic, bool room, bool datagram) {
    if (mitm) { return SocketBackend::Host; }
    if (automatic) {
        return datagram ? SocketBackend::AutomaticLanOnline : SocketBackend::Host;
    }
    return room ? SocketBackend::Room : SocketBackend::Host;
}
// LAN Online's automatic transport (without ldn_mitm) takes every game socket, so a frontend room,
// a room by code included, carries none of the game's traffic.
constexpr bool LanOnlineBypassesRoom(bool mitm, bool automatic) {
    return !mitm && automatic;
}
} // namespace Service::LDN
