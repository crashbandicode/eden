// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.2 volunteering, the caller's policy (CONTRACT-volunteer.md as corrected by Rulings 1281/1284). RED STUB: the
// declarations the tests use, with no behaviour yet.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Network::P2P::Volunteering {

inline constexpr const char* SettingName = "";
inline constexpr const char* SettingText = "";

inline constexpr std::uint32_t OptedIn = 1u;
inline constexpr std::uint32_t AllowNew = 2u;
inline constexpr std::uint32_t Reclaim = 4u;
inline constexpr std::uint32_t Refresh = 8u;
inline constexpr std::uint32_t CoreOk = 0u;

class Setting {
public:
    bool On() const {
        return false;
    }
    void Set(bool) {}
};

struct Inputs {
    bool setting = false;
    bool program_open = false;
    bool own_match = false;
    bool reclaim = false;
    bool refresh = false;
};

constexpr std::uint32_t ActivityFor(const Inputs&) {
    return 0;
}

enum class LocalGrant { None, BlockedPair, LatencyDetour };

constexpr bool Reclaims(LocalGrant) {
    return false;
}

constexpr bool OutsideMayForward(std::size_t, std::size_t) {
    return false;
}

struct RunnerCounts {
    std::uint64_t opened = 0, open_failed = 0, service_refused = 0;
    std::uint32_t last_refusal = 0;
};

template <class Core>
class Runner {
public:
    template <class Open>
    bool Turn(const Inputs&, std::uint64_t, Open&&) {
        return false;
    }
    bool Running() const {
        return false;
    }
    Core* Worker() {
        return nullptr;
    }
    RunnerCounts Counts() const {
        return {};
    }
};

} // namespace Network::P2P::Volunteering
