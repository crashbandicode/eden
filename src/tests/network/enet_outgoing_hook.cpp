// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Eden's ENet patch (.patch/enet/0003-outgoing-hook.patch): a host's outgoing hook sends each datagram in place of
// enet_socket_send. Null (the default) is the stock send. A hook decides per destination, so one peer can go through
// it (the 0.3.2 admission tunnel) while another peer of the same host keeps the stock send and its MTU. Connect,
// reliable resend after a datagram the hook declined, and fragments all pass through it. Real UDP on 127.0.0.1.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <enet/enet.h>

namespace {

struct EnetScope {
    EnetScope() : ok{enet_initialize() == 0} {}
    ~EnetScope() {
        if (ok) {
            enet_deinitialize();
        }
    }
    bool ok;
};

ENetHost* LoopbackServer(enet_uint16 first) {
    for (enet_uint16 port = first; port < first + 40; ++port) {
        ENetAddress address{};
        enet_address_set_host_ip(&address, "127.0.0.1");
        address.port = port;
        if (ENetHost* host = enet_host_create(&address, 4, 1, 0, 0)) {
            return host;
        }
    }
    return nullptr;
}

ENetAddress Loopback(enet_uint16 port) {
    ENetAddress address{};
    enet_address_set_host_ip(&address, "127.0.0.1");
    address.port = port;
    return address;
}

/// The test's hook: datagrams to `tunneled` are counted and sized (and the first `decline` of them declined as a
/// refused seal would be); every datagram is then sent on the socket exactly as the stock path would.
struct Hook {
    ENetAddress tunneled{};
    int decline = 0;
    int declined = 0;
    int tunneled_sent = 0;
    int other_sent = 0;
    std::size_t largest = 0;
};

int ENET_CALLBACK Outgoing(ENetHost* host, void* context, const ENetAddress* address, const ENetBuffer* buffers,
                           std::size_t count) {
    auto* hook = static_cast<Hook*>(context);
    if (address->host == hook->tunneled.host && address->port == hook->tunneled.port) {
        std::size_t size = 0;
        for (std::size_t i = 0; i < count; ++i) {
            size += buffers[i].dataLength;
        }
        hook->largest = std::max(hook->largest, size);
        if (hook->declined < hook->decline) {
            ++hook->declined;
            return 0; // not sent: ENet treats it as lost and resends what was reliable
        }
        ++hook->tunneled_sent;
    } else {
        ++hook->other_sent;
    }
    return enet_socket_send(host->socket, address, buffers, count);
}

/// Services all hosts until `done` or the deadline.
template <typename Done>
bool Pump(std::initializer_list<ENetHost*> hosts, Done done, std::vector<ENetEvent>& events,
          std::chrono::milliseconds limit = std::chrono::milliseconds(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        for (ENetHost* host : hosts) {
            ENetEvent event{};
            while (enet_host_service(host, &event, 1) > 0) {
                events.push_back(event);
            }
        }
        if (done()) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("ENet outgoing hook: null keeps the stock send", "[network][enet]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    ENetHost* server = LoopbackServer(48120);
    REQUIRE(server != nullptr);
    ENetHost* client = enet_host_create(nullptr, 1, 1, 0, 0);
    REQUIRE(client != nullptr);
    CHECK(client->outgoing == nullptr); // off unless a caller opts in
    CHECK(client->outgoingContext == nullptr);
    auto address = Loopback(server->address.port);
    ENetPeer* peer = enet_host_connect(client, &address, 1, 0);
    REQUIRE(peer != nullptr);
    std::vector<ENetEvent> events;
    bool connected = false;
    REQUIRE(Pump({server, client}, [&] {
        for (const auto& e : events) {
            connected = connected || (e.type == ENET_EVENT_TYPE_CONNECT && e.peer == peer);
        }
        return connected;
    }, events));
    CHECK(peer->mtu == ENET_HOST_DEFAULT_MTU);
    // Every datagram the client sent reached the server's socket: the stock path, nothing in between.
    // (The client's last datagram may still be on its way: let the server read it.)
    CHECK(client->totalSentPackets > 0);
    CHECK(Pump({server}, [&] { return server->totalReceivedPackets == client->totalSentPackets; }, events,
               std::chrono::milliseconds(1000)));
    CHECK(server->totalReceivedData == client->totalSentData);
    enet_host_destroy(client);
    enet_host_destroy(server);
}

TEST_CASE("ENet outgoing hook: one peer through the hook at 1,024 B, another untouched at 1,392 B; connect, "
          "resend and fragments pass",
          "[network][enet]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    ENetHost* tunneled = LoopbackServer(48160);
    ENetHost* ordinary = LoopbackServer(48200);
    REQUIRE(tunneled != nullptr);
    REQUIRE(ordinary != nullptr);
    ENetHost* client = enet_host_create(nullptr, 2, 1, 0, 0);
    REQUIRE(client != nullptr);
    Hook hook;
    hook.tunneled = Loopback(tunneled->address.port);
    hook.decline = 3; // the first three datagrams to the tunneled peer are declined: CONNECT must be resent
    client->outgoing = &Outgoing;
    client->outgoingContext = &hook;

    // The MTU is taken from the host at connect: 1,024 B for the tunneled peer only.
    client->mtu = 1024;
    ENetPeer* through = enet_host_connect(client, &hook.tunneled, 1, 0);
    client->mtu = ENET_HOST_DEFAULT_MTU;
    auto plain_address = Loopback(ordinary->address.port);
    ENetPeer* plain = enet_host_connect(client, &plain_address, 1, 0);
    REQUIRE(through != nullptr);
    REQUIRE(plain != nullptr);

    std::vector<ENetEvent> events;
    const auto connected = [&](ENetPeer* p) {
        return std::any_of(events.begin(), events.end(),
                           [&](const ENetEvent& e) { return e.type == ENET_EVENT_TYPE_CONNECT && e.peer == p; });
    };
    // Three declined CONNECTs are resent after 0.5, 1 and 2 s: 10 s leaves room on a slow machine.
    REQUIRE(Pump({tunneled, ordinary, client}, [&] { return connected(through) && connected(plain); }, events,
                 std::chrono::milliseconds(10000)));
    CHECK(hook.declined == 3); // the declined CONNECTs did not end the peer: ENet resent them
    CHECK(through->mtu == 1024);
    CHECK(plain->mtu == ENET_HOST_DEFAULT_MTU);

    // A reliable 4,000 B message to each: fragments through the hook for one, stock for the other.
    std::vector<std::uint8_t> big(4000);
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<std::uint8_t>(i * 7);
    }
    REQUIRE(enet_peer_send(through, 0, enet_packet_create(big.data(), big.size(), ENET_PACKET_FLAG_RELIABLE)) == 0);
    REQUIRE(enet_peer_send(plain, 0, enet_packet_create(big.data(), big.size(), ENET_PACKET_FLAG_RELIABLE)) == 0);
    const auto before = hook.tunneled_sent;
    int received = 0;
    REQUIRE(Pump({tunneled, ordinary, client}, [&] {
        received = 0;
        for (auto& e : events) {
            if (e.type == ENET_EVENT_TYPE_RECEIVE && e.packet != nullptr) {
                CHECK(e.packet->dataLength == big.size());
                CHECK(std::memcmp(e.packet->data, big.data(), big.size()) == 0);
                ++received;
            }
        }
        return received == 2;
    }, events));
    CHECK(hook.tunneled_sent - before >= 4);  // 4,000 B in at most 1,024 B datagrams: four fragments or more
    CHECK(hook.largest <= 1024);              // nothing to the tunneled peer above its MTU
    CHECK(hook.other_sent > 0);               // the ordinary peer's datagrams went the stock way through the hook
    for (auto& e : events) {
        if (e.type == ENET_EVENT_TYPE_RECEIVE && e.packet != nullptr) {
            enet_packet_destroy(e.packet);
        }
    }
    enet_host_destroy(client);
    enet_host_destroy(ordinary);
    enet_host_destroy(tunneled);
}
