// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>

namespace Network::P2P {

/// Fills the buffer from the operating system's CSPRNG. Returns false if it is unavailable.
bool OsRandomBytes(void* buffer, std::size_t size);

} // namespace Network::P2P
