// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R635 secure room (EDP3) through the mainline adapter's eden_room_v3 API: the adapter owns discovery,
// punching, the SPAKE2 handshake with mutual confirmation and the rotating host code and its timing. Eden supplies clocks,
// OS entropy, bootstrap contacts and the room hand-off. This header does not include the adapter's C header.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

#include "network/p2p/types.h"

namespace Network::P2P {

/// True when this build links the R635 secure room (the adapter ships eden_room_v3.h).
bool RoomV3Available();

/// Bytes of one EDP3 datagram, any revision the adapter speaks (EDEN_ROOM_V3_PACKET_LEN).
inline constexpr std::size_t RoomV3PacketLen = 136;

/// Product name of an adapter step mark (eden_room_v3_next_mark), "unknown" for a step this build does not know.
std::string_view RoomV3MarkName(std::uint32_t step);

/// The host's bounded repair of a lost final reply after the hand-off: owns the adapter handle that take() left
/// holding only the confirmation replay (eden_room_v3_replay). Reply and Stop run on the room's ENet service thread
/// only; the destructor may run anywhere once the hook is gone.
class RoomV3Replay {
public:
    using Clock = std::function<std::uint64_t()>;
    RoomV3Replay(void* handle, Clock clock);
    ~RoomV3Replay();
    RoomV3Replay(const RoomV3Replay&) = delete;
    RoomV3Replay& operator=(const RoomV3Replay&) = delete;

    /// The exact reply for the peer's retransmitted confirmation, or false (not ours, or the repair has ended).
    bool Reply(const Endpoint& from, std::span<const std::uint8_t> datagram,
               std::array<std::uint8_t, RoomV3PacketLen>& reply) noexcept;
    /// Ends the repair and frees the handle.
    void Stop() noexcept;

private:
    void* handle = nullptr; ///< eden_room_v3_handle*
    Clock clock;            ///< The monotonic clock the attempt was opened with.
};

} // namespace Network::P2P
