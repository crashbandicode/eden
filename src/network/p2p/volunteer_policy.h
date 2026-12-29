// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.2 volunteering, the caller's policy (CONTRACT-volunteer.md a6c5a2c2 as corrected by Rulings 1281/1284). A player
// may let this program carry ANOTHER room's newcomer when neither a direct path nor a member of that room works. This
// is separate from in-room routing, which needs no setting and is never touched here.
//
// - One setting, its own item, off by default (`Setting`, `SettingName`, `SettingText`: the only place of the words).
// - The core's code-free worker exists only while the setting is on and the program is open (`Runner`). Opt-out and
//   program exit stop it in the same pass: the core is told activity 0 (it withdraws its targets, erases ticket and
//   route keys, discards queued data and answers nothing), then the worker is stopped and dropped.
// - Nothing new while the volunteer's own match runs (AllowNew off); an already committed route may finish as the
//   contract says (the core keeps its own lease).
// - Own gameplay first (contract line 45): a blocked pair of the own room takes the forwarding place back (Reclaim); a
//   latency detour does not. The outside route uses only the forwarding share of a pass that the member's own traffic
//   and its own room's forwarding left (`OutsideMayForward`).
//
// Game-independent: nothing here knows a game, a player count or a screen.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace Network::P2P::Volunteering {

/// The setting's item name and its text (Ruling 1289 C5: SSC's wording word for word, the one the operator sees;
/// it replaces CONTRACT-volunteer.md line 48). Both frontends show exactly these; change the words here only.
inline constexpr const char* SettingName = "Volunteering";
inline constexpr const char* SettingText =
    "Volunteering lets you carry another room\u2019s connection. Your device can see both network addresses and the "
    "timing and sizes of packets. It cannot read the room code or gameplay or access the keys that protect it.";

/// The core's activity flags (EDEN_ROOM_M3B_VOLUNTEER_*; volunteer.cpp checks they are equal).
inline constexpr std::uint32_t OptedIn = 1u;
inline constexpr std::uint32_t AllowNew = 2u;
inline constexpr std::uint32_t Reclaim = 4u;
inline constexpr std::uint32_t Refresh = 8u;
/// The core's OK (EDEN_DHT_OK; checked in volunteer.cpp).
inline constexpr std::uint32_t CoreOk = 0u;

/// The player's choice: off until the player turns it on. Written by a frontend, read by the worker; no lock.
class Setting {
public:
    bool On() const {
        return on.load(std::memory_order_acquire);
    }
    void Set(bool value) {
        on.store(value, std::memory_order_release);
    }

private:
    std::atomic<bool> on{false};
};

/// What one worker pass knows.
struct Inputs {
    bool setting = false;      ///< The player's setting.
    bool program_open = false; ///< The program runs (false from exit on).
    bool own_match = false;    ///< The volunteer's own room or match runs: nothing new.
    bool reclaim = false;      ///< A blocked pair of the own room needs the forwarding place now.
    bool refresh = false;      ///< The existing 28 s mapping refresh opportunity (the core spaces it, too).
};

/// The activity for this pass: 0 whenever the worker may not run.
constexpr std::uint32_t ActivityFor(const Inputs& in) {
    if (!in.setting || !in.program_open) {
        return 0;
    }
    std::uint32_t activity = OptedIn;
    if (in.reclaim) {
        activity |= Reclaim; // the core releases the outside route and offers nothing new in this pass
    } else if (!in.own_match) {
        activity |= AllowNew;
    }
    if (in.refresh) {
        activity |= Refresh;
    }
    return activity;
}

/// A local grant that would use this member's forwarding place.
enum class LocalGrant {
    None,
    BlockedPair,   ///< A pair of the own room with no working direct path: may take the place back.
    LatencyDetour, ///< A faster route for a pair that has a working direct path: may not.
};

constexpr bool Reclaims(LocalGrant grant) {
    return grant == LocalGrant::BlockedPair;
}

/// Own gameplay first: an outside datagram may use the member's raw-queue share only while this pass's forwarding left
/// some of it, and (Ruling 1295 C) only while more slots are left than outside datagrams already took in this pass.
/// `forwarded_in_pass` counts every forwarded datagram of the pass, the outside ones (`outside_in_pass`) included. So
/// an outside burst that comes first takes at most half of a pass's share and the room's own frames of that pass
/// (which arrive later) still find the other half; no forecast and no number of its own.
constexpr bool OutsideMayForward(std::size_t forwarded_in_pass, std::size_t outside_in_pass, std::size_t per_pass) {
    return forwarded_in_pass < per_pass && per_pass - forwarded_in_pass > outside_in_pass;
}

/// What one outside-route forward call hands on, copied out: the core's send callback only queues here (it may run
/// under the pair engine's lock), and the datagrams go out on the volunteer's socket after the call. `allow` false: the
/// pass's share is used up (own gameplay first). A datagram not taken is counted in `declined`, never dropped silently.
/// Up to two per call (Ruling 1359 1): the call that completes a lease renewal acknowledges both ends (core
/// admission_tunnel.rs renew: one submit per end); every other call hands on at most one.
template <class To, std::size_t WireMax>
struct RouteSends {
    static constexpr std::size_t Max = 2;
    struct Datagram {
        To to{};
        std::array<std::uint8_t, WireMax> bytes{};
        std::size_t size = 0;
    };
    bool allow = true;
    std::array<Datagram, Max> taken{};
    std::size_t count = 0;
    std::uint64_t declined = 0;

    /// True when taken; false (and counted) when the share is closed, the datagram is empty or too large, or this call
    /// already handed on Max.
    bool Take(const To& to, const std::uint8_t* data, std::size_t size) {
        if (!allow || count == Max || size == 0 || size > WireMax) {
            ++declined;
            return false;
        }
        auto& datagram = taken[count++];
        std::copy_n(data, size, datagram.bytes.begin());
        datagram.size = size;
        datagram.to = to;
        return true;
    }
};

/// Counts only.
struct RunnerCounts {
    std::uint64_t opened = 0;          ///< Workers opened.
    std::uint64_t open_failed = 0;     ///< Passes whose open gave no worker (tried again next pass).
    std::uint64_t service_refused = 0; ///< Passes whose service the core refused (worker stopped as on opt-out).
    std::uint64_t stopped = 0;         ///< Workers stopped (opt-out, exit or refusal).
    std::uint64_t optout_refused = 0;  ///< Opt-out services the core refused (the worker was stopped anyway).
    std::uint32_t last_refusal = 0;    ///< The core's result of the last refused service.
};

/// The code-free worker while it may exist. `Core` has `std::uint32_t Service(std::uint64_t now, std::uint32_t
/// activity)` (the core's result) and `void Stop()`.
template <class Core>
class Runner {
public:
    /// One pass: opens the worker with `open` (returns std::optional<Core>) when it may run, tells it this pass's
    /// activity, and in the pass it may no longer run tells it 0 and stops it. Whether a worker runs after the pass.
    template <class Open>
    bool Turn(const Inputs& inputs, std::uint64_t now, Open&& open) {
        const std::uint32_t activity = ActivityFor(inputs);
        if (activity == 0) {
            StopNow(now);
            return false;
        }
        if (!core) {
            core = std::forward<Open>(open)();
            if (!core) {
                ++counts.open_failed;
                return false;
            }
            ++counts.opened;
        }
        if (const std::uint32_t rc = core->Service(now, activity); rc != CoreOk) {
            ++counts.service_refused;
            counts.last_refusal = rc;
            StopNow(now);
            return false;
        }
        return true;
    }

    /// Program exit or opt-out outside a pass: the same stop.
    void StopNow(std::uint64_t now) {
        if (!core) {
            return;
        }
        // The opt-out: its result cannot keep the worker (the stop follows regardless), so a refusal is only counted.
        if (const std::uint32_t rc = core->Service(now, 0); rc != CoreOk) {
            ++counts.optout_refused;
            counts.last_refusal = rc;
        }
        core->Stop();
        core.reset();
        ++counts.stopped;
    }

    bool Running() const {
        return core.has_value();
    }
    Core* Worker() {
        return core ? &*core : nullptr;
    }
    RunnerCounts Counts() const {
        return counts;
    }

private:
    std::optional<Core> core;
    RunnerCounts counts;
};

} // namespace Network::P2P::Volunteering
