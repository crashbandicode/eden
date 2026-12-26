// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <random>
#include <set>
#include <vector>

#include <boost/icl/interval_set.hpp>

#include "dynarmic/backend/block_range_information.h"

using namespace Dynarmic;

namespace {

template<typename P>
struct Reference {
    struct Entry {
        P first;
        P last;
        u64 location;
    };
    std::vector<Entry> entries;

    std::set<u64> Invalidate(const boost::icl::interval_set<P>& invalidated) {
        std::set<u64> result;
        std::erase_if(entries, [&](const Entry& e) {
            if (boost::icl::intersects(invalidated, boost::icl::discrete_interval<P>::closed(e.first, e.last))) {
                result.insert(e.location);
                return true;
            }
            return false;
        });
        return result;
    }
};

template<typename P>
std::set<u64> ToSet(const ::Common::unordered_set<IR::LocationDescriptor>& locations) {
    std::set<u64> result;
    for (const auto& l : locations) {
        result.insert(l.Value());
    }
    return result;
}

template<typename P>
void RandomizedAgainstReference(u64 seed, P space) {
    std::mt19937_64 rng(seed);
    Backend::BlockRangeInformation<P> info;
    Reference<P> ref;
    u64 next_location = 1;

    for (int round = 0; round < 400; round++) {
        const int adds = int(rng() % 40);
        for (int i = 0; i < adds; i++) {
            const P first = P(rng() % space);
            // Mostly small blocks, occasionally a huge one and occasionally one at the very top.
            P length = P(rng() % 64);
            if (rng() % 50 == 0) {
                length = P(rng() % space);
            }
            const P last = (first + length < first || first + length >= space + 64) ? P(space) : P(first + length);
            const u64 location = next_location++;
            if (rng() % 10 == 0 && next_location > 2) {
                // A block with several ranges.
                const u64 again = 1 + rng() % (next_location - 2);
                info.AddRange(boost::icl::discrete_interval<P>::closed(first, last), IR::LocationDescriptor{again});
                ref.entries.push_back({first, last, again});
                continue;
            }
            info.AddRange(boost::icl::discrete_interval<P>::closed(first, last), IR::LocationDescriptor{location});
            ref.entries.push_back({first, last, location});
        }
        if (rng() % 97 == 0) {
            // Empty ranges are ignored.
            info.AddRange(boost::icl::discrete_interval<P>::right_open(5, 5), IR::LocationDescriptor{999999});
        }
        boost::icl::interval_set<P> invalidated;
        const int n = int(rng() % 4);
        for (int i = 0; i < n; i++) {
            const P a = P(rng() % space);
            const P delta = P(rng() % (rng() % 5 == 0 ? 4096 : 64));
            const P b = P(a + std::min<P>(delta, P(std::numeric_limits<P>::max() - 1 - a)));
            switch (rng() % 3) {
            case 0:
                invalidated.add(boost::icl::discrete_interval<P>::closed(a, std::max(a, b)));
                break;
            case 1:
                invalidated.add(boost::icl::discrete_interval<P>::right_open(a, std::max<P>(a, b) + 1));
                break;
            default:
                invalidated.add(boost::icl::discrete_interval<P>::right_open(a, b));
                break;
            }
        }
        REQUIRE(ToSet<P>(info.InvalidateRanges(invalidated)) == ref.Invalidate(invalidated));
        if (round % 100 == 99) {
            info.ClearCache();
            ref.entries.clear();
        }
    }
    // Round 399 cleared both maps above, so this final full-range check runs on an empty map; the
    // per-round comparisons above are what check populated maps (against partial ranges only).
    boost::icl::interval_set<P> all;
    all.add(boost::icl::discrete_interval<P>::closed(P(0), std::numeric_limits<P>::max()));
    REQUIRE(ToSet<P>(info.InvalidateRanges(all)) == ref.Invalidate(all));
    REQUIRE(info.InvalidateRanges(all).empty());
}

}  // namespace

TEST_CASE("BlockRangeInformation: matches a brute-force reference (u64)", "[block_range_information]") {
    for (u64 seed = 1; seed <= 8; seed++) {
        RandomizedAgainstReference<u64>(seed, 100000);
    }
    RandomizedAgainstReference<u64>(100, std::numeric_limits<u64>::max() - 1024);
}

TEST_CASE("BlockRangeInformation: matches a brute-force reference (u32)", "[block_range_information]") {
    for (u32 seed = 1; seed <= 8; seed++) {
        RandomizedAgainstReference<u32>(seed, 100000);
    }
    RandomizedAgainstReference<u32>(100, std::numeric_limits<u32>::max() - 1024);
}

TEST_CASE("BlockRangeInformation: boundaries", "[block_range_information]") {
    Backend::BlockRangeInformation<u64> info;
    info.AddRange(boost::icl::discrete_interval<u64>::closed(100, 199), IR::LocationDescriptor{1});
    info.AddRange(boost::icl::discrete_interval<u64>::right_open(200, 300), IR::LocationDescriptor{2});
    const auto line = [](u64 a, u64 b) {
        boost::icl::interval_set<u64> s;
        s.add(boost::icl::discrete_interval<u64>::right_open(a, b));
        return s;
    };
    REQUIRE(info.InvalidateRanges(line(0, 100)).empty());
    REQUIRE(info.InvalidateRanges(line(300, 364)).empty());
    REQUIRE(ToSet<u64>(info.InvalidateRanges(line(199, 200))) == std::set<u64>{1});
    REQUIRE(ToSet<u64>(info.InvalidateRanges(line(299, 300))) == std::set<u64>{2});
    REQUIRE(info.InvalidateRanges(line(0, 1000)).empty());
}

TEST_CASE("BlockRangeInformation: scale, 50,000 invalidations over 100,000 blocks", "[block_range_information]") {
    constexpr u64 count = 100000;
    Backend::BlockRangeInformation<u64> info;
    for (u64 i = 0; i < count; i++) {
        const u64 start = 0x8000000 + i * 32;
        info.AddRange(boost::icl::discrete_interval<u64>::right_open(start, start + 32), IR::LocationDescriptor{i});
    }
    const auto begin = std::chrono::steady_clock::now();
    std::set<u64> seen;
    for (u64 i = 0; i < count / 2; i++) {
        boost::icl::interval_set<u64> line;
        const u64 start = 0x8000000 + i * 64;
        line.add(boost::icl::discrete_interval<u64>::right_open(start, start + 64));
        const auto found = info.InvalidateRanges(line);
        // Each 64-byte line holds exactly two 32-byte blocks.
        REQUIRE(found.size() == 2);
        for (const auto& l : found) {
            seen.insert(l.Value());
        }
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    REQUIRE(seen.size() == count);
    // A scan of every block per call would need 5e9 predicate calls here (many seconds).
    INFO("scale invalidation took " << elapsed << " s");
    REQUIRE(elapsed < 2.0);
}