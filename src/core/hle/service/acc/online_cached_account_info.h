// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace Service::Account {

// NasUserBaseForApplication returned by GetNintendoAccountUserResourceCacheForApplication.
// The SDK's CachedNintendoAccountInfo::GetBirthday reads a NUL-terminated "YYYY-MM-DD" date from
// offset zero; games split it at the two '-' (an empty date makes SSBU throw std::out_of_range).
// A fixed neutral birthday, no country (0x20) and no other account data.
inline constexpr std::size_t OnlineCachedAccountInfoSize = 0x68;

inline constexpr auto OnlineCachedAccountInfo = [] {
    std::array<std::uint8_t, OnlineCachedAccountInfoSize> data{};
    constexpr char birthday[] = "2000-01-01";
    for (std::size_t i = 0; i < sizeof(birthday); ++i) {
        data[i] = static_cast<std::uint8_t>(birthday[i]);
    }
    return data;
}();

} // namespace Service::Account
