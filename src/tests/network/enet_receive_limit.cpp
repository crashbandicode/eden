// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Eden's ENet patch (.patch/enet/0001-bounded-receive-pass.patch): a host with receiveLimit reads at most that
// many datagrams per service call, counting the ones its intercept consumes, and the call then returns instead
// of waiting; a host without it keeps ENet's own pass. Real UDP sockets on 127.0.0.1.

#include <array>
#include <chrono>
#include <cstdint>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <enet/enet.h>

namespace {

int g_reads = 0;

/// Counts every datagram and consumes it, as a code room's intercept does for traffic that is not ENet's.
int CountAndConsume(ENetHost*, ENetEvent*) {
    ++g_reads;
    return 1;
}

struct EnetScope {
    EnetScope() : ok{enet_initialize() == 0} {}
    ~EnetScope() {
        if (ok) {
            enet_deinitialize();
        }
    }
    bool ok;
};

/// Sends count junk datagrams to the host's port from a separate socket, then lets them arrive.
void Flood(const ENetHost* host, int count) {
    ENetSocket sender = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    REQUIRE(sender != ENET_SOCKET_NULL);
    ENetAddress to{};
    enet_address_set_host_ip(&to, "127.0.0.1");
    to.port = host->address.port;
    std::array<std::uint8_t, 24> junk{};
    junk.fill(0xA5);
    for (int i = 0; i < count; ++i) {
        ENetBuffer buffer{};
        buffer.data = junk.data();
        buffer.dataLength = junk.size();
        REQUIRE(enet_socket_send(sender, &to, &buffer, 1) == static_cast<int>(junk.size()));
    }
    enet_socket_destroy(sender);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

ENetHost* LoopbackHost() {
    for (enet_uint16 port = 47990; port < 48030; ++port) {
        ENetAddress address{};
        enet_address_set_host_ip(&address, "127.0.0.1");
        address.port = port;
        if (ENetHost* host = enet_host_create(&address, 4, 1, 0, 0)) {
            return host;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("ENet receive limit bounds reads per service call", "[network][enet]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    ENetHost* host = LoopbackHost();
    REQUIRE(host != nullptr);
    CHECK(host->receiveLimit == 0); // off unless a caller opts in
    host->receiveLimit = 32;
    host->intercept = CountAndConsume;
    Flood(host, 100);

    ENetEvent event{};
    g_reads = 0;
    const auto start = std::chrono::steady_clock::now();
    CHECK(enet_host_service(host, &event, 1000) == 0);
    // At the limit the call returns at once instead of waiting out its timeout.
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
    CHECK(g_reads == 32);
    CHECK(enet_host_service(host, &event, 0) == 0);
    CHECK(g_reads == 64);
    CHECK(enet_host_service(host, &event, 0) == 0);
    CHECK(g_reads == 96);
    CHECK(enet_host_service(host, &event, 0) == 0);
    CHECK(g_reads == 100); // the remainder, then the socket is empty
    // A partial burst must also hand control back before a second read pass.
    Flood(host, 3);
    const auto partial = std::chrono::steady_clock::now();
    CHECK(enet_host_service(host, &event, 1000) == 0);
    CHECK(std::chrono::steady_clock::now() - partial < std::chrono::milliseconds(500));
    CHECK(g_reads == 103);
    enet_host_destroy(host);
}

TEST_CASE("ENet without a receive limit keeps its own pass", "[network][enet]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    ENetHost* host = LoopbackHost();
    REQUIRE(host != nullptr);
    host->intercept = CountAndConsume;
    Flood(host, 100);

    ENetEvent event{};
    g_reads = 0;
    CHECK(enet_host_service(host, &event, 0) == 0);
    CHECK(g_reads == 100); // all of them in one pass (ENet reads up to 256)
    enet_host_destroy(host);
}
