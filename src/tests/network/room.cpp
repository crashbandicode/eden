// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Room admission on 127.0.0.1: direct (P2P) rooms admit two seats with the same nickname, ordinary rooms
// still refuse a used nickname. Real ENet sockets on loopback, no Eden core.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <set>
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
    std::atomic<int> seen{-1};
    std::atomic<int> error_when_idle{-1};
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(false, 4, "Eden");
    REQUIRE(port.has_value());

    auto& a = f.a;
    auto& b = f.b;
    a.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(a); }, std::chrono::seconds(5)));

    const auto state_handle = b.BindOnStateChanged([&](const State& state) {
        if (state == State::Idle) {
            if (const auto error = b.GetLastError()) {
                error_when_idle = static_cast<int>(*error);
            }
        }
    });
    const auto handle = b.BindOnError([&](const Error& e) { seen = static_cast<int>(e); });
    b.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    // The refusal is visible as soon as the state leaves Joining, with its reason.
    REQUIRE(WaitFor([&] { return b.GetState() == State::Idle; }, std::chrono::seconds(5)));
    REQUIRE(b.GetJoinRefusal().has_value());
    CHECK(*b.GetJoinRefusal() == Error::NameCollision);
    // The error callback follows the state change on the member's thread.
    CHECK(WaitFor([&] { return seen.load() != -1; }, std::chrono::seconds(5)));
    b.Unbind(handle);
    b.Unbind(state_handle);
    CHECK(error_when_idle.load() == static_cast<int>(Error::NameCollision));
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

TEST_CASE("A member whose host closes the room is told the room closed", "[network][room][room-closed]") {
    std::atomic<int> seen{-1};
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(false, 2, "Eden");
    REQUIRE(port.has_value());

    auto& member = f.a;
    member.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
    REQUIRE(WaitFor([&] { return Admitted(member); }, std::chrono::seconds(5)));
    const auto handle = member.BindOnError([&](const Error& e) { seen = static_cast<int>(e); });

    f.room.Destroy(); // the room's close message, as when its host closes it
    REQUIRE(WaitFor([&] { return seen.load() != -1; }, std::chrono::seconds(5)));
    member.Unbind(handle);
    CHECK(seen.load() != static_cast<int>(Error::LostConnection));
    CHECK(seen.load() == static_cast<int>(Error::RoomClosed));
    CHECK(member.GetState() == State::Idle);
    CHECK_FALSE(member.IsConnected());
}

namespace {

Network::IPv4Address Host(unsigned host) {
    return {192, 168, 1, static_cast<std::uint8_t>(host)};
}

// Element-wise: the Windows (clang, MSVC STL) module build finds no operator== for std::array/std::optional of
// Network::IPv4Address in this test unit.
bool IsHost(const Network::IPv4Address& addr, unsigned host) {
    const auto want = Host(host);
    return std::equal(addr.begin(), addr.end(), want.begin(), want.end());
}

bool IsHost(const std::optional<Network::IPv4Address>& addr, unsigned host) {
    return addr.has_value() && IsHost(*addr, host);
}

} // namespace

TEST_CASE("Reusing a room starts the address cursor in the new pool", "[network][room]") {
    Fixture f;
    REQUIRE(f.initialised);
    for (auto* member : {&f.a, &f.b}) {
        const auto port = f.Create(false, 2, "Eden");
        REQUIRE(port.has_value());
        member->Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, Password);
        REQUIRE(WaitFor([&] { return Admitted(*member); }, std::chrono::seconds(5)));
        const bool first = IsHost(member->GetFakeIpAddress(), 1);
        CHECK(first);
        member->Leave();
        f.room.Destroy();
    }
}

TEST_CASE("Room address pool hands out round-robin in the room's /24", "[network][room]") {
    using Network::NextPoolAddress;
    std::set<unsigned> taken_hosts;
    const auto taken = [&](const Network::IPv4Address& addr) {
        REQUIRE(addr[0] == 192);
        REQUIRE(addr[1] == 168);
        REQUIRE(addr[2] == 1);
        return taken_hosts.contains(addr[3]);
    };
    // A fresh room starts at host 1 and continues after the last address it handed out, never back at the lowest
    // free one.
    auto cursor = Host(0);
    for (unsigned host = 1; host <= 5; ++host) {
        const auto next = NextPoolAddress(cursor, taken);
        REQUIRE(IsHost(next, host));
        taken_hosts.insert(host);
        cursor = *next;
    }
    taken_hosts.erase(2);
    CHECK(IsHost(NextPoolAddress(cursor, taken), 6));
    // It wraps within the /24 (host 254, then 1) and skips what is taken; a restored room continues after the
    // successor's own address.
    taken_hosts = {1};
    CHECK(IsHost(NextPoolAddress(Host(254), taken), 2));
    CHECK(IsHost(NextPoolAddress(Host(253), taken), 254));
    taken_hosts = {41, 42};
    CHECK(IsHost(NextPoolAddress(Host(40), taken), 43));
    // Every host taken: no address (the room then falls back to its other ranges).
    for (unsigned host = 1; host <= 254; ++host) {
        taken_hosts.insert(host);
    }
    CHECK_FALSE(NextPoolAddress(Host(7), taken).has_value());
    taken_hosts.erase(7);
    CHECK(IsHost(NextPoolAddress(Host(7), taken), 7)); // the only free one, after a full cycle
}

TEST_CASE("Room address pool survives many hand-overs and turnover at capacity", "[network][room]") {
    // Ruling 721 fixture: 70,000 pool joins at hub capacity 8 with a hand-over every 97 joins. Staying guests are held
    // for the successor and come back (preferred address, the cursor stays) or time out. No admission may fail for want
    // of an address, no live, held or successor address may be issued, every address stays in the room's /24, and an
    // address is reissued only after the cursor has passed all 254 positions since it was last issued.
    constexpr unsigned Capacity = 8;
    constexpr unsigned Joins = 70'000;
    std::mt19937 random{721};
    std::set<unsigned> live;      // members' hosts
    std::set<unsigned> returning; // staying guests held after a hand-over
    std::optional<unsigned> kept; // the successor's own host
    unsigned returning_until = 0;
    auto cursor = Host(0);
    std::uint64_t advanced = 0; // cursor positions moved since the last hand-over
    std::map<unsigned, std::uint64_t> issued_at;
    unsigned handovers = 0;
    unsigned reissued = 0;
    const auto pick = [&](const std::set<unsigned>& from) {
        auto it = from.begin();
        std::advance(it, std::uniform_int_distribution<std::size_t>{0, from.size() - 1}(random));
        return *it;
    };
    const auto taken = [&](const Network::IPv4Address& addr) {
        return live.contains(addr[3]) || returning.contains(addr[3]) || (kept && *kept == addr[3]);
    };
    for (unsigned join = 1; join <= Joins; ++join) {
        // Hand-overs through the first half; the second half is one long room life, so the cursor wraps many times.
        if (join <= Joins / 2 && join % 97 == 0 && live.size() >= 2) {
            // Hand-over: a random member succeeds; the creator departs; the others are held until they come back.
            std::set<unsigned> others = live;
            const auto successor = pick(others);
            others.erase(successor);
            others.erase(pick(others)); // the departing creator (any other member)
            kept = successor;
            live = {successor};
            returning = std::move(others);
            returning_until = join + 3;
            cursor = Host(successor);
            advanced = 0;
            issued_at.clear();
            ++handovers;
        }
        if (!returning.empty() && join >= returning_until) {
            // Half come back on their own address (no pool join); the rest time out and are released.
            for (const auto host : returning) {
                if (random() % 2 == 0 && live.size() < Capacity) {
                    live.insert(host);
                }
            }
            returning.clear();
        }
        while (live.size() + returning.size() >= Capacity) {
            std::set<unsigned> leavers = live;
            if (kept) {
                leavers.erase(*kept);
            }
            live.erase(pick(leavers));
        }
        const auto next = Network::NextPoolAddress(cursor, taken);
        REQUIRE(next.has_value());
        REQUIRE((*next)[0] == 192);
        REQUIRE((*next)[1] == 168);
        REQUIRE((*next)[2] == 1);
        const unsigned host = (*next)[3];
        REQUIRE(host >= 1);
        REQUIRE(host <= 254);
        REQUIRE_FALSE(taken(*next));
        const unsigned step = (host + 254 - cursor[3]) % 254;
        advanced += step == 0 ? 254 : step;
        if (const auto last = issued_at.find(host); last != issued_at.end()) {
            REQUIRE(advanced - last->second >= 254);
            ++reissued;
        }
        issued_at[host] = advanced;
        live.insert(host);
        cursor = *next;
    }
    CHECK(handovers > 300);
    CHECK(reissued > 30'000); // the cursor wrapped over 100 times in the long room life
}

TEST_CASE("Room packet counts cannot allocate past the received bytes", "[network][room]") {
    Network::Packet packet;
    packet.Write(std::uint32_t{8192});
    packet.Write(std::uint8_t{0x35});
    std::vector<std::uint8_t> data;
    REQUIRE_FALSE(static_cast<bool>(packet.Read(data)));
    REQUIRE(data.empty());

    packet.Clear();
    const std::vector<std::uint8_t> complete{0x35, 0x42};
    packet.Write(complete);
    REQUIRE(static_cast<bool>(packet.Read(data)));
    REQUIRE(data == complete);
    REQUIRE(packet.EndOfPacket());
}
