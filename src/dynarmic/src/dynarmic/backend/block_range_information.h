// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <map>

#include <boost/icl/interval_set.hpp>

#include "dynarmic/ir/location_descriptor.h"

import common.container;

namespace Dynarmic::Backend {

template<typename P>
class BlockRangeInformation {
public:
    void AddRange(boost::icl::discrete_interval<P> range, IR::LocationDescriptor location);
    void ClearCache();
    ::Common::unordered_set<IR::LocationDescriptor> InvalidateRanges(const boost::icl::interval_set<P>& invalidated);

private:
    /// The guest code [first, last] a block was translated from, indexed by first so that
    /// invalidating a small range (the guest invalidates one cache line per call) does not scan
    /// every block. Entries overlapping an invalidated range are erased. An interval map of block
    /// sets held ~300 bytes per block.
    struct Range {
        P last;
        IR::LocationDescriptor location;
    };
    std::multimap<P, Range> ranges;
    /// Upper bound of last - first over all held ranges; bounds how far below an invalidated
    /// range a start can lie and still overlap it.
    P max_span = 0;
};

}  // namespace Dynarmic::Backend
