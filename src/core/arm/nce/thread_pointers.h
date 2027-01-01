// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Core {

/// Where the guest's two thread pointers (TPIDR_EL0 and TPIDRRO_EL0) are kept with native code execution.
///
/// The scheduler puts those of the next thread into the context of the core. The guest's code reads them
/// from the parameters of the thread. So every run copies them there and back. A run that was asked for
/// can be refused before it begins, when an interrupt is waiting: then nothing was copied, and for a
/// thread that never ran before the parameters hold no pointers at all.

/// The guest's code starts to run
template <typename Context, typename Parameters>
void GiveThreadPointers(const Context& context, Parameters& parameters) {
    parameters.tpidr_el0 = context.tpidr_el0;
    parameters.tpidrro_el0 = context.tpidrro_el0;
}

/// The guest's code has stopped. It can only have changed the first one.
template <typename Context, typename Parameters>
void TakeThreadPointers(Context& context, const Parameters& parameters) {
    context.tpidr_el0 = parameters.tpidr_el0;
}

/// The core gives the thread back, after a run or after a refused one
template <typename Context, typename Parameters>
void ReleaseThreadPointers(Context& context, const Parameters& parameters) {
    context.tpidr_el0 = parameters.tpidr_el0;
    context.tpidrro_el0 = parameters.tpidrro_el0;
}

} // namespace Core
