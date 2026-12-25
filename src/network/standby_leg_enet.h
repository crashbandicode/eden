// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The ENet standby leg (see standby_leg.h) on a member's room socket, which stays with its owner. Defined in the
// network module (it links ENet); ENet must be initialised. No ENet types here.

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "network/adopted_socket.h"
#include "network/standby_leg.h"

namespace Network {

/// Default time a leg may take to connect (and the ENet peer timeout after it connected).
inline constexpr std::uint32_t StandbyConnectTimeoutMs = 5000;

/// A candidate's server or a follower's client on `socket` (a bound IPv4 UDP socket that another reader services).
/// A follower starts connecting to its candidate at once. Null for an invalid peer list or socket.
std::unique_ptr<StandbyLeg> MakeEnetStandbyLeg(AdoptedSocket::Native socket, bool candidate,
                                               std::vector<StandbyPeer> peers,
                                               std::uint32_t connect_timeout_ms = StandbyConnectTimeoutMs);

} // namespace Network
