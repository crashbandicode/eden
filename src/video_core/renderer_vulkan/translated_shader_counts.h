// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

import common.types;

namespace Vulkan {

/// What the store did since a game was started. Read by the control interface.
struct TranslatedShaderCounts {
    std::atomic<u64> loaded{};     ///< Translations taken from the disk
    std::atomic<u64> translated{}; ///< Shaders translated because the disk had none
    std::atomic<u64> stored{};     ///< Translations given to the disk
    std::atomic<u64> damaged{};    ///< Entries refused because their bytes changed
    std::atomic<u64> compared{};   ///< Entries translated again and compared
    std::atomic<u64> different{};  ///< Of those, entries that were not the same
    std::atomic<bool> active{};

    void Reset() noexcept;
};
[[nodiscard]] TranslatedShaderCounts& GetTranslatedShaderCounts() noexcept;

} // namespace Vulkan
