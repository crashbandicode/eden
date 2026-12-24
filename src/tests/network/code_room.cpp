// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Code-room admission on 127.0.0.1: remote members prove a granted seat by answering the room's per-connection
// challenge, the creator joins over loopback with the in-process password, and a departure frees exactly the
// departed member's seat. A fake gate stands in for the P2P adapter; real ENet sockets, no Eden core.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/code_room_gate.h"

import network;

namespace {

using State = Network::RoomMember::State;
using Error = Network::RoomMember::Error;
using Network::CodeRoomChallenge;
using Network::CodeRoomProof;

constexpr const char* Loopback = "127.0.0.1";
constexpr std::uint32_t LoopbackIpv4 = 0x7F000001;
constexpr const char* CreatorPassword = "creator-only-password";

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

/// The proof a seat's holder can make: a keyed mix of seat, challenge and every Join field byte. Only the
/// shape matters here (the adapter computes the real HMAC); a change to any input changes the result.
CodeRoomProof ProofFor(std::uint64_t seat_key, const CodeRoomChallenge& challenge,
                       std::span<const std::uint8_t> fields) {
    CodeRoomProof proof{};
    std::uint64_t mix = seat_key * 0x9E3779B97F4A7C15ULL;
    for (const auto b : challenge) {
        mix = (mix ^ b) * 0x100000001B3ULL;
    }
    for (const auto b : fields) {
        mix = (mix ^ b) * 0x100000001B3ULL;
    }
    for (std::size_t i = 0; i < proof.size(); ++i) {
        mix = (mix ^ i) * 0x100000001B3ULL;
        proof[i] = static_cast<std::uint8_t>(mix >> 56);
    }
    return proof;
}

/// Stands in for the adapter: grants seats to loopback ports, checks proofs once, records commits and releases.
class FakeGate final : public Network::CodeRoomGate {
public:
    /// Grants a seat to the loopback tuple with this port; returns the seat's incarnation (its proof key).
    std::uint64_t Grant(std::uint16_t port) {
        std::lock_guard lock{mutex};
        const auto seat = next_seat++;
        routes[port] = seat;
        return seat;
    }

    bool RouteAllowed(const Network::CodeRoomTuple& tuple) override {
        std::lock_guard lock{mutex};
        return tuple.ipv4 == LoopbackIpv4 && routes.contains(tuple.port);
    }

    std::optional<std::uint64_t> VerifyJoin(const Network::CodeRoomTuple& tuple,
                                            const CodeRoomChallenge& challenge,
                                            std::span<const std::uint8_t> join_fields,
                                            const CodeRoomProof& proof) override {
        std::lock_guard lock{mutex};
        ++verify_calls;
        const auto it = routes.find(tuple.port);
        if (tuple.ipv4 != LoopbackIpv4 || it == routes.end() || spent.contains(it->second)) {
            return std::nullopt;
        }
        if (proof != ProofFor(it->second, challenge, join_fields)) {
            return std::nullopt;
        }
        spent.insert(it->second);
        last_fields.assign(join_fields.begin(), join_fields.end());
        return it->second;
    }

    bool Commit(std::uint64_t seat) override {
        std::lock_guard lock{mutex};
        if (refuse_commit) {
            return false;
        }
        committed.push_back(seat);
        return true;
    }

    /// Makes the next commits fail, as an adapter whose seat lapsed in the meantime would.
    void RefuseCommits() {
        std::lock_guard lock{mutex};
        refuse_commit = true;
    }

    void Release(std::uint64_t seat) override {
        std::lock_guard lock{mutex};
        released.push_back(seat);
        std::erase_if(routes, [seat](const auto& entry) { return entry.second == seat; });
    }

    void CreatorBound(const Network::CodeRoomTuple& tuple) override {
        std::lock_guard lock{mutex};
        creators.push_back(tuple);
    }
    std::vector<Network::CodeRoomTuple> Creators() {
        std::lock_guard lock{mutex};
        return creators;
    }

    std::vector<std::uint64_t> Committed() {
        std::lock_guard lock{mutex};
        return committed;
    }
    std::vector<std::uint64_t> Released() {
        std::lock_guard lock{mutex};
        return released;
    }
    int VerifyCalls() {
        std::lock_guard lock{mutex};
        return verify_calls;
    }
    std::vector<std::uint8_t> LastFields() {
        std::lock_guard lock{mutex};
        return last_fields;
    }

private:
    std::mutex mutex;
    std::map<std::uint16_t, std::uint64_t> routes;
    std::set<std::uint64_t> spent;
    std::uint64_t next_seat = 101;
    std::vector<std::uint64_t> committed;
    std::vector<std::uint64_t> released;
    std::vector<std::uint8_t> last_fields;
    std::vector<Network::CodeRoomTuple> creators;
    int verify_calls = 0;
    bool refuse_commit = false;
};

Network::CodeRoomProver ProverFor(std::uint64_t seat_key) {
    return [seat_key](const CodeRoomChallenge& challenge, std::span<const std::uint8_t> fields) {
        return std::optional<CodeRoomProof>{ProofFor(seat_key, challenge, fields)};
    };
}

constexpr std::size_t Guests = 3;

struct Fixture {
    Fixture() : gate{std::make_shared<FakeGate>()} {
        initialised = Network::Init();
    }
    ~Fixture() {
        for (auto& guest : guests) {
            guest.Leave();
        }
        creator.Leave();
        room.Destroy();
        Network::Shutdown();
    }

    /// A code room of capacity slots: the gate admits remote members, the creator uses its loopback entry.
    std::optional<std::uint16_t> Create(std::uint32_t slots) {
        for (std::uint16_t port = 47900; port < 47990; port += 6) {
            if (!room.SetAllowedPeers({{Loopback, 0}}) || !room.SetCodeRoomGate(gate)) {
                return std::nullopt;
            }
            if (room.Create("Code room", "", "", port, CreatorPassword, slots, "Eden")) {
                base_port = port;
                return port;
            }
        }
        return std::nullopt;
    }
    std::uint16_t GuestPort(std::size_t i) const {
        return static_cast<std::uint16_t>(base_port + 1 + i);
    }
    void JoinGuest(std::size_t i, const std::string& nickname, Network::CodeRoomProver prover) {
        guests[i].SetCodeRoomProver(std::move(prover));
        guests[i].Join(nickname, Loopback, base_port, GuestPort(i), Network::NoPreferredIP, "");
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
    std::shared_ptr<FakeGate> gate;
    Network::Room room;
    std::uint16_t base_port = 0;
    Network::RoomMember creator;
    std::array<Network::RoomMember, Guests> guests;
};

} // namespace

TEST_CASE("Code room admits each proven member and commits its seat", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::vector<std::uint64_t> seats;
    for (std::size_t i = 0; i < Guests; ++i) {
        seats.push_back(f.gate->Grant(f.GuestPort(i)));
        f.JoinGuest(i, "Eden", ProverFor(seats.back()));
    }
    REQUIRE(WaitFor(
        [&] {
            return std::all_of(f.guests.begin(), f.guests.end(), [](auto& g) { return Admitted(g); }) &&
                   f.creator.GetMemberCount() == 4;
        },
        std::chrono::seconds(5)));

    CHECK(f.Nicknames() == std::vector<std::string>{"Eden", "Eden-2", "Eden-3", "Eden-4"});
    CHECK(f.creator.GetState() == State::Moderator); // the creator keeps the host's name and rights
    auto committed = f.gate->Committed();
    std::sort(committed.begin(), committed.end());
    CHECK(committed == seats);
    CHECK(f.gate->Released().empty());
    // The authenticated fields are the Join's wire bytes between type and password, as sent.
    const std::vector<std::uint8_t> expected_tail{0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 1};
    const auto fields = f.gate->LastFields();
    REQUIRE(fields.size() == 4 + 4 + expected_tail.size());
    CHECK(std::vector<std::uint8_t>(fields.begin(), fields.begin() + 8) ==
          std::vector<std::uint8_t>{0, 0, 0, 4, 'E', 'd', 'e', 'n'});
    CHECK(std::vector<std::uint8_t>(fields.begin() + 8, fields.end()) == expected_tail);
}

TEST_CASE("Code room refuses a tuple without a seat before any proof", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    f.JoinGuest(0, "Eden", ProverFor(1)); // no seat was granted to this port
    // This loopback connection completes CONNECT but gets no challenge.
    // Its original connect deadline must still end the Join.
    CHECK(WaitFor([&] { return !f.guests[0].IsConnected(); }, std::chrono::seconds(7)));
    CHECK_FALSE(Admitted(f.guests[0]));
    CHECK(f.room.GetRoomMemberList().empty());
    CHECK(f.gate->VerifyCalls() == 0);
}

TEST_CASE("Code room refuses a wrong proof and keeps the seat for the right one", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    const auto seat = f.gate->Grant(f.GuestPort(0));
    f.JoinGuest(0, "Eden", ProverFor(seat + 1000));
    REQUIRE(WaitFor([&] { return f.guests[0].GetJoinRefusal().has_value(); }, std::chrono::seconds(5)));
    CHECK(*f.guests[0].GetJoinRefusal() == Error::WrongPassword);
    CHECK(f.room.GetRoomMemberList().empty());
    CHECK(f.gate->Committed().empty());

    // A failed proof spends nothing: the holder's next connection, with a fresh challenge, gets in.
    f.guests[0].Leave();
    f.JoinGuest(0, "Eden", ProverFor(seat));
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]); }, std::chrono::seconds(5)));
    CHECK(f.gate->Committed() == std::vector<std::uint64_t>{seat});
}

TEST_CASE("Code room releases exactly the departed member's seat for a replacement",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    const auto first = f.gate->Grant(f.GuestPort(0));
    const auto other = f.gate->Grant(f.GuestPort(1));
    f.JoinGuest(0, "Alpha", ProverFor(first));
    f.JoinGuest(1, "Bravo", ProverFor(other));
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); },
                    std::chrono::seconds(5)));

    f.guests[0].Leave();
    REQUIRE(WaitFor([&] { return f.gate->Released() == std::vector<std::uint64_t>{first}; },
                    std::chrono::seconds(5)));
    CHECK(f.Nicknames() == std::vector<std::string>{"Bravo"});

    // The replacement holds a new seat on the same tuple; the old incarnation stays spent.
    const auto replacement = f.gate->Grant(f.GuestPort(0));
    REQUIRE(replacement != first);
    f.JoinGuest(0, "Charlie", ProverFor(replacement));
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && f.guests[1].GetMemberCount() == 2; },
                    std::chrono::seconds(5)));
    CHECK(f.Nicknames() == std::vector<std::string>{"Bravo", "Charlie"});
    CHECK(f.gate->Released() == std::vector<std::uint64_t>{first});
}

TEST_CASE("Code room admits the creator by password only over loopback", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, "not-the-password");
    REQUIRE(WaitFor([&] { return f.creator.GetJoinRefusal().has_value(); }, std::chrono::seconds(5)));
    CHECK(*f.creator.GetJoinRefusal() == Error::WrongPassword);

    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    CHECK(f.gate->VerifyCalls() == 0); // the creator never reaches the gate
}

TEST_CASE("Code room removes a member whose seat cannot be committed", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    f.gate->RefuseCommits();
    const auto seat = f.gate->Grant(f.GuestPort(0));
    f.JoinGuest(0, "Eden", ProverFor(seat));
    REQUIRE(WaitFor([&] { return f.guests[0].GetJoinRefusal().has_value(); }, std::chrono::seconds(5)));
    CHECK(*f.guests[0].GetJoinRefusal() == Error::WrongPassword);
    CHECK(f.Nicknames() == std::vector<std::string>{"Eden"});
    CHECK(f.gate->Released() == std::vector<std::uint64_t>{seat}); // the verified seat is given back
    CHECK(f.creator.GetMemberCount() == 1);                          // nobody was told about it
}

TEST_CASE("Code room binds the creator's exact tuple and refuses another creator connection",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());

    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    const auto creators = f.gate->Creators();
    REQUIRE(creators.size() == 1);
    CHECK(creators[0].ipv4 == LoopbackIpv4);

    // Another loopback connection, even with the password, is no second creator.
    Network::RoomMember second;
    second.Join("Other", Loopback, *port, f.GuestPort(2), Network::NoPreferredIP, CreatorPassword);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK_FALSE(Admitted(second));
    CHECK(f.Nicknames() == std::vector<std::string>{"Eden"});
    CHECK(f.gate->Creators().size() == 1);
    CHECK(f.gate->VerifyCalls() == 0);
    second.Leave();
}
