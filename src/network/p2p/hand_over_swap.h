// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The swap after a planned hand-over (M3), one member's side, shared by the frontends and the tests. Call it off the
// network threads (it waits for a connection). Room and Member are Network::Room and Network::RoomMember (the
// network module), as in AttachCodeRoomPairs.
//
// Successor (its engine's HandOver().leased): the room is restored on the member's own socket while the member still
// holds it, the old creator is told (EDAE 7, queued on the old connection, which leaves first), then the socket moves
// to a new room with the restored hub as its gate and the member joins it as the creator at its kept address.
//
// Follower (HandOver().followed): the member leaves the old room keeping its socket, switches its engine to the
// follower control, and joins the successor from the same tuple. The successor greets it before its Join; the Join
// waits until the member's voting key and its report of the followed lease are queued, and asks for its kept address.
// The successor admits it on its restored seat, whatever the proof field carries.
//
// Privacy: nothing here logs an address, port, code or key.

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"

namespace Network::P2P {

inline std::string HandOverDottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

/// Successor: returns the new room's hub (also the active hub), or null with `failure` set.
template <typename Room, typename Member>
std::shared_ptr<CodeRoomHub> TakeOverRoom(Room& room, const std::shared_ptr<Member>& member,
                                          const std::shared_ptr<CodeRoomPairs>& pairs, const SessionOptions& options,
                                          std::shared_ptr<StepTimeline> timeline, const std::string& nickname,
                                          Failure& failure) {
    failure = Failure::None;
    if (!member->IsConnected()) {
        failure = Failure::Cancelled;
        return nullptr;
    }
    const auto kept = member->GetFakeIpAddress();
    auto hub = pairs->OpenSuccessor(options, std::move(timeline), member->NativeSocket(), failure);
    if (!hub) {
        return nullptr;
    }
    auto socket = member->DetachSocket(); // the report to the old creator leaves first
    if (!socket.Valid() || !room.SetCodeRoomGate(hub) || !room.SetAllowedPeers({{"127.0.0.1", 0}})) {
        failure = Failure::SocketError;
        return nullptr;
    }
    room.SetRawIntercept(hub->MakeIntercept());
    if (!room.Create("Room by code", "", "", hub->LocalPort(), hub->CreatorPassword(), hub->Capacity(), nickname, {},
                     {}, std::move(socket))) {
        failure = Failure::SocketError;
        return nullptr;
    }
    SetActiveHub(hub);
    member->Join(nickname, "127.0.0.1", hub->LocalPort(), 0, kept, hub->CreatorPassword(), "", {},
                 [hub](std::uint16_t port) { return hub->BindCreator(port); });
    return hub;
}

/// Follower: true once the Join to the successor is under way (the member's state then tells the outcome).
template <typename Member>
bool ReturnToSuccessor(const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                       const SessionOptions& options, const std::string& nickname, Failure& failure) {
    failure = Failure::None;
    auto route = pairs->SuccessorRoute();
    if (!route || !member->IsConnected()) {
        failure = Failure::Cancelled;
        return false;
    }
    if (options.allow_loopback && options.test_room_tuple) {
        route = options.test_room_tuple(*route);
    }
    const auto kept = member->GetFakeIpAddress();
    auto socket = member->DetachSocket();
    if (!socket.Valid() || !pairs->PrepareReturn()) {
        failure = Failure::SocketError;
        return false;
    }
    // The successor admits a returning member by its report on the restored seat; the proof field is unused.
    member->SetCodeRoomProver([](const CodeRoomChallenge&, std::span<const std::uint8_t>) {
        return std::optional<CodeRoomProof>{CodeRoomProof{}};
    });
    member->SetCodeRoomJoinGate(ReturnGate(pairs));
    AttachCodeRoomPairs(member, pairs, *route);
    member->Join(nickname, HandOverDottedIp(route->ip).c_str(), route->port, 0, kept, "", "", std::move(socket));
    return true;
}

} // namespace Network::P2P
