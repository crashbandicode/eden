// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "video_core/shader_environment.h"
#include "video_core/vulkan_common/pipeline_cache_file.h"

import common.types;

namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<char>;

constexpr Vulkan::PipelineCacheMagic MAGIC{'e', 'd', 'e', 'n', 't', 'e', 's', 't'};
constexpr u32 VERSION = 7;
constexpr size_t HEADER_SIZE = 32;
constexpr size_t SIZE_OFFSET = 16;
constexpr size_t CHECKSUM_OFFSET = 24;

struct TempDir {
    fs::path path{fs::temp_directory_path() /
                  ("eden-pipeline-cache-test-" +
                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))};
    TempDir() {
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    size_t Entries() const {
        return static_cast<size_t>(
            std::distance(fs::directory_iterator{path}, fs::directory_iterator{}));
    }
};

Bytes Payload(size_t size) {
    Bytes payload(size);
    for (size_t i = 0; i < size; ++i) {
        payload[i] = static_cast<char>(i * 31 + i / 256 + 1);
    }
    return payload;
}

Bytes Load(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return Bytes{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

void Store(const fs::path& path, const Bytes& data, size_t size) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(data.data(), static_cast<std::streamsize>(size));
    REQUIRE(file.good());
}

auto Read(const fs::path& path, u32 version = VERSION) {
    return Vulkan::ReadPipelineCacheFile(path, MAGIC, version);
}

template <typename T>
void Append(Bytes& out, const T& value) {
    const auto* const data = reinterpret_cast<const char*>(&value);
    out.insert(out.end(), data, data + sizeof(value));
}
} // Anonymous namespace

TEST_CASE("PipelineCacheFile: a complete file is returned and replaced", "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "cache.bin";
    REQUIRE_FALSE(Read(path));
    for (const size_t size : {size_t{0}, size_t{1}, size_t{4096}, size_t{100'000}, size_t{300}}) {
        const auto payload = Payload(size);
        REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, payload));
        const auto read = Read(path);
        REQUIRE(read);
        REQUIRE(*read == payload);
        REQUIRE(dir.Entries() == 1);
    }
}

TEST_CASE("PipelineCacheFile: a cut-off file is deleted", "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "cache.bin";
    for (const size_t payload_size : {size_t{200}, size_t{20'000}}) {
        REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, Payload(payload_size)));
        const auto complete = Load(path);
        // Every place of the small file; the write buffer's page borders in the large one.
        const size_t step = payload_size == 200 ? 1 : 4096;
        size_t accepted{};
        size_t kept{};
        for (size_t size = 0; size < complete.size(); size += step) {
            Store(path, complete, size);
            accepted += Read(path).has_value();
            kept += fs::exists(path);
        }
        CHECK(accepted == 0);
        CHECK(kept == 0);
    }
}

TEST_CASE("PipelineCacheFile: a changed file is deleted", "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "cache.bin";
    REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, Payload(500)));
    auto data = Load(path);
    SECTION("wrong magic") {
        data[0] ^= 1;
    }
    SECTION("old version") {
        const u32 old_version = VERSION - 1;
        std::memcpy(data.data() + sizeof(MAGIC), &old_version, sizeof(old_version));
    }
    SECTION("wrong length") {
        data[SIZE_OFFSET] ^= 1;
    }
    SECTION("huge length") {
        data[SIZE_OFFSET + 7] = 0x7f;
    }
    SECTION("wrong checksum") {
        data[CHECKSUM_OFFSET] ^= 1;
    }
    SECTION("changed payload") {
        data[HEADER_SIZE + 250] ^= 1;
    }
    SECTION("zeroed end") {
        std::fill(data.end() - 100, data.end(), '\0');
    }
    SECTION("trailing data") {
        data.push_back('x');
    }
    Store(path, data, data.size());
    CHECK_FALSE(Read(path));
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("PipelineCacheFile: the format without length and checksum is deleted",
          "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "cache.bin";
    Bytes data;
    Append(data, MAGIC);
    Append(data, VERSION - 1);
    const auto payload = Payload(5000);
    data.insert(data.end(), payload.begin(), payload.end());
    Store(path, data, data.size());
    CHECK_FALSE(Read(path));
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("PipelineCacheFile: an unfinished write leaves the previous file usable",
          "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "cache.bin";
    const auto payload = Payload(5000);
    REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, payload));
    auto temporary = path;
    temporary += ".tmp";
    SECTION("found by the next read") {
        Store(temporary, Payload(4096), 4096);
        const auto read = Read(path);
        REQUIRE(read);
        CHECK(*read == payload);
    }
    SECTION("found by the next read without a cache file") {
        fs::rename(path, temporary);
        CHECK_FALSE(Read(path));
        CHECK(dir.Entries() == 0);
        REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, payload));
    }
    SECTION("found by the next write") {
        Store(temporary, Payload(9000), 9000);
        REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, Payload(10)));
        const auto read = Read(path);
        REQUIRE(read);
        CHECK(*read == Payload(10));
    }
    CHECK(dir.Entries() == 1);
}

TEST_CASE("PipelineCacheFile: a failed write leaves no file", "[video_core][pipeline-cache]") {
    const TempDir dir;
    CHECK_FALSE(Vulkan::WritePipelineCacheFile(dir.path / "missing" / "cache.bin", MAGIC, VERSION,
                                               Payload(10)));
    // The rename fails: the name is taken by a folder that is not empty.
    const auto taken = dir.path / "taken";
    fs::create_directories(taken / "inside");
    CHECK_FALSE(Vulkan::WritePipelineCacheFile(taken, MAGIC, VERSION, Payload(10)));
    CHECK(dir.Entries() == 1);
}

TEST_CASE("PipelineCacheFile: large driver cache round trip", "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "vulkan_pipelines.bin";
    const auto data = Payload(60 * 1024 * 1024 + 7);
    REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, data));
    const auto loaded = Read(path);
    REQUIRE(loaded);
    CHECK(*loaded == data);
}

#ifndef _WIN32
TEST_CASE("PipelineCacheFile: another writer owns the pending replacement",
          "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "vulkan_static_pipelines.bin";
    const auto temporary = dir.path / "vulkan_static_pipelines.bin.tmp";
    const auto previous = Payload(65);
    REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, previous));
    const int fd = ::open(dir.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(::flock(fd, LOCK_EX | LOCK_NB) == 0);
    const auto partial = Payload(123);
    Store(temporary, partial, partial.size());
    CHECK(Read(path) == previous);
    CHECK(fs::exists(temporary));
    CHECK_FALSE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, Payload(128)));
    CHECK(Load(temporary) == partial);
    CHECK(Read(path) == previous);
    REQUIRE(::close(fd) == 0);
    CHECK(Read(path) == previous);
    CHECK_FALSE(fs::exists(temporary));
}
#endif

TEST_CASE("LoadPipelines: zeroed record never dispatches an empty environment list",
          "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "vulkan.bin";
    Bytes list;
    Append(list, std::array<char, 8>{'y', 'u', 'z', 'u', 'c', 'a', 'c', 'h'});
    Append(list, VERSION);
    Append(list, std::array<char, 32>{});
    Store(path, list, list.size());
    REQUIRE(Load(path) == list);
    size_t loaded{};
    REQUIRE_NOTHROW(VideoCommon::LoadPipelines(
        std::stop_token{}, path, VERSION,
        [&](std::ifstream&, VideoCommon::FileEnvironment) { ++loaded; },
        [&](std::ifstream&, std::vector<VideoCommon::FileEnvironment>) { ++loaded; }));
    CHECK(loaded == 0);
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("LoadPipelines: a cut-off list ends the load without an exception", "[video_core][pipeline-cache]") {
    constexpr size_t KEY_SIZE = 24;
    Bytes record;
    Append(record, u32{1}); // environments
    Append(record, u64{16}); // code size
    for (int i = 0; i < 4; ++i) {
        Append(record, u64{1}); // texture types, pixel formats, constant buffer values, replacements
    }
    for (int i = 0; i < 6; ++i) {
        Append(record, u32{8}); // local memory size to viewport transform state
    }
    Append(record, Shader::Stage::Compute);
    Append(record, std::array<u64, 2>{});
    Append(record, u32{1});
    Append(record, Shader::TextureType{});
    Append(record, u32{1});
    Append(record, Shader::TexturePixelFormat{});
    Append(record, u64{1});
    Append(record, u32{1});
    Append(record, u64{1});
    Append(record, Shader::ReplaceConstant{});
    Append(record, std::array<u32, 4>{1, 1, 1, 0}); // workgroup size, shared memory size
    Append(record, std::array<char, KEY_SIZE>{});

    Bytes list;
    Append(list, std::array<char, 8>{'y', 'u', 'z', 'u', 'c', 'a', 'c', 'h'});
    Append(list, VERSION);
    const size_t first = list.size();
    list.insert(list.end(), record.begin(), record.end());
    list.insert(list.end(), record.begin(), record.end());

    const TempDir dir;
    const auto path = dir.path / "vulkan.bin";
    for (size_t size = 0; size <= list.size(); ++size) {
        Store(path, list, size);
        size_t loaded{};
        size_t graphics{};
        REQUIRE_NOTHROW(VideoCommon::LoadPipelines(
            std::stop_token{}, path, VERSION,
            [&](std::ifstream& file, VideoCommon::FileEnvironment) {
                std::array<char, KEY_SIZE> key;
                file.read(key.data(), key.size());
                ++loaded;
            },
            [&](std::ifstream&, std::vector<VideoCommon::FileEnvironment>) { ++graphics; }));
        const bool whole = size >= first && (size - first) % record.size() == 0;
        REQUIRE(loaded == (size < first ? 0 : (size - first) / record.size()));
        REQUIRE(graphics == 0);
        REQUIRE(fs::exists(path) == whole);
    }
}
