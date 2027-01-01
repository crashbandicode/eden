// SPDX-FileCopyrightText: Copyright 2027 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "network/p2p/lan_follow.h"
#ifdef EDEN_P2P_ROOM_V3
#include "network/p2p/room_v3_abi.h"
#endif

using namespace Network::P2P;

namespace {

constexpr std::uint32_t Mask24 = 0xFFFFFF00u;
constexpr LanAddress Wifi{0xC0A80C0Au, Mask24};
constexpr LanAddress Cable{0xC0A80C4Du, Mask24};
constexpr std::uint32_t Tunnel = 0x0A080002u;

struct Machine {
    std::uint32_t route = Wifi.ip;
    std::optional<LanAddress> lan = Wifi;
    int routes = 0;
    int lists = 0;
    LanFollow Follow(std::optional<LanAddress> opened) {
        return LanFollow{opened, [this] { ++routes; return route; }, [this](std::uint32_t) { ++lists; return lan; }};
    }
};

} // namespace

TEST_CASE("P2P: a room follows the address its machine has at home", "[p2p][lan-follow]") {
    Machine machine;
    auto follow = machine.Follow(Wifi);
    for (std::uint64_t now = 0; now < 60'000; now += 10) {
        REQUIRE_FALSE(follow.Look(now, true));
    }
    CHECK(machine.routes == 20); // every three seconds
    CHECK(machine.lists == 1);   // the interfaces only once while the route stays

    machine.route = Cable.ip;
    machine.lan = Cable;
    CHECK(follow.Look(60'000, true) == Cable);
    CHECK_FALSE(follow.Look(60'010, true));
    CHECK_FALSE(follow.Look(63'000, true)); // told once
    CHECK(machine.lists == 2);
}

TEST_CASE("P2P: nobody looks for a new address beside a closed room", "[p2p][lan-follow]") {
    Machine machine;
    auto follow = machine.Follow(Wifi);
    for (std::uint64_t now = 0; now < 60'000; now += 10) {
        REQUIRE_FALSE(follow.Look(now, false));
    }
    CHECK(machine.routes == 0);
    machine.route = Cable.ip;
    machine.lan = Cable;
    CHECK(follow.Look(60'000, true) == Cable); // joinable again: at once
}

TEST_CASE("P2P: behind a VPN the home network is looked at every 15 seconds", "[p2p][lan-follow]") {
    Machine machine;
    machine.route = Tunnel;
    auto follow = machine.Follow(Wifi);
    for (std::uint64_t now = 0; now < 30'000; now += 10) {
        REQUIRE_FALSE(follow.Look(now, true));
    }
    CHECK(machine.lists == 2);
    machine.lan = Cable; // the route still is the tunnel's
    std::optional<LanAddress> told;
    std::uint64_t now = 30'000;
    for (; now < 50'000 && !told; now += 10) {
        told = follow.Look(now, true);
    }
    CHECK(told == Cable);
    CHECK(now <= 45'010);
}

TEST_CASE("P2P: a machine without a network keeps its last address until it has one", "[p2p][lan-follow]") {
    Machine machine;
    auto follow = machine.Follow(Wifi);
    CHECK_FALSE(follow.Look(0, true));
    machine.route = 0;
    machine.lan = std::nullopt;
    CHECK_FALSE(follow.Look(3'000, true));
    machine.route = Wifi.ip;
    machine.lan = Wifi;
    CHECK_FALSE(follow.Look(6'000, true)); // back where it was: nothing new
    machine.route = Cable.ip;
    machine.lan = Cable;
    CHECK(follow.Look(9'000, true) == Cable);

    // A room that was opened without a network gets its address later.
    Machine late;
    late.route = 0;
    late.lan = std::nullopt;
    auto opened_without = late.Follow(std::nullopt);
    CHECK_FALSE(opened_without.Look(0, true));
    late.route = Wifi.ip;
    late.lan = Wifi;
    CHECK(opened_without.Look(3'000, true) == Wifi);
}

#ifdef EDEN_P2P_ROOM_V3
TEST_CASE("P2P: a room by code takes a port of the system and searches by no broadcast", "[p2p][lan-follow]") {
    for (const bool host : {false, true}) {
        for (const bool same_nat : {false, true}) {
            SessionOptions options;
            options.same_nat_path = same_nat;
            eden_room_v3_config config{};
            CHECK(RoomAbi::ConfigureLan(config, options, host) == 0);
            CHECK(config.use_lan != 1);
            CHECK((same_nat || config.use_lan == 0));
            options.local_port = 40'123; // a port the player chose
            CHECK(RoomAbi::ConfigureLan(config, options, host) == 40'123);
        }
    }
}
#endif
