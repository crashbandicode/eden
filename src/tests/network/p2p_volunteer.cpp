// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.2 volunteering (CONTRACT-volunteer.md, Rulings 1269-1284), the caller's policy: the setting, when the
// code-free worker may run, what the core is told on each pass, the same-pass stop and own gameplay first. The core
// sits behind a seam here, so these cases need no adapter and send nothing.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/p2p/volunteer_policy.h"

namespace {

using namespace Network::P2P::Volunteering;

/// A core that records what it was told (the adapter's code-free worker in the product).
struct FakeCore {
    std::vector<std::uint32_t>* told = nullptr;
    std::uint32_t* stops = nullptr;
    std::uint32_t answer = CoreOk;

    std::uint32_t Service(std::uint64_t, std::uint32_t activity) {
        told->push_back(activity);
        return answer;
    }
    void Stop() {
        ++*stops;
    }
};

constexpr Inputs On{.setting = true, .program_open = true, .own_match = false, .reclaim = false, .refresh = false};

} // namespace

TEST_CASE("Volunteering: the setting is off until the player turns it on (0.3.2)", "[network][p2p][volunteer]") {
    Setting setting;
    CHECK_FALSE(setting.On());
    setting.Set(true);
    CHECK(setting.On());
    setting.Set(false);
    CHECK_FALSE(setting.On());
}

TEST_CASE("Volunteering: the setting's text is the contract's, kept in one place (0.3.2)",
          "[network][p2p][volunteer]") {
    // Ruling 1289 C5: SSC's wording, word for word (replaces CONTRACT-volunteer.md line 48).
    CHECK(std::string{SettingText} ==
          "Volunteering lets you carry another room\u2019s connection. Your device can see both network addresses "
          "and the timing and sizes of packets. It cannot read the room code or gameplay or access the keys that "
          "protect it.");
    CHECK(std::string{SettingName} == "Volunteering");
}

TEST_CASE("Volunteering: what the core is told on each pass (0.3.2)", "[network][p2p][volunteer]") {
    // Setting off or program closing: nothing at all (the core withdraws, erases and answers nothing).
    CHECK(ActivityFor(Inputs{.setting = false, .program_open = true}) == 0);
    CHECK(ActivityFor(Inputs{.setting = true, .program_open = false}) == 0);
    CHECK(ActivityFor(Inputs{.setting = false, .program_open = true, .reclaim = true, .refresh = true}) == 0);
    // On: opted in and free for new work.
    CHECK(ActivityFor(On) == (OptedIn | AllowNew));
    // The volunteer's own match: nothing new, a committed route may finish.
    CHECK(ActivityFor(Inputs{.setting = true, .program_open = true, .own_match = true}) == OptedIn);
    // A blocked pair of its own room takes the place back: no new outside work in that pass either.
    CHECK(ActivityFor(Inputs{.setting = true, .program_open = true, .reclaim = true}) == (OptedIn | Reclaim));
    // The refresh opportunity is passed through.
    CHECK(ActivityFor(Inputs{.setting = true, .program_open = true, .refresh = true}) ==
          (OptedIn | AllowNew | Refresh));
}

TEST_CASE("Volunteering: a blocked pair of the own room reclaims the place, a latency detour does not (0.3.2)",
          "[network][p2p][volunteer]") {
    CHECK(Reclaims(LocalGrant::BlockedPair));
    CHECK_FALSE(Reclaims(LocalGrant::LatencyDetour));
    CHECK_FALSE(Reclaims(LocalGrant::None));
}

TEST_CASE("Volunteering: own gameplay first, the outside route takes only what the pass left (0.3.2)",
          "[network][p2p][volunteer]") {
    // The member's per-pass share of its raw queue, shared with its own room's forwarding.
    CHECK(OutsideMayForward(0, 0, 64));
    CHECK(OutsideMayForward(63, 0, 64));
    CHECK_FALSE(OutsideMayForward(64, 0, 64));
    CHECK_FALSE(OutsideMayForward(65, 0, 64));
}

// Ruling 1359 1 (cause A, ssc-carried-seat 19:56Z): the forward call that completes an outside lease renewal
// acknowledges both ends in one call (core admission_tunnel.rs renew: one submit per end, in the route's end order).
// Here, as in the rig, the creator's proof came first and consumed nothing; the guest's proof completes the pair, and
// the call hands on the guest's ack first and the creator's second, the one the volunteer used to refuse. Both go
// out; one the call cannot take is counted.
TEST_CASE("Volunteering: the call that completes a renewal hands on both ends' acknowledgements (0.3.2)",
          "[network][p2p][volunteer]") {
    using Sends = RouteSends<int, 73>;
    std::array<std::uint8_t, 73> creator_ack{};
    std::array<std::uint8_t, 73> guest_ack{};
    creator_ack.fill(0xC1);
    guest_ack.fill(0x6E);
    constexpr int Creator = 1;
    constexpr int Guest = 2;

    Sends first; // the creator's proof: nothing to send yet
    CHECK(first.count == 0);
    CHECK(first.declined == 0);

    Sends completing; // the guest's proof completes the pair
    CHECK(completing.Take(Guest, guest_ack.data(), guest_ack.size()));
    CHECK(completing.Take(Creator, creator_ack.data(), creator_ack.size())); // the second: the creator's
    REQUIRE(completing.count == 2);
    CHECK(completing.declined == 0);
    CHECK(completing.taken[0].to == Guest);
    CHECK(completing.taken[0].size == guest_ack.size());
    CHECK(completing.taken[0].bytes == guest_ack);
    CHECK(completing.taken[1].to == Creator);
    CHECK(completing.taken[1].bytes == creator_ack);

    // A datagram the call cannot send is counted, never dropped silently.
    CHECK_FALSE(completing.Take(Creator, creator_ack.data(), creator_ack.size())); // a third: more than both ends
    CHECK(completing.declined == 1);
    Sends closed;
    closed.allow = false; // the pass's share is used up
    CHECK_FALSE(closed.Take(Creator, creator_ack.data(), creator_ack.size()));
    CHECK_FALSE(closed.Take(Guest, guest_ack.data(), guest_ack.size()));
    CHECK(closed.count == 0);
    CHECK(closed.declined == 2);
    Sends sized;
    CHECK_FALSE(sized.Take(Creator, creator_ack.data(), 0));
    std::array<std::uint8_t, 74> oversized{};
    CHECK_FALSE(sized.Take(Creator, oversized.data(), oversized.size()));
    CHECK(sized.declined == 2);
}

// Ruling 1295 C. One pass of the member's raw-queue share as the pair engine keeps it: `forwarded` counts every
// forwarded datagram of the pass, `outside` those of the outside route; a room frame (a stream copy for a pair this
// member carries, a carried joiner's tunnel datagram) goes out while forwarded < per_pass, as in the engine.
TEST_CASE("Volunteering: an outside burst in one pass leaves the room's own frames of that pass their slots (0.3.2)",
          "[network][p2p][volunteer]") {
    constexpr std::size_t per_pass = 64;
    std::size_t forwarded = 0;
    std::size_t outside = 0;
    std::size_t outside_refused = 0;
    // The burst comes first: 200 outside frames before any frame of the room in this pass.
    for (int i = 0; i < 200; ++i) {
        if (OutsideMayForward(forwarded, outside, per_pass)) {
            ++forwarded;
            ++outside;
        } else {
            ++outside_refused;
        }
    }
    CHECK(outside == per_pass / 2); // at most half of the pass
    CHECK(outside_refused == 200 - per_pass / 2);
    // The room's own frames of the same pass, later: stream copies and tunnel datagrams, 32 of them.
    std::size_t room = 0;
    for (int i = 0; i < 32; ++i) {
        if (forwarded < per_pass) {
            ++forwarded;
            ++room;
        }
    }
    CHECK(room == 32); // every one went out
    CHECK(forwarded == per_pass);
    CHECK_FALSE(OutsideMayForward(forwarded, outside, per_pass)); // and the pass is closed for the outside route

    // Room frames first: the outside route takes only what is left, and never more than is still left after it.
    forwarded = 60;
    outside = 0;
    std::size_t late = 0;
    while (OutsideMayForward(forwarded, outside, per_pass)) {
        ++forwarded;
        ++outside;
        ++late;
    }
    CHECK(late == 2); // 4 left: two for the outside route, two kept
    // A quiet room costs the outside route nothing it used before in ordinary traffic: a few frames a pass all pass.
    CHECK(OutsideMayForward(5, 5, per_pass));
}

TEST_CASE("Volunteering: no worker without the setting, none opened while off (0.3.2)", "[network][p2p][volunteer]") {
    for (const auto inputs : {Inputs{.setting = false, .program_open = true}, Inputs{.setting = true}}) {
        std::vector<std::uint32_t> told;
        std::uint32_t stops = 0;
        Runner<FakeCore> runner;
        bool opened = false;
        CHECK_FALSE(runner.Turn(inputs, 1, [&] {
            opened = true;
            return std::optional<FakeCore>{FakeCore{&told, &stops}};
        }));
        CHECK_FALSE(opened);
        CHECK_FALSE(runner.Running());
        CHECK(told.empty());
        CHECK(stops == 0);
    }
}

TEST_CASE("Volunteering: on, the worker runs and is told each pass (0.3.2)", "[network][p2p][volunteer]") {
    std::vector<std::uint32_t> told;
    std::uint32_t stops = 0;
    Runner<FakeCore> runner;
    REQUIRE(runner.Turn(On, 1, [&] { return std::optional<FakeCore>{FakeCore{&told, &stops}}; }));
    CHECK(runner.Running());
    REQUIRE(runner.Turn(Inputs{.setting = true, .program_open = true, .own_match = true}, 2,
                        [] { return std::optional<FakeCore>{}; }));
    CHECK(told == std::vector<std::uint32_t>{OptedIn | AllowNew, OptedIn});
    CHECK(stops == 0);
}

TEST_CASE("Volunteering: opt-out and program exit stop the worker in the same pass (0.3.2)",
          "[network][p2p][volunteer]") {
    for (const auto stop : {Inputs{.setting = false, .program_open = true}, Inputs{.setting = true}}) {
        std::vector<std::uint32_t> told;
        std::uint32_t stops = 0;
        Runner<FakeCore> runner;
        REQUIRE(runner.Turn(On, 1, [&] { return std::optional<FakeCore>{FakeCore{&told, &stops}}; }));
        bool reopened = false;
        CHECK_FALSE(runner.Turn(stop, 2, [&] {
            reopened = true;
            return std::optional<FakeCore>{FakeCore{&told, &stops}};
        }));
        CHECK_FALSE(reopened); // never opened again in the stopping pass
        CHECK_FALSE(runner.Running());
        // Told the opt-out (activity 0) once, then stopped once, in that pass.
        CHECK(told == std::vector<std::uint32_t>{OptedIn | AllowNew, 0});
        CHECK(stops == 1);
        // A later pass while off tells nothing more.
        CHECK_FALSE(runner.Turn(stop, 3, [] { return std::optional<FakeCore>{}; }));
        CHECK(told.size() == 2);
        CHECK(stops == 1);
    }
}

TEST_CASE("Volunteering: a core that refuses its pass is stopped as on opt-out and counted (0.3.2)",
          "[network][p2p][volunteer]") {
    std::vector<std::uint32_t> told;
    std::uint32_t stops = 0;
    Runner<FakeCore> runner;
    REQUIRE(runner.Turn(On, 1, [&] { return std::optional<FakeCore>{FakeCore{&told, &stops}}; }));
    runner.Worker()->answer = 3; // any core result but OK
    CHECK_FALSE(runner.Turn(On, 2, [] { return std::optional<FakeCore>{}; }));
    CHECK_FALSE(runner.Running());
    CHECK(told == std::vector<std::uint32_t>{OptedIn | AllowNew, OptedIn | AllowNew, 0});
    CHECK(stops == 1);
    CHECK(runner.Counts().service_refused == 1);
    CHECK(runner.Counts().last_refusal == 3);
}

TEST_CASE("Volunteering: a worker that cannot open is counted and tried again next pass (0.3.2)",
          "[network][p2p][volunteer]") {
    Runner<FakeCore> runner;
    CHECK_FALSE(runner.Turn(On, 1, [] { return std::optional<FakeCore>{}; }));
    CHECK(runner.Counts().open_failed == 1);
    std::vector<std::uint32_t> told;
    std::uint32_t stops = 0;
    CHECK(runner.Turn(On, 2, [&] { return std::optional<FakeCore>{FakeCore{&told, &stops}}; }));
    CHECK(runner.Counts().opened == 1);
}
