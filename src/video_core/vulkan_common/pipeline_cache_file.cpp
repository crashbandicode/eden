// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fstream>

#include "video_core/vulkan_common/pipeline_cache_file.h"

namespace Vulkan {

// Today's reading and writing of the two files, moved here unchanged for the red test.

std::optional<std::vector<char>> ReadPipelineCacheFile(const std::filesystem::path& filename,
                                                       const PipelineCacheMagic& magic,
                                                       u32 version) {
    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return std::nullopt;
    }
    const auto total = static_cast<size_t>(file.tellg());
    file.seekg(0, std::ios::beg);
    PipelineCacheMagic file_magic{};
    u32 file_version{};
    file.read(file_magic.data(), file_magic.size())
        .read(reinterpret_cast<char*>(&file_version), sizeof(file_version));
    if (!file || file_magic != magic || file_version != version) {
        return std::nullopt;
    }
    std::vector<char> payload(total - file_magic.size() - sizeof(file_version));
    file.read(payload.data(), static_cast<std::streamsize>(payload.size()));
    return payload;
}

bool WritePipelineCacheFile(const std::filesystem::path& filename, const PipelineCacheMagic& magic,
                            u32 version, std::span<const char> payload) {
    std::ofstream file(filename, std::ios::binary | std::ios::trunc);
    file.write(magic.data(), magic.size())
        .write(reinterpret_cast<const char*>(&version), sizeof(version))
        .write(payload.data(), static_cast<std::streamsize>(payload.size()));
    return file.good();
}

} // namespace Vulkan
