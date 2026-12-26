// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// M3b part 3b-1: the standby leg (network/standby_leg.h) between real ENet hosts on real UDP sockets on 127.0.0.1.
// Each socket has one reader, the test: it reads every datagram and offers it to that end's leg, as a member's raw
// intercept does. An end whose member has not turned yet has no leg and drops what arrives. Ported from SSC
// standby.rs (860e1e3) tests, plus loss, duplicates and the connect deadline (R787).

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <enet/enet.h>

#include "network/enet_adopt.h"
#include "network/standby_leg_enet.h"

namespace {

using Network::StandbyEndpoint;
using Network::StandbyLeg;
using Network::StandbyMember;
using Network::StandbyPeer;
using LegState = StandbyLeg::LegState;

struct EnetScope {
    EnetScope() : ok{enet_initialize() == 0} {}
    ~EnetScope() {
        if (ok) {
            enet_deinitialize();
        }
    }
    bool ok;
};

constexpr StandbyMember A{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
constexpr StandbyMember B{2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2};
constexpr StandbyMember C{3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3};
constexpr StandbyMember D{4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};

/// A member's room socket with the test as its one reader.
struct End {
    ENetSocket socket = ENET_SOCKET_NULL;
    StandbyEndpoint at{};
    std::unique_ptr<StandbyLeg> leg;
    /// A raw ENet client in place of a follower's leg (to send envelopes the leg would never build).
    ENetHost* raw = nullptr;
    ENetPeer* raw_peer = nullptr;
    bool raw_connected = false;
    std::vector<std::pair<StandbyMember, std::vector<std::uint8_t>>> heard;
    std::uint64_t not_mine = 0;
    std::uint64_t received = 0;

    End() {
        socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
        REQUIRE(socket != ENET_SOCKET_NULL);
        ENetAddress any{};
        enet_address_set_host_ip(&any, "127.0.0.1");
        any.port = 0;
        REQUIRE(enet_socket_bind(socket, &any) == 0);
        REQUIRE(enet_socket_set_option(socket, ENET_SOCKOPT_NONBLOCK, 1) == 0);
        ENetAddress bound{};
        REQUIRE(enet_socket_get_address(socket, &bound) == 0);
        at = {0x7F000001u, bound.port};
    }
    ~End() {
        leg.reset();
        if (raw != nullptr) {
            raw->socket = ENET_SOCKET_NULL;
            enet_host_destroy(raw);
        }
        enet_socket_destroy(socket);
    }
    End(const End&) = delete;
    End& operator=(const End&) = delete;

    Network::AdoptedSocket::Native Native() const {
        return static_cast<Network::AdoptedSocket::Native>(socket);
    }

    void Turn(bool candidate, std::vector<StandbyPeer> peers, std::uint32_t timeout_ms = 3000) {
        leg = Network::MakeEnetStandbyLeg(Native(), candidate, std::move(peers), timeout_ms);
        REQUIRE(leg != nullptr);
    }

    void RawConnect(const StandbyEndpoint& to) {
        raw = Network::PrepareEnetHost(Native(), 0, 1, Network::StandbyChannel + 1, 0, 0);
        REQUIRE(raw != nullptr);
        raw->noReceive = 1;
        ENetAddress address{};
        address.host = ENET_HOST_TO_NET_32(to.ip);
        address.port = to.port;
        raw_peer = enet_host_connect(raw, &address, Network::StandbyChannel + 1, 0);
        REQUIRE(raw_peer != nullptr);
    }

    void RawSend(std::span<const std::uint8_t> bytes, std::uint8_t channel = Network::StandbyChannel) {
        ENetPacket* packet = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
        REQUIRE(enet_peer_send(raw_peer, channel, packet) == 0);
        enet_host_flush(raw);
    }
};

using Drop = std::function<bool(const End& to, std::uint64_t nth)>;

/// One pass: every end reads its socket and offers each datagram to its leg (or raw host), then services it.
/// `copies`: how many times each datagram is offered (duplicates).
void Pass(std::span<End* const> ends, const Drop& drop = {}, int copies = 1) {
    std::array<std::uint8_t, ENET_PROTOCOL_MAXIMUM_MTU> data{};
    for (End* end : ends) {
        for (;;) {
            ENetAddress from{};
            ENetBuffer buffer{};
            buffer.data = data.data();
            buffer.dataLength = data.size();
            const int length = enet_socket_receive(end->socket, &from, &buffer, 1);
            if (length <= 0) {
                break;
            }
            const std::uint64_t nth = end->received++;
            if (drop && drop(*end, nth)) {
                continue;
            }
            const StandbyEndpoint sender{ENET_NET_TO_HOST_32(from.host), from.port};
            for (int copy = 0; copy < copies; ++copy) {
                if (end->leg) {
                    if (!end->leg->Offer(sender, data.data(), static_cast<std::size_t>(length))) {
                        ++end->not_mine;
                    }
                } else if (end->raw != nullptr) {
                    (void)enet_host_inject(end->raw, &from, data.data(), static_cast<std::size_t>(length));
                } else {
                    ++end->not_mine; // not turned yet
                }
            }
        }
        if (end->leg) {
            end->leg->Service([end](const StandbyMember& from, std::span<const std::uint8_t> frame) {
                end->heard.emplace_back(from, std::vector<std::uint8_t>(frame.begin(), frame.end()));
            });
        } else if (end->raw != nullptr) {
            ENetEvent event{};
            while (enet_host_service(end->raw, &event, 0) > 0) {
                if (event.type == ENET_EVENT_TYPE_CONNECT) {
                    end->raw_connected = true;
                } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                    end->heard.emplace_back(StandbyMember{}, std::vector<std::uint8_t>(
                                                                 event.packet->data,
                                                                 event.packet->data + event.packet->dataLength));
                    enet_packet_destroy(event.packet);
                }
            }
            enet_host_flush(end->raw);
        }
    }
}

bool Run(std::span<End* const> ends, const std::function<bool()>& done, std::chrono::milliseconds limit,
         const Drop& drop = {}, int copies = 1) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        Pass(ends, drop, copies);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void Passes(std::span<End* const> ends, int n) {
    for (int i = 0; i < n; ++i) {
        Pass(ends);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::vector<std::uint8_t> Drain(std::uint8_t n) {
    std::vector<std::uint8_t> frame(Network::StandbyDrainFrame, n);
    frame[0] = Network::StandbyDrainTag;
    return frame;
}

std::vector<std::uint8_t> Relay(const StandbyMember& to, std::span<const std::uint8_t> frame) {
    std::vector<std::uint8_t> out{Network::StandbyRelayKind};
    out.insert(out.end(), to.begin(), to.end());
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}

/// A room of three: A and B follow, C is the candidate.
struct Room {
    End a, b, c;
    std::array<End*, 3> all{&a, &b, &c};

    void TurnAll(std::uint32_t timeout_ms = 3000) {
        a.Turn(false, {{C, c.at}}, timeout_ms);
        b.Turn(false, {{C, c.at}}, timeout_ms);
        c.Turn(true, {{A, a.at}, {B, b.at}}, timeout_ms);
    }
    bool Connect() {
        return Run(all, [&] { return a.leg->AllConnected() && b.leg->AllConnected() && c.leg->AllConnected(); },
                   std::chrono::seconds(3));
    }
};

} // namespace

TEST_CASE("Standby leg: peer lists and construction", "[network][standby]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    const StandbyEndpoint e1{0x7F000001u, 1000}, e2{0x7F000001u, 1001};
    using Network::ValidStandbyPeers;
    const std::vector<StandbyPeer> none;
    const std::vector<StandbyPeer> one{{A, e1}};
    const std::vector<StandbyPeer> two{{A, e1}, {B, e2}};
    const std::vector<StandbyPeer> same_id{{A, e1}, {A, e2}};
    const std::vector<StandbyPeer> same_route{{A, e1}, {B, e1}};
    const std::vector<StandbyPeer> zero_port{{A, {0x7F000001u, 0}}};
    std::vector<StandbyPeer> eight;
    for (std::uint8_t i = 0; i < 8; ++i) {
        eight.push_back({StandbyMember{static_cast<std::uint8_t>(10 + i)},
                         {0x7F000001u, static_cast<std::uint16_t>(2000 + i)}});
    }
    CHECK_FALSE(ValidStandbyPeers(true, none));
    CHECK(ValidStandbyPeers(true, one));
    CHECK(ValidStandbyPeers(true, two));
    CHECK(ValidStandbyPeers(false, one));
    CHECK_FALSE(ValidStandbyPeers(false, two)); // a follower has exactly its candidate
    CHECK_FALSE(ValidStandbyPeers(true, same_id));
    CHECK_FALSE(ValidStandbyPeers(true, same_route));
    CHECK_FALSE(ValidStandbyPeers(true, zero_port));
    CHECK_FALSE(ValidStandbyPeers(true, eight));
    eight.pop_back();
    CHECK(ValidStandbyPeers(true, eight));

    End end;
    CHECK(Network::MakeEnetStandbyLeg(end.Native(), false, two) == nullptr);
    CHECK(Network::MakeEnetStandbyLeg(end.Native(), true, none) == nullptr);
    CHECK(Network::MakeEnetStandbyLeg(end.Native(), true, one, 0) == nullptr);
    CHECK(Network::MakeEnetStandbyLeg(Network::AdoptedSocket::Invalid, true, one) == nullptr);
    auto leg = Network::MakeEnetStandbyLeg(end.Native(), true, two);
    REQUIRE(leg != nullptr);
    CHECK(leg->Candidate());
    // Only a leg's own tuples are its datagrams.
    const std::uint8_t byte = 0;
    CHECK(leg->Offer(e1, &byte, 1));
    CHECK_FALSE(leg->Offer({0x7F000001u, 999}, &byte, 1));
    CHECK(leg->Count().offered == 1);
    leg->Close();
    CHECK(leg->Offer(e2, &byte, 1)); // still this leg's, but dropped
    CHECK(leg->Count().dropped == 2); // the queued one and the late one
    leg.reset();
    // The socket stays with its owner.
    ENetAddress bound{};
    CHECK(enet_socket_get_address(end.socket, &bound) == 0);
    CHECK(bound.port == end.at.port);
}

TEST_CASE("Standby leg: followers connect to the candidate and carry leg frames both ways", "[network][standby]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    Room room;
    room.TurnAll();
    CHECK(room.c.leg->State(A) == LegState::Connecting);
    CHECK_FALSE(room.a.leg->SendLeg(C, std::vector<std::uint8_t>{1, 2})); // not connected yet: not queued
    REQUIRE(room.Connect());
    CHECK(room.a.leg->State(C) == LegState::Connected);
    CHECK(room.c.leg->State(B) == LegState::Connected);

    const std::vector<std::uint8_t> ready{1, 0xAA, 0xBB};
    const std::vector<std::uint8_t> installed(Network::StandbyCarried, 2);
    const std::vector<std::uint8_t> too_long(Network::StandbyCarried + 1, 2);
    CHECK(room.a.leg->SendLeg(C, ready));
    CHECK(room.b.leg->SendLeg(C, installed));
    CHECK(room.c.leg->SendLeg(A, installed));
    CHECK_FALSE(room.c.leg->SendLeg(A, too_long));
    CHECK_FALSE(room.c.leg->SendLeg(A, {}));
    CHECK_FALSE(room.c.leg->SendLeg(D, ready));  // not a leg of this hand-over
    CHECK_FALSE(room.a.leg->SendLeg(B, ready));  // a follower's only leg is to its candidate
    CHECK_FALSE(room.c.leg->SendRelay(A, Drain(1))); // the candidate never relays its own
    REQUIRE(Run(room.all, [&] { return room.c.heard.size() == 2 && room.a.heard.size() == 1; },
                std::chrono::seconds(2)));
    Passes(room.all, 10);
    CHECK(room.c.heard.size() == 2);
    CHECK(room.b.heard.empty());
    std::vector<std::pair<StandbyMember, std::vector<std::uint8_t>>> expect_c{{A, ready}, {B, installed}};
    std::sort(room.c.heard.begin(), room.c.heard.end());
    CHECK(room.c.heard == expect_c);
    CHECK(room.a.heard.front() == std::pair{C, installed});
    CHECK(room.c.leg->Count().sent == 1);
    CHECK(room.a.leg->Count().refused == 0);
    // Nothing of these legs went anywhere else.
    CHECK(room.a.not_mine == 0);
    CHECK(room.c.not_mine == 0);
}

TEST_CASE("Standby leg: the candidate keeps an accepted drain until the second follower connects",
          "[network][standby]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    Room room;
    room.a.Turn(false, {{C, room.c.at}});
    room.c.Turn(true, {{A, room.a.at}, {B, room.b.at}});
    std::array<End*, 3> all{&room.a, &room.b, &room.c};
    REQUIRE(Run(all, [&] { return room.a.leg->AllConnected(); }, std::chrono::seconds(3)));
    CHECK(room.a.leg->SendRelay(B, Drain(1)));
    CHECK(room.a.leg->SendRelay(B, Drain(2)));
    REQUIRE(Run(all, [&] { return room.c.leg->Count().forwarded == 2; }, std::chrono::seconds(2)));
    Passes(all, 20);
    CHECK(room.a.heard.empty());
    CHECK(room.c.heard.empty()); // a relayed drain is carried, never heard by the candidate
    // B turns late; its leg connects, then gets both drains in order, from A.
    room.b.Turn(false, {{C, room.c.at}});
    REQUIRE(Run(all, [&] { return room.b.heard.size() == 2; }, std::chrono::seconds(3)));
    Passes(all, 10);
    const std::vector<std::pair<StandbyMember, std::vector<std::uint8_t>>> expect{{A, Drain(1)}, {A, Drain(2)}};
    CHECK(room.b.heard == expect);
    CHECK(room.a.heard.empty());
}

TEST_CASE("Standby leg: the candidate forwards only a drain to a different follower, at most twice per pair",
          "[network][standby]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    End a, b, c;
    std::array<End*, 3> all{&a, &b, &c};
    a.RawConnect(c.at);
    b.Turn(false, {{C, c.at}});
    c.Turn(true, {{A, a.at}, {B, b.at}});
    REQUIRE(Run(all, [&] { return a.raw_connected && b.leg->AllConnected() && c.leg->AllConnected(); },
                std::chrono::seconds(3)));
    std::vector<std::uint8_t> not_drain(Network::StandbyDrainFrame, 1);
    std::vector<std::uint8_t> long_drain = Drain(9);
    long_drain.push_back(0);
    a.RawSend(Relay(A, Drain(1)));              // back to its own sender
    a.RawSend(Relay(C, Drain(2)));              // to the candidate
    a.RawSend(Relay(D, Drain(3)));              // to a member not in this hand-over
    a.RawSend(Relay(B, not_drain));             // not a drain
    a.RawSend(Relay(B, long_drain));            // oversize
    a.RawSend(Relay(B, Drain(4)), 0);           // wrong channel
    a.RawSend(std::vector<std::uint8_t>{9, 1}); // unknown kind
    a.RawSend(std::vector<std::uint8_t>{Network::StandbyLegKind}); // empty leg frame
    a.RawSend(Relay(B, Drain(5)));
    a.RawSend(Relay(B, Drain(6)));
    a.RawSend(Relay(B, Drain(7))); // over the cap of two per directed pair
    REQUIRE(Run(all, [&] { return b.heard.size() == 2; }, std::chrono::seconds(3)));
    Passes(all, 20);
    const std::vector<std::pair<StandbyMember, std::vector<std::uint8_t>>> expect{{A, Drain(5)}, {A, Drain(6)}};
    CHECK(b.heard == expect);
    CHECK(a.heard.empty()); // nothing echoed
    CHECK(c.heard.empty());
    const auto counts = c.leg->Count();
    CHECK(counts.refused == 8);
    CHECK(counts.forwarded == 2);
    CHECK(counts.forward_capped == 1);
    // The other direction has its own cap.
    CHECK(b.leg->SendRelay(A, Drain(8)));
    REQUIRE(Run(all, [&] { return a.heard.size() == 1; }, std::chrono::seconds(2)));
    std::vector<std::uint8_t> expect_out = Relay(B, Drain(8));
    CHECK(a.heard.front().second == expect_out);
}

TEST_CASE("Standby leg: frames arrive once and in order through loss and duplicates", "[network][standby]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    Room room;
    room.TurnAll();
    REQUIRE(room.Connect());
    // A fifth of the datagrams are lost, drawn from a fixed seed; each delivered one is offered twice. Not a
    // periodic pattern: counted over all senders or per sender, "every Nth" phase-locks with ENet's regular
    // retransmissions and can starve one direction (seen in repeats), which is not the loss this case is about.
    auto random = std::make_shared<std::mt19937>(0x5EEDu);
    const Drop lossy = [random](const End&, std::uint64_t) {
        return std::uniform_int_distribution<int>{0, 4}(*random) == 0;
    };
    for (std::uint8_t i = 0; i < 6; ++i) {
        CHECK(room.a.leg->SendLeg(C, std::vector<std::uint8_t>{i}));
    }
    CHECK(room.a.leg->SendRelay(B, Drain(1)));
    CHECK(room.b.leg->SendRelay(A, Drain(2)));
    REQUIRE(Run(room.all,
                [&] { return room.c.heard.size() == 6 && room.b.heard.size() == 1 && room.a.heard.size() == 1; },
                std::chrono::seconds(15), lossy, 2));
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < until) {
        Pass(room.all, lossy, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(room.c.heard.size() == 6);
    for (std::uint8_t i = 0; i < 6; ++i) {
        CHECK(room.c.heard[i] == std::pair{A, std::vector<std::uint8_t>{i}});
    }
    CHECK(room.b.heard == std::vector<std::pair<StandbyMember, std::vector<std::uint8_t>>>{{A, Drain(1)}});
    CHECK(room.a.heard == std::vector<std::pair<StandbyMember, std::vector<std::uint8_t>>>{{B, Drain(2)}});
    CHECK(room.a.leg->AllConnected());
    CHECK(room.c.leg->AllConnected());
}

TEST_CASE("Standby leg: a leg that cannot connect fails, with no reconnect", "[network][standby]") {
    EnetScope scope;
    REQUIRE(scope.ok);
    // The candidate never turns: the follower's leg fails at its deadline.
    End a, c;
    std::array<End*, 2> ends{&a, &c};
    a.Turn(false, {{C, c.at}}, 300);
    REQUIRE(Run(ends, [&] { return a.leg->State(C) == LegState::Failed; }, std::chrono::seconds(3)));
    CHECK_FALSE(a.leg->AllConnected());
    CHECK_FALSE(a.leg->SendLeg(C, std::vector<std::uint8_t>{1}));
    CHECK(c.not_mine > 0); // its connect attempts reached a member that had not turned

    // The follower never turns: the candidate's leg to it fails; the other leg is unaffected.
    End x, y, z;
    std::array<End*, 3> three{&x, &y, &z};
    x.Turn(false, {{C, z.at}}, 300);
    z.Turn(true, {{A, x.at}, {B, y.at}}, 300);
    REQUIRE(Run(three, [&] { return z.leg->State(B) == LegState::Failed; }, std::chrono::seconds(3)));
    CHECK(z.leg->State(A) == LegState::Connected);
    CHECK_FALSE(z.leg->AllConnected());
    // A late follower is refused: never a reconnect after the deadline.
    y.Turn(false, {{C, z.at}}, 300);
    REQUIRE(Run(three, [&] { return y.leg->State(C) == LegState::Failed; }, std::chrono::seconds(3)));
    CHECK(z.leg->State(B) == LegState::Failed);
}
