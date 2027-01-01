// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/shader_translation.h"
#include "video_core/renderer_vulkan/translated_shader_counts.h"

import common.types;

namespace Vulkan {

/// Translated shaders on the disk, one file per game. New entries are appended; the file is only
/// replaced to drop entries nobody asked for. Every entry stands alone with its own checksums, so
/// damage costs the damaged entries. Any failure ends in a translation, never in an error.
///
/// Safe for several threads, and for several processes with the same file.
class TranslatedShaderStore {
public:
    // Super Smash Bros. Ultimate with 8377 pipelines needs 40 MB
    static constexpr u64 MAX_FILE_BYTES = 256ULL << 20;

    explicit TranslatedShaderStore(std::filesystem::path filename, u64 max_file_bytes = MAX_FILE_BYTES);
    ~TranslatedShaderStore();

    TranslatedShaderStore(const TranslatedShaderStore&) = delete;
    TranslatedShaderStore& operator=(const TranslatedShaderStore&) = delete;

    /// The bytes stored under a key. Only until FinishLoad.
    [[nodiscard]] std::optional<std::vector<char>> Load(const TranslationKey& key);

    /// A translation with its modules. Nothing when a part of it is missing or damaged.
    [[nodiscard]] std::optional<TranslatedShaders> LoadTranslation(const TranslationKey& key);

    /// Keeps a translation. Modules that are there already are not kept twice.
    void StoreTranslation(const TranslationKey& key, const TranslatedShaders& shaders);

    /// Forgets an entry, so that Store takes a new one
    void Discard(const TranslationKey& key);

    /// Keeps an entry. Written to the disk with later ones, at the latest by Flush.
    void Store(const TranslationKey& key, std::span<const char> data);

    /// Writes what Store kept
    void Flush();

    /// Ends the reading. After a complete load the entries nobody asked for are dropped when they take
    /// too much space: other builds, drivers and settings, or pipelines that no longer exist.
    void FinishLoad(bool complete);

    /// Bytes of the file at the last look
    [[nodiscard]] u64 FileBytes() const noexcept {
        return file_bytes.load(std::memory_order_relaxed);
    }

private:
    class File;
    struct Entry {
        u64 offset; ///< Of the record, zero for one not read from the file
        u32 payload_size;
        u32 raw_size;
        u64 payload_hash;
        bool wanted;
    };
    struct KeyHash {
        size_t operator()(const TranslationKey& key) const noexcept {
            return static_cast<size_t>(key.hash[0]);
        }
    };
    using Index = std::unordered_map<TranslationKey, Entry, KeyHash>;
    struct Scan {
        Index index;
        u64 clean_end{};
    };

    static Scan ScanFile(const File& file);
    bool Append(std::span<const char> records, bool& busy);
    void DropUnwanted();

    const std::filesystem::path filename;
    const u64 max_file_bytes;

    std::mutex index_mutex;
    Index index;
    std::unique_ptr<File> reader;
    /// End of the last whole entry and size of the file when it was read. Differ after a torn write.
    u64 clean_end{};
    u64 scanned_size{};

    std::mutex pending_mutex;
    std::vector<char> pending;
    std::chrono::steady_clock::time_point last_flush{std::chrono::steady_clock::now()};

    std::mutex write_mutex;
    std::atomic<bool> closed_for_writing{};
    std::atomic<u64> file_bytes{};
};

} // namespace Vulkan
