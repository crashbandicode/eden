// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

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
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "common/logging.h"
#include "video_core/renderer_vulkan/translated_shader_store.h"

import common.compression;
import common.fs;
import common.hash;
import common.types;

namespace Vulkan {
namespace {

// The layout of the file. What is inside an entry follows the version of the translator, which is part
// of its key.
constexpr u32 FILE_VERSION = 1;
constexpr u32 RECORD_MAGIC = 0x56505345; // "ESPV"
constexpr u64 ALIGNMENT = 8;
constexpr size_t FLUSH_BYTES = 1U << 20;
constexpr size_t MAX_PENDING_BYTES = 16U << 20;
constexpr std::chrono::seconds FLUSH_INTERVAL{2};
constexpr u32 MAX_RAW_BYTES = 256U << 20;
constexpr u64 MIN_UNWANTED_BYTES = 1U << 20;
constexpr s32 COMPRESSION_LEVEL = 1;

struct FileHeader {
    std::array<char, 8> magic{'e', 'd', 'e', 'n', 's', 'p', 'v', 'c'};
    u32 version{FILE_VERSION};
    u32 reserved{};

    bool operator==(const FileHeader&) const = default;
};
static_assert(sizeof(FileHeader) == 16 && std::has_unique_object_representations_v<FileHeader>);

struct RecordHeader {
    u32 magic;
    u32 payload_size;
    u128 key;
    u32 input_size;
    u32 raw_size;
    u64 payload_hash; ///< Of the payload and the key: an entry can not stand in for another one
    u64 header_hash;
};
static_assert(sizeof(RecordHeader) == 48 && std::has_unique_object_representations_v<RecordHeader>);

u64 HashHeader(const RecordHeader& header) {
    return Common::CityHash64(reinterpret_cast<const char*>(&header),
                              offsetof(RecordHeader, header_hash));
}

u64 HashPayload(std::span<const char> payload, const TranslationKey& key) {
    return Common::CityHash64WithSeeds(payload.data(), payload.size(), key.hash[0], key.hash[1]);
}

constexpr u64 Align(u64 offset) {
    return (offset + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
}

template <typename T>
std::span<char> BytesOf(T& object) {
    return {reinterpret_cast<char*>(&object), sizeof(object)};
}

bool IsWhole(const RecordHeader& header, u64 offset, u64 size) {
    return header.magic == RECORD_MAGIC && header.header_hash == HashHeader(header) &&
           offset + sizeof(header) + header.payload_size <= size;
}

std::filesystem::path TemporaryName(std::filesystem::path filename) {
    filename += ".tmp";
    return filename;
}

} // Anonymous namespace

/// A file read and written at given places. Closing it, or the end of the process, gives the lock back.
class TranslatedShaderStore::File {
public:
    enum class Mode {
        Read,
        Write,    ///< Created when missing
        Truncate, ///< Created empty
    };

    File(const File&) = delete;
    File& operator=(const File&) = delete;

#ifdef _WIN32
    File(const std::filesystem::path& path, Mode mode) {
        const DWORD access{mode == Mode::Read ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE};
        const DWORD creation{mode == Mode::Read    ? OPEN_EXISTING
                             : mode == Mode::Write ? OPEN_ALWAYS
                                                   : CREATE_ALWAYS};
        handle = ::CreateFileW(path.c_str(), access,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               creation, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~File() {
        if (IsOpen()) {
            ::CloseHandle(handle);
        }
    }
    bool IsOpen() const {
        return handle != INVALID_HANDLE_VALUE;
    }
    u64 Size() const {
        LARGE_INTEGER size{};
        return ::GetFileSizeEx(handle, &size) ? static_cast<u64>(size.QuadPart) : 0;
    }
    bool Truncate(u64 size) const {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(size);
        return ::SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) && ::SetEndOfFile(handle);
    }
    /// Returns false while another process or thread writes
    bool Lock() const {
        // A place far behind the end: a lock keeps others from reading the bytes it covers
        OVERLAPPED place{};
        place.OffsetHigh = 0x40000000;
        return ::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                            &place) ||
               ::GetLastError() != ERROR_LOCK_VIOLATION;
    }
    /// A file that is open can not be replaced or deleted for good
    bool IsStillAt(const std::filesystem::path&) const {
        return true;
    }

private:
    s64 Transfer(u64 offset, char* data, size_t size, bool write) const {
        OVERLAPPED place{};
        place.Offset = static_cast<DWORD>(offset);
        place.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD done{};
        const DWORD part{static_cast<DWORD>(std::min<size_t>(size, 1U << 30))};
        const BOOL ok{write ? ::WriteFile(handle, data, part, &done, &place)
                            : ::ReadFile(handle, data, part, &done, &place)};
        return ok ? static_cast<s64>(done) : -1;
    }

    HANDLE handle;
#else
    File(const std::filesystem::path& path, Mode mode) {
        const int flags{mode == Mode::Read    ? O_RDONLY
                        : mode == Mode::Write ? O_RDWR | O_CREAT
                                              : O_RDWR | O_CREAT | O_TRUNC};
        fd = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
    }
    ~File() {
        if (IsOpen()) {
            ::close(fd);
        }
    }
    bool IsOpen() const {
        return fd >= 0;
    }
    u64 Size() const {
        struct stat info{};
        return ::fstat(fd, &info) == 0 ? static_cast<u64>(info.st_size) : 0;
    }
    bool Truncate(u64 size) const {
        return ::ftruncate(fd, static_cast<off_t>(size)) == 0;
    }
    /// Returns false while another process or thread writes. Only then: a storage without locks (network
    /// drives, some Android folders) must still keep its files, and the checksums cover the rest.
    bool Lock() const {
        return ::flock(fd, LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK;
    }
    /// False when the file was deleted or replaced since it was opened
    bool IsStillAt(const std::filesystem::path& path) const {
        struct stat mine{};
        struct stat there{};
        return ::fstat(fd, &mine) == 0 && ::stat(path.c_str(), &there) == 0 &&
               mine.st_ino == there.st_ino && mine.st_dev == there.st_dev;
    }

private:
    s64 Transfer(u64 offset, char* data, size_t size, bool write) const {
        ssize_t done;
        do {
            done = write ? ::pwrite(fd, data, size, static_cast<off_t>(offset))
                         : ::pread(fd, data, size, static_cast<off_t>(offset));
        } while (done < 0 && errno == EINTR);
        return done;
    }

    int fd;
#endif

public:
    bool ReadAt(u64 offset, std::span<char> data) const {
        while (!data.empty()) {
            const s64 done{Transfer(offset, data.data(), data.size(), false)};
            if (done <= 0) {
                return false;
            }
            offset += static_cast<u64>(done);
            data = data.subspan(static_cast<size_t>(done));
        }
        return true;
    }
    bool WriteAt(u64 offset, std::span<const char> data) const {
        while (!data.empty()) {
            const s64 done{Transfer(offset, const_cast<char*>(data.data()), data.size(), true)};
            if (done <= 0) {
                return false;
            }
            offset += static_cast<u64>(done);
            data = data.subspan(static_cast<size_t>(done));
        }
        return true;
    }
    bool HasHeader() const {
        FileHeader header;
        return Size() >= sizeof(header) && ReadAt(0, BytesOf(header)) && header == FileHeader{};
    }
};

void TranslatedShaderCounts::Reset() noexcept {
    for (auto* const count : {&loaded, &translated, &stored, &damaged, &compared, &different}) {
        count->store(0, std::memory_order_relaxed);
    }
    active = false;
}

TranslatedShaderCounts& GetTranslatedShaderCounts() noexcept {
    static TranslatedShaderCounts counts;
    return counts;
}

TranslatedShaderStore::TranslatedShaderStore(std::filesystem::path filename_, u64 max_file_bytes_)
    : filename{std::move(filename_)}, max_file_bytes{max_file_bytes_} {
    auto file{std::make_unique<File>(filename, File::Mode::Read)};
    if (!file->IsOpen()) {
        return;
    }
    file_bytes = scanned_size = clean_end = file->Size();
    if (file->Size() > max_file_bytes) {
        // Never written by us. Searching gigabytes for an entry would hold up the start.
        LOG_WARNING(Render_Vulkan, "The file of translated shaders is too large and is replaced");
        return;
    }
    if (!file->HasHeader()) {
        LOG_INFO(Render_Vulkan, "Translated shaders of another format are not used");
        return;
    }
    auto scan{ScanFile(*file)};
    index = std::move(scan.index);
    clean_end = scan.clean_end;
    reader = std::move(file);
}

TranslatedShaderStore::~TranslatedShaderStore() {
    Flush();
}

TranslatedShaderStore::Scan TranslatedShaderStore::ScanFile(const File& file) {
    const u64 size{file.Size()};
    Scan scan{.index{}, .clean_end = sizeof(FileHeader)};
    std::vector<char> window;
    // The next place behind damage where a whole entry starts
    const auto find_next{[&](u64 offset) {
        while (offset + sizeof(RecordHeader) <= size) {
            window.resize(static_cast<size_t>(std::min<u64>(size - offset, 1U << 20)));
            if (!file.ReadAt(offset, window)) {
                return size;
            }
            size_t at{0};
            for (; at + sizeof(RecordHeader) <= window.size(); at += ALIGNMENT) {
                RecordHeader header;
                std::memcpy(&header, window.data() + at, sizeof(header));
                if (IsWhole(header, offset + at, size)) {
                    return offset + at;
                }
            }
            offset += at;
        }
        return size;
    }};
    u64 offset{sizeof(FileHeader)};
    while (offset + sizeof(RecordHeader) <= size) {
        RecordHeader header;
        if (!file.ReadAt(offset, BytesOf(header))) {
            break;
        }
        if (!IsWhole(header, offset, size)) {
            GetTranslatedShaderCounts().damaged.fetch_add(1, std::memory_order_relaxed);
            offset = find_next(offset + ALIGNMENT);
            continue;
        }
        // The last one counts: an entry is only written again when the one before was refused
        scan.index.insert_or_assign(TranslationKey{header.key, header.input_size},
                                    Entry{
                                        .offset = offset,
                                        .payload_size = header.payload_size,
                                        .raw_size = header.raw_size,
                                        .payload_hash = header.payload_hash,
                                        .wanted = false,
                                    });
        scan.clean_end = offset + sizeof(header) + header.payload_size;
        offset = Align(scan.clean_end);
    }
    return scan;
}

std::optional<std::vector<char>> TranslatedShaderStore::Load(const TranslationKey& key) {
    if (!reader) {
        return std::nullopt;
    }
    Entry entry;
    {
        std::scoped_lock lock{index_mutex};
        const auto it{index.find(key)};
        if (it == index.end() || it->second.offset == 0) {
            return std::nullopt;
        }
        entry = it->second;
    }
    std::vector<char> payload(entry.payload_size);
    std::vector<char> data;
    const bool intact{[&] {
        if (entry.raw_size == 0 || entry.raw_size > MAX_RAW_BYTES ||
            !reader->ReadAt(entry.offset + sizeof(RecordHeader), payload) ||
            HashPayload(payload, key) != entry.payload_hash) {
            return false;
        }
        data.resize(entry.raw_size);
        return Common::Compression::DecompressDataZSTD(
                   std::span(reinterpret_cast<const u8*>(payload.data()), payload.size()),
                   std::span(reinterpret_cast<u8*>(data.data()), data.size())) == data.size();
    }()};
    if (!intact) {
        GetTranslatedShaderCounts().damaged.fetch_add(1, std::memory_order_relaxed);
        Discard(key);
        return std::nullopt;
    }
    std::scoped_lock lock{index_mutex};
    if (const auto it{index.find(key)}; it != index.end()) {
        it->second.wanted = true;
    }
    return data;
}

std::optional<TranslatedShaders> TranslatedShaderStore::LoadTranslation(const TranslationKey& key) {
    const auto data{Load(key)};
    if (!data) {
        return std::nullopt;
    }
    return DecodeTranslation(*data, [this](const TranslationKey& code_key) {
        std::vector<u32> code;
        if (const auto bytes{Load(code_key)}; bytes && bytes->size() % sizeof(u32) == 0) {
            code.resize(bytes->size() / sizeof(u32));
            std::memcpy(code.data(), bytes->data(), bytes->size());
        }
        return code;
    });
}

void TranslatedShaderStore::StoreTranslation(const TranslationKey& key,
                                             const TranslatedShaders& shaders) {
    // The modules first: what an interrupted write cuts off is then the entry that needs them
    for (const auto& stage : shaders) {
        if (!stage.code.empty()) {
            Store(MakeCodeKey(stage.code), {reinterpret_cast<const char*>(stage.code.data()),
                                            stage.code.size() * sizeof(u32)});
        }
    }
    Store(key, EncodeTranslation(shaders));
}

void TranslatedShaderStore::Discard(const TranslationKey& key) {
    std::scoped_lock lock{index_mutex};
    index.erase(key);
}

void TranslatedShaderStore::Store(const TranslationKey& key, std::span<const char> data) {
    if (closed_for_writing.load(std::memory_order_relaxed) || data.empty() ||
        data.size() > MAX_RAW_BYTES) {
        return;
    }
    {
        std::scoped_lock lock{index_mutex};
        const auto [it, is_new]{index.try_emplace(key, Entry{.offset = 0,
                                                             .payload_size = 0,
                                                             .raw_size = 0,
                                                             .payload_hash = 0,
                                                             .wanted = true})};
        if (!is_new) {
            it->second.wanted = true;
            return;
        }
    }
    const std::vector<u8> compressed{Common::Compression::CompressDataZSTD(
        reinterpret_cast<const u8*>(data.data()), data.size(), COMPRESSION_LEVEL)};
    if (compressed.empty()) {
        return;
    }
    const std::span payload{reinterpret_cast<const char*>(compressed.data()), compressed.size()};
    RecordHeader header{
        .magic = RECORD_MAGIC,
        .payload_size = static_cast<u32>(payload.size()),
        .key = key.hash,
        .input_size = key.input_size,
        .raw_size = static_cast<u32>(data.size()),
        .payload_hash = HashPayload(payload, key),
        .header_hash = 0,
    };
    header.header_hash = HashHeader(header);

    bool is_due;
    {
        std::scoped_lock lock{pending_mutex};
        const auto bytes{BytesOf(header)};
        pending.resize(static_cast<size_t>(Align(pending.size())));
        pending.insert(pending.end(), bytes.begin(), bytes.end());
        pending.insert(pending.end(), payload.begin(), payload.end());
        is_due = pending.size() >= FLUSH_BYTES ||
                 std::chrono::steady_clock::now() - last_flush >= FLUSH_INTERVAL;
    }
    if (is_due) {
        Flush();
    }
}

void TranslatedShaderStore::Flush() {
    std::vector<char> records;
    {
        std::scoped_lock lock{pending_mutex};
        records.swap(pending);
        last_flush = std::chrono::steady_clock::now();
    }
    if (records.empty()) {
        return;
    }
    std::scoped_lock write_lock{write_mutex};
    bool busy{};
    if (closed_for_writing || Append(records, busy)) {
        return;
    }
    if (!busy) {
        // A full or read-only disk. The game goes on, the next start translates these again.
        LOG_WARNING(Render_Vulkan, "Translated shaders can not be written to {}",
                    Common::FS::PathToUTF8String(filename));
        closed_for_writing = true;
        return;
    }
    // Another process is writing. Try again with the next ones, unless that goes on for too long.
    std::scoped_lock lock{pending_mutex};
    if (records.size() + pending.size() <= MAX_PENDING_BYTES) {
        records.resize(static_cast<size_t>(Align(records.size())));
        records.insert(records.end(), pending.begin(), pending.end());
        pending = std::move(records);
    }
}

bool TranslatedShaderStore::Append(std::span<const char> records, bool& busy) {
    for (int attempt = 0; attempt < 10; ++attempt) {
        busy = false;
        const File file{filename, File::Mode::Write};
        if (!file.IsOpen()) {
            return false;
        }
        if (!file.Lock()) {
            busy = true;
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
            continue;
        }
        if (!file.IsStillAt(filename)) {
            // Replaced by another process, or deleted by the user, between the two calls
            busy = true;
            continue;
        }
        u64 size{file.Size()};
        if (size > max_file_bytes || !file.HasHeader()) {
            // New, of another format or not ours
            const FileHeader header;
            if (!file.Truncate(0) ||
                !file.WriteAt(0, {reinterpret_cast<const char*>(&header), sizeof(header)})) {
                file.Truncate(0);
                return false;
            }
            size = sizeof(header);
        } else if (size == scanned_size && clean_end < size) {
            // What an interrupted write left behind would hide the entries written after it
            if (!file.Truncate(clean_end)) {
                return false;
            }
            size = clean_end;
        }
        const u64 start{Align(size)};
        if (start + records.size() > max_file_bytes) {
            LOG_INFO(Render_Vulkan, "The file of translated shaders is full ({} MB)", size >> 20);
            closed_for_writing = true;
            return true;
        }
        // The gap before the first entry reads as zero
        if (!file.WriteAt(start, records)) {
            file.Truncate(size);
            return false;
        }
        scanned_size = clean_end = 0;
        file_bytes = start + records.size();
        return true;
    }
    return false;
}

void TranslatedShaderStore::FinishLoad(bool complete) {
    Flush();
    {
        std::scoped_lock lock{index_mutex};
        reader.reset();
    }
    if (complete) {
        std::scoped_lock write_lock{write_mutex};
        DropUnwanted();
    }
}

void TranslatedShaderStore::DropUnwanted() {
    const auto temporary{TemporaryName(filename)};
    {
        const File file{filename, File::Mode::Read};
        if (!file.IsOpen() || !file.Lock() || !file.IsStillAt(filename) || !file.HasHeader()) {
            return;
        }
        // Left by a process that was killed below
        std::error_code ec;
        std::filesystem::remove(temporary, ec);

        const u64 size{file.Size()};
        const auto scan{size > max_file_bytes ? Scan{} : ScanFile(file)};
        std::vector<Entry> kept;
        u64 kept_bytes{sizeof(FileHeader)};
        {
            std::scoped_lock lock{index_mutex};
            for (const auto& [key, entry] : scan.index) {
                if (const auto it{index.find(key)}; it != index.end() && it->second.wanted) {
                    kept.push_back(entry);
                    kept_bytes += Align(sizeof(RecordHeader) + entry.payload_size);
                }
            }
        }
        const u64 unwanted{size - std::min(size, kept_bytes)};
        if (unwanted <= std::max(kept_bytes / 2, MIN_UNWANTED_BYTES)) {
            return;
        }
        std::ranges::sort(kept, {}, &Entry::offset);

        const File target{temporary, File::Mode::Truncate};
        const FileHeader header;
        std::vector<char> buffer(sizeof(header));
        std::memcpy(buffer.data(), &header, sizeof(header));
        u64 written{};
        bool ok{target.IsOpen()};
        const auto write{[&] {
            ok = ok && target.WriteAt(written, buffer);
            written += buffer.size();
            buffer.clear();
        }};
        for (const Entry& entry : kept) {
            const size_t start{buffer.size()};
            const size_t bytes{sizeof(RecordHeader) + entry.payload_size};
            buffer.resize(static_cast<size_t>(Align(start + bytes)));
            ok = ok && file.ReadAt(entry.offset, std::span(buffer).subspan(start, bytes));
            if (buffer.size() >= FLUSH_BYTES) {
                write();
            }
            if (!ok) {
                break;
            }
        }
        write();
        if (!ok) {
            std::filesystem::remove(temporary, ec);
            return;
        }
        LOG_INFO(Render_Vulkan, "Translated shaders: {} KB nobody asked for are dropped, {} KB stay",
                 unwanted >> 10, written >> 10);
        file_bytes = written;
#ifndef _WIN32
        // Under the lock: another process sees either file whole
        std::filesystem::rename(temporary, filename, ec);
        if (ec) {
            std::filesystem::remove(temporary, ec);
        }
        return;
#endif
    }
#ifdef _WIN32
    // Windows replaces only files that nobody has open. While another process uses it, it stays.
    std::error_code ec;
    std::filesystem::rename(temporary, filename, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
    }
#endif
}

} // namespace Vulkan
