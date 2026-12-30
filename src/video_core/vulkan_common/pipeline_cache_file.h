// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

import common.types;

namespace Vulkan {

using PipelineCacheMagic = std::array<char, 8>;

/// Reads the driver data of a pipeline cache file. Drivers trust the sizes inside that data and read
/// past the end of a cut-off file, so only a complete, unchanged file of this version is returned.
/// Old or damaged files and interrupted writes are removed when no other replacement is in progress.
[[nodiscard]] std::optional<std::vector<char>> ReadPipelineCacheFile(
    const std::filesystem::path& filename, const PipelineCacheMagic& magic, u32 version);

/// Writes a pipeline cache file under a temporary name and renames it into place once it is complete.
/// On failure the previous file stays. Returns true when the new file is in place.
bool WritePipelineCacheFile(const std::filesystem::path& filename, const PipelineCacheMagic& magic,
                            u32 version, std::span<const char> payload);

} // namespace Vulkan
