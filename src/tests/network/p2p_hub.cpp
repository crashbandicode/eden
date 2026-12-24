// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A multi-member room by code end to end on loopback: a host session opens the hub, the room adopts its socket
// with the hub as its code gate, and guest sessions found by the published code join by their seats' proofs.
// One jech DHT node on 127.0.0.1 stands in for the public DHT. Builds without the multi-member adapter skip.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/code_room_gate.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"
#include "network/p2p/session.h"

import network;

using namespace Network::P2P;

namespace {

/// One jech node on loopback, served on its own thread.
struct LocalDht {
    DhtNode node;
    std::atomic<bool> stop{false};
    std::thread server;
    std::string address;

    LocalDht() {
        std::string error;
        if (!node.Open(0, true, error)) {
            return;
        }
        address = "127.0.0.1:" + std::to_string(node.LocalPort());
        server = std::thread([this] {
            while (!stop) {
                node.Poll(10, [](const Endpoint&, std::span<const std::uint8_t>) {});
            }
        });
    }
    ~LocalDht() {
        stop = true;
        if (server.joinable()) {
            server.join();
        }
        node.Close();
    }
};

SessionOptions Offline(const LocalDht& dht) {
    SessionOptions options;
    options.bootstrap_nodes = {dht.address};
    options.allow_loopback = true;
    return options;
}

using Result = std::pair<std::optional<Connection>, Failure>;

struct Outcome {
    std::promise<Result> promise;
    std::future<Result> future = promise.get_future();
    Session::DoneFn Fn() {
        return [this](std::optional<Connection> c, Failure f) { promise.set_value({std::move(c), f}); };
    }
};

bool WaitFor(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

bool Admitted(const Network::RoomMember& member) {
    const auto state = member.GetState();
    return state == Network::RoomMember::State::Joined || state == Network::RoomMember::State::Moderator;
}

std::string DottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

struct NetworkScope {
    bool ok = Network::Init();
    ~NetworkScope() {
        Network::Shutdown();
    }
};

} // namespace

TEST_CASE("Hub: a room by code admits several guests by their seats' proofs", "[network][p2p][hub]") {
    if (!HubAvailable()) {
        SUCCEED("built without the multi-member adapter");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    // The host session hands over at once: the hub, its bound socket and the creator's password.
    Outcome host_done;
    auto host = Session::Host(Offline(dht), nullptr, host_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [opened, host_failure] = host_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(opened.has_value());
    REQUIRE(opened->hub != nullptr);
    REQUIRE(opened->capacity == HubCapacity);
    REQUIRE(opened->socket.Valid());
    const auto hub = opened->hub;

    Network::Room room;
    REQUIRE(room.SetCodeRoomGate(hub));
    REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
    room.SetRawIntercept(hub->MakeIntercept());
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    CHECK_FALSE(hub->BindCreator(1));
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));

    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;
    REQUIRE(code.size() == 8);
    CHECK(hub->Admission() == HubAdmission::Open);

    constexpr std::size_t Guests = 2;
    std::vector<std::unique_ptr<Network::RoomMember>> guests;
    std::vector<std::unique_ptr<Session>> sessions;
    for (std::size_t i = 0; i < Guests; ++i) {
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        INFO("guest " << i << " failure " << Describe(failure));
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(static_cast<bool>(joined->prover)); // a member of a hub answers the challenge with its seat
        REQUIRE(joined->peer.port == opened->local_port);

        auto guest = std::make_unique<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        guest->SetRawIntercept(MakeGuestDemux(joined->peer));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        guests.push_back(std::move(guest));
    }

    REQUIRE(WaitFor([&] { return creator.GetMemberCount() == 1 + Guests; }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Seats().members == 1 + Guests; }, std::chrono::seconds(5)));
    CHECK(hub->Seats().capacity == HubCapacity);

    // A departure frees its seat in the adapter's count.
    guests.front()->Leave();
    REQUIRE(WaitFor([&] { return creator.GetMemberCount() == Guests; }, std::chrono::seconds(10)));
    REQUIRE(WaitFor([&] { return hub->Seats().members == Guests; }, std::chrono::seconds(10)));

    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}

TEST_CASE("Hub: two guests carry their room messages on their pair", "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    Outcome host_done;
    auto host = Session::Host(Offline(dht), nullptr, host_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [opened, host_failure] = host_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(opened.has_value());
    const auto hub = opened->hub;
    REQUIRE(hub != nullptr);

    Network::Room room;
    REQUIRE(room.SetCodeRoomGate(hub));
    REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
    room.SetRawIntercept(hub->MakeIntercept());
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    constexpr std::size_t Guests = 2;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    for (std::size_t i = 0; i < Guests; ++i) {
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(guest, joined->pairs, joined->peer);
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
    }
    // Each guest was introduced to the other (over loopback there is no direct candidate: the pair uses the hub).
    REQUIRE(WaitFor([&] { return engines[0]->Count().pairs == 1 && engines[1]->Count().pairs == 1; },
                    std::chrono::seconds(5)));

    std::mutex mutex;
    std::vector<Network::ProxyPacket> received;
    const auto handle = guests[1]->BindOnProxyPacketReceived([&](const Network::ProxyPacket& packet) {
        std::lock_guard lock{mutex};
        received.push_back(packet);
    });
    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, guests[0]->GetFakeIpAddress(), 7000};
    packet.remote_endpoint = {Network::Domain::INET, guests[1]->GetFakeIpAddress(), 7001};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    for (std::uint8_t i = 0; i < 20; ++i) {
        packet.data = {i, 0xAB};
        guests[0]->SendProxyPacket(packet);
    }
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return received.size() == 20;
        },
        std::chrono::seconds(5)));
    {
        std::lock_guard lock{mutex};
        for (std::uint8_t i = 0; i < 20; ++i) {
            CHECK(received[i].data == std::vector<std::uint8_t>{i, 0xAB}); // in order, each once
        }
    }
    CHECK(engines[0]->Count().sent_hub == 20);
    CHECK(engines[1]->Count().delivered == 20);
    CHECK(engines[1]->Count().refused == 0);

    // A broadcast stays on the room.
    packet.broadcast = true;
    guests[0]->SendProxyPacket(packet);
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return received.size() == 21;
        },
        std::chrono::seconds(5)));
    CHECK(engines[1]->Count().delivered == 20);

    // A departure ends the pair on the other side; the guest stays in the room.
    guests[0]->Leave();
    REQUIRE(WaitFor([&] { return engines[1]->Count().pairs == 0; }, std::chrono::seconds(10)));
    CHECK(Admitted(*guests[1]));

    guests[1]->Unbind(handle);
    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}