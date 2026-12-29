// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/admission_guest.h"

#include "eden_room_v3.h"

#ifdef EDEN_P2P_MEMBER_ADMISSION

#include <array>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "network/p2p/room_v3_abi.h"

namespace Network::P2P {

namespace {

using RoomAbi::FromAbi;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;

/// The tunnel's framing (EDRA v1): anything else is not the tunnel's.
bool IsTunnelFrame(const std::uint8_t* data, std::size_t size) {
    return size >= 5 && std::memcmp(data, "EDRA\x01", 5) == 0;
}

/// One UDP datagram on the member's own socket: the bytes sent, 0 would block, -1 error (enet_socket_send's
/// meaning).
int SendOn(std::uintptr_t native, const Endpoint& to, const std::uint8_t* data, std::size_t size) {
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(to.ip);
    sin.sin_port = htons(to.port);
#ifdef _WIN32
    const int sent = sendto(static_cast<SOCKET>(native), reinterpret_cast<const char*>(data), static_cast<int>(size),
                            0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
    if (sent < 0) {
        return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
    }
#else
    const auto sent = sendto(static_cast<int>(native), data, size, 0, reinterpret_cast<const sockaddr*>(&sin),
                             sizeof(sin));
    if (sent < 0) {
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    }
#endif
    return static_cast<int>(sent);
}

} // namespace

AdmissionGuest::AdmissionGuest(eden_room_m3b_admission_endpoint* endpoint_, const Endpoint& room_,
                               std::function<void(const std::string&)> trace_)
    : endpoint{endpoint_}, room{room_}, trace{std::move(trace_)} {
    Trace("the room connection runs in a member's tunnel");
}

AdmissionGuest::~AdmissionGuest() {
    std::lock_guard lock{mutex};
    eden_room_m3b_admission_endpoint_stop(endpoint);
    endpoint = nullptr;
}

int AdmissionGuest::Send(std::uintptr_t native, const std::uint8_t* data, std::size_t size) noexcept {
    std::array<std::uint8_t, EDEN_ROOM_M3B_ADMISSION_WIRE_MAX> wire;
    eden_dht_endpoint target{};
    std::size_t written = 0;
    {
        std::lock_guard lock{mutex};
        native_socket = native;
        // The core refuses anything above its 1,024 B datagram limit before copying it.
        if (endpoint == nullptr ||
            eden_room_m3b_admission_endpoint_seal(endpoint, SteadyMs(), data, size, wire.data(), wire.size(), &target,
                                                  &written) != EDEN_DHT_OK ||
            written == 0 || written > wire.size()) {
            ++counts.seal_refused;
            if (!seal_refused_traced) {
                seal_refused_traced = true;
                Trace("a datagram was not sealed (counted; ENet resends reliable data)");
            }
            return 0; // not sent: ENet treats it as lost
        }
        ++counts.sealed;
    }
    const int sent = SendOn(native, FromAbi(target), wire.data(), written);
    if (sent == static_cast<int>(written)) {
        budget.Sent(written); // the carrier charges it to this direction's window
    }
    std::lock_guard lock{mutex};
    if (sent == static_cast<int>(written)) {
        ++counts.sent;
        counts.sent_bytes += written;
        return static_cast<int>(size); // ENet counts its own datagram as sent
    }
    ++counts.send_failed;
    return sent < 0 ? -1 : 0;
}

void AdmissionGuest::Attached() noexcept {
    std::lock_guard lock{mutex};
    if (attached || endpoint == nullptr) {
        return; // the one-time transition (R1267 rule 3)
    }
    attached = true;
    const auto rc = eden_room_m3b_admission_endpoint_attached(endpoint, SteadyMs());
    counts.attached = rc == EDEN_DHT_OK ? 1 : 0;
    Trace(rc == EDEN_DHT_OK ? "attached" : "attach refused rc=" + std::to_string(rc));
}

int AdmissionGuest::Tunnel(std::uint32_t ip, std::uint16_t port, const std::uint8_t* data, std::size_t size,
                           std::uint8_t* out, std::size_t capacity, std::size_t* written, std::uint32_t* from_ip,
                           std::uint16_t* from_port) noexcept {
    if (!IsTunnelFrame(data, size)) {
        return -1;
    }
    std::lock_guard lock{mutex};
    counts.received_bytes += size;
#ifdef EDEN_P2P_VOLUNTEER
    // 0.3.2: an outside route's lease acknowledgement is typed control, never ENet's (consumed here either way when
    // it opens; one that does not open goes on to the ordinary open, which drops it if it is nothing of the tunnel's).
    if (endpoint != nullptr && size == EDEN_ROOM_M3B_VOLUNTEER_RENEWAL_WIRE &&
        eden_room_m3b_admission_endpoint_open_volunteer_renewal(endpoint, SteadyMs(), ToAbi(Endpoint{ip, port}), data,
                                                                size) == EDEN_DHT_OK) {
        ++counts.renewal_acks;
        return 0;
    }
#endif
    std::size_t opened = 0;
    // R1267 rule 1: no result is also a forged, repeated or foreign datagram: dropped, never the end of the
    // connection. The source is the datagram's actual receive source.
    if (endpoint == nullptr ||
        eden_room_m3b_admission_endpoint_open(endpoint, SteadyMs(), ToAbi(Endpoint{ip, port}), data, size, out,
                                              capacity, &opened) != EDEN_DHT_OK ||
        opened == 0 || opened > capacity) {
        ++counts.open_dropped;
        return 0;
    }
    ++counts.opened;
    *written = opened;
    *from_ip = room.ip;
    *from_port = room.port;
    return 1;
}

void AdmissionGuest::Renew() noexcept {
#ifdef EDEN_P2P_VOLUNTEER
    std::array<std::uint8_t, EDEN_ROOM_M3B_VOLUNTEER_RENEWAL_WIRE> wire{};
    eden_dht_endpoint target{};
    std::size_t written = 0;
    std::uintptr_t socket = 0;
    {
        std::lock_guard lock{mutex};
        if (endpoint == nullptr || !attached || !native_socket) {
            return;
        }
        socket = *native_socket;
        // Opportunity on every pass: the core opens a renewal only once 28 s passed since the last one and otherwise
        // repeats an unanswered one after its 2 s query timeout, at most twice.
        const auto rc = eden_room_m3b_admission_endpoint_seal_volunteer_renewal(endpoint, SteadyMs(), 1, wire.data(),
                                                                                wire.size(), &target, &written);
        if (rc == EDEN_ROOM_V3_NO_RESULT) {
            return; // nothing due, or a member's tunnel (no outside lease)
        }
        if (rc != EDEN_DHT_OK || written == 0 || written > wire.size()) {
            ++counts.renewal_refused;
            return;
        }
    }
    const int sent = SendOn(socket, FromAbi(target), wire.data(), written);
    if (sent == static_cast<int>(written)) {
        budget.Sent(written); // the volunteer charges a renewal to the same window
    }
    std::lock_guard lock{mutex};
    if (sent == static_cast<int>(written)) {
        ++counts.renewals_sent;
    } else {
        ++counts.renewal_send_failed;
    }
#endif
}

AdmissionGuest::Counts AdmissionGuest::Count() const {
    const auto game = budget.Count();
    std::lock_guard lock{mutex};
    auto out = counts;
    out.game_admitted = game.game_admitted;
    out.game_dropped = game.game_dropped;
    out.game_dropped_bytes = game.game_dropped_bytes;
    out.window_peak = game.window_peak;
    return out;
}

} // namespace Network::P2P

#endif // EDEN_P2P_MEMBER_ADMISSION
