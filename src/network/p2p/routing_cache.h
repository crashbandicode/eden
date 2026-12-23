// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R645 (D) persistent routing state, the caller's half. The adapter owns the contact blob's format and validates it
// (eden_room_v3_routing_start / eden_room_v3_routing_export); this file only moves opaque bytes: one private file,
// read once before the first tick (at most 2 KiB), one export just before the adapter's ownership ends, and a
// write by atomic replacement, at most once per 60 s and only when the bytes changed. The caller never parses the
// bytes, never logs them and never names the file in a log. Any storage problem is a silent cold start.
//
// Default OFF: nothing here runs unless the frontend sets SessionOptions::routing_store. The permanent cold switch
// (SessionOptions::routing_cold, EDEN_P2P_COLD=1) always wins: no storage call at all, an empty payload with the
// COLD flag, and nothing exported or written. This header does not include the adapter's C header.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Network::P2P {

/// The adapter's read cap (EDEN_ROOM_V3_ROUTING_CACHE_MAX): the export buffer's size and the file's limit.
inline constexpr std::size_t RoutingCacheMax = 2048;
/// Process-wide minimum gap between two writes.
inline constexpr std::uint64_t RoutingWriteIntervalMs = 60'000;
/// EDEN_ROOM_V3_ROUTING_COLD.
inline constexpr std::uint32_t RoutingFlagCold = 1u << 0;
/// The adapter's result codes this layer cares about (EDEN_DHT_OK, EDEN_ROOM_V3_NO_RESULT).
inline constexpr std::uint32_t RoutingResultOk = 0;
inline constexpr std::uint32_t RoutingResultNoResult = 6;
/// EDEN_ROOM_V3_CACHE_BOOTSTRAP_ACTIVE: bit 6 of the poll's progress flags.
inline constexpr std::uint32_t RoomV3CacheBootstrapActive = 1u << 6;

/// Where the bytes live. The seam the tests instrument; the shipped one is a private file (MakeFileRoutingStorage).
class RoutingStorage {
public:
    enum class ReadResult : std::uint8_t {
        Ok,      ///< `out` holds the file.
        Missing, ///< No such file.
        Error,   ///< Anything else: permissions, not a regular file, I/O error.
    };
    virtual ~RoutingStorage() = default;
    /// Reads the whole file into `out` but never more than `limit` bytes: a longer file leaves exactly `limit`
    /// bytes, so the caller can tell "over the cap" from "at the cap" by asking for cap + 1.
    virtual ReadResult Read(std::vector<std::uint8_t>& out, std::size_t limit) = 0;
    /// Replaces the file with `bytes` atomically: the old file survives intact unless the new one is complete.
    virtual bool Replace(std::span<const std::uint8_t> bytes) = 0;
};

/// Test hook of the file storage: called after each stage of a replacement ("temp_written", "temp_synced");
/// returning true abandons the replacement on the spot, as a crash would (the temporary file stays behind).
using RoutingFileFault = std::function<bool(std::string_view stage)>;

/// A private file at `path`: read capped, replaced through a same-directory temporary file ("<path>.tmp") that is
/// flushed to disk and then renamed over the target (rename on POSIX, MoveFileExW with MOVEFILE_REPLACE_EXISTING on
/// Windows). POSIX files are created 0600. Never follows a symlink or opens a non-regular file on POSIX.
std::shared_ptr<RoutingStorage> MakeFileRoutingStorage(std::filesystem::path path,
                                                       RoutingFileFault fault = {});

/// The file's name inside the config directory (desktop) or the app's private files directory (Android).
inline constexpr std::string_view RoutingFileName = "p2p_routing.bin";

/// Process-wide state behind the one file: the last bytes known to be in it, the newest snapshot that has not been
/// written yet, and the write clock. Thread-safe; one writer at a time.
class RoutingStore {
public:
    using Clock = std::function<std::uint64_t()>;
    /// `clock`: monotonic milliseconds (empty: the steady clock).
    explicit RoutingStore(std::shared_ptr<RoutingStorage> storage, Clock clock = {});

    /// The one capped read of an attempt. Empty for a missing, empty, oversized or unreadable file (a cold start).
    /// A throttled snapshot is the newest input only while its disk baseline is unchanged.
    /// Remembers the actual file bytes so an unchanged snapshot is not written back.
    /// Ok with no bytes means the file was empty or oversized. Error forbids replacement this attempt.
    std::vector<std::uint8_t> Load(RoutingStorage::ReadResult* result = nullptr);
    /// Hands over the attempt's snapshot (empty: none) and writes the newest pending one if a write is permitted:
    /// the bytes differ from the file's and the last write was at least 60 s ago. Otherwise the snapshot stays
    /// pending for the next permitted write. A failed write drops that snapshot and leaves the old file.
    /// Returns true when a write was attempted and succeeded.
    bool Submit(std::vector<std::uint8_t> snapshot);

    /// For tests and traces: counts only.
    struct Stats {
        std::uint32_t reads = 0;
        std::uint32_t writes = 0;
        std::uint32_t write_failures = 0;
    };
    Stats GetStats() const;

    /// Points the store at another file (the frontend's profile changed). Pending bytes belong to the old file.
    void SetStorage(std::shared_ptr<RoutingStorage> storage);

private:
    mutable std::mutex mutex;
    std::shared_ptr<RoutingStorage> storage;
    Clock clock;
    bool known_missing = false; ///< An absent file is distinct from an unknown or invalid baseline.
    std::vector<std::uint8_t> known;   ///< What the file holds as far as we know (empty: unknown or none).
    std::vector<std::uint8_t> pending; ///< The newest snapshot not yet written.
    std::optional<std::uint64_t> last_write_ms;
    Stats stats;
};

/// The process-wide store the frontends share, so the 60 s ceiling spans attempts. The first call creates it; a
/// later call with another path points it at that file.
std::shared_ptr<RoutingStore> ProcessRoutingStore(const std::filesystem::path& path);

/// The adapter's two routing calls, behind a seam: the shipped implementation calls the C symbols (present when the
/// adapter's header declares them), tests substitute a recorder. Return codes are the adapter's u32 results.
class RoutingAdapter {
public:
    virtual ~RoutingAdapter() = default;
    virtual std::uint32_t Start(void* handle, std::uint32_t flags, std::span<const std::uint8_t> cache,
                                std::uint64_t utc_seconds) = 0;
    virtual std::uint32_t Export(void* handle, std::span<std::uint8_t> out, std::uint64_t utc_seconds,
                                 std::size_t& out_len) = 0;
    /// Test seam on the poll's progress flags (default: unchanged). The shipped adapter never overrides it.
    virtual std::uint32_t ObserveProgressFlags(std::uint32_t flags) {
        return flags;
    }
};

/// The adapter this build links, or null when its header predates the routing calls (persistence is then
/// unavailable and every option is ignored).
RoutingAdapter* ProductionRoutingAdapter();

/// EDEN_P2P_COLD=1 in the environment (read each time, so a mid-run change still stops a write).
bool RoutingColdFromEnvironment();

/// One attempt's use of the above: Begin before the first tick, Export once before the adapter releases the
/// room (take_socket or stop), and the destructor commits the snapshot (after the handle is stopped, if this object
/// is declared before the handle's guard). Not thread-safe: the P2P worker only.
class RoutingAttempt {
public:
    /// `cold`: the option; the environment is checked as well. `store` null: persistence off.
    /// `adapter` null: the shipped adapter. `note`: a class string, never contents or a path.
    RoutingAttempt(std::shared_ptr<RoutingStore> store, std::shared_ptr<RoutingAdapter> adapter, bool cold,
                   std::function<void(const std::string&)> note);
    ~RoutingAttempt();
    RoutingAttempt(const RoutingAttempt&) = delete;
    RoutingAttempt& operator=(const RoutingAttempt&) = delete;

    enum class Mode : std::uint8_t {
        Off,    ///< Persistence disabled (default), or the adapter has no routing calls.
        Cold,   ///< The cold switch: COLD flag, empty payload, no storage, no export.
        Active, ///< Started with the file's bytes (possibly none).
    };

    /// Reads the file once (unless cold or off) and calls the adapter's start once. Idempotent after the first.
    void Begin(void* handle, std::uint64_t utc_seconds);
    /// The single export, on the same worker, while the room still owns the table. Later calls do nothing.
    void Export(std::uint64_t utc_seconds);
    /// The current mode.
    Mode GetMode() const {
        return mode;
    }
    /// Whether the cache-active bit may count (only when start ran in Active mode).
    std::uint32_t ObserveProgressFlags(std::uint32_t flags);
    bool Exported() const {
        return exported;
    }

private:
    void Commit() noexcept;

    std::shared_ptr<RoutingStore> store;
    std::shared_ptr<RoutingAdapter> adapter_owner;
    RoutingAdapter* adapter = nullptr;
    bool cold_option = false;
    std::function<void(const std::string&)> note;
    void* handle = nullptr;
    Mode mode = Mode::Off;
    bool begun = false;
    bool exported = false;
    bool read_failed = false;
    std::vector<std::uint8_t> snapshot;
};

/// What an empty bootstrap DNS result means (R645): the attempt may end as "no route" only if DNS produced no seed,
/// no LAN path exists and the adapter reports no cache activity after this tick. With a usable imported contact
/// queued, a matching cache request outstanding or a validated cache response, zero DNS answers alone never fail
/// an attempt; the adapter's own deadline still ends it. `progress_flags` is the poll sampled after this tick.
/// R662: positive evidence survives table churn and display transitions. Pending cache work alone
/// is transient and never sets this latch.
struct RoomV3DhtEvidence {
    bool answered = false;

    constexpr void Observe(bool validated, bool code_shown, bool peer_seen, std::uint32_t contacts) {
        answered |= validated || code_shown || peer_seen || contacts != 0;
    }
};

/// R656: the DHT is not "unreachable" once it has demonstrably answered. The cache bit clears when the imported
/// contacts have done their job, so a table that holds contacts (`table_contacts`, counted this tick) or prior
/// evidence (`answered`, sticky for the attempt) also keeps the attempt alive until its own deadline.
constexpr bool RoomV3EmptyDnsIsTerminal(bool resolver_done, int seeded, bool lan_enabled,
                                        std::uint32_t progress_flags, std::uint32_t table_contacts,
                                        bool answered) {
    return resolver_done && seeded == 0 && !lan_enabled &&
           (progress_flags & RoomV3CacheBootstrapActive) == 0 && table_contacts == 0 && !answered;
}

} // namespace Network::P2P
