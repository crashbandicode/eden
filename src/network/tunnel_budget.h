// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R25 (Ruling 1333): a room connection that runs in a carrier's tunnel (a member's or an outside volunteer's) shares
// that carrier's per-direction byte window. Whatever the window refuses is lost, and the room's game copies travel as
// reliable ENet data, so under overload ENet resends them into the full window until room control can no longer get
// through and the seat ends. The ENet end that sends into the tunnel therefore mirrors its own direction of the
// window and lets the room's game copies use it only up to a share. The rest stays for what must arrive: room control,
// ENet's acknowledgements and its resends. A copy that does not fit is dropped before ENet takes it, counted, never
// queued or delayed. Nothing changes for a connection without a tunnel; no limit of the carrier changes.
//
// Plain header (not part of the network module) so the room, the room member and the p2p library can all use it.

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Network {

class TunnelBudget {
public:
    /// The carrier's allowance, as the core spends it (adapter relay.rs Bytes::spend_shared, admission_tunnel.rs
    /// forward): 17 ticks of 63 ms, 374,850 B for everything one helper carries, both directions together (Ruling
    /// 1346: 350,000 B/s up and down), each forwarded datagram charged its sealed size plus 28 B (IPv4 and UDP
    /// headers, `stream_wire_cost`). Unchanged here; only mirrored.
    static constexpr std::uint64_t TickMs = 63;
    static constexpr std::size_t Ticks = 17;
    static constexpr std::size_t Window = 374'850;
    static constexpr std::size_t IpUdp = 28;
    /// Each ENet end mirrors its own direction only, so it takes half of the helper's one allowance.
    static constexpr std::size_t Direction = Window / 2;
    /// Kept for room control, acknowledgements and resends: 8,192 B per 1.071 s, as before Ruling 1346.
    static constexpr std::size_t ControlShare = 8 * 1024;
    /// What game copies may use of this direction: 179,233 B per 1.071 s.
    static constexpr std::size_t GameShare = Direction - ControlShare;
    /// A game copy's cost before ENet framed and sealed it: its message, an ENet reliable command (12 B), the
    /// tunnel's inner seal (at most 56 B), EDRA (64 B) and IPv4/UDP (28 B). ENet may pack several copies into one
    /// datagram, so this is an upper estimate.
    static constexpr std::size_t CopyOverhead = 12 + 56 + 64 + IpUdp;

    struct Counts {
        std::uint64_t game_admitted = 0;     ///< Game copies handed on to ENet.
        std::uint64_t game_dropped = 0;      ///< Game copies dropped before ENet: the window's share was used.
        std::uint64_t game_dropped_bytes = 0; ///< ... their message bytes.
        std::uint64_t window_peak = 0;       ///< The highest window sum seen (sent datagrams, with IpUdp), bytes.
    };

    /// A datagram of `wire_bytes` (sealed, UDP payload) went into the tunnel in this direction.
    void Sent(std::size_t wire_bytes) {
        std::lock_guard lock{mutex};
        const auto cost = wire_bytes + IpUdp;
        Advance(NowMs());
        rotations[tick % Ticks] += cost;
        // What was admitted and is now on its way is in this datagram: no longer pending.
        pending = pending > cost ? pending - cost : 0;
        const auto sum = Sum();
        if (sum > counts.window_peak) {
            counts.window_peak = sum;
        }
    }

    /// Whether a game copy of `message_bytes` may go to ENet now. False: drop it (counted).
    bool AdmitGame(std::size_t message_bytes) {
        std::lock_guard lock{mutex};
        Advance(NowMs());
        const auto cost = message_bytes + CopyOverhead;
        if (Sum() + pending + cost > GameShare) {
            ++counts.game_dropped;
            counts.game_dropped_bytes += message_bytes;
            return false;
        }
        pending += cost;
        ++counts.game_admitted;
        return true;
    }

    Counts Count() const {
        std::lock_guard lock{mutex};
        return counts;
    }

private:
    static std::uint64_t NowMs() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    void Advance(std::uint64_t now_ms) {
        const auto now_tick = now_ms / TickMs;
        if (!started) {
            started = true;
            tick = now_tick;
            return;
        }
        if (now_tick <= tick) {
            return;
        }
        // What was admitted in an earlier tick has gone out with ENet's next service (or was not sent at all): from
        // here only the datagrams actually sent count, so a stale estimate never holds the share.
        pending = 0;
        if (now_tick - tick >= Ticks) {
            rotations.fill(0);
        } else {
            for (auto t = tick + 1; t <= now_tick; ++t) {
                rotations[t % Ticks] = 0;
            }
        }
        tick = now_tick;
    }

    std::size_t Sum() const {
        std::size_t sum = 0;
        for (const auto bytes : rotations) {
            sum += bytes;
        }
        return sum;
    }

    mutable std::mutex mutex;
    std::array<std::size_t, Ticks> rotations{};
    std::uint64_t tick = 0;
    bool started = false;
    std::size_t pending = 0; ///< Game copies admitted in the current tick, not yet sent (estimated cost).
    Counts counts;
};

} // namespace Network
