// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Bootstrap name resolution off the packet loop. Start() launches one helper per "host:port" name at once (in
// parallel with the room key derivation); the session loop collects finished answers with Take(), which never
// blocks. getaddrinfo cannot be cancelled, so each helper is detached and only touches shared state; an answer
// after the deadline or after the resolver is gone is discarded.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "network/p2p/types.h"

namespace Network::P2P {

class BootstrapResolver {
public:
    struct Answer {
        std::size_t index = 0;    ///< Position of the name in the list given to Start().
        bool ok = false;          ///< False: lookup failed.
        std::uint64_t ms = 0;     ///< Time from Start() to the answer.
        std::vector<Endpoint> addresses; ///< IPv4, at most MaxPerName.
    };
    static constexpr std::size_t MaxPerName = 16;

    BootstrapResolver() = default;
    ~BootstrapResolver();
    BootstrapResolver(const BootstrapResolver&) = delete;
    BootstrapResolver& operator=(const BootstrapResolver&) = delete;

    /// Starts every lookup at once. Names past the deadline count as failed. Returns how many started.
    std::size_t Start(const std::vector<std::string>& names, std::uint64_t timeout_ms);

    /// Finished answers since the last call (non-blocking). Names whose deadline has passed come back failed.
    std::vector<Answer> Take();

    /// Every name has been answered or has timed out.
    bool Done() const;

    std::size_t Size() const {
        return total;
    }

private:
    struct Shared;
    std::shared_ptr<Shared> shared;
    std::vector<bool> reported;
    std::size_t total = 0;
    std::size_t reported_count = 0;
    std::uint64_t start_ms = 0;
    std::uint64_t deadline_ms = 0;
};

} // namespace Network::P2P
