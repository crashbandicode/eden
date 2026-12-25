// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R732/R736: which channel carries code-room control, and the pending member's bounded early-control queue.

#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/code_room_channels.h"

using Network::ControlVerdict;
using Network::EarlyControlQueue;

namespace {

std::vector<std::uint8_t> Frame(std::size_t size, std::uint8_t tag) {
    std::vector<std::uint8_t> frame(size, 0);
    if (size > 0) {
        frame[0] = tag;
    }
    return frame;
}

} // namespace

TEST_CASE("Code room control channels: verdicts by channel and admission", "[network][room][p2p]") {
    using Network::ControlChannel;
    using Network::RoomChannel;
    // A member: channel 1 is held until admitted, then delivered; channel 0 is admission only.
    CHECK(Network::MemberControlVerdict(ControlChannel, false) == ControlVerdict::Hold);
    CHECK(Network::MemberControlVerdict(ControlChannel, true) == ControlVerdict::Deliver);
    CHECK(Network::MemberControlVerdict(RoomChannel, false) == ControlVerdict::Drop);
    CHECK(Network::MemberControlVerdict(RoomChannel, false, true) == ControlVerdict::Deliver);
    CHECK(Network::MemberControlVerdict(RoomChannel, true, true) == ControlVerdict::Drop);
    CHECK_FALSE(Network::CodeRoomChannelsReady(1));
    CHECK(Network::CodeRoomChannelsReady(2));
    auto greeting = std::vector<std::uint8_t>{'E', 'D', 'M', 'I', 1, 2};
    CHECK(Network::ReturnGreeting(greeting));
    greeting[5] = 4;
    CHECK(Network::ReturnGreeting(greeting));
    greeting[5] = 7;
    CHECK_FALSE(Network::ReturnGreeting(greeting));
    CHECK(Network::MemberControlVerdict(RoomChannel, true) == ControlVerdict::Drop);
    CHECK(Network::MemberControlVerdict(2, false) == ControlVerdict::Drop);
    CHECK(Network::MemberControlVerdict(2, true) == ControlVerdict::Drop);
    // The room: a seated member's control on channel 1 only, a pre-Join note on channel 0 only.
    CHECK(Network::RoomControlVerdict(ControlChannel, true) == ControlVerdict::Deliver);
    CHECK(Network::RoomControlVerdict(RoomChannel, true) == ControlVerdict::Drop);
    CHECK(Network::RoomControlVerdict(RoomChannel, false) == ControlVerdict::Deliver);
    CHECK(Network::RoomControlVerdict(ControlChannel, false) == ControlVerdict::Drop);
    CHECK(Network::RoomControlVerdict(2, true) == ControlVerdict::Drop);
    // Relayed pair frames are game data.
    CHECK(Network::RelayChannelAllowed(RoomChannel));
    CHECK_FALSE(Network::RelayChannelAllowed(ControlChannel));
    // The cap: 2 + (capacity - 1).
    CHECK(Network::EarlyControlFramesFor(2) == 3);
    CHECK(Network::EarlyControlFramesFor(4) == 5);
    CHECK(Network::EarlyControlFramesFor(8) == 9);
    // R744: from the authenticated Grant; unknown or out of range takes the largest room's cap.
    CHECK(Network::EarlyControlFramesFor(0) == 9);
    CHECK(Network::EarlyControlFramesFor(9) == 9);
    CHECK(Network::EarlyControlFramesFor(1) == 2);
    CHECK(Network::CodeRoomChannels == 2);
}

TEST_CASE("Code room early control: a new visit's cap replaces the last one and frees what was held",
          "[network][room][p2p]") {
    EarlyControlQueue queue;
    for (std::uint8_t i = 0; i < 6; ++i) {
        REQUIRE(queue.Push(Frame(32, i)) == EarlyControlQueue::Result::Held);
    }
    queue.Reset(Network::EarlyControlFramesFor(2));
    CHECK(queue.Size() == 0);
    CHECK(queue.Capacity() == 0);
    CHECK(queue.HighWater() == 0);
    CHECK(queue.Limit() == 3);
    for (std::uint8_t i = 0; i < 3; ++i) {
        REQUIRE(queue.Push(Frame(32, i)) == EarlyControlQueue::Result::Held);
    }
    CHECK(queue.Push(Frame(32, 3)) == EarlyControlQueue::Result::Overflow);
    queue.Reset(Network::EarlyControlFramesFor(8));
    CHECK(queue.Limit() == 9);
}

TEST_CASE("Code room early control: a full burst drains in order", "[network][room][p2p]") {
    EarlyControlQueue queue;
    REQUIRE(queue.Limit() == 9);
    for (std::uint8_t i = 0; i < 9; ++i) {
        REQUIRE(queue.Push(Frame(Network::EarlyControlFrameMax, i)) == EarlyControlQueue::Result::Held);
    }
    CHECK(queue.Size() == 9);
    CHECK(queue.HighWater() == 9);
    std::vector<std::uint8_t> order;
    queue.Drain([&](std::span<const std::uint8_t> frame) {
        CHECK(frame.size() == Network::EarlyControlFrameMax);
        order.push_back(frame[0]);
    });
    CHECK(order == std::vector<std::uint8_t>{0, 1, 2, 3, 4, 5, 6, 7, 8});
    CHECK(queue.Size() == 0);
    CHECK(queue.Capacity() == 0); // freed at Joined
}

TEST_CASE("Code room early control: one over the cap or an oversize frame is a gap", "[network][room][p2p]") {
    EarlyControlQueue queue{Network::EarlyControlFramesFor(4)};
    for (std::uint8_t i = 0; i < 5; ++i) {
        REQUIRE(queue.Push(Frame(16, i)) == EarlyControlQueue::Result::Held);
    }
    CHECK(queue.Push(Frame(16, 5)) == EarlyControlQueue::Result::Overflow);
    CHECK(queue.Size() == 5); // nothing more was kept

    EarlyControlQueue sized;
    CHECK(sized.Push(Frame(Network::EarlyControlFrameMax + 1, 1)) == EarlyControlQueue::Result::Oversize);
    CHECK(sized.Size() == 0);
    // Oversize is checked first: a full queue still reports the larger frame as oversize.
    CHECK(queue.Push(Frame(Network::EarlyControlFrameMax + 1, 6)) == EarlyControlQueue::Result::Oversize);
}

TEST_CASE("Code room early control: teardown frees and the queue serves repeated visits", "[network][room][p2p]") {
    EarlyControlQueue queue;
    for (int visit = 0; visit < 3; ++visit) {
        for (std::uint8_t i = 0; i < 9; ++i) {
            REQUIRE(queue.Push(Frame(64, i)) == EarlyControlQueue::Result::Held);
        }
        CHECK(queue.Push(Frame(64, 9)) == EarlyControlQueue::Result::Overflow);
        queue.Clear(); // refusal or close
        CHECK(queue.Size() == 0);
        CHECK(queue.Capacity() == 0);
    }
    // After a teardown the next visit starts empty and drains only its own frames.
    REQUIRE(queue.Push(Frame(8, 42)) == EarlyControlQueue::Result::Held);
    std::vector<std::uint8_t> order;
    queue.Drain([&](std::span<const std::uint8_t> frame) { order.push_back(frame[0]); });
    CHECK(order == std::vector<std::uint8_t>{42});
}
