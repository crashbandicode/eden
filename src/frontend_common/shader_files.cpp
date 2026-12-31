// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <system_error>

#include "frontend_common/shader_files.h"

import common.fs;

namespace FrontendCommon::ShaderFiles {
namespace {

std::filesystem::path Directory(u64 program_id) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) /
           std::format("{:016x}", program_id);
}

} // Anonymous namespace

std::optional<Kind> ParseKind(std::string_view name) {
    if (name == "translated") {
        return Kind::Translated;
    }
    if (name == "driver") {
        return Kind::Driver;
    }
    if (name == "vulkan") {
        return Kind::Vulkan;
    }
    if (name == "all") {
        return Kind::All;
    }
    return std::nullopt;
}

std::vector<File> List(u64 program_id) {
    std::vector<File> files;
    std::error_code ec;
    for (std::filesystem::directory_iterator it{Directory(program_id), ec}, end; !ec && it != end;
         it.increment(ec)) {
        std::error_code entry_ec;
        const auto bytes{it->is_regular_file(entry_ec) ? it->file_size(entry_ec) : 0};
        if (!entry_ec) {
            files.push_back({Common::FS::PathToUTF8String(it->path().filename()), bytes});
        }
    }
    std::ranges::sort(files, {}, &File::name);
    return files;
}

bool Clear(u64 program_id, Kind kind) {
    const auto directory{Directory(program_id)};
    std::error_code ec;
    if (kind == Kind::All) {
        std::filesystem::remove_all(directory, ec);
        return !ec;
    }
    bool ok{true};
    const auto remove{[&](const char* name) {
        std::filesystem::remove(directory / name, ec);
        ok &= !ec;
    }};
    if (kind != Kind::Driver) {
        remove("vulkan_shaders.bin");
        remove("vulkan_shaders.bin.tmp");
    }
    if (kind != Kind::Translated) {
        remove("vulkan_pipelines.bin");
    }
    if (kind == Kind::Vulkan) {
        remove("vulkan.bin");
    }
    return ok;
}

std::optional<u64> ParseProgramId(std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
    }
    u64 program_id{};
    const auto [end, error]{std::from_chars(text.data(), text.data() + text.size(), program_id, 16)};
    if (text.empty() || text.size() > 16 || error != std::errc{} ||
        end != text.data() + text.size() || program_id == 0) {
        return std::nullopt;
    }
    return program_id;
}

} // namespace FrontendCommon::ShaderFiles
