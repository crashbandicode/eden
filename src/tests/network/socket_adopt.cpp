// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R644: the room's ENet host adopts the P2P adapter's bound UDP socket instead of the adapter closing it and ENet
// binding the same port again. These tests stand in for the adapter with their own bound sockets on 127.0.0.1, so
// the owner and the ENet adoption are tested without the adapter: same socket and endpoint before and after, a
// datagram queued before the adoption is read after it, the socket is closed exactly once on every path.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <enet/enet.h>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#endif

#include "network/adopted_socket.h"
#include "network/enet_adopt.h"
#include "network/raw_intercept.h"

import network;

namespace {

using Network::AdoptedSocket;
using State = Network::RoomMember::State;
using Error = Network::RoomMember::Error;

constexpr const char* Loopback = "127.0.0.1";
constexpr const char* Password = "direct-room-password";

bool WaitFor(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

/// ENet (and Winsock) for one test.
struct NetworkInit {
    NetworkInit() {
        ok = Network::Init();
    }
    ~NetworkInit() {
        Network::Shutdown();
    }
    bool ok = false;
};

ENetAddress LoopbackAddress(std::uint16_t port) {
    ENetAddress a{};
    enet_address_set_host_ip(&a, Loopback);
    a.port = port;
    return a;
}

/// A UDP socket bound to 127.0.0.1 on an OS-chosen port, as the adapter's loopback transport is.
ENetSocket BoundUdp() {
    const ENetSocket s = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    if (s == ENET_SOCKET_NULL) {
        return s;
    }
    const ENetAddress a = LoopbackAddress(0);
    if (enet_socket_bind(s, &a) < 0) {
        enet_socket_destroy(s);
        return ENET_SOCKET_NULL;
    }
    return s;
}

std::uint16_t PortOf(ENetSocket s) {
    ENetAddress a{};
    return enet_socket_get_address(s, &a) == 0 ? a.port : 0;
}

AdoptedSocket::Native ToNative(ENetSocket s) {
    return static_cast<AdoptedSocket::Native>(s);
}

/// Whether `s` still names an open socket. POSIX: the descriptor itself (F_GETFD fails with EBADF once closed).
bool IsOpen(ENetSocket s) {
#ifdef _WIN32
    int type = 0;
    int size = sizeof(type);
    return getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &size) == 0;
#else
    errno = 0;
    return fcntl(s, F_GETFD) != -1 || errno != EBADF;
#endif
}

/// Whether another socket can bind 127.0.0.1:port now (false while the port is held).
bool PortFree(std::uint16_t port) {
    const ENetSocket s = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    if (s == ENET_SOCKET_NULL) {
        return false;
    }
    const ENetAddress a = LoopbackAddress(port);
    const bool bound = enet_socket_bind(s, &a) == 0;
    enet_socket_destroy(s);
    return bound;
}

bool SendTo(ENetSocket from, std::uint16_t port, const std::string& bytes) {
    const ENetAddress to = LoopbackAddress(port);
    ENetBuffer buffer;
    buffer.data = const_cast<char*>(bytes.data());
    buffer.dataLength = bytes.size();
    return enet_socket_send(from, &to, &buffer, 1) == static_cast<int>(bytes.size());
}

/// One datagram within `timeout_ms`, with the sender's port.
std::optional<std::pair<std::string, std::uint16_t>> Receive(ENetSocket s, std::uint32_t timeout_ms) {
    enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
    if (enet_socket_wait(s, &condition, timeout_ms) != 0 || (condition & ENET_SOCKET_WAIT_RECEIVE) == 0) {
        return std::nullopt;
    }
    std::array<char, 1500> data{};
    ENetBuffer buffer;
    buffer.data = data.data();
    buffer.dataLength = data.size();
    ENetAddress from{};
    const int n = enet_socket_receive(s, &from, &buffer, 1);
    if (n <= 0) {
        return std::nullopt;
    }
    return std::make_pair(std::string(data.data(), static_cast<std::size_t>(n)), from.port);
}

/// ENet's raw intercept (public in ENet 1.3.18) records what the host's receive path reads.
struct Seen {
    std::vector<std::string> payloads;
    std::vector<std::uint16_t> from_ports;
};
Seen* g_seen = nullptr;

int ENET_CALLBACK RecordDatagram(ENetHost* host, ENetEvent* /*event*/) {
    if (g_seen != nullptr) {
        g_seen->payloads.emplace_back(reinterpret_cast<const char*>(host->receivedData), host->receivedDataLength);
        g_seen->from_ports.push_back(host->receivedAddress.port);
    }
    return 1; // consumed: not ENet protocol
}

void Service(ENetHost* host, int passes) {
    for (int i = 0; i < passes; ++i) {
        ENetEvent event{};
        (void)enet_host_service(host, &event, 10);
    }
}

/// A Room raw intercept that answers "ping" with "pong" from the room's own socket.
struct PingResponder {
    static constexpr std::array<std::uint8_t, 4> Pong{'p', 'o', 'n', 'g'};
    std::atomic<int> pings{0};

    static bool OnDatagram(void* context, std::uint32_t, std::uint16_t, const std::uint8_t* data, std::size_t size,
                           const std::uint8_t** reply, std::size_t* reply_size) noexcept {
        auto* self = static_cast<PingResponder*>(context);
        if (size != 4 || std::memcmp(data, "ping", 4) != 0) {
            return false;
        }
        ++self->pings;
        *reply = Pong.data();
        *reply_size = Pong.size();
        return true;
    }
    static Network::RawIntercept Make(const std::shared_ptr<PingResponder>& responder) {
        Network::RawIntercept hook;
        hook.on_datagram = &OnDatagram;
        hook.context = responder;
        return hook;
    }
};

} // namespace

TEST_CASE("Adopted socket owner: sentinel, moves, release, close once", "[network][room][p2p][r644]") {
    NetworkInit init;
    REQUIRE(init.ok);

    // The ABI's "no socket" is UINTPTR_MAX (also Winsock's INVALID_SOCKET); 0 is a valid socket.
    STATIC_REQUIRE(AdoptedSocket::Invalid == UINTPTR_MAX);
    const auto base = AdoptedSocket::ClosedCount();
    {
        AdoptedSocket empty;
        REQUIRE_FALSE(empty.Valid());
        REQUIRE(empty.Get() == AdoptedSocket::Invalid);
        empty.Close(); // nothing to close
        AdoptedSocket zero{0};
        REQUIRE(zero.Valid());
        REQUIRE(zero.Release() == 0); // never close descriptor 0 here
    }
    REQUIRE(AdoptedSocket::ClosedCount() == base);

    const ENetSocket a = BoundUdp();
    const ENetSocket b = BoundUdp();
    REQUIRE(a != ENET_SOCKET_NULL);
    REQUIRE(b != ENET_SOCKET_NULL);
    {
        AdoptedSocket first{ToNative(a)};
        AdoptedSocket moved{std::move(first)};
        REQUIRE_FALSE(first.Valid()); // NOLINT(bugprone-use-after-move): moved-from is empty by contract
        REQUIRE(moved.Get() == ToNative(a));

        AdoptedSocket other{ToNative(b)};
        other = std::move(moved); // closes b once, now owns a
        REQUIRE(AdoptedSocket::ClosedCount() == base + 1);
        REQUIRE_FALSE(IsOpen(b));
        REQUIRE(IsOpen(a));
        REQUIRE(other.Get() == ToNative(a));

        auto& self = other;
        other = std::move(self); // self-move keeps the socket
        REQUIRE(other.Get() == ToNative(a));
        REQUIRE(IsOpen(a));
    } // closes a once
    REQUIRE(AdoptedSocket::ClosedCount() == base + 2);
    REQUIRE_FALSE(IsOpen(a));

    // Release hands the socket on without closing; the empty owner then closes nothing.
    const ENetSocket c = BoundUdp();
    REQUIRE(c != ENET_SOCKET_NULL);
    {
        AdoptedSocket owner{ToNative(c)};
        REQUIRE(owner.Release() == ToNative(c));
        REQUIRE_FALSE(owner.Valid());
    }
    REQUIRE(AdoptedSocket::ClosedCount() == base + 2);
    REQUIRE(IsOpen(c));
    AdoptedSocket{ToNative(c)}.Close();
    REQUIRE_FALSE(IsOpen(c));
    REQUIRE(AdoptedSocket::ClosedCount() == base + 3);
}

TEST_CASE("ENet adopts a bound UDP socket: same socket and endpoint, no new bind, closed once by ENet",
          "[network][room][p2p][r644]") {
    NetworkInit init;
    REQUIRE(init.ok);
    const ENetSocket s = BoundUdp();
    REQUIRE(s != ENET_SOCKET_NULL);
    const std::uint16_t port = PortOf(s);
    REQUIRE(port != 0);
    const auto base = AdoptedSocket::ClosedCount();

    AdoptedSocket owner{ToNative(s)};
    ENetHost* host = Network::AdoptEnetHost(owner, port, 2, 1, 0, 0);
    REQUIRE(host != nullptr);
    REQUIRE_FALSE(owner.Valid()); // ENet owns it now
    REQUIRE(host->socket == s);   // the very same socket: nothing was created and bound in its place
    REQUIRE(PortOf(host->socket) == port);
    REQUIRE(host->address.port == port);
    REQUIRE(host->address.host == LoopbackAddress(0).host);
    REQUIRE_FALSE(PortFree(port)); // still held: no other socket can take the port
#ifndef _WIN32
    REQUIRE((fcntl(s, F_GETFL) & O_NONBLOCK) != 0); // the options enet_host_create applies
    int broadcast = 0;
    socklen_t size = sizeof(broadcast);
    REQUIRE(getsockopt(s, SOL_SOCKET, SO_BROADCAST, &broadcast, &size) == 0);
    REQUIRE(broadcast == 1);
#endif

    enet_host_destroy(host);
    REQUIRE_FALSE(IsOpen(s)); // POSIX: F_GETFD fails with EBADF
    REQUIRE(PortFree(port));
    // ENet closed it; the released owner closes nothing (no double close).
    owner.Close();
    REQUIRE(AdoptedSocket::ClosedCount() == base);
}

TEST_CASE("A datagram queued before the adoption is read by ENet after it", "[network][room][p2p][r644]") {
    NetworkInit init;
    REQUIRE(init.ok);
    const ENetSocket s = BoundUdp();
    const ENetSocket sender = BoundUdp();
    REQUIRE(s != ENET_SOCKET_NULL);
    REQUIRE(sender != ENET_SOCKET_NULL);
    const std::uint16_t port = PortOf(s);
    const std::uint16_t sender_port = PortOf(sender);
#ifndef _WIN32
    // A connected sender reports ICMP port unreachable as ECONNREFUSED; it must never see one.
    const ENetAddress to = LoopbackAddress(port);
    REQUIRE(enet_socket_connect(sender, &to) == 0);
#endif

    // The adapter's last moments: the peer's datagram arrives while nobody reads the socket.
    REQUIRE(SendTo(sender, port, "queued-before"));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    AdoptedSocket owner{ToNative(s)};
    ENetHost* host = Network::AdoptEnetHost(owner, port, 2, 1, 0, 0);
    REQUIRE(host != nullptr);
    Seen seen;
    g_seen = &seen;
    host->intercept = &RecordDatagram;
    REQUIRE(SendTo(sender, port, "sent-after"));
    Service(host, 10);
    g_seen = nullptr;

    REQUIRE(seen.payloads == std::vector<std::string>{"queued-before", "sent-after"});
    REQUIRE(std::all_of(seen.from_ports.begin(), seen.from_ports.end(),
                        [&](std::uint16_t p) { return p == sender_port; }));
#ifndef _WIN32
    int pending = -1;
    socklen_t size = sizeof(pending);
    REQUIRE(getsockopt(sender, SOL_SOCKET, SO_ERROR, &pending, &size) == 0);
    REQUIRE(pending == 0);
    char byte = 0;
    errno = 0;
    REQUIRE(recv(sender, &byte, 1, MSG_DONTWAIT) == -1);
    REQUIRE(errno != ECONNREFUSED);
    REQUIRE((errno == EAGAIN || errno == EWOULDBLOCK));
#endif
    enet_host_destroy(host);
    REQUIRE_FALSE(IsOpen(s));

#ifndef _WIN32
    // Control: the same connected sender towards a closed port does see the refusal, so the check above means
    // something. (The port was just freed by enet_host_destroy.)
    REQUIRE(SendTo(sender, port, "to-a-closed-port"));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    char again = 0;
    errno = 0;
    REQUIRE(recv(sender, &again, 1, MSG_DONTWAIT) == -1);
    REQUIRE(errno == ECONNREFUSED);
#endif
    enet_socket_destroy(sender);
}

TEST_CASE("Adoption refuses what ENet cannot use, and the owner then closes once", "[network][room][p2p][r644]") {
    NetworkInit init;
    REQUIRE(init.ok);
    const auto base = AdoptedSocket::ClosedCount();

    // Not the expected port.
    const ENetSocket s = BoundUdp();
    REQUIRE(s != ENET_SOCKET_NULL);
    const std::uint16_t port = PortOf(s);
    {
        AdoptedSocket owner{ToNative(s)};
        const auto wrong = static_cast<std::uint16_t>(port == 65535 ? 1 : port + 1);
        REQUIRE(Network::AdoptEnetHost(owner, wrong, 2, 1, 0, 0) == nullptr);
        REQUIRE(owner.Get() == ToNative(s)); // still the owner's
    }
    REQUIRE_FALSE(IsOpen(s));
    REQUIRE(AdoptedSocket::ClosedCount() == base + 1);

    // A stream socket.
    const ENetSocket stream = enet_socket_create(ENET_SOCKET_TYPE_STREAM);
    REQUIRE(stream != ENET_SOCKET_NULL);
    const ENetAddress any = LoopbackAddress(0);
    REQUIRE(enet_socket_bind(stream, &any) == 0);
    {
        AdoptedSocket owner{ToNative(stream)};
        REQUIRE(Network::AdoptEnetHost(owner, 0, 2, 1, 0, 0) == nullptr);
    }
    REQUIRE_FALSE(IsOpen(stream));
    REQUIRE(AdoptedSocket::ClosedCount() == base + 2);

    // An unbound datagram socket.
    const ENetSocket unbound = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    REQUIRE(unbound != ENET_SOCKET_NULL);
    {
        AdoptedSocket owner{ToNative(unbound)};
        REQUIRE(Network::AdoptEnetHost(owner, 0, 2, 1, 0, 0) == nullptr);
    }
    REQUIRE(AdoptedSocket::ClosedCount() == base + 3);

    // The empty owner (the sentinel) adopts nothing.
    AdoptedSocket empty;
    REQUIRE(Network::AdoptEnetHost(empty, 0, 2, 1, 0, 0) == nullptr);
    REQUIRE(AdoptedSocket::ClosedCount() == base + 3);
}

TEST_CASE("Direct room and member adopt their sockets; the guest is admitted; each closes once",
          "[network][room][p2p][r644]") {
    NetworkInit init;
    REQUIRE(init.ok);
    const ENetSocket host_socket = BoundUdp();
    const ENetSocket guest_socket = BoundUdp();
    REQUIRE(host_socket != ENET_SOCKET_NULL);
    REQUIRE(guest_socket != ENET_SOCKET_NULL);
    const std::uint16_t host_port = PortOf(host_socket);
    const std::uint16_t guest_port = PortOf(guest_socket);
    const auto base = AdoptedSocket::ClosedCount();

    // The guest's first datagram arrives before the room exists; the room's raw intercept answers it from the
    // adopted socket, as the host's DirectPathResponder answers a retransmitted confirmation.
    const ENetSocket prober = BoundUdp();
    REQUIRE(prober != ENET_SOCKET_NULL);
    REQUIRE(SendTo(prober, host_port, "ping"));

    Network::Room room;
    auto responder = std::make_shared<PingResponder>();
    REQUIRE(room.SetRawIntercept(PingResponder::Make(responder)));
    REQUIRE(room.SetAllowedPeers({{Loopback, guest_port}, {Loopback, 0}}));
    REQUIRE(room.Create("Direct connection", "", "", host_port, Password, 2, "Eden", {}, {},
                        AdoptedSocket{ToNative(host_socket)}));
    REQUIRE(room.GetRoomInformation().port == host_port);
    REQUIRE_FALSE(PortFree(host_port));

    const auto queued_reply = Receive(prober, 2000);
    REQUIRE(queued_reply.has_value());
    REQUIRE(queued_reply->first == "pong");
    REQUIRE(queued_reply->second == host_port); // from the adopted socket itself
    REQUIRE(SendTo(prober, host_port, "ping"));
    const auto later_reply = Receive(prober, 2000);
    REQUIRE(later_reply.has_value());
    REQUIRE(later_reply->second == host_port);
    REQUIRE(responder->pings == 2);
    enet_socket_destroy(prober);

    {
        Network::RoomMember guest;
        guest.Join("Guest", Loopback, host_port, guest_port, Network::NoPreferredIP, Password, "",
                   AdoptedSocket{ToNative(guest_socket)});
        REQUIRE(WaitFor(
            [&] {
                const auto state = guest.GetState();
                return state == State::Joined || state == State::Moderator;
            },
            std::chrono::seconds(5)));
        REQUIRE(room.GetRoomMemberList().size() == 1);
        REQUIRE_FALSE(PortFree(guest_port));
        REQUIRE(IsOpen(guest_socket));
        guest.Leave();
        REQUIRE_FALSE(IsOpen(guest_socket));
        REQUIRE(PortFree(guest_port));
    }
    REQUIRE(IsOpen(host_socket));
    room.ClearRawIntercept();
    room.Destroy();
    REQUIRE_FALSE(IsOpen(host_socket));
    REQUIRE(PortFree(host_port));
    REQUIRE(AdoptedSocket::ClosedCount() == base); // ENet closed both; no owner closed anything
}

TEST_CASE("Create or Join failing after the take closes the socket once", "[network][room][p2p][r644]") {
    NetworkInit init;
    REQUIRE(init.ok);
    const auto base = AdoptedSocket::ClosedCount();

    SECTION("Create on a port that is not the socket's") {
        const ENetSocket s = BoundUdp();
        REQUIRE(s != ENET_SOCKET_NULL);
        const std::uint16_t port = PortOf(s);
        Network::Room room;
        const auto wrong = static_cast<std::uint16_t>(port == 65535 ? 1 : port + 1);
        REQUIRE_FALSE(room.Create("Direct connection", "", "", wrong, Password, 2, "Eden", {}, {},
                                  AdoptedSocket{ToNative(s)}));
        REQUIRE(room.GetState() == Network::Room::State::Closed);
        REQUIRE_FALSE(IsOpen(s));
        REQUIRE(AdoptedSocket::ClosedCount() == base + 1);
        room.Destroy();
        REQUIRE(AdoptedSocket::ClosedCount() == base + 1);
    }
    SECTION("Join from a port that is not the socket's") {
        const ENetSocket s = BoundUdp();
        REQUIRE(s != ENET_SOCKET_NULL);
        const std::uint16_t port = PortOf(s);
        std::optional<Error> error;
        Network::RoomMember member;
        const auto handle = member.BindOnError([&](const Error& e) { error = e; });
        const auto wrong = static_cast<std::uint16_t>(port == 65535 ? 1 : port + 1);
        member.Join("Guest", Loopback, 9, wrong, Network::NoPreferredIP, Password, "", AdoptedSocket{ToNative(s)});
        REQUIRE(member.GetState() == State::Idle);
        REQUIRE(error == std::optional<Error>{Error::UnknownError});
        REQUIRE_FALSE(IsOpen(s));
        REQUIRE(AdoptedSocket::ClosedCount() == base + 1);
        member.Unbind(handle);
    }
    SECTION("Join to a silent room: ENet keeps the socket for a retry and closes it once at the end") {
        const ENetSocket s = BoundUdp();
        const ENetSocket silent = BoundUdp(); // bound, never answers: no ICMP either
        REQUIRE(s != ENET_SOCKET_NULL);
        REQUIRE(silent != ENET_SOCKET_NULL);
        {
            std::optional<Error> error;
            Network::RoomMember member;
            const auto handle = member.BindOnError([&](const Error& e) { error = e; });
            member.Join("Guest", Loopback, PortOf(silent), PortOf(s), Network::NoPreferredIP, Password, "",
                        AdoptedSocket{ToNative(s)});
            REQUIRE(member.GetState() == State::Idle);
            REQUIRE(error == std::optional<Error>{Error::CouldNotConnect});
            REQUIRE(IsOpen(s)); // the member's ENet host owns it
            member.Unbind(handle);
        }
        REQUIRE_FALSE(IsOpen(s)); // the member's destruction closed it
        REQUIRE(AdoptedSocket::ClosedCount() == base);
        enet_socket_destroy(silent);
    }
}
