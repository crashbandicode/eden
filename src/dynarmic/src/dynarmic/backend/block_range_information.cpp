// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/block_range_information.h"

#include <algorithm>

#include <boost/icl/interval_set.hpp>

import common.types;
import common.container;

namespace Dynarmic::Backend {

template<typename P>
void BlockRangeInformation<P>::AddRange(boost::icl::discrete_interval<P> range, IR::LocationDescriptor location) {
    if (!boost::icl::is_empty(range)) {
        const P first = boost::icl::first(range);
        const P last = boost::icl::last(range);
        max_span = std::max<P>(max_span, last - first);
        ranges.emplace(first, Range{last, location});
    }
}

template<typename P>
void BlockRangeInformation<P>::ClearCache() {
    ranges.clear();
    max_span = 0;
}

template<typename P>
::Common::unordered_set<IR::LocationDescriptor> BlockRangeInformation<P>::InvalidateRanges(const boost::icl::interval_set<P>& invalidated) {
    ::Common::unordered_set<IR::LocationDescriptor> erase_locations;
    for (const auto& interval : invalidated) {
        if (ranges.empty()) {
            break;
        }
        if (boost::icl::is_empty(interval)) {
            continue;
        }
        const P lo = boost::icl::first(interval);
        const P hi = boost::icl::last(interval);
        // An overlapping range starts at most max_span below lo and no later than hi.
        auto it = ranges.lower_bound(lo > max_span ? lo - max_span : P{0});
        const auto end = ranges.upper_bound(hi);
        while (it != end) {
            if (it->second.last >= lo) {
                erase_locations.insert(it->second.location);
                it = ranges.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (ranges.empty()) {
        max_span = 0;
    }
    return erase_locations;
}
template class BlockRangeInformation<u32>;
template class BlockRangeInformation<u64>;

}  // namespace Dynarmic::Backend
