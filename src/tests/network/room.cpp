// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Room admission on 127.0.0.1: direct (P2P) rooms admit two seats with the same nickname, ordinary rooms
// still refuse a used nickname. Real ENet sockets on loopback, no Eden core.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

import network;

namespace {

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

bool Admitted(const Network::RoomMember& member) {
    const auto state = member.GetState();
    return state == State::Joined || state == State::Moderator;
}

/// ENet init/deinit for one test, and a room that is always destroyed (its thread runs until Destroy).
struct Fixture {
    Fixture() {
        initialised = Network::Init();
    }
    ~Fixture() {
        // Members leave before the room goes and before they are destroyed (a connected member asserts).
        a.Leave();
        b.Leave();
        room.Destroy();
        Network::Shutdown();
    }

    /// Creates the room on the first free port of a small range; direct rooms admit the guest's fixed client
    /// port and the local creator (any port of 127.0.0.1), as the P2P hand-off does.
    std::optional<std::uint16_t> Create(bool direct, std::uint32_t slots, const std::string& host_name) {
        for (std::uint16_t port = 47810; port < 47890; port += 2) {
            guest_port = static_cast<std::uint16_t>(port + 1);
            if (direct && !room.SetAllowedPeers({{Loopback, guest_port}, {Loopback, 0}})) {
                return std::nullopt;
            }
            if (room.Create(direct ? "Direct connection" : "Ordinary room", "", "", port, Password, slots,
                            host_name)) {
                return port;
            }
        }
        return std::nullopt;
    }

    std::vector<std::string> Nicknames() const {
        std::vector<std::string> names;
        for (const auto& m : room.GetRoomMemberList()) {
            names.push_back(m.nickname);
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    bool initialised = false;
    Network::Room room;
    std::uint16_t guest_port = 0;
    Network::RoomMember a;
    Network::RoomMember b;
};

} // namespace

TEST_CASE("Direct room admits a second seat with the same nickname", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(true, 2, "Eden");
    REQUIRE(port.has_value());

    auto& host = f.a;
    auto& guest = f.b;
    // The local creator joins over loopback with client port 0, the guest from its fixed (punched) port.
    host.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(host); }, std::chrono::seconds(5)));
    guest.Join("Eden", Loopback, *port, f.guest_port, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor(
        [&] {
            return Admitted(host) && Admitted(guest) && host.GetMemberCount() == 2 &&
                   guest.GetMemberCount() == 2;
        },
        std::chrono::seconds(5)));

    CHECK_FALSE(guest.GetJoinRefusal().has_value());
    CHECK(f.Nicknames() == std::vector<std::string>{"Eden", "Eden-2"});
    CHECK(host.GetNickname() == "Eden");
    CHECK(guest.GetNickname() == "Eden-2"); // the member takes the name it was admitted under
    CHECK(host.GetState() == State::Moderator);
    CHECK(guest.GetState() == State::Joined);
}

TEST_CASE("Direct room keeps the host's nickname for the creator when the guest joins first",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(true, 2, "Eden");
    REQUIRE(port.has_value());

    auto& host = f.a;
    auto& guest = f.b;
    guest.Join("Eden", Loopback, *port, f.guest_port, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(guest); }, std::chrono::seconds(5)));
    CHECK(guest.GetNickname() == "Eden-2");
    CHECK(guest.GetState() == State::Joined); // not the host's moderator rights

    host.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor(
        [&] {
            return Admitted(host) && host.GetMemberCount() == 2 && guest.GetMemberCount() == 2;
        },
        std::chrono::seconds(5)));
    CHECK(f.Nicknames() == std::vector<std::string>{"Eden", "Eden-2"});
    CHECK(host.GetNickname() == "Eden");
    CHECK(host.GetState() == State::Moderator);
}

TEST_CASE("Direct room renames within the nickname length limit", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const std::string long_name = "ABCDEFGHIJKLMNOPQRST"; // 20 characters, the maximum
    const auto port = f.Create(true, 2, long_name);
    REQUIRE(port.has_value());

    auto& host = f.a;
    auto& guest = f.b;
    host.Join(long_name, Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(host); }, std::chrono::seconds(5)));
    guest.Join(long_name, Loopback, *port, f.guest_port, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(guest) && host.GetMemberCount() == 2; },
                    std::chrono::seconds(5)));
    CHECK(guest.GetNickname() == "ABCDEFGHIJKLMNOPQR-2");
}

TEST_CASE("Direct room still refuses a malformed nickname", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(true, 2, "Eden");
    REQUIRE(port.has_value());

    auto& guest = f.b;
    guest.Join("ab", Loopback, *port, f.guest_port, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return guest.GetJoinRefusal().has_value(); }, std::chrono::seconds(5)));
    CHECK(*guest.GetJoinRefusal() == Error::NameCollision);
    CHECK(guest.GetState() == State::Idle);
    CHECK(f.room.GetRoomMemberList().empty());
}

TEST_CASE("Ordinary room still refuses a used nickname, and says so at once", "[network][room]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(false, 4, "Eden");
    REQUIRE(port.has_value());

    auto& a = f.a;
    auto& b = f.b;
    a.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(a); }, std::chrono::seconds(5)));

    std::atomic<int> seen{-1};
    const auto handle = b.BindOnError([&](const Error& e) { seen = static_cast<int>(e); });
    b.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    // The refusal is visible as soon as the state leaves Joining, with its reason.
    REQUIRE(WaitFor([&] { return b.GetState() == State::Idle; }, std::chrono::seconds(5)));
    REQUIRE(b.GetJoinRefusal().has_value());
    CHECK(*b.GetJoinRefusal() == Error::NameCollision);
    // The error callback follows the state change on the member's thread.
    CHECK(WaitFor([&] { return seen.load() != -1; }, std::chrono::seconds(5)));
    b.Unbind(handle);
    CHECK(seen.load() == static_cast<int>(Error::NameCollision));
    CHECK(f.Nicknames() == std::vector<std::string>{"Eden"});
    CHECK(a.GetNickname() == "Eden");
    CHECK(b.GetNickname() == "Eden");

    // A different name still joins the same ordinary room.
    b.Join("Eden2", Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(b) && a.GetMemberCount() == 2; }, std::chrono::seconds(5)));
    CHECK_FALSE(b.GetJoinRefusal().has_value());
    CHECK(f.Nicknames() == std::vector<std::string>{"Eden", "Eden2"});
}
