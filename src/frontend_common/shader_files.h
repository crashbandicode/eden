// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

import common.types;

namespace FrontendCommon::ShaderFiles {

/// The files a game's shaders are kept in
enum class Kind {
    Translated, ///< Vulkan shaders translated by Eden
    Driver,     ///< Pipelines compiled by the Vulkan driver
    Vulkan,     ///< The list of Vulkan pipelines and all that is made from it
    All,        ///< Everything, OpenGL included
};
[[nodiscard]] std::optional<Kind> ParseKind(std::string_view name);

struct File {
    std::string name;
    u64 bytes{};
};
[[nodiscard]] std::vector<File> List(u64 program_id);

/// Deletes the files of a kind. The game must not run. Returns false when a file is still there.
bool Clear(u64 program_id, Kind kind);

/// A program id as the shader folders are named, 16 hexadecimal digits at most
[[nodiscard]] std::optional<u64> ParseProgramId(std::string_view text);

} // namespace FrontendCommon::ShaderFiles
