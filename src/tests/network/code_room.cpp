// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Code-room admission on 127.0.0.1: remote members prove a granted seat by answering the room's per-connection
// challenge, the creator joins over loopback with the in-process password, and a departure frees exactly the
// departed member's seat. A fake gate stands in for the P2P adapter; real ENet sockets, no Eden core.

#include <algorithm>
#include <array>
#include <atomic>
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
#include <catch2/generators/catch_generators.hpp>

#include <enet/enet.h>

#include "network/code_room_channels.h"
#include "network/code_room_gate.h"
#include "network/raw_intercept.h"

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

/// The member ID the fake gate gives a seat: the seat in its first eight bytes (little endian), then a filler.
std::array<std::uint8_t, 16> MemberId(std::uint64_t seat) {
    std::array<std::uint8_t, 16> id{};
    id.fill(0xA5);
    for (std::size_t i = 0; i < 8; ++i) {
        id[i] = static_cast<std::uint8_t>(seat >> (8 * i));
    }
    return id;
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
        events.push_back("verify " + std::to_string(tuple.port));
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

    std::optional<std::uint64_t> VerifyJoinWithReport(const Network::CodeRoomTuple& tuple,
                                                       const CodeRoomChallenge& challenge,
                                                       std::span<const std::uint8_t> fields,
                                                       const CodeRoomProof& proof,
                                                       std::size_t report_size) override {
        return report_size == 38 ? VerifyJoin(tuple, challenge, fields, proof) : std::nullopt;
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
        if (control_on_join && link != nullptr && link->CreatorAddress()) {
            ++release_maps;
        }
        released.push_back(seat);
        std::erase_if(routes, [seat](const auto& entry) { return entry.second == seat; });
    }

    bool Departing(std::uint64_t seat) override {
        std::lock_guard lock{mutex};
        departing.push_back(seat);
        return keep_carrier;
    }
    void KeepCarriers(bool keep) {
        std::lock_guard lock{mutex};
        keep_carrier = keep;
    }
    std::vector<std::uint64_t> Departures() {
        std::lock_guard lock{mutex};
        return departing;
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

    // M2 envelope (service thread): the link, member IDs for relays, and an optional control frame per join.
    void Linked(Network::CodeRoomLink* next) override {
        std::lock_guard lock{mutex};
        link = next;
        ++link_changes;
    }
    std::optional<std::uint64_t> RelayTarget(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                                             std::array<std::uint8_t, 16>& from) override {
        std::lock_guard lock{mutex};
        ++relay_requests;
        for (const auto seat : committed) {
            const auto id = MemberId(seat);
            if (std::equal(id.begin(), id.end(), to.begin()) && seat != from_seat &&
                std::find(released.begin(), released.end(), seat) == released.end()) {
                from = MemberId(from_seat);
                return seat;
            }
        }
        return std::nullopt;
    }
    void ControlFrom(std::uint64_t seat, std::span<const std::uint8_t> frame) override {
        std::lock_guard lock{mutex};
        controls_from.emplace_back(seat, std::vector<std::uint8_t>(frame.begin(), frame.end()));
    }
    std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> ControlsFrom() {
        std::lock_guard lock{mutex};
        return controls_from;
    }
    void Joined(std::uint64_t seat) override {
        Network::CodeRoomLink* current;
        {
            std::lock_guard lock{mutex};
            current = control_on_join ? link : nullptr;
        }
        if (current != nullptr) {
            const std::array<std::uint8_t, 2> frame{0xEE, static_cast<std::uint8_t>(seat)};
            const auto address = current->SeatAddress(seat);
            const auto tuple = current->SeatTuple(seat);
            const auto creator = current->CreatorAddress();
            std::lock_guard lock{mutex};
            control_sent.push_back(current->SendControl(seat, frame));
            seat_known.push_back(address.has_value() && tuple.has_value() && tuple->port != 0 && creator.has_value() && *creator != *address);
        }
    }
    void SendControlOnJoin() {
        std::lock_guard lock{mutex};
        control_on_join = true;
    }
    int ReleaseMaps() {
        std::lock_guard lock{mutex};
        return release_maps;
    }
    int RelayRequests() {
        std::lock_guard lock{mutex};
        return relay_requests;
    }
    int LinkChanges() {
        std::lock_guard lock{mutex};
        return link_changes;
    }
    bool HasLink() {
        std::lock_guard lock{mutex};
        return link != nullptr;
    }
    std::vector<bool> ControlSent() {
        std::lock_guard lock{mutex};
        return control_sent;
    }
    std::vector<bool> SeatKnown() {
        std::lock_guard lock{mutex};
        return seat_known;
    }

    // M3 (a handed-over room): greeting frames per returning tuple, reports before the Join, held addresses.
    void Greet(std::uint16_t port, std::vector<std::vector<std::uint8_t>> frames) {
        std::lock_guard lock{mutex};
        greetings[port] = std::move(frames);
    }
    void Reserve(const std::array<std::uint8_t, 4>& address, std::uint16_t port) {
        std::lock_guard lock{mutex};
        reserved[address] = port;
    }
    std::vector<std::vector<std::uint8_t>> Greeting(const Network::CodeRoomTuple& tuple) override {
        std::lock_guard lock{mutex};
        const auto it = greetings.find(tuple.port);
        return tuple.ipv4 == LoopbackIpv4 && it != greetings.end() ? it->second
                                                                   : std::vector<std::vector<std::uint8_t>>{};
    }
    void ControlBefore(const Network::CodeRoomTuple& tuple, const Network::CodeRoomChallenge&,
                       std::span<const std::uint8_t> frame) override {
        std::lock_guard lock{mutex};
        events.push_back("report " + std::to_string(tuple.port) + " " + std::to_string(frame.size()));
    }
    bool AddressReserved(const std::array<std::uint8_t, 4>& address, const Network::CodeRoomTuple& joining) override {
        std::lock_guard lock{mutex};
        const auto it = reserved.find(address);
        return it != reserved.end() && !(joining.ipv4 == LoopbackIpv4 && joining.port == it->second);
    }
    void Unreserve(const std::array<std::uint8_t, 4>& address) {
        std::lock_guard lock{mutex};
        reserved.erase(address);
    }
    std::vector<std::string> Events() {
        std::lock_guard lock{mutex};
        return events;
    }

private:
    std::map<std::uint16_t, std::vector<std::vector<std::uint8_t>>> greetings;
    std::map<std::array<std::uint8_t, 4>, std::uint16_t> reserved;
    std::vector<std::string> events;
    Network::CodeRoomLink* link = nullptr;
    int link_changes = 0;
    int release_maps = 0;
    int relay_requests = 0;
    std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> controls_from;
    bool control_on_join = false;
    std::vector<bool> control_sent;
    std::vector<bool> seat_known;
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
    bool keep_carrier = false;
    std::vector<std::uint64_t> departing;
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

// 0.3.4 (rig row ho6): the host of a closing room stays until every member has the notice. Notice: one guest hears
// nothing at all for the first 100 ms of the close. Earlier: it gets the notice at once, but a game packet sent before it
// was lost, and ENet hands over in order. Never: a guest that hears nothing any more holds the host up for about a second.
TEST_CASE("Code room tells every member that it closes, for at most a second", "[network][room][p2p][room-closed]") {
    enum class Lost { Notice, Earlier, Never };
    const Lost lost = GENERATE(Lost::Notice, Lost::Earlier, Lost::Never);
    CAPTURE(static_cast<int>(lost));
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));

    static constexpr std::array<std::uint8_t, 8> GameBytes{0xC3, 0x5A, 0xC3, 0x5A, 0xC3, 0x5A, 0xC3, 0x5A};
    struct Deaf {
        std::atomic<std::int64_t> until_ms{0}; // steady clock
        std::atomic<bool> game_only{false}; // only datagrams with GameBytes are lost
        std::atomic<int> dropped{0};
        static std::int64_t Now() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
    };
    auto deaf = std::make_shared<Deaf>();
    Network::RawIntercept hook;
    hook.context = deaf;
    hook.on_datagram = [](void* context, std::uint32_t, std::uint16_t, const std::uint8_t* data, std::size_t size,
                          const std::uint8_t**, std::size_t*) noexcept {
        auto* d = static_cast<Deaf*>(context);
        const bool drop = Deaf::Now() < d->until_ms.load() &&
                          (!d->game_only.load() ||
                           std::search(data, data + size, GameBytes.begin(), GameBytes.end()) != data + size);
        d->dropped += drop ? 1 : 0;
        return drop; // true: this datagram is lost
    };
    f.guests[0].SetRawIntercept(std::move(hook));
    for (std::size_t i = 0; i < Guests; ++i) {
        f.JoinGuest(i, "Eden", ProverFor(f.gate->Grant(f.GuestPort(i))));
    }
    REQUIRE(WaitFor(
        [&] {
            return std::all_of(f.guests.begin(), f.guests.end(), [](auto& g) { return Admitted(g); }) &&
                   f.creator.GetMemberCount() == 4;
        },
        std::chrono::seconds(5)));
    f.creator.Leave();
    REQUIRE(WaitFor([&] { return f.guests[0].GetMemberCount() == 3; }, std::chrono::seconds(2)));

    if (lost == Lost::Earlier) {
        deaf->game_only = true;
        deaf->until_ms = Deaf::Now() + 60'000;
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, f.guests[1].GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, f.guests[0].GetFakeIpAddress(), 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.data.assign(GameBytes.begin(), GameBytes.end());
        f.guests[1].SendProxyPacket(packet);
        REQUIRE(WaitFor([&] { return deaf->dropped.load() > 0; }, std::chrono::seconds(2)));
    }
    const auto began = std::chrono::steady_clock::now();
    deaf->until_ms = Deaf::Now() + (lost == Lost::Never ? 60'000 : 100);
    f.room.Destroy();
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::milliseconds(1500));
    for (std::size_t i = lost == Lost::Never ? 1 : 0; i < Guests; ++i) {
        CAPTURE(i);
        CHECK(WaitFor([&] { return !f.guests[i].IsConnected(); }, std::chrono::seconds(2)));
        CHECK(f.guests[i].GetLastError() == Error::RoomClosed);
    }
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

namespace {

/// What a member's code-room handler saw: the frame type, its body, and whether the member was already admitted.
struct Received {
    std::uint8_t type;
    std::vector<std::uint8_t> body;
    bool admitted;
};

class Inbox {
public:
    void Install(Network::RoomMember& member) {
        member.SetNextCodeRoomHooks([this, &member](std::uint8_t type, std::span<const std::uint8_t> body) {
            std::lock_guard lock{mutex};
            frames.push_back({type, {body.begin(), body.end()}, Admitted(member)});
        }, {});
    }
    std::vector<Received> Frames() {
        std::lock_guard lock{mutex};
        return frames;
    }

private:
    std::mutex mutex;
    std::vector<Received> frames;
};

std::vector<std::uint8_t> Concat(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
    std::vector<std::uint8_t> out(a.begin(), a.end());
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

} // namespace

TEST_CASE("Code room relays a pair frame under the sender's own member ID", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    CHECK(f.gate->HasLink());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::array<Inbox, 2> inboxes;
    std::array<std::uint64_t, 2> seats{};
    for (std::size_t i = 0; i < 2; ++i) {
        inboxes[i].Install(f.guests[i]);
        seats[i] = f.gate->Grant(f.GuestPort(i));
        f.JoinGuest(i, "Eden", ProverFor(seats[i]));
    }
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));

    // Dropped by the room: an unknown member, the sender itself, an empty and an oversized frame.
    const std::array<std::uint8_t, 3> payload{1, 2, 3};
    const auto unknown = MemberId(999);
    const auto self = MemberId(seats[1]);
    f.guests[1].SendCodeRoomRelay(unknown, payload);
    f.guests[1].SendCodeRoomRelay(self, payload);
    f.guests[1].SendCodeRoomRelay(MemberId(seats[0]), {});
    f.guests[1].SendCodeRoomRelay(MemberId(seats[0]),
                                  std::vector<std::uint8_t>(Network::CodeRoomRelayMax + 1, 0x42));
    // Delivered, with the sender's ID in place of the destination's.
    const std::array<std::uint8_t, 2> marker{7, 9};
    f.guests[1].SendCodeRoomRelay(MemberId(seats[0]), marker);
    REQUIRE(WaitFor([&] { return !inboxes[0].Frames().empty(); }, std::chrono::seconds(5)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto frames = inboxes[0].Frames();
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].type == 0x1b);
    CHECK(frames[0].body == Concat(MemberId(seats[1]), marker));
    CHECK(inboxes[1].Frames().empty());
    CHECK(f.gate->RelayRequests() == 3); // the empty and oversized frames never left the sender
}

TEST_CASE("Code room hands a member's own control frame to the gate under its seat", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::array<std::uint64_t, 2> seats{};
    for (std::size_t i = 0; i < 2; ++i) {
        seats[i] = f.gate->Grant(f.GuestPort(i));
        f.JoinGuest(i, "Eden", ProverFor(seats[i]));
    }
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));

    // Not queued: the creator holds no seat control, and an empty or oversized frame never leaves a member.
    const std::array<std::uint8_t, 3> key{5, 6, 7};
    CHECK_FALSE(f.creator.SendCodeRoomControl(key));
    CHECK_FALSE(f.guests[0].SendCodeRoomControl({}));
    CHECK_FALSE(f.guests[0].SendCodeRoomControl(std::vector<std::uint8_t>(Network::CodeRoomRelayMax + 1, 1)));
    // Each member's frame reaches the gate once, under that member's own seat.
    CHECK(f.guests[1].SendCodeRoomControl(key));
    CHECK(f.guests[0].SendCodeRoomControl(key));
    REQUIRE(WaitFor([&] { return f.gate->ControlsFrom().size() == 2; }, std::chrono::seconds(5)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto got = f.gate->ControlsFrom();
    REQUIRE(got.size() == 2);
    // Two members' connections carry no order between them: one frame under each seat.
    std::sort(got.begin(), got.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    auto expected = seats;
    std::sort(expected.begin(), expected.end());
    CHECK(got[0].first == expected[0]);
    CHECK(got[1].first == expected[1]);
    for (const auto& entry : got) {
        CHECK(entry.second == std::vector<std::uint8_t>(key.begin(), key.end()));
    }
    // R732: admitted members sent on channel 1 and the room dropped nothing for arriving on the wrong channel.
    for (std::size_t i = 0; i < 2; ++i) {
        const auto counts = f.guests[i].CodeRoomControlCounts();
        CHECK(counts.on_control_channel);
        CHECK(counts.wrong_channel == 0);
        CHECK(counts.control_gap == 0);
    }
    CHECK(f.room.ControlWrongChannel() == 0);
}

TEST_CASE("Code room sends a member's control frames after its JoinSuccess", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    f.gate->SendControlOnJoin();
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    Inbox inbox;
    inbox.Install(f.guests[0]);
    const auto seat = f.gate->Grant(f.GuestPort(0));
    f.JoinGuest(0, "Eden", ProverFor(seat));
    REQUIRE(WaitFor([&] { return !inbox.Frames().empty(); }, std::chrono::seconds(5)));

    const auto frames = inbox.Frames();
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].type == 0x1a);
    CHECK(frames[0].body == std::vector<std::uint8_t>{0xEE, static_cast<std::uint8_t>(seat)});
    // Channel 1 may overtake the JoinSuccess on channel 0; a held frame is handed over only once admitted.
    CHECK(frames[0].admitted);
    const auto counts = f.guests[0].CodeRoomControlCounts();
    CHECK(counts.on_control_channel);
    CHECK(counts.wrong_channel == 0);
    CHECK(counts.control_gap == 0);
    CHECK(f.room.ControlWrongChannel() == 0);
    CHECK(f.gate->ControlSent() == std::vector<bool>{true});
    CHECK(f.gate->SeatKnown() == std::vector<bool>{true});
    f.creator.Leave();
    f.guests[0].Leave();
    f.room.Destroy();
    CHECK_FALSE(f.gate->HasLink());
    CHECK(f.gate->LinkChanges() == 2);
}

TEST_CASE("Code room pair router takes unicast messages and delivery reproduces them", "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::mutex mutex;
    std::vector<std::vector<std::uint8_t>> routed;
    std::vector<Network::ProxyPacket> received;
    f.guests[0].SetNextCodeRoomHooks({}, [&](std::span<const std::uint8_t> message) {
        std::lock_guard lock{mutex};
        routed.emplace_back(message.begin(), message.end());
        return message[16] == 0; // takes unicast; declines a broadcast, which then goes through the room
    });
    for (std::size_t i = 0; i < 2; ++i) {
        f.JoinGuest(i, "Eden", ProverFor(f.gate->Grant(f.GuestPort(i))));
    }
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));

    const auto handle = f.guests[1].BindOnProxyPacketReceived([&](const Network::ProxyPacket& packet) {
        std::lock_guard lock{mutex};
        received.push_back(packet);
    });

    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, f.guests[0].GetFakeIpAddress(), 7000};
    packet.remote_endpoint = {Network::Domain::INET, f.guests[1].GetFakeIpAddress(), 7001};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    packet.data = {0xDE, 0xAD, 0xBE, 0xEF};
    f.guests[0].SendProxyPacket(packet);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::vector<std::uint8_t> message;
    {
        std::lock_guard lock{mutex};
        REQUIRE(routed.size() == 1);
        CHECK(received.empty()); // the pair path took it; the room never saw it
        message = routed[0];
    }
    CHECK(message.size() == 21 + packet.data.size());
    CHECK(message[0] == 0x05);

    // Malformed or truncated messages are refused; the complete one arrives as if the room had sent it.
    CHECK_FALSE(f.guests[1].DeliverCodeRoomMessage(std::span{message}.first(message.size() - 1)));
    auto wrong_type = message;
    wrong_type[0] = 0x06;
    CHECK_FALSE(f.guests[1].DeliverCodeRoomMessage(wrong_type));
    CHECK(f.guests[1].DeliverCodeRoomMessage(message));
    {
        std::lock_guard lock{mutex};
        REQUIRE(received.size() == 1);
        CHECK(received[0].data == packet.data);
        CHECK(received[0].local_endpoint.portno == 7000);
        CHECK(received[0].remote_endpoint.ip == f.guests[1].GetFakeIpAddress());
        CHECK_FALSE(received[0].broadcast);
    }

    // R1002: a broadcast is offered to the router too (the pair engine splits it into addressed copies); one the
    // router declines goes through the room, once.
    packet.broadcast = true;
    f.guests[0].SendProxyPacket(packet);
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return received.size() == 2;
        },
        std::chrono::seconds(5)));
    {
        std::lock_guard lock{mutex};
        CHECK(routed.size() == 2);
        CHECK(received[1].broadcast);
    }
    f.guests[1].Unbind(handle);
}

namespace {
/// R1002: RoomMember::SendCodeRoomProxies where the member has it (false on the base, which has none).
template <typename Member>
bool SendProxyCopy(Member& member, std::span<const std::uint8_t> message) {
    const std::vector<std::uint8_t> copy(message.begin(), message.end());
    if constexpr (requires { member.SendCodeRoomProxies(std::span<const std::vector<std::uint8_t>>{&copy, 1}, 1); }) {
        return member.SendCodeRoomProxies(std::span<const std::vector<std::uint8_t>>{&copy, 1}, 1);
    }
    return false;
}
} // namespace

// R1002 C1: a guest's addressed copy of its broadcast needs no hub change. The room hands it to the one member at
// that room address, the creator (an ENet member too) included, and to nobody else; a flagged broadcast is no copy.
TEST_CASE("Code room hands an addressed broadcast copy to that one member, the creator too (R1002)",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::mutex mutex;
    std::vector<std::vector<std::uint8_t>> routed;
    f.guests[0].SetNextCodeRoomHooks({}, [&](std::span<const std::uint8_t> message) {
        std::lock_guard lock{mutex};
        routed.emplace_back(message.begin(), message.end());
        return true; // kept here: the test sends it as a copy
    });
    for (std::size_t i = 0; i < 2; ++i) {
        f.JoinGuest(i, "Eden", ProverFor(f.gate->Grant(f.GuestPort(i))));
    }
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));
    std::array<std::vector<Network::ProxyPacket>, 3> received; // creator, guest 0, guest 1
    std::array<Network::RoomMember*, 3> members{&f.creator, &f.guests[0], &f.guests[1]};
    std::vector<decltype(f.creator.BindOnProxyPacketReceived({}))> handles;
    for (std::size_t i = 0; i < members.size(); ++i) {
        handles.push_back(members[i]->BindOnProxyPacketReceived([&, i](const Network::ProxyPacket& packet) {
            std::lock_guard lock{mutex};
            received[i].push_back(packet);
        }));
    }
    // The game's broadcast as guest 0 would send it, addressed to the creator with the flag clear (taken by the
    // router, so only the bytes are kept).
    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, f.guests[0].GetFakeIpAddress(), 7000};
    packet.remote_endpoint = {Network::Domain::INET, f.creator.GetFakeIpAddress(), 7000};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    packet.data = {0xB1, 0x05};
    f.guests[0].SendProxyPacket(packet);
    std::vector<std::uint8_t> to_creator;
    {
        std::lock_guard lock{mutex};
        REQUIRE(routed.size() == 1);
        to_creator = routed[0];
    }
    auto to_guest = to_creator;
    const auto guest_ip = f.guests[1].GetFakeIpAddress();
    std::copy(guest_ip.begin(), guest_ip.end(), to_guest.begin() + 9);
    auto flagged = to_creator;
    flagged[16] = 1;

    REQUIRE(SendProxyCopy(f.guests[0], to_creator));
    REQUIRE(SendProxyCopy(f.guests[0], to_guest));
    CHECK_FALSE(SendProxyCopy(f.guests[0], flagged));
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return received[0].size() == 1 && received[2].size() == 1;
        },
        std::chrono::seconds(5)));
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // a second copy anywhere gets 200 ms to show
    {
        std::lock_guard lock{mutex};
        CHECK(received[0].size() == 1);
        CHECK(received[1].empty());
        CHECK(received[2].size() == 1);
        for (const std::size_t i : {std::size_t{0}, std::size_t{2}}) {
            CHECK(received[i][0].data == packet.data);
            CHECK(received[i][0].local_endpoint.ip == f.guests[0].GetFakeIpAddress()); // the game sees its source
            CHECK_FALSE(received[i][0].broadcast);
        }
    }
    for (std::size_t i = 0; i < members.size(); ++i) {
        members[i]->Unbind(handles[i]);
    }
}
TEST_CASE("Code room moderation publishes the surviving roster outside the member lock", "[network][room][p2p]") {
    for (const auto action : {Network::IdModKick, Network::IdModBan}) {
        Fixture f;
        REQUIRE(f.initialised);
        f.gate->SendControlOnJoin();
        const auto port = f.Create(4);
        REQUIRE(port.has_value());
        f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
        REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
        const auto seat = f.gate->Grant(f.GuestPort(0));
        f.JoinGuest(0, "First", ProverFor(seat));
        f.JoinGuest(1, "Other", ProverFor(f.gate->Grant(f.GuestPort(1))));
        REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));
        f.creator.SendModerationRequest(action, "First");
        REQUIRE(WaitFor([&] { return f.gate->ReleaseMaps() == 1; }, std::chrono::seconds(5)));
        CHECK(f.gate->Released() == std::vector<std::uint64_t>{seat});
        CHECK(Admitted(f.guests[1]));
        if (action == Network::IdModKick) {
            REQUIRE(WaitFor([&] { return !f.guests[0].IsConnected(); }, std::chrono::seconds(5)));
            // Join tears down the previous loop internally. Its cleanup must not remove the next hooks.
            Inbox replacement;
            replacement.Install(f.guests[0]);
            const auto next = f.gate->Grant(f.GuestPort(0));
            f.JoinGuest(0, "Again", ProverFor(next));
            REQUIRE(WaitFor([&] { return !replacement.Frames().empty(); }, std::chrono::seconds(5)));
            CHECK(replacement.Frames().front().body ==
                  std::vector<std::uint8_t>{0xEE, static_cast<std::uint8_t>(next)});
            f.guests[0].Leave();
        }
    }
}

TEST_CASE("A rejected code-room relay ends the visit before the next sequence", "[network][room][p2p]") {
    std::atomic<bool> rejected{false};
    std::atomic<bool> bypass{false};
    Fixture f;
    REQUIRE(f.initialised);
    f.gate->SendControlOnJoin();
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    auto& guest = f.guests[0];
    // The network thread cannot drain while it is in this callback.
    guest.SetNextCodeRoomHooks([&](std::uint8_t, std::span<const std::uint8_t>) {
        const auto target = MemberId(42);
        const std::array<std::uint8_t, 1> frame{1};
        for (int i = 0; i < 256; ++i) {
            if (!guest.SendCodeRoomRelay(target, frame)) {
                bypass = guest.SendCodeRoomRelay(target, frame);
                rejected = true;
                break;
            }
        }
    }, {});
    f.JoinGuest(0, "First", ProverFor(f.gate->Grant(f.GuestPort(0))));
    REQUIRE(WaitFor([&] { return rejected.load() && !guest.IsConnected(); }, std::chrono::seconds(5)));
    CHECK_FALSE(bypass.load());
    CHECK(f.gate->RelayRequests() == 0);
}

TEST_CASE("Code room grants a just released address to nobody else before the pool passed it (R748)",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    f.JoinGuest(0, "First", ProverFor(f.gate->Grant(f.GuestPort(0))));
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]); }, std::chrono::seconds(5)));
    const auto released = f.guests[0].GetFakeIpAddress();
    CHECK(released == Network::IPv4Address{192, 168, 1, 2});

    // A preference for any other free address is granted as before (and does not move the pool's cursor).
    const Network::IPv4Address chosen{192, 168, 1, 9};
    f.guests[1].SetCodeRoomProver(ProverFor(f.gate->Grant(f.GuestPort(1))));
    f.guests[1].Join("Second", Loopback, *port, f.GuestPort(1), chosen, "");
    REQUIRE(WaitFor([&] { return Admitted(f.guests[1]); }, std::chrono::seconds(5)));
    CHECK(f.guests[1].GetFakeIpAddress() == chosen);

    f.guests[0].Leave();
    REQUIRE(WaitFor([&] { return f.room.GetRoomMemberList().size() == 2; }, std::chrono::seconds(5)));

    // A newcomer asking for the address that was just released gets the next pool address, not a refusal.
    f.guests[2].SetCodeRoomProver(ProverFor(f.gate->Grant(f.GuestPort(2))));
    f.guests[2].Join("Third", Loopback, *port, f.GuestPort(2), released, "");
    REQUIRE(WaitFor([&] { return Admitted(f.guests[2]); }, std::chrono::seconds(5)));
    CHECK(f.guests[2].GetFakeIpAddress() != released);
    CHECK(f.guests[2].GetFakeIpAddress() == Network::IPv4Address{192, 168, 1, 3});
    CHECK_FALSE(f.guests[2].GetJoinRefusal().has_value());
}

namespace {

ENetAddress LoopbackTo(std::uint16_t port) {
    ENetAddress address{};
    enet_address_set_host(&address, "127.0.0.1");
    address.port = port;
    return address;
}

void SendRaw(ENetPeer* peer, std::uint8_t channel, std::vector<std::uint8_t> bytes) {
    ENetPacket* packet = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
    if (packet != nullptr && enet_peer_send(peer, channel, packet) != 0) {
        enet_packet_destroy(packet);
    }
}

} // namespace

TEST_CASE("Room verifies the complete SH1 Join trailer with its original signed fields",
          "[network][room][sh1]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    const auto seat = f.gate->Grant(f.GuestPort(0));
    const auto bind = LoopbackTo(f.GuestPort(0));
    std::unique_ptr<ENetHost, decltype(&enet_host_destroy)> host{
        enet_host_create(&bind, 1, Network::CodeRoomChannels, 0, 0), &enet_host_destroy};
    REQUIRE(host != nullptr);
    const auto to = LoopbackTo(*port);
    auto* peer = enet_host_connect(host.get(), &to, Network::CodeRoomChannels, 0);
    REQUIRE(peer != nullptr);

    enum class Shape { Authentic, ModifiedReport, InvalidToken, ShortReport };
    const auto shape = GENERATE(Shape::Authentic, Shape::ModifiedReport, Shape::InvalidToken, Shape::ShortReport);
    bool success = false, refused = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!success && !refused && std::chrono::steady_clock::now() < deadline) {
        ENetEvent event{};
        if (enet_host_service(host.get(), &event, 20) <= 0 || event.type != ENET_EVENT_TYPE_RECEIVE) {
            continue;
        }
        std::unique_ptr<ENetPacket, decltype(&enet_packet_destroy)> packet{event.packet, &enet_packet_destroy};
        if (packet->dataLength == 0) {
            continue;
        }
        switch (packet->data[0]) {
        case Network::IdJoinChallenge: {
            CodeRoomChallenge challenge{};
            REQUIRE(packet->dataLength == 1 + challenge.size());
            std::copy_n(packet->data + 1, challenge.size(), challenge.begin());
            const std::vector<std::uint8_t> prefix{
                0, 0, 0, 5, 'G', 'u', 'e', 's', 't',
                Network::NoPreferredIP[0], Network::NoPreferredIP[1],
                Network::NoPreferredIP[2], Network::NoPreferredIP[3],
                0, 0, 0, static_cast<std::uint8_t>(Network::network_version)};
            std::array<std::uint8_t, 38> report{};
            report.fill(0x5A);
            auto fields = prefix;
            fields.insert(fields.end(), report.begin(), report.end());
            const auto proof = ProofFor(seat, challenge, fields);
            std::vector<std::uint8_t> join{Network::IdJoinRequest};
            join.insert(join.end(), prefix.begin(), prefix.end());
            join.insert(join.end(), {0, 0, 0, 64});
            constexpr char Hex[] = "0123456789abcdef";
            for (const auto byte : proof) {
                join.push_back(Hex[byte >> 4]);
                join.push_back(Hex[byte & 0xF]);
            }
            join.insert(join.end(), {0, 0, 0, 0}); // empty token
            if (shape == Shape::InvalidToken) {
                join.back() = 0xFF; // claims bytes beyond the packet
            }
            if (shape == Shape::ModifiedReport) {
                report.back() ^= 1;
            }
            const auto end = shape == Shape::ShortReport ? report.end() - 1 : report.end();
            join.insert(join.end(), report.begin(), end);
            SendRaw(peer, Network::RoomChannel, std::move(join));
            break;
        }
        case Network::IdJoinSuccess:
            success = true;
            break;
        case Network::IdWrongPassword:
            refused = true;
            break;
        default:
            break;
        }
    }
    CHECK(success == (shape == Shape::Authentic));
    CHECK(refused == (shape != Shape::Authentic));
}

TEST_CASE("A room member signs and appends its report once for the Join", "[network][room][sh1]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));

    Network::CodeRoomLocalReport report{};
    report.fill(0x5A);
    auto& guest = f.guests[0];
    const auto seat = f.gate->Grant(f.GuestPort(0));
    guest.SetCodeRoomProver(ProverFor(seat), report);
    guest.Join("Guest", Loopback, *port, f.GuestPort(0), Network::NoPreferredIP, "");
    REQUIRE(WaitFor([&] { return Admitted(guest); }, std::chrono::seconds(5)));
    const auto fields = f.gate->LastFields();
    REQUIRE(fields.size() == 17 + report.size());
    CHECK(std::equal(report.begin(), report.end(), fields.end() - report.size()));
    guest.Leave();
    REQUIRE(WaitFor([&] { return f.gate->Released().size() == 1; }, std::chrono::seconds(2)));

    // A later visit that offers no report uses precisely the old Join prefix.
    f.JoinGuest(0, "Guest", ProverFor(f.gate->Grant(f.GuestPort(0))));
    REQUIRE(WaitFor([&] { return Admitted(guest); }, std::chrono::seconds(5)));
    CHECK(f.gate->LastFields().size() == 17);
}

TEST_CASE("Code room refuses a one-channel peer at admission with the wrong-version reply (R763)",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    (void)f.gate->Grant(f.GuestPort(0)); // the tuple is authorized: only the channel count refuses it
    const auto bind = LoopbackTo(f.GuestPort(0));
    ENetHost* host = enet_host_create(&bind, 1, 1, 0, 0);
    REQUIRE(host != nullptr);
    const auto to = LoopbackTo(*port);
    REQUIRE(enet_host_connect(host, &to, 1, 0) != nullptr);
    bool connected = false, mismatch = false, challenged = false, disconnected = false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!disconnected && std::chrono::steady_clock::now() < until) {
        ENetEvent event{};
        if (enet_host_service(host, &event, 20) <= 0) {
            continue;
        }
        if (event.type == ENET_EVENT_TYPE_CONNECT) {
            connected = true;
        } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            mismatch = mismatch || event.packet->data[0] == Network::IdVersionMismatch;
            challenged = challenged || event.packet->data[0] == Network::IdJoinChallenge;
            enet_packet_destroy(event.packet);
        } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            disconnected = true;
        }
    }
    enet_host_destroy(host);
    CHECK(connected);
    CHECK(mismatch);
    CHECK_FALSE(challenged); // refused before any challenge or greeting
    CHECK(disconnected);
    CHECK(f.gate->VerifyCalls() == 0);
}

TEST_CASE("Room member publishes only complete rosters within the connection limit", "[network][room][r1-roster]") {
    std::atomic<unsigned> published{0};
    std::atomic<bool> complete{false};
    Fixture f;
    REQUIRE(f.initialised);
    const auto bind = LoopbackTo(0);
    std::unique_ptr<ENetHost, decltype(&enet_host_destroy)> server{
        enet_host_create(&bind, 1, Network::CodeRoomChannels, 0, 0), &enet_host_destroy};
    REQUIRE(server != nullptr);
    REQUIRE(server->address.port != 0);

    // Deliver all three on the same ordered channel. The final valid roster is the receive barrier.
    const auto roster = [](std::uint32_t count, const std::string& name) {
        Network::Packet packet;
        const Network::RoomInformation info{};
        packet.Write(static_cast<std::uint8_t>(Network::IdRoomInformation));
        packet.Write(name);
        packet.Write(info.description);
        packet.Write(info.member_slots);
        packet.Write(info.port);
        packet.Write(info.preferred_game.name);
        packet.Write(info.host_username);
        packet.Write(count);
        const Network::RoomMember::MemberInformation row{};
        for (std::uint32_t i = 0; i < count; ++i) {
            packet.Write(row.nickname);
            packet.Write(row.fake_ip);
            packet.Write(row.game_info.name);
            packet.Write(row.game_info.id);
            packet.Write(row.game_info.version);
            packet.Write(row.username);
            packet.Write(row.display_name);
            packet.Write(row.avatar_url);
        }
        const auto* data = static_cast<const std::uint8_t*>(packet.GetData());
        return std::vector<std::uint8_t>(data, data + packet.GetDataSize());
    };
    auto& guest = f.guests.front();
    const auto observer = guest.BindOnRoomInformationChanged([&](const Network::RoomInformation& info) {
        ++published;
        if (info.name == "complete") {
            complete = true;
        }
    });
    std::jthread sender([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            ENetEvent event{};
            if (enet_host_service(server.get(), &event, 10) <= 0) {
                continue;
            }
            if (event.type == ENET_EVENT_TYPE_CONNECT) {
                SendRaw(event.peer, Network::RoomChannel, roster(Network::MaxConcurrentConnections + 1, "over"));
                auto partial = roster(2, "partial");
                partial.pop_back(); // truncated final field of the second member
                SendRaw(event.peer, Network::RoomChannel, partial);
                SendRaw(event.peer, Network::RoomChannel, roster(Network::MaxConcurrentConnections, "complete"));
                enet_host_flush(server.get());
            } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                enet_packet_destroy(event.packet);
            }
        }
    });
    guest.Join("Guest", Loopback, server->address.port, 0, Network::NoPreferredIP, "");
    const bool received = WaitFor([&] { return complete.load(); }, std::chrono::seconds(5));
    const auto count = guest.GetMemberCount();
    guest.Leave();
    guest.Unbind(observer);
    REQUIRE(received);
    CHECK(published.load() == 1);
    CHECK(count == Network::MaxConcurrentConnections);
}

TEST_CASE("Code room member frees its held early control when its admission fails (R734 item 5)",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    // A stand-in room on two channels: three control frames on channel 1 before any Join result, then a refusal.
    ENetHost* server = nullptr;
    std::uint16_t port = 0;
    for (std::uint16_t candidate = 48100; candidate < 48160 && server == nullptr; candidate += 3) {
        const auto bind = LoopbackTo(candidate);
        server = enet_host_create(&bind, 2, 2, 0, 0);
        port = candidate;
    }
    REQUIRE(server != nullptr);
    std::atomic<bool> refused_sent{false};
    std::unique_ptr<ENetHost, decltype(&enet_host_destroy)> owner{server, &enet_host_destroy};
    std::jthread room_thread([&](std::stop_token stop) {
        ENetPeer* member = nullptr;
        std::optional<std::chrono::steady_clock::time_point> refuse_at;
        while (!stop.stop_requested()) {
            ENetEvent event{};
            if (enet_host_service(server, &event, 10) > 0) {
                if (event.type == ENET_EVENT_TYPE_CONNECT && member == nullptr) {
                    member = event.peer;
                    for (std::uint8_t i = 0; i < 3; ++i) {
                        SendRaw(member, Network::ControlChannel,
                                {static_cast<std::uint8_t>(Network::IdCodeRoomControl), 'E', 'D', 'M', 'I', 1, 9, i});
                    }
                    enet_host_flush(server);
                    refuse_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
                } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                    enet_packet_destroy(event.packet);
                }
            }
            if (refuse_at && !refused_sent.load() && std::chrono::steady_clock::now() >= *refuse_at) {
                SendRaw(member, Network::RoomChannel, {static_cast<std::uint8_t>(Network::IdWrongPassword)});
                enet_host_flush(server);
                refused_sent = true;
            }
        }
    });
    Inbox inbox;
    Network::RoomMember member;
    inbox.Install(member);
    member.SetCodeRoomProver(ProverFor(1));
    member.Join("Holder", Loopback, port, 0, Network::NoPreferredIP, "");
    REQUIRE(WaitFor([&] { return member.CodeRoomControlCounts().early_held_max == 3; }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return member.GetJoinRefusal() == Error::WrongPassword; }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return member.CodeRoomControlCounts().early_held == 0; }, std::chrono::seconds(5)));
    CHECK(inbox.Frames().empty()); // nothing held was ever handed over without admission
    CHECK(member.CodeRoomControlCounts().control_gap == 0);
    member.Leave();
    room_thread.request_stop();
    room_thread.join();
}

TEST_CASE("Code room member caps its early control by the granted capacity (R744: 3/5/9 for 2/4/8 seats)",
          "[network][room][p2p]") {
    Inbox inbox;
    Fixture f;
    REQUIRE(f.initialised);
    // A stand-in room on two channels that sends `frames` control frames on channel 1 and never a Join result.
    const auto visit = [&](std::uint32_t capacity, std::uint8_t frames, bool returning = false) {
        ENetHost* server = nullptr;
        std::uint16_t port = 0;
        for (std::uint16_t candidate = 48170; candidate < 48230 && server == nullptr; candidate += 3) {
            const auto bind = LoopbackTo(candidate);
            server = enet_host_create(&bind, 2, 2, 0, 0);
            port = candidate;
        }
        REQUIRE(server != nullptr);
        std::unique_ptr<ENetHost, decltype(&enet_host_destroy)> owner{server, &enet_host_destroy};
        std::jthread room_thread([&](std::stop_token stop) {
            ENetPeer* member = nullptr;
            while (!stop.stop_requested()) {
                ENetEvent event{};
                if (enet_host_service(server, &event, 10) <= 0) {
                    continue;
                }
                if (event.type == ENET_EVENT_TYPE_CONNECT && member == nullptr) {
                    member = event.peer;
                    for (std::uint8_t i = 0; i < frames; ++i) {
                        SendRaw(member, Network::ControlChannel,
                                {static_cast<std::uint8_t>(Network::IdCodeRoomControl), 'E', 'D', 'M', 'I', 1, 9, i});
                    }
                    enet_host_flush(server);
                } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                    enet_packet_destroy(event.packet);
                }
            }
        });
        auto pending = returning ? f.guests[0].PrepareNext(true) : std::make_shared<Network::RoomMember>();
        REQUIRE(pending != nullptr);
        auto& member = *pending;
        inbox.Install(member);
        member.SetCodeRoomProver(ProverFor(1));
        if (!returning && capacity != 0) {
            member.SetCodeRoomCapacity(capacity);
        }
        member.Join("Holder", Loopback, port, 0, Network::NoPreferredIP, "");
        const auto limit = Network::EarlyControlFramesFor(capacity);
        REQUIRE(WaitFor([&] { return member.CodeRoomControlCounts().early_limit == limit; },
                        std::chrono::seconds(5)));
        if (frames > limit) {
            // One over the granted cap ends the visit (control_gap) and frees what was held.
            REQUIRE(WaitFor([&] { return member.CodeRoomControlCounts().control_gap == 1; }, std::chrono::seconds(5)));
            REQUIRE(WaitFor([&] { return !member.IsConnected(); }, std::chrono::seconds(5)));
            CHECK(member.CodeRoomControlCounts().early_held == 0);
            CHECK(member.CodeRoomControlCounts().early_held_max == limit);
        } else {
            REQUIRE(WaitFor([&] { return member.CodeRoomControlCounts().early_held == frames; },
                            std::chrono::seconds(5)));
            CHECK(member.CodeRoomControlCounts().control_gap == 0);
        }
        CHECK(inbox.Frames().empty()); // never handed over without admission
        if (returning) {
            f.guests[0].AbortNext();
            CHECK(Admitted(f.guests[0]));
        } else {
            member.Leave();
        }
        room_thread.request_stop();
        room_thread.join();
    };
    SECTION("a returning shadow inherits the two-seat grant and rejects the fourth frame") {
        const auto original = f.Create(2);
        REQUIRE(original.has_value());
        f.creator.Join("Eden", Loopback, *original, 0, Network::NoPreferredIP, CreatorPassword);
        REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
        f.guests[0].SetCodeRoomCapacity(2);
        f.JoinGuest(0, "Guest", ProverFor(f.gate->Grant(f.GuestPort(0))));
        REQUIRE(WaitFor([&] { return Admitted(f.guests[0]); }, std::chrono::seconds(5)));
        visit(2, 4, true);
    }
    SECTION("two seats hold three and end on the fourth") {
        visit(2, 4);
    }
    SECTION("four seats hold five and end on the sixth") {
        visit(4, 6);
    }
    SECTION("eight seats hold the same burst of four") {
        visit(8, 4);
    }
    SECTION("an unknown capacity keeps the largest cap") {
        visit(0, 4);
    }
}

TEST_CASE("Code room address reuse: late traffic for a member that left reaches nobody, and datagrams are bound to "
          "their sender (R734)",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::array<std::uint64_t, 2> seats{};
    for (std::size_t i = 0; i < 2; ++i) {
        seats[i] = f.gate->Grant(f.GuestPort(i));
        f.JoinGuest(i, i == 0 ? "Leaver" : "Stayer", ProverFor(seats[i]));
    }
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));
    auto& stays = f.guests[1];
    const auto old_address = f.guests[0].GetFakeIpAddress();
    f.guests[0].Leave();
    REQUIRE(WaitFor([&] { return f.room.GetRoomMemberList().size() == 2; }, std::chrono::seconds(5)));

    // The replacement asks for the old holder's address and gets another one (R748); its receivers count all.
    auto& replacement = f.guests[2];
    Inbox inbox;
    inbox.Install(replacement);
    const auto new_seat = f.gate->Grant(f.GuestPort(2));
    replacement.SetCodeRoomProver(ProverFor(new_seat));
    replacement.Join("Newcomer", Loopback, *port, f.GuestPort(2), old_address, "");
    REQUIRE(WaitFor([&] { return Admitted(replacement); }, std::chrono::seconds(5)));
    REQUIRE(replacement.GetFakeIpAddress() != old_address);
    std::mutex mutex;
    std::vector<Network::ProxyPacket> to_new;
    std::vector<Network::ProxyPacket> to_creator;
    std::vector<Network::LDNPacket> ldn_new;
    std::vector<Network::LDNPacket> ldn_creator;
    const auto h1 = replacement.BindOnProxyPacketReceived([&](const Network::ProxyPacket& p) {
        std::lock_guard lock{mutex};
        to_new.push_back(p);
    });
    const auto h2 = f.creator.BindOnProxyPacketReceived([&](const Network::ProxyPacket& p) {
        std::lock_guard lock{mutex};
        to_creator.push_back(p);
    });
    const auto h3 = replacement.BindOnLdnPacketReceived([&](const Network::LDNPacket& p) {
        std::lock_guard lock{mutex};
        ldn_new.push_back(p);
    });
    const auto h4 = f.creator.BindOnLdnPacketReceived([&](const Network::LDNPacket& p) {
        std::lock_guard lock{mutex};
        ldn_creator.push_back(p);
    });

    const auto proxy = [&](const Network::IPv4Address& from, const Network::IPv4Address& to, std::uint8_t tag) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, from, 7000};
        packet.remote_endpoint = {Network::Domain::INET, to, 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        packet.data = {tag};
        stays.SendProxyPacket(packet);
    };
    const auto ldn = [&](const Network::IPv4Address& from, const Network::IPv4Address& to, std::uint8_t tag) {
        Network::LDNPacket packet{};
        packet.type = Network::LDNPacketType::Scan;
        packet.local_ip = from;
        packet.remote_ip = to;
        packet.broadcast = false;
        packet.data = {tag};
        stays.SendLdnPacket(packet);
    };
    const auto own = stays.GetFakeIpAddress();
    const auto creator_address = f.creator.GetFakeIpAddress();
    // Game datagram and LDN frame classes: late traffic addressed to the old holder reaches nobody.
    proxy(own, old_address, 1);
    ldn(own, old_address, 1);
    // Sent "by" another member: a claimed source that is not the sender's own address is dropped and counted.
    proxy(replacement.GetFakeIpAddress(), creator_address, 2);
    ldn(replacement.GetFakeIpAddress(), creator_address, 2);
    proxy(old_address, creator_address, 3);
    ldn(old_address, creator_address, 3);
    // Pair (relay) class: a frame for the old holder's member ID reaches nobody.
    const std::array<std::uint8_t, 2> marker{7, 9};
    stays.SendCodeRoomRelay(MemberId(seats[0]), marker);
    // The control: the sender's own traffic to the replacement arrives, attributed to the sender.
    proxy(own, replacement.GetFakeIpAddress(), 4);
    ldn(own, replacement.GetFakeIpAddress(), 4);
    REQUIRE(WaitFor([&] {
        std::lock_guard lock{mutex};
        return !to_new.empty() && !ldn_new.empty();
    }, std::chrono::seconds(5)));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    replacement.Unbind(h1);
    f.creator.Unbind(h2);
    replacement.Unbind(h3);
    f.creator.Unbind(h4);
    std::lock_guard lock{mutex};
    REQUIRE(to_new.size() == 1);
    CHECK(to_new[0].data == std::vector<std::uint8_t>{4});
    CHECK(to_new[0].local_endpoint.ip == own);
    REQUIRE(ldn_new.size() == 1);
    CHECK(ldn_new[0].data == std::vector<std::uint8_t>{4});
    CHECK(ldn_new[0].local_ip == own);
    CHECK(to_creator.empty());
    CHECK(ldn_creator.empty());
    CHECK(inbox.Frames().empty());
    CHECK(f.room.SourceMismatches() == 4);
}

TEST_CASE("Room drops a game or LDN datagram one byte short of its routing header and routes an exactly complete one",
          "[network][room][p2p]") {
    // The length check is shared by every room; a stock room lets a raw ENet peer send without a Join, so the
    // exact byte counts can be driven directly (17 B proxy header, 11 B LDN header).
    Fixture f;
    REQUIRE(f.initialised);
    std::uint16_t port = 0;
    for (std::uint16_t candidate = 48200; candidate < 48260 && port == 0; candidate += 3) {
        if (f.room.Create("Plain room", "", "", candidate, "", 4, "Eden")) {
            port = candidate;
        }
    }
    REQUIRE(port != 0);
    auto& receiver = f.guests[0];
    std::mutex mutex;
    std::vector<Network::ProxyPacket> proxies;
    std::vector<Network::LDNPacket> ldns;
    const auto h1 = receiver.BindOnProxyPacketReceived([&](const Network::ProxyPacket& p) {
        std::lock_guard lock{mutex};
        proxies.push_back(p);
    });
    const auto h2 = receiver.BindOnLdnPacketReceived([&](const Network::LDNPacket& p) {
        std::lock_guard lock{mutex};
        ldns.push_back(p);
    });
    receiver.Join("Receiver", Loopback, port, 0, Network::NoPreferredIP, "");
    REQUIRE(WaitFor([&] { return receiver.IsConnected() && f.room.GetRoomMemberList().size() == 1; },
                    std::chrono::seconds(5)));

    const auto bind = LoopbackTo(static_cast<std::uint16_t>(port + 2));
    ENetHost* host = enet_host_create(&bind, 1, Network::CodeRoomChannels, 0, 0);
    REQUIRE(host != nullptr);
    const auto to = LoopbackTo(port);
    ENetPeer* peer = enet_host_connect(host, &to, Network::CodeRoomChannels, 0);
    REQUIRE(peer != nullptr);
    bool connected = false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!connected && std::chrono::steady_clock::now() < until) {
        ENetEvent event{};
        if (enet_host_service(host, &event, 20) > 0 && event.type == ENET_EVENT_TYPE_CONNECT) {
            connected = true;
        }
    }
    REQUIRE(connected);
    // Proxy: type, domain, address, port, domain, address, port, protocol, broadcast. LDN: type, kind, two
    // addresses, broadcast. The broadcast flag is the last header byte, so the short forms end just before it. A
    // complete datagram follows its header with the payload's 4-byte count, here zero (no data).
    constexpr std::size_t ProxyHeader = 17;
    constexpr std::size_t LdnHeader = 11;
    std::vector<std::uint8_t> proxy{static_cast<std::uint8_t>(Network::IdProxyPacket), 0, 10, 13, 0, 9, 0x1B, 0x58,
                                    0, 10, 13, 0, 8, 0x1B, 0x59, 1, 1, 0, 0, 0, 0};
    std::vector<std::uint8_t> ldn{static_cast<std::uint8_t>(Network::IdLdnPacket), 1, 10, 13, 0, 9, 10, 13, 0, 8, 1,
                                  0, 0, 0, 0};
    REQUIRE(proxy.size() == ProxyHeader + 4);
    REQUIRE(ldn.size() == LdnHeader + 4);
    SendRaw(peer, Network::RoomChannel, {proxy.begin(), proxy.begin() + ProxyHeader - 1});
    SendRaw(peer, Network::RoomChannel, {ldn.begin(), ldn.begin() + LdnHeader - 1});
    SendRaw(peer, Network::RoomChannel, proxy);
    SendRaw(peer, Network::RoomChannel, ldn);
    enet_host_flush(host);
    const auto received = [&] {
        std::lock_guard lock{mutex};
        return !proxies.empty() && !ldns.empty();
    };
    const auto served_until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!received() && std::chrono::steady_clock::now() < served_until) {
        ENetEvent event{};
        if (enet_host_service(host, &event, 20) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            enet_packet_destroy(event.packet);
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    enet_peer_disconnect_now(peer, 0);
    enet_host_destroy(host);
    receiver.Unbind(h1);
    receiver.Unbind(h2);
    std::lock_guard lock{mutex};
    REQUIRE(proxies.size() == 1); // only the complete header was routed
    CHECK(proxies[0].broadcast);
    CHECK(proxies[0].data.empty());
    REQUIRE(ldns.size() == 1);
    CHECK(ldns[0].broadcast);
    CHECK(ldns[0].data.empty());
}

TEST_CASE("A member's native LDN goodbye reaches the room before the Leave that follows it (R902)",
          "[network][room]") {
    // The frontends call SendLdnGoodbye right before Leave: the LDN layer's own Disconnect or Destroy goes out on the
    // still-open connection, and the Leave cannot drop it.
    Fixture f;
    REQUIRE(f.initialised);
    std::uint16_t port = 0;
    for (std::uint16_t candidate = 48260; candidate < 48320 && port == 0; candidate += 3) {
        if (f.room.Create("Plain room", "", "", candidate, "", 4, "Eden")) {
            port = candidate;
        }
    }
    REQUIRE(port != 0);
    auto& receiver = f.guests[0];
    auto& leaver = f.guests[1];
    std::mutex mutex;
    std::vector<Network::LDNPacket> seen;
    const auto handle = receiver.BindOnLdnPacketReceived([&](const Network::LDNPacket& p) {
        std::lock_guard lock{mutex};
        seen.push_back(p);
    });
    receiver.Join("Receiver", Loopback, port, 0, Network::NoPreferredIP, "");
    leaver.Join("Leaver", Loopback, port, 0, Network::NoPreferredIP, "");
    REQUIRE(WaitFor([&] { return receiver.IsConnected() && leaver.IsConnected() &&
                                 f.room.GetRoomMemberList().size() == 2; },
                    std::chrono::seconds(5)));
    std::atomic<int> said{0};
    const int owner = 0;
    Network::SetLdnGoodbye(&owner, [&](const std::function<void(const Network::LDNPacket&)>& to_room) {
        Network::LDNPacket goodbye{};
        goodbye.type = Network::LDNPacketType::Disconnect;
        goodbye.local_ip = leaver.GetFakeIpAddress();
        goodbye.remote_ip = receiver.GetFakeIpAddress();
        goodbye.broadcast = false;
        goodbye.data.assign(0x40, 0); // a NodeInfo's size
        to_room(goodbye);
        ++said;
    });
    leaver.SendLdnGoodbye();
    leaver.Leave();
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return !seen.empty();
        },
        std::chrono::seconds(5)));
    // A member no longer connected says nothing: no session state changes under a room that cannot carry it.
    leaver.SendLdnGoodbye();
    CHECK(said.load() == 1);
    Network::SetLdnGoodbye(&owner, {});
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    receiver.Unbind(handle);
    std::lock_guard lock{mutex};
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].type == Network::LDNPacketType::Disconnect);
    CHECK(seen[0].data.size() == 0x40u);
}

TEST_CASE("Code room leave notice: a kept carrier leaves the member list at once, carries control only and ends "
          "by its deadline",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));
    std::array<std::uint64_t, 2> seats{};
    for (std::size_t i = 0; i < 2; ++i) {
        seats[i] = f.gate->Grant(f.GuestPort(i));
        f.JoinGuest(i, i == 0 ? "Carrier" : "Ordinary", ProverFor(seats[i]));
    }
    REQUIRE(WaitFor([&] { return Admitted(f.guests[0]) && Admitted(f.guests[1]); }, std::chrono::seconds(5)));
    std::mutex mutex;
    std::vector<Network::ProxyPacket> to_creator;
    const auto handle = f.creator.BindOnProxyPacketReceived([&](const Network::ProxyPacket& p) {
        std::lock_guard lock{mutex};
        to_creator.push_back(p);
    });

    // The gate keeps a carrier: the member is gone at once, its seat is not released yet.
    REQUIRE(WaitFor([&] { return f.guests[0].GetMemberCount() == 3; }, std::chrono::seconds(2)));
    f.gate->KeepCarriers(true);
    REQUIRE(f.guests[0].SendCodeRoomControl(Network::CodeRoomLeaveNotice));
    REQUIRE(WaitFor([&] { return f.room.GetRoomMemberList().size() == 2; }, std::chrono::seconds(2)));
    const auto noticed = std::chrono::steady_clock::now();
    CHECK(f.gate->Departures() == std::vector<std::uint64_t>{seats[0]});
    CHECK(f.gate->Released().empty());
    // Its old connection carries control to the gate and nothing else (no game data reaches anyone).
    const std::array<std::uint8_t, 3> vote{1, 2, 3};
    REQUIRE(f.guests[0].SendCodeRoomControl(vote));
    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, f.guests[0].GetFakeIpAddress(), 7000};
    packet.remote_endpoint = {Network::Domain::INET, f.creator.GetFakeIpAddress(), 7001};
    packet.protocol = Network::Protocol::UDP;
    packet.data = {9};
    f.guests[0].SendProxyPacket(packet);
    REQUIRE(WaitFor([&] { return f.gate->ControlsFrom().size() == 1; }, std::chrono::seconds(2)));
    CHECK(f.gate->ControlsFrom()[0].first == seats[0]);
    CHECK(f.gate->ControlsFrom()[0].second == std::vector<std::uint8_t>(vote.begin(), vote.end()));
    // This fake leaver still listens on channel zero. Its old roster must not
    // receive the live room's update removing it.
    REQUIRE(WaitFor([&] { return f.guests[1].GetMemberCount() == 2; }, std::chrono::seconds(2)));
    CHECK(f.guests[0].GetMemberCount() == 3);
    // The deadline ends it (forced), and only then is the seat released, once.
    REQUIRE(WaitFor([&] { return f.gate->Released() == std::vector<std::uint64_t>{seats[0]}; },
                    std::chrono::seconds(7)));
    const auto lasted = std::chrono::steady_clock::now() - noticed;
    CHECK(lasted >= std::chrono::milliseconds(Network::DepartureCarrierMs - 200));
    CHECK(lasted < std::chrono::milliseconds(Network::DepartureCarrierMs + 1500));
    {
        std::lock_guard lock{mutex};
        CHECK(to_creator.empty());
    }

    // The gate keeps no carrier: an ordinary departure, released once.
    f.gate->KeepCarriers(false);
    REQUIRE(f.guests[1].SendCodeRoomControl(Network::CodeRoomLeaveNotice));
    REQUIRE(WaitFor([&] { return f.gate->Released().size() == 2; }, std::chrono::seconds(3)));
    CHECK(f.gate->Released()[1] == seats[1]);
    CHECK(f.room.GetRoomMemberList().size() == 1);
    f.creator.Unbind(handle);
}

TEST_CASE("Code room greets a returning member, takes its report before the Join and holds its address",
          "[network][room][p2p]") {
    Fixture f;
    REQUIRE(f.initialised);
    const auto port = f.Create(4);
    REQUIRE(port.has_value());
    const Network::IPv4Address held{192, 168, 1, 2};
    // Guest 0 returns from the predecessor: greeted with two frames, its address held for it alone.
    f.gate->Greet(f.GuestPort(0), {{'E', 'D', 'M', 'I', 1, 2}, {'E', 'D', 'M', 'I', 1, 4}});
    f.gate->Reserve(held, f.GuestPort(0));
    f.creator.Join("Eden", Loopback, *port, 0, Network::NoPreferredIP, CreatorPassword);
    REQUIRE(WaitFor([&] { return Admitted(f.creator); }, std::chrono::seconds(5)));

    // Nobody else gets the held address: asked for, it is a collision; picked by the room, it is skipped.
    f.guests[1].SetCodeRoomProver(ProverFor(f.gate->Grant(f.GuestPort(1))));
    f.guests[1].Join("Eden", Loopback, *port, f.GuestPort(1), held, "");
    REQUIRE(WaitFor([&] { return f.guests[1].GetState() == State::Idle; }, std::chrono::seconds(5)));
    CHECK(f.guests[1].GetJoinRefusal() == Error::IpCollision);
    f.JoinGuest(2, "Eden", ProverFor(f.gate->Grant(f.GuestPort(2))));
    REQUIRE(WaitFor([&] { return Admitted(f.guests[2]); }, std::chrono::seconds(5)));
    CHECK(f.guests[2].GetFakeIpAddress() == Network::IPv4Address{192, 168, 1, 3});

    // The returning member sees its greeting before it is admitted, reports, and only then answers the challenge.
    std::mutex frames_mutex;
    std::vector<std::vector<std::uint8_t>> greeted;
    std::atomic<bool> reported{false};
    auto& guest = f.guests[0];
    guest.SetNextCodeRoomHooks(
        [&](std::uint8_t type, std::span<const std::uint8_t> body) {
            std::lock_guard lock{frames_mutex};
            if (type != 0x1a || reported) {
                return;
            }
            greeted.emplace_back(body.begin(), body.end());
            if (greeted.size() == 2) {
                const std::array<std::uint8_t, 3> report{0x77, 1, 2};
                reported = guest.SendCodeRoomControl(report);
            }
        },
        {});
    guest.SetCodeRoomJoinGate([&] { return reported.load(); });
    const auto seat = f.gate->Grant(f.GuestPort(0));
    guest.SetCodeRoomProver(ProverFor(seat));
    guest.Join("Eden", Loopback, *port, f.GuestPort(0), held, "");
    REQUIRE(WaitFor([&] { return Admitted(guest); }, std::chrono::seconds(5)));
    CHECK(guest.GetFakeIpAddress() == held);
    {
        std::lock_guard lock{frames_mutex};
        CHECK(greeted == std::vector<std::vector<std::uint8_t>>{{'E', 'D', 'M', 'I', 1, 2}, {'E', 'D', 'M', 'I', 1, 4}});
    }
    const auto events = f.gate->Events();
    const auto report = std::find(events.begin(), events.end(), "report " + std::to_string(f.GuestPort(0)) + " 3");
    const auto verify = std::find(events.begin(), events.end(), "verify " + std::to_string(f.GuestPort(0)));
    REQUIRE(report != events.end());
    REQUIRE(verify != events.end());
    CHECK(report < verify);
    // An ordinary connection is not greeted and its frames before the Join reach nobody.
    CHECK(std::count_if(events.begin(), events.end(), [](const auto& e) { return e.starts_with("report"); }) == 1);

    // A member leaving for the next room keeps its socket: the room sees it go at once, and the same socket joins
    // again.
    auto socket = guest.DetachSocket();
    REQUIRE(socket.Valid());
    CHECK(guest.GetState() == State::Idle);
    REQUIRE(WaitFor(
        [&] {
            const auto released = f.gate->Released();
            return std::find(released.begin(), released.end(), seat) != released.end();
        },
        std::chrono::seconds(2)));
    f.gate->Unreserve(held);
    guest.SetCodeRoomProver(ProverFor(f.gate->Grant(f.GuestPort(0))));
    guest.Join("Eden", Loopback, *port, f.GuestPort(0), Network::NoPreferredIP, "", "", std::move(socket));
    REQUIRE(WaitFor([&] { return Admitted(guest); }, std::chrono::seconds(5)));
}
