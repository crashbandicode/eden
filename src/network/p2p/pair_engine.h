// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A code-room guest's direct pairs (M2). The hub sends each guest its control frames (`0x1a || EDMI`): the roster,
// its address map and an introduction for each new pair of guests. For each introduced pair the guests prove a
// direct route with probes on their room sockets, switch to it with offers carried by the hub (`0x1b`), and then
// send each unicast room message for the other guest (one complete IdProxyPacket message of at most 1,024 bytes)
// sealed for the pair: directly once the route is active, through the hub before that or after a fallback. Broadcast
// and oversized messages, and messages for the host, stay on the room.
//
// Fallback: a full direct window (the ninth unacknowledged frame), a hard send failure, or 250 ms without delivery
// progress while frames wait. The pair then resends its unacknowledged frames in order through the hub and stays
// there.
//
// Privacy: traces carry counts and kinds only, never an ID, address, port or key.

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "network/p2p/types.h"
#include "network/raw_intercept.h"

namespace Network::P2P {

/// True when this build links the pair calls (an adapter with eden_room_m2).
bool PairsAvailable();

class CodeRoomPairs {
public:
    /// What the engine sends through its room member. Each call only queues; any thread.
    struct Sink {
        /// `0x1b || member || frame` to the hub for that member; false when it was not queued.
        std::function<bool(std::span<const std::uint8_t, 16> member, std::span<const std::uint8_t> frame)> relay;
        /// A raw datagram from the member's room socket; failed runs if the socket refuses it.
        std::function<void(const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed)>
            datagram;
        /// A room message that arrived over a pair, delivered as if the room had sent it.
        std::function<bool(std::span<const std::uint8_t> message)> deliver;
        /// `0x1a || frame` from this member to the hub (its voting key); false when not queued (offered again).
        std::function<bool(std::span<const std::uint8_t> frame)> control;
    };
    struct Counters {
        std::uint32_t pairs = 0;     ///< Introduced pairs alive now.
        std::uint32_t proved = 0;    ///< Pairs with a proved direct route (ever).
        std::uint32_t direct = 0;    ///< Pairs whose outgoing direct path became active (ever).
        std::uint32_t fallbacks = 0; ///< Pairs that fell back to the hub (ever).
        std::uint64_t sent_direct = 0;
        std::uint64_t sent_hub = 0;
        std::uint64_t delivered = 0;
        std::uint64_t refused = 0; ///< Pair payloads that were not a room message from the pair's member.
    };

    virtual ~CodeRoomPairs() = default;

    /// Before the Join: where the engine sends.
    virtual void Bind(Sink sink) = 0;
    /// The member's service thread: a control or relay frame from the room (body without the type byte).
    virtual void OnFrame(std::uint8_t type, std::span<const std::uint8_t> body) = 0;
    /// Any thread: offered each unicast room message; true when a pair carries it.
    virtual bool Route(std::span<const std::uint8_t> message) = 0;
    /// The member's raw intercept: the guest demux for the room's tuple, probes and direct frames of the pairs, and
    /// the engine's timers on the idle hook.
    virtual Network::RawIntercept MakeIntercept(const Endpoint& room) = 0;
    virtual Counters Count() const = 0;
    /// True once this member's voting key is queued for the hub (planned hand-over builds only).
    virtual bool VoterKeySent() const {
        return false;
    }
    /// A guest's part in a planned hand-over so far (all false in an ordinary room).
    struct HandOverView {
        bool cohort = false;   ///< The creator's live cohort (EDMI 6) is pinned.
        bool voted = false;    ///< This member's lease ballot (EDAE 2) is queued.
        bool snapshot = false; ///< The live snapshot (EDMI 3) is held.
        bool removal_voted = false;     ///< This member's transition ballot (EDAE 5) is queued.
        bool removal_committed = false; ///< Both certificate halves verified: the cohort is the guests alone.
        bool asked = false;    ///< This member asked for the next term's lease (its turn, with every route).
        bool leased = false;   ///< This member holds the next term's lease and sent its certificate.
        bool followed = false; ///< This member verified a successor's certificate and follows it on their pair.
        bool ended = false;    ///< No successor within 20 s of the removal: the room ends.
    };
    virtual HandOverView HandOver() const {
        return {};
    }
};

/// True when this build links the planned hand-over calls (an adapter with eden_room_m3).
bool HandOverAvailable();

/// Installs a guest's pairs on its room member before the Join (Member: Network::RoomMember). The member keeps the
/// engine alive through its hooks; the engine holds the member weakly. Leave clears the hooks.
template <typename Member>
void AttachCodeRoomPairs(const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                         const Endpoint& room) {
    std::weak_ptr<Member> weak = member;
    CodeRoomPairs::Sink sink;
    sink.relay = [weak](std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        return m && m->SendCodeRoomRelay(id, frame);
    };
    sink.datagram = [weak](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed) {
        if (auto m = weak.lock()) {
            const std::array<std::uint8_t, 4> ip{static_cast<std::uint8_t>(to.ip >> 24),
                                                 static_cast<std::uint8_t>(to.ip >> 16),
                                                 static_cast<std::uint8_t>(to.ip >> 8),
                                                 static_cast<std::uint8_t>(to.ip)};
            m->SendRawDatagram(ip, to.port, std::move(bytes), std::move(failed));
        }
    };
    sink.deliver = [weak](std::span<const std::uint8_t> message) {
        auto m = weak.lock();
        return m && m->DeliverCodeRoomMessage(message);
    };
    sink.control = [weak](std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        return m && m->SendCodeRoomControl(frame);
    };
    pairs->Bind(std::move(sink));
    member->SetNextCodeRoomHooks(
        [pairs](std::uint8_t type, std::span<const std::uint8_t> body) { pairs->OnFrame(type, body); },
        [pairs](std::span<const std::uint8_t> message) { return pairs->Route(message); });
    member->SetRawIntercept(pairs->MakeIntercept(room));
}

} // namespace Network::P2P

#ifdef EDEN_P2P_ROOM_M2
// network_p2p only: the guest engine over the adapter's control channel (taken with seat 0 after Join success).
struct eden_room_m2_control;
namespace Network::P2P {
/// take: called once, on the first control frame; returns the channel and fills its grant, or null.
using TakeGuestControl = std::function<eden_room_m2_control*(void* member_info)>;
std::shared_ptr<CodeRoomPairs> MakeGuestPairs(TakeGuestControl take, std::function<void(const std::string&)> trace);
} // namespace Network::P2P
#endif
