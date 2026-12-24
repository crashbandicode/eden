// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Eden's ENet patch (.patch/enet/0002-inject-without-receive.patch): a host with noReceive never reads or waits on
// its socket; another reader feeds it with enet_host_inject on the host's own thread. Here the test is that reader:
// it drains the client's socket itself and injects every datagram. Real UDP sockets on 127.0.0.1.

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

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

ENetHost* LoopbackServer() {
    for (enet_uint16 port = 48040; port < 48080; ++port) {
        ENetAddress address{};
        enet_address_set_host_ip(&address, "127.0.0.1");
        address.port = port;
        if (ENetHost* host = enet_host_create(&address, 4, 1, 0, 0)) {
            return host;
        }
    }
    return nullptr;
}

/// The other reader: takes every waiting datagram from the client's socket and injects it. Returns the count.
int DrainAndInject(ENetHost* client) {
    int injected = 0;
    std::array<std::uint8_t, ENET_PROTOCOL_MAXIMUM_MTU> data{};
    for (;;) {
        ENetAddress from{};
        ENetBuffer buffer{};
        buffer.data = data.data();
        buffer.dataLength = data.size();
        const int length = enet_socket_receive(client->socket, &from, &buffer, 1);
        if (length <= 0) {
            return injected;
        }
        REQUIRE(enet_host_inject(client, &from, data.data(), static_cast<std::size_t>(length)) == 0);
        ++injected;
    }
}

} // namespace

TEST_CASE("ENet host without receive is fed only by injection", "[network][enet]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    ENetHost* server = LoopbackServer();
    REQUIRE(server != nullptr);
    ENetHost* client = enet_host_create(nullptr, 1, 1, 0, 0);
    REQUIRE(client != nullptr);
    CHECK(client->noReceive == 0); // off unless a caller opts in
    client->noReceive = 1;

    // Invalid input is refused without touching the host.
    const std::uint8_t byte = 0;
    ENetAddress any{};
    CHECK(enet_host_inject(client, &any, nullptr, 1) == -1);
    CHECK(enet_host_inject(client, &any, &byte, 0) == -1);
    CHECK(enet_host_inject(client, nullptr, &byte, 1) == -1);
    CHECK(enet_host_inject(client, &any, &byte, sizeof(client->packetData[0]) + 1) == -1);

    // A no-receive host never waits on its socket: it returns at once.
    ENetEvent event{};
    const auto start = std::chrono::steady_clock::now();
    CHECK(enet_host_service(client, &event, 1000) == 0);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));

    ENetAddress server_address{};
    enet_address_set_host_ip(&server_address, "127.0.0.1");
    server_address.port = server->address.port;
    REQUIRE(enet_host_connect(client, &server_address, 1, 0) != nullptr);

    bool server_connected = false;
    bool client_connected = false;
    bool sent = false;
    std::string received;
    int injected = 0;
    ENetPeer* server_peer = nullptr;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (received.empty() && std::chrono::steady_clock::now() < deadline) {
        while (enet_host_service(server, &event, 5) > 0) {
            if (event.type == ENET_EVENT_TYPE_CONNECT) {
                server_connected = true;
                server_peer = event.peer;
            }
        }
        if (server_connected && !sent) {
            const char hello[] = "hello";
            ENetPacket* packet = enet_packet_create(hello, sizeof(hello), ENET_PACKET_FLAG_RELIABLE);
            REQUIRE(enet_peer_send(server_peer, 0, packet) == 0);
            sent = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        injected += DrainAndInject(client);
        while (enet_host_service(client, &event, 0) > 0) {
            if (event.type == ENET_EVENT_TYPE_CONNECT) {
                client_connected = true;
            } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                received.assign(reinterpret_cast<const char*>(event.packet->data), event.packet->dataLength - 1);
                enet_packet_destroy(event.packet);
            }
        }
    }
    CHECK(server_connected);
    CHECK(client_connected);
    CHECK(received == "hello");
    CHECK(injected > 0);
    // Every datagram the client handled came through injection, none through its own read.
    CHECK(client->totalReceivedPackets == static_cast<enet_uint32>(injected));

    enet_host_destroy(client);
    enet_host_destroy(server);
}
