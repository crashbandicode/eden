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

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <cerrno>
#include <csignal>
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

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

// Locks the replacement of a cache file the way another Eden instance does.
class OtherInstance {
public:
    explicit OtherInstance(const fs::path& path) {
#ifdef _WIN32
        lock = ::CreateFileW((path.wstring() + L".lock").c_str(), DELETE, 0, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        REQUIRE(lock != INVALID_HANDLE_VALUE);
#else
        lock = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        REQUIRE(lock >= 0);
        REQUIRE(::flock(lock, LOCK_EX | LOCK_NB) == 0);
#endif
    }
    void Leave() {
#ifdef _WIN32
        REQUIRE(::CloseHandle(lock));
#else
        REQUIRE(::close(lock) == 0);
#endif
    }

private:
#ifdef _WIN32
    HANDLE lock;
#else
    int lock;
#endif
};

#ifdef __linux__
int flock_error{};
#endif
} // Anonymous namespace

#ifdef __linux__
// Stands in for the C library's function in this program: a storage that cannot lock.
extern "C" int flock(int fd, int operation) noexcept {
    if (flock_error != 0) {
        errno = flock_error;
        return -1;
    }
    return static_cast<int>(::syscall(SYS_flock, fd, operation));
}
#endif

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

TEST_CASE("PipelineCacheFile: another writer owns the pending replacement",
          "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "vulkan_static_pipelines.bin";
    const auto temporary = dir.path / "vulkan_static_pipelines.bin.tmp";
    const auto previous = Payload(65);
    REQUIRE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, previous));
    OtherInstance other{path};
    const auto partial = Payload(123);
    Store(temporary, partial, partial.size());
    CHECK(Read(path) == previous);
    CHECK(fs::exists(temporary));
    CHECK_FALSE(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, Payload(128)));
    CHECK(Load(temporary) == partial);
    CHECK(Read(path) == previous);
    other.Leave();
    CHECK(Read(path) == previous);
    CHECK_FALSE(fs::exists(temporary));
}

TEST_CASE("PipelineCacheFile: a storage without locks still saves and cleans up",
          "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "cache.bin";
    const auto temporary = dir.path / "cache.bin.tmp";
#ifdef _WIN32
    // The lock cannot be opened, but nobody holds it.
    fs::create_directories(dir.path / "cache.bin.lock");
#else
    SECTION("the folder cannot be opened") {
        fs::permissions(dir.path, fs::perms::owner_write | fs::perms::owner_exec);
    }
#ifdef __linux__
    SECTION("the lock is not supported") {
        flock_error = EOPNOTSUPP;
    }
    SECTION("the system has no locks left") {
        flock_error = ENOLCK;
    }
#endif
#endif
    CHECK(Vulkan::WritePipelineCacheFile(path, MAGIC, VERSION, Payload(300)));
    CHECK(Read(path) == Payload(300));
    Store(temporary, Payload(50), 50);
    CHECK(Read(path) == Payload(300));
    CHECK_FALSE(fs::exists(temporary));
    Store(path, Payload(100), 100);
    CHECK_FALSE(Read(path));
    CHECK_FALSE(fs::exists(path));
#ifdef __linux__
    flock_error = 0;
#endif
    fs::permissions(dir.path, fs::perms::owner_all);
}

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

// Two instances that append to the same list can mix their records.
TEST_CASE("LoadPipelines: a record with impossible sizes is discarded",
          "[video_core][pipeline-cache]") {
    Bytes list;
    Append(list, std::array<char, 8>{'y', 'u', 'z', 'u', 'c', 'a', 'c', 'h'});
    Append(list, VERSION);
    SECTION("environments") {
        Append(list, ~u32{0});
    }
    SECTION("more environments than shader programs") {
        Append(list, u32{7});
        for (int i = 0; i < 7; ++i) {
            Append(list, std::array<u64, 5>{});
            Append(list, std::array<u32, 6>{});
            Append(list, Shader::Stage::VertexB);
            Append(list, Shader::ProgramHeader{});
        }
    }
    SECTION("code") {
        Append(list, u32{1});
        Append(list, ~u64{0} / 2);
        Append(list, std::array<char, 128>{});
    }
    const TempDir dir;
    const auto path = dir.path / "vulkan.bin";
    Store(path, list, list.size());
    size_t loaded{};
    const auto load = [&] {
        VideoCommon::LoadPipelines(
            std::stop_token{}, path, VERSION,
            [&](std::ifstream&, VideoCommon::FileEnvironment) { ++loaded; },
            [&](std::ifstream&, std::vector<VideoCommon::FileEnvironment>) { ++loaded; });
    };
    CHECK_NOTHROW(load());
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

TEST_CASE("SerializePipeline: a list that cannot be opened stays", "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "vulkan.bin";
    const Bytes key = Payload(40);
    VideoCommon::SerializePipeline(key, {}, path, VERSION);
    const Bytes list = Load(path);
    REQUIRE(list.size() == 12 + 4 + key.size());

    fs::permissions(path, fs::perms::owner_read);
    VideoCommon::SerializePipeline(key, {}, path, VERSION);
    REQUIRE(fs::exists(path));
    CHECK(Load(path) == list);

    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
    VideoCommon::SerializePipeline(key, {}, path, VERSION);
    CHECK(Load(path).size() == list.size() + 4 + key.size());
}

#ifdef __linux__
TEST_CASE("SerializePipeline: a full disk costs only the new entry", "[video_core][pipeline-cache]") {
    const TempDir dir;
    const auto path = dir.path / "vulkan.bin";
    VideoCommon::SerializePipeline(Payload(40), {}, path, VERSION);
    const Bytes list = Load(path);

    // The file may grow by half an entry
    const size_t entry = GENERATE(size_t{100}, size_t{100'000});
    rlimit before{};
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &before) == 0);
    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    const rlimit full{.rlim_cur = list.size() + entry / 2, .rlim_max = before.rlim_max};
    const int limited = ::setrlimit(RLIMIT_FSIZE, &full);
    VideoCommon::SerializePipeline(Payload(entry), {}, path, VERSION);
    const int restored = ::setrlimit(RLIMIT_FSIZE, &before);
    std::signal(SIGXFSZ, handler);
    REQUIRE((limited == 0 && restored == 0));

    REQUIRE(fs::exists(path));
    CHECK(Load(path) == list);
}
#endif
