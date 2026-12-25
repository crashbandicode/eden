// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Code rooms carry migration control on its own reliable ENet channel (R722/R732/R736). Channel 0 keeps room and
// game traffic and admission: Join, the Join result and a returning member's note before its Join (and the
// successor's greeting for it). Channel 1 carries every code-room control frame (EDMI) between admitted members, so a
// withheld room or game packet never holds a migration frame back.
//
// ENet may deliver the first channel-1 frames before the Join result on channel 0. A pending member holds them, in
// arrival order and on the heap, up to the largest valid initial burst: roster, address map and one introduction per
// other seat, 2 + (capacity - 1) frames of at most 545 bytes each. One more, or a larger one, ends the visit
// (control_gap): a frame dropped here could not be recovered, and joining without it would miss a prerequisite. The
// queue drains in order on the Join result, before the next frame, and is freed on refusal, close or a new visit.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Network {

/// The ENet channels of a code room connection.
inline constexpr std::uint8_t RoomChannel = 0;
inline constexpr std::uint8_t ControlChannel = 1;
inline constexpr std::size_t CodeRoomChannels = 2;

/// The largest code-room control frame on the wire: the envelope byte and a 544-byte EDMI frame.
inline constexpr std::size_t EarlyControlFrameMax = 545;
/// The largest room capacity a code room grants (Eden's hub and SSC: 8 seats, host included).
inline constexpr std::size_t CodeRoomMaxCapacity = 8;
/// Frames a pending member may hold before its Join result: 2 + (capacity - 1), from the capacity in the host's
/// authenticated Grant (3/5/9 for 2/4/8 seats, as SSC). An unknown (0) or out-of-range capacity takes the largest.
inline constexpr std::size_t EarlyControlFramesFor(std::size_t capacity) {
    if (capacity == 0 || capacity > CodeRoomMaxCapacity) {
        capacity = CodeRoomMaxCapacity;
    }
    return 2 + (capacity - 1);
}
inline constexpr std::size_t EarlyControlFrames = EarlyControlFramesFor(8);
static_assert(EarlyControlFrames == 9);

constexpr bool CodeRoomChannelsReady(std::size_t negotiated) {
    return negotiated >= CodeRoomChannels;
}

// Only the restored roster and address map can greet a returning member.
// This classification never authenticates a frame. The control owner does that.
constexpr bool ReturnGreeting(std::span<const std::uint8_t> body) {
    return body.size() >= 6 && body[0] == 'E' && body[1] == 'D' && body[2] == 'M' && body[3] == 'I' &&
           body[4] == 1 && (body[5] == 2 || body[5] == 4);
}

/// What a receiver does with a code-room control frame, by channel and admission.
enum class ControlVerdict : std::uint8_t {
    Deliver, ///< To the code-room handler now.
    Hold,    ///< Into the pending member's early queue (channel 1 before the Join result).
    Drop,    ///< Wrong channel: dropped and counted.
};

/// A member receiving a control frame from its room. Before the Join result, channel 0 carries only admission (a
/// successor's greeting) and channel 1 is held; once admitted, control is channel 1 only.
constexpr ControlVerdict MemberControlVerdict(std::uint8_t channel, bool admitted, bool greeting = false) {
    if (channel == ControlChannel) {
        return admitted ? ControlVerdict::Deliver : ControlVerdict::Hold;
    }
    if (channel == RoomChannel) {
        return !admitted && greeting ? ControlVerdict::Deliver : ControlVerdict::Drop;
    }
    return ControlVerdict::Drop;
}

/// The room receiving a control frame from a connection: a returning member's note before its Join on channel 0, an
/// admitted member's control on channel 1.
constexpr ControlVerdict RoomControlVerdict(std::uint8_t channel, bool seated) {
    if (seated) {
        return channel == ControlChannel ? ControlVerdict::Deliver : ControlVerdict::Drop;
    }
    return channel == RoomChannel ? ControlVerdict::Deliver : ControlVerdict::Drop;
}

/// A member's graceful leave (DESIGN "Graceful-leave carrier"): this exact control body on its own admitted
/// connection's channel 1. It grants nothing beyond what a disconnect does (the sender gives up its own seat); EDMI
/// frames are never this short, so it cannot be mistaken for one.
inline constexpr std::array<std::uint8_t, 2> CodeRoomLeaveNotice{0x4C, 0x56};
/// How long a departed member's old control may carry its one departure vote (the adapter's token lifetime).
inline constexpr std::uint64_t DepartureCarrierMs = 5'000;

/// A relayed pair frame is game data: channel 0 only.
constexpr bool RelayChannelAllowed(std::uint8_t channel) {
    return channel == RoomChannel;
}

/// The pending member's early control queue (heap-owned, freed with the visit).
class EarlyControlQueue {
public:
    enum class Result : std::uint8_t {
        Held,
        Overflow, ///< One frame more than the cap: control_gap.
        Oversize, ///< A frame over 545 bytes: control_gap.
    };

    explicit EarlyControlQueue(std::size_t max_frames = EarlyControlFrames) : limit{max_frames} {}

    /// The whole frame as received (envelope byte included).
    Result Push(std::span<const std::uint8_t> frame) {
        if (frame.size() > EarlyControlFrameMax) {
            return Result::Oversize;
        }
        if (frames.size() >= limit) {
            return Result::Overflow;
        }
        frames.emplace_back(frame.begin(), frame.end());
        if (frames.size() > high_water) {
            high_water = frames.size();
        }
        return Result::Held;
    }

    /// Hands every held frame over in arrival order, then frees them.
    template <typename Fn>
    void Drain(Fn&& deliver) {
        auto held = std::move(frames);
        Clear();
        for (const auto& frame : held) {
            deliver(std::span<const std::uint8_t>{frame});
        }
    }

    /// Frees every held frame (refusal, close, a new visit).
    void Clear() {
        decltype(frames){}.swap(frames);
    }

    /// A new visit's cap (owner thread, before the visit's first frame): frees anything held and resets the mark.
    void Reset(std::size_t max_frames) {
        Clear();
        limit = max_frames;
        high_water = 0;
    }

    std::size_t Size() const {
        return frames.size();
    }
    std::size_t Capacity() const {
        return frames.capacity();
    }
    std::size_t HighWater() const {
        return high_water;
    }
    std::size_t Limit() const {
        return limit;
    }

private:
    std::size_t limit;
    std::size_t high_water = 0;
    std::vector<std::vector<std::uint8_t>> frames;
};

} // namespace Network
