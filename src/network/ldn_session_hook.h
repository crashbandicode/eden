// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R636 timing: the LDN service reports that the game's local-wireless session in the current room is connected, so
// a direct-connection session can mark the first gameplay frame after it. Plain header (like raw_intercept.h) so core
// can report without depending on the p2p library; nothing is installed outside a direct connection.

#pragma once

#include <atomic>

namespace Network::LdnSessionHook {

using Fn = void (*)() noexcept;

inline std::atomic<Fn> g_connected{nullptr};

/// Installed by the p2p library while it waits for this signal (nullptr clears it).
inline void Set(Fn fn) noexcept {
    g_connected.store(fn, std::memory_order_release);
}

/// Called by the LDN service when an LDN session over the room becomes connected (host: a station joined the
/// access point; station: connected to the host's network). Not on any per-frame path.
inline void NotifyConnected() noexcept {
    if (const Fn fn = g_connected.load(std::memory_order_acquire)) {
        fn();
    }
}

} // namespace Network::LdnSessionHook
