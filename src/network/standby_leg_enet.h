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

/// Default time a leg may take to connect: half the 20 s hand-over window, so a lossy handshake gets several tries
/// and the drain and Installed reports still fit after it.
inline constexpr std::uint32_t StandbyConnectTimeoutMs = 10'000;
/// After it connected, a leg fails when an unacknowledged reliable frame is older than the maximum, or older than the
/// minimum once ENet's retransmission backoff is spent. The plan's own expiry still fails it closed before either.
inline constexpr std::uint32_t StandbyLiveTimeoutMinMs = 5'000;
inline constexpr std::uint32_t StandbyLiveTimeoutMaxMs = 15'000;

/// A candidate's server or a follower's client on `socket` (a bound IPv4 UDP socket that another reader services).
/// A follower starts connecting to its candidate at once. Null for an invalid peer list or socket.
std::unique_ptr<StandbyLeg> MakeEnetStandbyLeg(AdoptedSocket::Native socket, bool candidate,
                                               std::vector<StandbyPeer> peers,
                                               std::uint32_t connect_timeout_ms = StandbyConnectTimeoutMs);

} // namespace Network
