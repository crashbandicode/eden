// SPDX-FileCopyrightText: Copyright 2027 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The address of this machine in its home can change while a room by code is open or a Join searches: Wi-Fi to cable,
// another access point, a new lease. A player in the same home finds the room by that address in its records, so the
// room's worker looks again now and then and tells the adapter, which publishes a change by itself.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace Network::P2P {

struct LanAddress {
    std::uint32_t ip = 0;   ///< Host byte order.
    std::uint32_t mask = 0; ///< Host byte order.
    bool operator==(const LanAddress&) const = default;
};

/// When to look and whether what is found is new. The two system calls are the caller's, so the rule is testable.
class LanFollow {
public:
    /// The address the OS uses towards the internet: a route lookup, nothing sent, and cheap.
    using Route = std::function<std::uint32_t()>;
    /// The LAN that goes with that route (RoomAbi::CurrentLan): lists the interfaces, which costs milliseconds on Windows.
    using Lan = std::function<std::optional<LanAddress>(std::uint32_t route)>;

    static constexpr std::uint64_t EveryMs = 3'000;
    /// Behind a VPN the route says nothing about the home network, so the interfaces are listed this often.
    static constexpr std::uint64_t ListEveryMs = 15'000;

    LanFollow(std::optional<LanAddress> opened, Route route_, Lan lan_)
        : known{opened}, route{std::move(route_)}, lan{std::move(lan_)} {}

    /// The address to tell the adapter, or nothing. `used`: a search runs, or the room can be joined.
    std::optional<LanAddress> Look(std::uint64_t now_ms, bool used) {
        if (!used || now_ms < next_look) {
            return std::nullopt;
        }
        next_look = now_ms + EveryMs;
        const std::uint32_t source = route();
        const bool behind_tunnel = !known || known->ip != source;
        if (listed && source == last_route && (!behind_tunnel || now_ms < next_list)) {
            return std::nullopt;
        }
        listed = true;
        last_route = source;
        next_list = now_ms + ListEveryMs;
        const auto found = lan(source);
        if (!found || found == known) {
            return std::nullopt; // without an address the adapter keeps the last one
        }
        known = found;
        return found;
    }

private:
    std::optional<LanAddress> known;
    Route route;
    Lan lan;
    bool listed = false;
    std::uint32_t last_route = 0;
    std::uint64_t next_look = 0;
    std::uint64_t next_list = 0;
};

} // namespace Network::P2P
