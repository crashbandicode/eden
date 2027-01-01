// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Translated shaders on the disk (vulkan_shaders.bin). A wrong shader must be impossible: whatever
// happens to the file or changes around it, the answer is the exact bytes that were stored or nothing.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/exception.h"
#include "video_core/renderer_vulkan/background_translations.h"
#include "video_core/renderer_vulkan/shader_translation.h"
#include "video_core/renderer_vulkan/translated_shader_store.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/shader_environment.h"

import common.types;

namespace {

using VideoCommon::FileEnvironment;
using Vulkan::TranslatedShaders;
using Vulkan::TranslatedShaderStore;
using Vulkan::TranslationDevice;
using Vulkan::TranslationKey;
using Vulkan::TranslationSettings;

struct TemporaryFile {
    TemporaryFile() {
        static int count = 0;
        dir = std::filesystem::temp_directory_path() /
              ("eden-shader-store-" + std::to_string(std::random_device{}()) + "-" +
               std::to_string(count++));
        std::filesystem::create_directories(dir);
        path = dir / "vulkan_shaders.bin";
    }
    ~TemporaryFile() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    std::vector<char> Read() const {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }
    void Write(const std::vector<char>& bytes) const {
        std::ofstream(path, std::ios::binary | std::ios::trunc)
            .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    std::filesystem::path dir;
    std::filesystem::path path;
};

TranslationKey Key(u64 number) {
    return {.hash = {number * 0x9E3779B97F4A7C15ULL, ~number}, .input_size = 100};
}

/// Bytes that belong to one number, partly random as shaders are
std::vector<char> Data(u64 number, size_t size = 700) {
    std::mt19937_64 random{number};
    std::vector<char> data(size);
    for (size_t index = 0; index < size; ++index) {
        data[index] = static_cast<char>(index % 3 == 0 ? random() : number);
    }
    return data;
}

/// Every answer is right or missing. Returns how many are there.
size_t CountRight(const std::filesystem::path& path, u64 count) {
    TranslatedShaderStore store{path};
    size_t right{};
    for (u64 number = 0; number < count; ++number) {
        if (const auto data{store.Load(Key(number))}) {
            REQUIRE(*data == Data(number));
            ++right;
        }
    }
    return right;
}

void Fill(const std::filesystem::path& path, u64 begin, u64 end) {
    TranslatedShaderStore store{path};
    for (u64 number = begin; number < end; ++number) {
        store.Store(Key(number), Data(number));
    }
}

struct GuestShader {
    std::vector<u64> code{1, 2, 3, 4};
    std::vector<std::pair<u32, Shader::TextureType>> textures{{8, Shader::TextureType::Color2D},
                                                              {16, Shader::TextureType::Color3D}};
    std::vector<std::pair<u32, Shader::TexturePixelFormat>> formats;
    std::vector<std::pair<u64, u32>> cbufs{{5, 50}, {6, 60}, {7, 70}};
    std::vector<std::pair<u64, Shader::ReplaceConstant>> replacements;
    u32 local_memory{};
    u32 texture_bound{2};
    u32 viewport_transform{1};
    std::array<u32, 20> sph{};

    /// As the pipeline list holds it
    FileEnvironment Environment() const {
        std::stringstream file(std::ios::in | std::ios::out | std::ios::binary);
        const auto add{[&file](const auto& value) {
            file.write(reinterpret_cast<const char*>(&value), sizeof(value));
        }};
        add(static_cast<u64>(code.size() * sizeof(u64)));
        add(static_cast<u64>(textures.size()));
        add(static_cast<u64>(formats.size()));
        add(static_cast<u64>(cbufs.size()));
        add(static_cast<u64>(replacements.size()));
        add(local_memory);
        add(texture_bound);
        add(u32{0});
        add(u32{0});
        add(static_cast<u32>(code.size() * sizeof(u64)));
        add(viewport_transform);
        add(Shader::Stage::VertexB);
        for (const u64 word : code) {
            add(word);
        }
        const auto add_all{[&add](const auto& entries) {
            for (const auto& [key, value] : entries) {
                add(key);
                add(value);
            }
        }};
        add_all(textures);
        add_all(formats);
        add_all(cbufs);
        add_all(replacements);
        add(sph);
        FileEnvironment env;
        env.Deserialize(file);
        REQUIRE(file);
        return env;
    }
};

TranslationKey KeyOf(const GuestShader& shader, const TranslationDevice& device = {},
                     const TranslationSettings& settings = {}, const std::string& version = "one",
                     const std::string& pipeline = "pipeline") {
    std::vector<FileEnvironment> envs;
    envs.push_back(shader.Environment());
    return Vulkan::MakeTranslationKey(Vulkan::HashTranslator(device, version), settings, pipeline,
                                      envs);
}

TranslatedShaders SomeShaders() {
    TranslatedShaders shaders;
    shaders[0].code = {0x07230203, 1, 2, 3};
    shaders[4].code = {0x07230203, 9};
    auto& info{shaders[4].info};
    info.uses_sample_id = true;
    info.uses_patches[29] = true;
    info.interpolation[31] = Shader::Interpolation::NoPerspective;
    info.loads.mask.set(511);
    info.legacy_stores_mapping[Shader::IR::Attribute::PositionX] = Shader::IR::Attribute::Generic3X;
    info.constant_buffer_mask = 0x8001;
    info.constant_buffer_used_sizes[17] = 0x1234;
    info.nvn_buffer_used.set(15);
    info.used_storage_buffer_types = Shader::IR::Type::U32 | Shader::IR::Type::F64;
    info.constant_buffer_descriptors.push_back({.index = 3, .count = 1});
    info.storage_buffers_descriptors.push_back(
        {.cbuf_index = 1, .cbuf_offset = 2, .count = 3, .is_written = true});
    info.texture_buffer_descriptors.push_back({.has_secondary = true, .size_shift = 4});
    info.image_buffer_descriptors.push_back({.format = Shader::ImageFormat::R32_UINT, .is_read = true});
    for (u32 index = 0; index < 20; ++index) {
        info.texture_descriptors.push_back(
            {.type = Shader::TextureType::ColorCube, .cbuf_offset = index, .index_shift = 5});
    }
    info.image_descriptors.push_back({.type = Shader::TextureType::Buffer, .count = 7});
    return shaders;
}

} // Anonymous namespace

TEST_CASE("Translated shaders: the key follows everything a translation depends on",
          "[video_core][shader-store]") {
    const GuestShader guest;
    const auto base{KeyOf(guest)};
    REQUIRE(base == KeyOf(guest));

    std::vector<TranslationKey> others;
    const auto with_guest{[&](const std::function<void(GuestShader&)>& change) {
        GuestShader changed;
        change(changed);
        others.push_back(KeyOf(changed));
    }};
    with_guest([](auto& s) { s.code[2] ^= 1; });
    with_guest([](auto& s) { s.code.push_back(5); });
    with_guest([](auto& s) { s.textures[0].second = Shader::TextureType::ColorCube; });
    with_guest([](auto& s) { s.textures[0].first = 9; });
    with_guest([](auto& s) { s.textures.pop_back(); });
    with_guest([](auto& s) { s.formats = {{8, Shader::TexturePixelFormat::R8_UINT}}; });
    with_guest([](auto& s) { s.cbufs[1].second = 61; });
    with_guest([](auto& s) { s.cbufs[1].first = 9; });
    with_guest([](auto& s) { s.replacements = {{6, Shader::ReplaceConstant::DrawID}}; });
    with_guest([](auto& s) { s.local_memory = 16; });
    with_guest([](auto& s) { s.texture_bound = 3; });
    with_guest([](auto& s) { s.viewport_transform = 0; });
    with_guest([](auto& s) { s.sph[19] = 1; });

    const auto with_device{[&](const std::function<void(TranslationDevice&)>& change) {
        TranslationDevice device;
        change(device);
        others.push_back(KeyOf(guest, device));
    }};
    with_device([](auto& d) { d.profile.supported_spirv = 0x00010600; });
    with_device([](auto& d) { d.profile.support_int8 = true; });
    with_device([](auto& d) { d.profile.support_int16 = true; });
    with_device([](auto& d) { d.profile.max_user_clip_distances = 8; });
    with_device([](auto& d) { d.host_info.min_ssbo_alignment = 64; });
    with_device([](auto& d) { d.host_info.support_float16 = true; });
    with_device([](auto& d) { d.host_info.support_attribute_texture_handle = true; });
    with_device([](auto& d) { d.driver_id = 1; });
    with_device([](auto& d) { d.driver_version = 1; });
    with_device([](auto& d) { d.has_transform_feedback = true; });
    with_device([](auto& d) { d.is_molten_vk = true; });
    with_device([](auto& d) { d.refuse_broken_patterns = true; });
    with_device([](auto& d) { d.max_shared_memory = 1; });

    others.push_back(KeyOf(guest, {}, {.up_scale = 2}));
    others.push_back(KeyOf(guest, {}, {.down_shift = 1}));
    others.push_back(KeyOf(guest, {}, {.rescaling = 1}));
    others.push_back(KeyOf(guest, {}, {.no_loop_safety_checks = 1}));
    others.push_back(KeyOf(guest, {}, {}, "two"));
    others.push_back(KeyOf(guest, {}, {}, "one", "pipelinf"));

    others.push_back(base);
    for (size_t a = 0; a < others.size(); ++a) {
        for (size_t b = 0; b < a; ++b) {
            CAPTURE(a, b);
            REQUIRE(others[a] != others[b]);
        }
    }
}

TEST_CASE("Translated shaders: the key does not follow the order of the list",
          "[video_core][shader-store]") {
    GuestShader turned;
    std::ranges::reverse(turned.cbufs);
    std::ranges::reverse(turned.textures);
    REQUIRE(KeyOf(turned) == KeyOf(GuestShader{}));
}

TEST_CASE("Translated shaders: written and read back", "[video_core][shader-store]") {
    const auto shaders{SomeShaders()};
    const auto bytes{Vulkan::EncodeTranslation(shaders)};
    const auto load_code{[&shaders](const TranslationKey& key) -> std::vector<u32> {
        for (const auto& stage : shaders) {
            if (!stage.code.empty() && Vulkan::MakeCodeKey(stage.code) == key) {
                return stage.code;
            }
        }
        return {};
    }};
    const auto read{Vulkan::DecodeTranslation(bytes, load_code)};
    REQUIRE(read);
    REQUIRE(Vulkan::EncodeTranslation(*read) == bytes);
    REQUIRE(*read == shaders);
    REQUIRE((*read)[0].code == shaders[0].code);
    REQUIRE((*read)[1].code.empty());
    REQUIRE((*read)[4].code == shaders[4].code);
    const auto& a{shaders[4].info};
    const auto& b{(*read)[4].info};
    REQUIRE(b.uses_sample_id);
    REQUIRE(a.uses_patches == b.uses_patches);
    REQUIRE(a.interpolation == b.interpolation);
    REQUIRE(a.loads.mask == b.loads.mask);
    REQUIRE(a.legacy_stores_mapping == b.legacy_stores_mapping);
    REQUIRE(a.constant_buffer_mask == b.constant_buffer_mask);
    REQUIRE(a.constant_buffer_used_sizes == b.constant_buffer_used_sizes);
    REQUIRE(a.nvn_buffer_used == b.nvn_buffer_used);
    REQUIRE(a.used_storage_buffer_types == b.used_storage_buffer_types);
    REQUIRE(a.constant_buffer_descriptors == b.constant_buffer_descriptors);
    REQUIRE(a.storage_buffers_descriptors == b.storage_buffers_descriptors);
    REQUIRE(a.texture_buffer_descriptors == b.texture_buffer_descriptors);
    REQUIRE(a.image_buffer_descriptors == b.image_buffer_descriptors);
    REQUIRE(a.texture_descriptors == b.texture_descriptors);
    REQUIRE(a.image_descriptors == b.image_descriptors);

    for (size_t size = 0; size < bytes.size(); ++size) {
        REQUIRE_FALSE(Vulkan::DecodeTranslation(std::span(bytes).first(size), load_code));
    }
    auto longer{bytes};
    longer.push_back(0);
    REQUIRE_FALSE(Vulkan::DecodeTranslation(longer, load_code));
    REQUIRE_FALSE(Vulkan::DecodeTranslation(bytes, [](const TranslationKey&) { return std::vector<u32>{}; }));

    auto other{shaders};
    other[4].info.texture_descriptors[3].index_cbuf_offset = 1;
    REQUIRE(other != shaders);
    other = shaders;
    other[4].code[1] ^= 1;
    REQUIRE(other != shaders);
}

TEST_CASE("Translated shaders: a module of several pipelines is kept once",
          "[video_core][shader-store]") {
    TemporaryFile file;
    std::mt19937 random{1};
    std::vector<TranslatedShaders> pipelines;
    TranslatedShaders shared{SomeShaders()};
    shared[0].code.resize(5000);
    std::ranges::generate(shared[0].code.begin() + 1, shared[0].code.end(), random);
    for (u32 index = 0; index < 20; ++index) {
        shared[4].code[1] = index;
        shared[4].info.constant_buffer_mask = index;
        pipelines.push_back(shared);
    }
    const auto store_all{[&] {
        TranslatedShaderStore store{file.path};
        for (u64 index = 0; index < pipelines.size(); ++index) {
            store.StoreTranslation(Key(index), pipelines[index]);
        }
    }};
    const auto count{[&] {
        TranslatedShaderStore store{file.path};
        size_t right{};
        for (u64 index = 0; index < pipelines.size(); ++index) {
            if (const auto read{store.LoadTranslation(Key(index))}) {
                REQUIRE(*read == pipelines[index]);
                ++right;
            }
        }
        return right;
    }};
    store_all();
    REQUIRE(std::filesystem::file_size(file.path) < 2 * 5000 * sizeof(u32));
    REQUIRE(count() == 20);

    // Damage in the shared module: no pipeline gets it, and it is written again
    auto damaged{file.Read()};
    damaged[10000] ^= 1;
    file.Write(damaged);
    REQUIRE(count() == 0);
    {
        TranslatedShaderStore store{file.path};
        for (u64 index = 0; index < pipelines.size(); ++index) {
            if (!store.LoadTranslation(Key(index))) {
                store.StoreTranslation(Key(index), pipelines[index]);
            }
        }
    }
    REQUIRE(count() == 20);
}

TEST_CASE("Translated shaders: found again by the next start", "[video_core][shader-store]") {
    TemporaryFile file;
    Fill(file.path, 0, 50);
    REQUIRE(CountRight(file.path, 50) == 50);
    Fill(file.path, 50, 60);
    REQUIRE(CountRight(file.path, 70) == 60);
    // Known entries are not written twice
    const auto size{std::filesystem::file_size(file.path)};
    Fill(file.path, 0, 60);
    REQUIRE(std::filesystem::file_size(file.path) == size);
}

TEST_CASE("Translated shaders: a changed byte costs one entry", "[video_core][shader-store]") {
    TemporaryFile file;
    Fill(file.path, 0, 8);
    const auto whole{file.Read()};
    REQUIRE(whole.size() > 8 * 300);
    for (size_t at = 0; at < whole.size(); ++at) {
        CAPTURE(at);
        auto damaged{whole};
        damaged[at] ^= static_cast<char>(1 << (at % 8));
        file.Write(damaged);
        const size_t right{CountRight(file.path, 8)};
        if (at < 16) {
            REQUIRE(right == 0); // The header of the file: another format
        } else {
            REQUIRE(right >= 7);
        }
    }
}

TEST_CASE("Translated shaders: a cut-off file keeps the entries before the cut",
          "[video_core][shader-store]") {
    TemporaryFile file;
    Fill(file.path, 0, 8);
    const auto whole{file.Read()};
    size_t last{};
    for (size_t size = 0; size <= whole.size(); size += 7) {
        CAPTURE(size);
        file.Write({whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(size)});
        const size_t right{CountRight(file.path, 8)};
        REQUIRE(right >= last);
        REQUIRE(right <= last + 1);
        last = right;

        // What is written after the interrupted write is found
        Fill(file.path, 0, 9);
        REQUIRE(CountRight(file.path, 9) == 9);
    }
}

TEST_CASE("Translated shaders: a damaged entry is replaced", "[video_core][shader-store]") {
    TemporaryFile file;
    Fill(file.path, 0, 3);
    auto damaged{file.Read()};
    damaged[damaged.size() / 2] ^= 4;
    file.Write(damaged);
    REQUIRE(CountRight(file.path, 3) == 2);
    {
        TranslatedShaderStore store{file.path};
        for (u64 number = 0; number < 3; ++number) {
            if (!store.Load(Key(number))) {
                store.Store(Key(number), Data(number));
            }
        }
    }
    REQUIRE(CountRight(file.path, 3) == 3);
}

TEST_CASE("Translated shaders: other files are not taken for ours", "[video_core][shader-store]") {
    TemporaryFile file;
    for (const std::string text : {"", "x", "something else, longer than a header of ours is"}) {
        file.Write({text.begin(), text.end()});
        REQUIRE(CountRight(file.path, 3) == 0);
        Fill(file.path, 0, 3);
        REQUIRE(CountRight(file.path, 3) == 3);
    }
    // No folder, no right to write: no error either
    const auto missing{file.dir / "missing" / "vulkan_shaders.bin"};
    Fill(missing, 0, 3);
    REQUIRE(CountRight(missing, 3) == 0);
}

TEST_CASE("Translated shaders: unwanted entries are dropped", "[video_core][shader-store]") {
    TemporaryFile file;
    constexpr size_t SIZE = 8192;
    const auto fill{[&](u64 begin, u64 end) {
        TranslatedShaderStore store{file.path};
        for (u64 number = begin; number < end; ++number) {
            store.Store(Key(number), Data(number, SIZE));
        }
    }};
    const auto start{[&](u64 begin, u64 end, bool complete) {
        TranslatedShaderStore store{file.path};
        size_t right{};
        for (u64 number = begin; number < end; ++number) {
            if (const auto data{store.Load(Key(number))}) {
                REQUIRE(*data == Data(number, SIZE));
                ++right;
            }
        }
        // Still taken after the load, for shaders the game brings
        store.Store(Key(1'000'000 + begin), Data(1'000'000 + begin, SIZE));
        store.FinishLoad(complete);
        return right;
    }};
    fill(0, 1000);
    const auto size{std::filesystem::file_size(file.path)};
    // A start that was stopped knows nothing about the rest
    REQUIRE(start(0, 100, false) == 100);
    REQUIRE(std::filesystem::file_size(file.path) >= size);
    // Few are unwanted: not worth writing the file again
    REQUIRE(start(0, 900, true) == 900);
    REQUIRE(std::filesystem::file_size(file.path) >= size);
    REQUIRE(start(0, 300, true) == 300);
    REQUIRE(std::filesystem::file_size(file.path) < size / 2);
    REQUIRE(start(0, 1000, true) == 300);
    REQUIRE_FALSE(std::filesystem::exists(file.dir / "vulkan_shaders.bin.tmp"));
}

TEST_CASE("Translated shaders: the file has a limit", "[video_core][shader-store]") {
    TemporaryFile file;
    constexpr u64 LIMIT = 100'000;
    for (int round = 0; round < 3; ++round) {
        TranslatedShaderStore store{file.path, LIMIT};
        for (u64 number = 0; number < 1000; ++number) {
            store.Store(Key(number), Data(number));
            store.Flush();
        }
        store.FinishLoad(true);
    }
    REQUIRE(std::filesystem::file_size(file.path) <= LIMIT);
    REQUIRE(CountRight(file.path, 1000) > 100);
}

TEST_CASE("Translated shaders: a file larger than ours is replaced, not read", "[video_core][shader-store]") {
    TemporaryFile file;
    constexpr u64 LIMIT = 1 << 20;
    Fill(file.path, 0, 5);
    // No blocks are used for the hole
    std::filesystem::resize_file(file.path, 64 * LIMIT);
    {
        TranslatedShaderStore store{file.path, LIMIT};
        REQUIRE_FALSE(store.Load(Key(1)));
        store.Store(Key(7), Data(7));
        store.FinishLoad(false);
        store.Store(Key(8), Data(8));
    }
    REQUIRE(std::filesystem::file_size(file.path) <= LIMIT);
    REQUIRE(CountRight(file.path, 10) == 2);

    // Also when a start brings nothing new
    std::filesystem::resize_file(file.path, 64 * LIMIT);
    TranslatedShaderStore{file.path, LIMIT}.FinishLoad(true);
    REQUIRE(std::filesystem::file_size(file.path) <= LIMIT);
}

TEST_CASE("Translated shaders: closing a game does not wait for what is still to be translated",
          "[video_core][shader-store]") {
    std::atomic<int> done{};
    std::atomic<bool> started{};
    const auto start{std::chrono::steady_clock::now()};
    {
        Vulkan::BackgroundTranslations translations{1000};
        for (int index = 0; index < 200; ++index) {
            REQUIRE(translations.Queue([&] {
                started = true;
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
                ++done;
            }));
        }
        while (!started) {
            std::this_thread::yield();
        }
    }
    const auto seconds{std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()};
    CAPTURE(seconds);
    REQUIRE(done >= 1); // The one that had begun is finished
    REQUIRE(done < 100);

    // Used again for the next game of the same renderer
    Vulkan::BackgroundTranslations translations{1000};
    translations.Cancel();
    std::atomic<bool> ran{};
    REQUIRE(translations.Queue([&] { ran = true; }));
    while (!ran) {
        std::this_thread::yield();
    }
}

TEST_CASE("Translated shaders: many new shaders at once do not pile up in memory",
          "[video_core][shader-store]") {
    Vulkan::BackgroundTranslations translations{16};
    std::atomic<bool> go{};
    std::atomic<int> ran{};
    int taken{};
    for (int index = 0; index < 1000; ++index) {
        taken += translations.Queue([&] {
            while (!go) {
                std::this_thread::yield();
            }
            ++ran;
        });
    }
    go = true;
    REQUIRE(taken == 16);
    while (ran < taken) {
        std::this_thread::yield();
    }
    // There is room again
    while (!translations.Queue([&] { ++ran; })) {
        std::this_thread::yield();
    }
    while (ran < taken + 1) {
        std::this_thread::yield();
    }
}

TEST_CASE("Translated shaders: several threads and several users of one file",
          "[video_core][shader-store]") {
    TemporaryFile file;
    constexpr u64 COUNT = 400;
    {
        TranslatedShaderStore one{file.path};
        TranslatedShaderStore two{file.path};
        std::vector<std::jthread> threads;
        for (u64 part = 0; part < 4; ++part) {
            threads.emplace_back([&, part] {
                auto& store{part < 2 ? one : two};
                for (u64 number = part; number < COUNT; number += 4) {
                    store.Store(Key(number), Data(number));
                    if (number % 16 < 4) {
                        store.Flush();
                    }
                }
            });
        }
    }
    REQUIRE(CountRight(file.path, COUNT) == COUNT);

    // One drops entries while the other writes
    {
        TranslatedShaderStore one{file.path};
        TranslatedShaderStore two{file.path};
        std::jthread writer{[&] { // NOLINT
            for (u64 number = COUNT; number < 2 * COUNT; ++number) {
                one.Store(Key(number), Data(number));
                one.Flush();
            }
        }};
        two.FinishLoad(true);
    }
    void(CountRight(file.path, 2 * COUNT));
}

#ifndef _WIN32
TEST_CASE("Translated shaders: killed while writing", "[video_core][shader-store]") {
    TemporaryFile file;
    size_t last{};
    for (int round = 0; round < 12; ++round) {
        const pid_t child{::fork()};
        REQUIRE(child >= 0);
        if (child == 0) {
            TranslatedShaderStore store{file.path};
            for (u64 number = 0;; ++number) {
                store.Store(Key(number), Data(number));
                store.Flush();
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20 + round * 7});
        ::kill(child, SIGKILL);
        int status{};
        REQUIRE(::waitpid(child, &status, 0) == child);
        const size_t right{CountRight(file.path, 100'000)};
        REQUIRE(right >= last);
        last = right;
    }
    REQUIRE(last > 10);
}

TEST_CASE("Translated shaders: a full disk", "[video_core][shader-store]") {
    TemporaryFile file;
    Fill(file.path, 0, 20);
    const auto size{std::filesystem::file_size(file.path)};
    const pid_t child{::fork()};
    REQUIRE(child >= 0);
    if (child == 0) {
        // The next write ends in the middle of an entry
        std::signal(SIGXFSZ, SIG_IGN);
        const rlimit limit{.rlim_cur = size + 1000, .rlim_max = size + 1000};
        ::setrlimit(RLIMIT_FSIZE, &limit);
        {
            TranslatedShaderStore store{file.path};
            for (u64 number = 20; number < 40; ++number) {
                store.Store(Key(number), Data(number));
            }
        }
        ::_exit(0);
    }
    int status{};
    REQUIRE(::waitpid(child, &status, 0) == child);
    REQUIRE(status == 0);
    REQUIRE(std::filesystem::file_size(file.path) == size);
    REQUIRE(CountRight(file.path, 40) == 20);
    Fill(file.path, 20, 40);
    REQUIRE(CountRight(file.path, 40) == 40);
}
#endif

// With a real list of pipelines (EDEN_SHADER_LIST=vulkan.bin): every shader is translated, stored and
// read, then translated a second time and compared bit by bit with what was read. The device is made up.
TEST_CASE("Translated shaders: a real list of pipelines", "[.shader-store-real]") {
    const char* const list{std::getenv("EDEN_SHADER_LIST")};
    REQUIRE(list);
    TemporaryFile copy;
    const auto list_path{copy.dir / "vulkan.bin"};
    std::filesystem::copy_file(list, list_path);

    TranslationDevice device;
    device.profile.supported_spirv = 0x00010300;
    device.profile.unified_descriptor_binding = true;
    device.profile.support_descriptor_aliasing = true;
    device.profile.support_int8 = true;
    device.profile.support_int16 = true;
    device.profile.support_float_controls = true;
    device.profile.support_vote = true;
    device.profile.support_derivative_control = true;
    device.profile.support_demote_to_helper_invocation = true;
    device.profile.support_typeless_image_loads = true;
    device.profile.support_viewport_index_layer_non_geometry = true;
    device.profile.max_subgroup_size = 128;
    device.profile.min_ssbo_alignment = 64;
    device.profile.max_user_clip_distances = 8;
    device.host_info.support_float16 = true;
    device.host_info.support_viewport_index_layer = true;
    device.host_info.support_conditional_barrier = true;
    device.host_info.support_attribute_texture_handle = true;
    device.host_info.ApplyDescriptorLimitPolicy();
    device.has_transform_feedback = true;
    const auto translator{Vulkan::HashTranslator(device)};
    const auto settings{TranslationSettings::Current()};

    struct Pipeline {
        std::vector<char> key;
        std::vector<FileEnvironment> envs;
        Vulkan::GraphicsPipelineCacheKey graphics;
        Vulkan::ComputePipelineCacheKey compute;
        bool is_compute;
    };
    std::vector<std::unique_ptr<Pipeline>> pipelines;
    const auto add{[&](std::ifstream& file, std::vector<FileEnvironment> envs, bool is_compute) {
        auto pipeline{std::make_unique<Pipeline>()};
        pipeline->envs = std::move(envs);
        pipeline->is_compute = is_compute;
        const auto read{[&](auto& key) {
            file.read(reinterpret_cast<char*>(&key), sizeof(key));
            pipeline->key.assign(reinterpret_cast<const char*>(&key),
                                 reinterpret_cast<const char*>(&key) + sizeof(key));
        }};
        is_compute ? read(pipeline->compute) : read(pipeline->graphics);
        pipelines.push_back(std::move(pipeline));
    }};
    VideoCommon::LoadPipelines(
        {}, list_path, 19,
        [&](std::ifstream& file, FileEnvironment env) {
            std::vector<FileEnvironment> envs;
            envs.push_back(std::move(env));
            add(file, std::move(envs), true);
        },
        [&](std::ifstream& file, std::vector<FileEnvironment> envs) {
            add(file, std::move(envs), false);
        });
    REQUIRE(pipelines.size() > 100);

    Vulkan::ShaderPools pools;
    const auto translate{[&](Pipeline& pipeline) {
        std::optional<TranslatedShaders> shaders;
        try {
            if (pipeline.is_compute) {
                shaders = Vulkan::TranslateCompute(pools, device, 0, 0, pipeline.envs[0]);
            } else {
                std::vector<Shader::Environment*> envs;
                for (auto& env : pipeline.envs) {
                    // As a start does it: a fresh environment
                    env.cbuf_word_cache.clear();
                    env.handle_cache.clear();
                    env.track_cache.clear();
                    envs.push_back(&env);
                }
                shaders = Vulkan::TranslateGraphics(pools, device, pipeline.graphics, envs);
            }
        } catch (const Shader::Exception&) {
        }
        pools.ReleaseContents();
        return shaders;
    }};
    using Clock = std::chrono::steady_clock;
    const auto since{[](Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    }};

    size_t raw_bytes{};
    size_t refused{};
    auto start{Clock::now()};
    {
        TranslatedShaderStore store{copy.path};
        for (auto& pipeline : pipelines) {
            const auto shaders{translate(*pipeline)};
            if (!shaders) {
                ++refused;
                continue;
            }
            for (const auto& stage : *shaders) {
                raw_bytes += stage.code.size() * sizeof(u32);
            }
            store.StoreTranslation(
                Vulkan::MakeTranslationKey(translator, settings, pipeline->key, pipeline->envs), *shaders);
        }
    }
    const auto translate_ms{since(start)};
    const auto file_bytes{std::filesystem::file_size(copy.path)};

    start = Clock::now();
    size_t loaded{};
    {
        TranslatedShaderStore store{copy.path};
        for (const auto& pipeline : pipelines) {
            loaded += store.LoadTranslation(Vulkan::MakeTranslationKey(translator, settings, pipeline->key,
                                                                       pipeline->envs))
                          .has_value();
        }
    }
    const auto load_ms{since(start)};

    size_t same{};
    TranslatedShaderStore store{copy.path};
    for (auto& pipeline : pipelines) {
        const auto shaders{translate(*pipeline)};
        const auto read{store.LoadTranslation(
            Vulkan::MakeTranslationKey(translator, settings, pipeline->key, pipeline->envs))};
        REQUIRE(read.has_value() == shaders.has_value());
        if (read) {
            REQUIRE(*read == *shaders);
            ++same;
        }
    }
    WARN("pipelines " << pipelines.size() << ", refused " << refused << ", the same " << same
                      << ", translate and store " << translate_ms << " ms, load " << load_ms
                      << " ms, SPIR-V " << raw_bytes << ", file " << file_bytes);
    REQUIRE(loaded == same);
    REQUIRE(same + refused == pipelines.size());
}
