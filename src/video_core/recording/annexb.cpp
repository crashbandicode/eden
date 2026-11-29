// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>

#include "video_core/recording/annexb.h"

namespace VideoCore::Recording {
namespace {
std::pair<std::size_t, std::size_t> FindStart(std::span<const u8> data, std::size_t from) {
    for (std::size_t i = from; i + 2 < data.size(); ++i) {
        if (data[i] != 0 || data[i + 1] != 0) {
            continue;
        }
        if (data[i + 2] == 1) {
            return {i, 3};
        }
        if (i + 3 < data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
            return {i, 4};
        }
    }
    return {data.size(), 0};
}
} // namespace

std::vector<NalUnit> SplitAnnexB(std::span<const u8> data) {
    std::vector<NalUnit> units;
    auto [start, length] = FindStart(data, 0);
    while (length != 0) {
        const std::size_t first = start + length;
        const auto [next, next_length] = FindStart(data, first);
        std::size_t end = next;
        while (end > first && data[end - 1] == 0) {
            --end;
        }
        if (end > first) {
            units.push_back(
                {data.data() + first, end - first, static_cast<u8>(data[first] & 0x1f)});
        }
        start = next;
        length = next_length;
    }
    return units;
}

} // namespace VideoCore::Recording
