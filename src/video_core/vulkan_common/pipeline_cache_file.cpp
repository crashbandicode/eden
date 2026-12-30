// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fstream>
#include <system_error>
#include <type_traits>

#include "common/logging.h"
#include "video_core/vulkan_common/pipeline_cache_file.h"

import common.fs;
import common.hash;
import common.types;

namespace Vulkan {
namespace {

struct Header {
    PipelineCacheMagic magic;
    u32 version;
    u32 reserved;
    u64 payload_size;
    u64 payload_hash;
};
static_assert(sizeof(Header) == 32 && std::has_unique_object_representations_v<Header>);

std::filesystem::path TemporaryName(std::filesystem::path filename) {
    filename += ".tmp";
    return filename;
}

std::optional<std::vector<char>> ReadPayload(std::ifstream& file, const PipelineCacheMagic& magic,
                                             u32 version) {
    const std::streamoff end{file.tellg()};
    if (end < static_cast<std::streamoff>(sizeof(Header))) {
        return std::nullopt;
    }
    Header header;
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!file || header.magic != magic || header.version != version ||
        header.payload_size != static_cast<u64>(end) - sizeof(header)) {
        return std::nullopt;
    }
    std::vector<char> payload(static_cast<size_t>(header.payload_size));
    file.read(payload.data(), static_cast<std::streamsize>(payload.size()));
    if (!file || header.payload_hash != Common::CityHash64(payload.data(), payload.size())) {
        return std::nullopt;
    }
    return payload;
}

} // Anonymous namespace

std::optional<std::vector<char>> ReadPipelineCacheFile(const std::filesystem::path& filename,
                                                       const PipelineCacheMagic& magic,
                                                       u32 version) {
    void(Common::FS::RemoveFile(TemporaryName(filename)));

    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return std::nullopt;
    }
    auto payload = ReadPayload(file, magic, version);
    file.close();
    if (!payload) {
        LOG_WARNING(Render_Vulkan, "Deleting old or damaged pipeline cache file {}",
                    Common::FS::PathToUTF8String(filename));
        void(Common::FS::RemoveFile(filename));
    }
    return payload;
}

bool WritePipelineCacheFile(const std::filesystem::path& filename, const PipelineCacheMagic& magic,
                            u32 version, std::span<const char> payload) {
    const Header header{
        .magic = magic,
        .version = version,
        .reserved = 0,
        .payload_size = payload.size(),
        .payload_hash = Common::CityHash64(payload.data(), payload.size()),
    };
    const auto temporary = TemporaryName(filename);
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(&header), sizeof(header))
        .write(payload.data(), static_cast<std::streamsize>(payload.size()))
        .flush();
    file.close();

    // Not synced to the disk: after a power cut the hash rejects a partly stored file.
    std::error_code ec;
    if (file) {
        // Replaces the previous file in one step, unlike Common::FS::RenameFile, which refuses to.
        std::filesystem::rename(temporary, filename, ec);
    }
    if (!file || ec) {
        LOG_ERROR(Render_Vulkan, "Failed to write pipeline cache file {}",
                  Common::FS::PathToUTF8String(filename));
        void(Common::FS::RemoveFile(temporary));
        return false;
    }
    return true;
}

} // namespace Vulkan
