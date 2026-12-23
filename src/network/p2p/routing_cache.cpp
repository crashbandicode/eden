// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R645 (D) persistent routing state, the caller's half (see routing_cache.h). Opaque bytes only: nothing here
// parses, logs or names the contents or the file.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <string_view>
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
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "network/p2p/routing_cache.h"

#ifdef EDEN_P2P_ROUTING
#include "eden_room_v3.h"
static_assert(EDEN_ROOM_V3_ROUTING_CACHE_MAX == Network::P2P::RoutingCacheMax);
static_assert(EDEN_ROOM_V3_ROUTING_COLD == Network::P2P::RoutingFlagCold);
static_assert(EDEN_ROOM_V3_CACHE_BOOTSTRAP_ACTIVE == Network::P2P::RoomV3CacheBootstrapActive);
static_assert(EDEN_ROOM_V3_NO_RESULT == Network::P2P::RoutingResultNoResult);
static_assert(EDEN_DHT_OK == Network::P2P::RoutingResultOk);
#endif

namespace Network::P2P {

namespace {

std::uint64_t SteadyMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

#ifdef _WIN32

class FileStorage final : public RoutingStorage {
public:
    FileStorage(std::filesystem::path path_, RoutingFileFault fault_)
        : path{std::move(path_)}, temp{path}, fault{std::move(fault_)} {
        temp += L".tmp";
    }

    ReadResult Read(std::vector<std::uint8_t>& out, std::size_t limit) override {
        out.clear();
        const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                          OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD error = ::GetLastError();
            return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ReadResult::Missing
                                                                                  : ReadResult::Error;
        }
        auto result = ReadResult::Ok;
        BY_HANDLE_FILE_INFORMATION info{};
        if (::GetFileType(file) != FILE_TYPE_DISK || !::GetFileInformationByHandle(file, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            result = ReadResult::Error;
        } else {
            out.resize(limit);
            std::size_t have = 0;
            while (have < limit) {
                DWORD got = 0;
                const DWORD want = static_cast<DWORD>(std::min<std::size_t>(limit - have, 1u << 16));
                if (!::ReadFile(file, out.data() + have, want, &got, nullptr)) {
                    result = ReadResult::Error;
                    break;
                }
                if (got == 0) {
                    break;
                }
                have += got;
            }
            out.resize(have);
        }
        ::CloseHandle(file);
        if (result != ReadResult::Ok) {
            out.clear();
        }
        return result;
    }

    bool Replace(std::span<const std::uint8_t> bytes) override {
        // Serialize across processes through the close-to-rename gap. A busy writer wins immediately.
        auto lock_path = temp;
        lock_path += L".lock";
        struct WriterGuard {
            HANDLE handle;
            ~WriterGuard() {
                if (handle != INVALID_HANDLE_VALUE) {
                    ::CloseHandle(handle);
                }
            }
        } guard{::CreateFileW(lock_path.c_str(), DELETE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr)};
        if (guard.handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        // Never truncate a previous writer's temporary file or follow a planted link.
        ::DeleteFileW(temp.c_str());
        const HANDLE file = ::CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return false;
        }
        bool ok = true;
        std::size_t done = 0;
        while (ok && done < bytes.size()) {
            DWORD wrote = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - done, 1u << 16));
            ok = ::WriteFile(file, bytes.data() + done, want, &wrote, nullptr) != 0 && wrote != 0;
            done += wrote;
        }
        if (ok && fault && fault("temp_written")) {
            ::CloseHandle(file);
            return false; // simulated crash: the temporary file stays
        }
        ok = ok && ::FlushFileBuffers(file) != 0;
        if (ok && fault && fault("temp_synced")) {
            ::CloseHandle(file);
            return false;
        }
        ::CloseHandle(file);
        ok = ok && ::MoveFileExW(temp.c_str(), path.c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
        if (!ok) {
            ::DeleteFileW(temp.c_str());
        }
        return ok;
    }

private:
    std::filesystem::path path;
    std::filesystem::path temp;
    RoutingFileFault fault;
};

#else

class FileStorage final : public RoutingStorage {
public:
    FileStorage(std::filesystem::path path_, RoutingFileFault fault_)
        : path{path_.string()}, temp{path + ".tmp"}, fault{std::move(fault_)} {}

    ReadResult Read(std::vector<std::uint8_t>& out, std::size_t limit) override {
        out.clear();
        // Nonblocking and no symlinks: a FIFO or a link planted at the name can neither stall the worker nor
        // redirect the read; only a regular file is read.
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            return errno == ENOENT ? ReadResult::Missing : ReadResult::Error;
        }
        auto result = ReadResult::Ok;
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
            result = ReadResult::Error;
        } else {
            out.resize(limit);
            std::size_t have = 0;
            while (have < limit) {
                const auto got = ::read(fd, out.data() + have, limit - have);
                if (got < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    result = ReadResult::Error;
                    break;
                }
                if (got == 0) {
                    break;
                }
                have += static_cast<std::size_t>(got);
            }
            out.resize(have);
        }
        ::close(fd);
        if (result != ReadResult::Ok) {
            out.clear();
        }
        return result;
    }

    bool Replace(std::span<const std::uint8_t> bytes) override {
        // A second process must never unlink this writer's open file and substitute its own.
        // Lock the containing directory through rename without leaving a lock file on disk.
        const auto slash = path.find_last_of('/');
        const auto directory = slash == std::string::npos ? "." : path.substr(0, slash == 0 ? 1 : slash);
        struct DirectoryGuard {
            int fd;
            ~DirectoryGuard() {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        } guard{::open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY)};
        if (guard.fd < 0 || ::flock(guard.fd, LOCK_EX | LOCK_NB) != 0) {
            return false;
        }
        ::unlink(temp.c_str()); // a leftover of an interrupted replacement
        const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            return false;
        }
        bool ok = ::fchmod(fd, 0600) == 0; // the umask can only narrow the mode, but be explicit
        std::size_t done = 0;
        while (ok && done < bytes.size()) {
            const auto wrote = ::write(fd, bytes.data() + done, bytes.size() - done);
            if (wrote < 0) {
                ok = errno == EINTR;
                continue;
            }
            if (wrote == 0) {
                ok = false;
                break;
            }
            done += static_cast<std::size_t>(wrote);
        }
        if (ok && fault && fault("temp_written")) {
            ::close(fd);
            return false; // simulated crash: the temporary file stays, the target is untouched
        }
        ok = ok && ::fsync(fd) == 0;
        if (ok && fault && fault("temp_synced")) {
            ::close(fd);
            return false;
        }
        ok = (::close(fd) == 0) && ok;
        ok = ok && ::rename(temp.c_str(), path.c_str()) == 0;
        if (!ok) {
            ::unlink(temp.c_str());
            return false;
        }
        (void)::fsync(guard.fd); // best effort after a successful rename
        return true;
    }

private:
    std::string path;
    std::string temp;
    RoutingFileFault fault;
};

#endif

#ifdef EDEN_P2P_ROUTING
/// The shipped adapter's routing calls (R645). The input is borrowed for the call only; the output buffer is
/// caller-owned and does not overlap `out_len`.
class ShippedAdapter final : public RoutingAdapter {
public:
    std::uint32_t Start(void* handle, std::uint32_t flags, std::span<const std::uint8_t> cache,
                        std::uint64_t utc_seconds) override {
        return eden_room_v3_routing_start(static_cast<eden_room_v3_handle*>(handle), flags,
                                          cache.empty() ? nullptr : cache.data(), cache.size(), utc_seconds);
    }
    std::uint32_t Export(void* handle, std::span<std::uint8_t> out, std::uint64_t utc_seconds,
                         std::size_t& out_len) override {
        out_len = 0;
        return eden_room_v3_routing_export(static_cast<eden_room_v3_handle*>(handle), out.data(), out.size(),
                                           utc_seconds, &out_len);
    }
};
#endif

std::mutex g_process_mutex;
std::shared_ptr<RoutingStore> g_process_store;
std::filesystem::path g_process_path;

} // namespace

std::shared_ptr<RoutingStorage> MakeFileRoutingStorage(std::filesystem::path path, RoutingFileFault fault) {
    return std::make_shared<FileStorage>(std::move(path), std::move(fault));
}

RoutingStore::RoutingStore(std::shared_ptr<RoutingStorage> storage_, Clock clock_)
    : storage{std::move(storage_)}, clock{clock_ ? std::move(clock_) : Clock{SteadyMs}} {}

std::vector<std::uint8_t> RoutingStore::Load(RoutingStorage::ReadResult* result) {
    std::scoped_lock lock{mutex};
    ++stats.reads;
    std::vector<std::uint8_t> bytes;
    // The extra byte distinguishes oversized input locally. Never forward it to the adapter.
    const auto status = storage ? storage->Read(bytes, RoutingCacheMax + 1) : RoutingStorage::ReadResult::Error;
    if (result != nullptr) {
        *result = status;
    }
    if (status == RoutingStorage::ReadResult::Error) {
        return {}; // no evidence of a change, and this attempt cannot commit
    }
    const bool missing = status == RoutingStorage::ReadResult::Missing;
    if (missing && known_missing && !pending.empty()) {
        return pending; // still no file after a prior throttled export
    }
    known_missing = missing;
    if (status != RoutingStorage::ReadResult::Ok || bytes.empty() || bytes.size() > RoutingCacheMax) {
        known.clear();
        pending.clear();
        return {};
    }
    // The next attempt must see the newest accepted export even when the write throttle
    // kept it in memory. A replacement on disk invalidates that pending lineage.
    if (!pending.empty() && bytes == known) {
        return pending;
    }
    pending.clear();
    known = bytes;
    return bytes;
}

bool RoutingStore::Submit(std::vector<std::uint8_t> snapshot) {
    std::scoped_lock lock{mutex};
    if (!snapshot.empty() && snapshot.size() <= RoutingCacheMax) {
        pending = std::move(snapshot); // the newest wins
    }
    if (pending.empty()) {
        return false;
    }
    if (pending == known) {
        pending.clear(); // unchanged: nothing to write
        return false;
    }
    const auto now = clock();
    if (last_write_ms && now >= *last_write_ms && now - *last_write_ms < RoutingWriteIntervalMs) {
        return false; // too soon: keep it for the next permitted write
    }
    last_write_ms = now; // a failed write also counts: no hammering of a broken disk
    const bool ok = storage && storage->Replace(pending);
    if (ok) {
        known_missing = false;
        known = pending;
        ++stats.writes;
    } else {
        ++stats.write_failures;
    }
    pending.clear();
    return ok;
}

RoutingStore::Stats RoutingStore::GetStats() const {
    std::scoped_lock lock{mutex};
    return stats;
}

void RoutingStore::SetStorage(std::shared_ptr<RoutingStorage> next) {
    std::scoped_lock lock{mutex};
    storage = std::move(next);
    known_missing = false;
    known.clear();
    pending.clear();
}

std::shared_ptr<RoutingStore> ProcessRoutingStore(const std::filesystem::path& path) {
    std::scoped_lock lock{g_process_mutex};
    if (!g_process_store) {
        g_process_store = std::make_shared<RoutingStore>(MakeFileRoutingStorage(path));
        g_process_path = path;
    } else if (g_process_path != path) {
        g_process_store->SetStorage(MakeFileRoutingStorage(path));
        g_process_path = path;
    }
    return g_process_store;
}

RoutingAdapter* ProductionRoutingAdapter() {
#ifdef EDEN_P2P_ROUTING
    static ShippedAdapter adapter;
    return &adapter;
#else
    return nullptr;
#endif
}

bool RoutingColdFromEnvironment() {
    const char* value = std::getenv("EDEN_P2P_COLD");
    return value != nullptr && std::string_view{value} == "1";
}

RoutingAttempt::RoutingAttempt(std::shared_ptr<RoutingStore> store_, std::shared_ptr<RoutingAdapter> adapter_,
                               bool cold, std::function<void(const std::string&)> note_)
    : store{std::move(store_)}, adapter_owner{std::move(adapter_)}, cold_option{cold}, note{std::move(note_)} {}

RoutingAttempt::~RoutingAttempt() {
    Commit();
}

void RoutingAttempt::Begin(void* handle_, std::uint64_t utc_seconds) {
    if (begun) {
        return;
    }
    begun = true;
    handle = handle_;
    adapter = adapter_owner ? adapter_owner.get() : ProductionRoutingAdapter();
    if (adapter == nullptr || handle == nullptr) {
        return;
    }
    const auto say = [&](const char* text) {
        if (note) {
            note(text);
        }
    };
    if (cold_option || RoutingColdFromEnvironment()) {
        // The permanent cold switch wins over the opt-in: no storage call of any kind, an empty payload with the
        // COLD flag so the adapter also never exports, and no write later.
        (void)adapter->Start(handle, RoutingFlagCold, {}, utc_seconds);
        mode = Mode::Cold;
        say("routing cache: cold");
        return;
    }
    if (!store) {
        return; // default OFF: no startup call, no storage
    }
    RoutingStorage::ReadResult status{};
    auto bytes = store->Load(&status);
    read_failed = status == RoutingStorage::ReadResult::Error;
    if (status == RoutingStorage::ReadResult::Ok && bytes.empty()) {
        // R664: distinguish rejected local input from absence without passing an oversized file.
        bytes.push_back(0);
        say("routing cache: rejected size");
    } else if (read_failed) {
        say("routing cache: read failed");
    } else {
        say(bytes.empty() ? "routing cache: none" : "routing cache: read");
    }
    if (adapter->Start(handle, 0, bytes, utc_seconds) != RoutingResultOk) {
        say("routing cache: refused");
        return;
    }
    mode = Mode::Active;
}

void RoutingAttempt::Export(std::uint64_t utc_seconds) {
    if (mode != Mode::Active || exported || adapter == nullptr || handle == nullptr) {
        return;
    }
    exported = true;
    std::vector<std::uint8_t> buffer(RoutingCacheMax); // heap: the fixed bound is known
    std::size_t length = 0;
    const auto rc = adapter->Export(handle, buffer, utc_seconds, length);
    if (rc == RoutingResultOk && length > 0 && length <= buffer.size()) {
        buffer.resize(length);
        snapshot = std::move(buffer);
        if (note) {
            note("routing cache: exported");
        }
    }
}

std::uint32_t RoutingAttempt::ObserveProgressFlags(std::uint32_t flags) {
    if (mode == Mode::Active && adapter != nullptr) {
        return adapter->ObserveProgressFlags(flags);
    }
    // Disabled, cold or refused: the cache cannot be what holds an attempt open.
    return flags & ~RoomV3CacheBootstrapActive;
}

void RoutingAttempt::Commit() noexcept {
    try {
        if (mode != Mode::Active || !store || read_failed || RoutingColdFromEnvironment()) {
            return; // a cold run never writes, and never commits another room's pending snapshot
        }
        const bool wrote = store->Submit(std::move(snapshot));
        snapshot.clear();
        if (note) {
            note(wrote ? "routing cache: written" : "routing cache: not written");
        }
    } catch (...) {
        // Storage problems are silent: the next attempt starts cold or from the old file.
    }
}

} // namespace Network::P2P
