// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>

namespace Network::P2P {

/// 0.3.2 (release-0.3.2/FFI-CHANGES-batch1.md row 3a): the application's expected busiest-window bytes per 1.071 s
/// window, both directions, of ONE routed pair and of a join tunnel PER OTHER MEMBER. The networking code holds no
/// game figure: the application sets them once, before it hosts, joins or volunteers, and every forwarder and the
/// creator's pool take them when they are created. 0 = unknown: the core accepts by its byte budget's drop order alone.
struct RelayPeaks {
    std::uint32_t pair_bytes = 0;
    std::uint32_t tunnel_bytes_per_member = 0;
};

namespace Detail {
inline std::atomic<std::uint64_t> relay_peaks{0};
} // namespace Detail

inline void SetRelayPeaks(RelayPeaks peaks) {
    Detail::relay_peaks.store((std::uint64_t{peaks.pair_bytes} << 32) | peaks.tunnel_bytes_per_member);
}

inline RelayPeaks GetRelayPeaks() {
    const auto packed = Detail::relay_peaks.load();
    return {static_cast<std::uint32_t>(packed >> 32), static_cast<std::uint32_t>(packed)};
}

} // namespace Network::P2P
