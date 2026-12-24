// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Persistent routing state, the caller's half. The adapter's routing calls and the storage sit behind
// seams, so these tests run with neither the real symbols nor a real contact blob: every byte string below is an
// arbitrary pattern, never an address (and certainly not a real one).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "network/p2p/dht_node.h"
#include "network/p2p/hub.h"
#include "network/p2p/room_v3.h"
#include "network/p2p/routing_cache.h"
#include "network/p2p/session.h"

using namespace Network::P2P;

namespace {

/// A two-party host session (a hub build hands the host the multi-member room at once; see p2p_hub.cpp).
bool TwoPartyHost() {
    return RoomV3Available() && !HubAvailable();
}

using Bytes = std::vector<std::uint8_t>;

Bytes Pattern(std::size_t size, std::uint8_t seed) {
    Bytes out(size);
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<std::uint8_t>(seed + i * 7);
    }
    return out;
}

/// A storage that counts every call: the instrument for "zero filesystem calls".
class CountingStorage final : public RoutingStorage {
public:
    ReadResult Read(Bytes& out, std::size_t limit) override {
        ++reads;
        last_limit = limit;
        if (fail_reads) {
            return ReadResult::Error;
        }
        out = content.value_or(Bytes{});
        if (out.size() > limit) {
            out.resize(limit);
        }
        return content ? ReadResult::Ok : ReadResult::Missing;
    }
    bool Replace(std::span<const std::uint8_t> bytes) override {
        ++writes;
        if (fail_writes) {
            return false;
        }
        content = Bytes(bytes.begin(), bytes.end());
        return true;
    }
    int Calls() const {
        return reads + writes;
    }
    std::optional<Bytes> content;
    bool fail_reads = false;
    bool fail_writes = false;
    int reads = 0;
    int writes = 0;
    std::size_t last_limit = 0;
};

/// A manual monotonic clock.
struct ManualClock {
    std::shared_ptr<std::uint64_t> now = std::make_shared<std::uint64_t>(1'000);
    RoutingStore::Clock Fn() const {
        return [n = now] { return *n; };
    }
    void Advance(std::uint64_t ms) const {
        *now += ms;
    }
};

/// Records the adapter calls in order; exports `blob` unless it is empty (then NO_RESULT).
class FakeAdapter final : public RoutingAdapter {
public:
    std::uint32_t Start(void*, std::uint32_t flags, std::span<const std::uint8_t> cache, std::uint64_t) override {
        std::scoped_lock lock{mutex};
        ++starts;
        start_flags = flags;
        start_bytes.assign(cache.begin(), cache.end());
        return start_result;
    }
    std::uint32_t Export(void*, std::span<std::uint8_t> out, std::uint64_t, std::size_t& out_len) override {
        std::scoped_lock lock{mutex};
        ++exports;
        out_len = 0;
        if (blob.empty()) {
            return RoutingResultNoResult;
        }
        buffer_size_ok = buffer_size_ok && out.size() == RoutingCacheMax;
        std::copy(blob.begin(), blob.end(), out.begin());
        out_len = blob.size();
        return RoutingResultOk;
    }
    std::uint32_t ObserveProgressFlags(std::uint32_t flags) override {
        return active_bit.load() ? flags | RoomV3CacheBootstrapActive : flags;
    }
    std::mutex mutex;
    int starts = 0;
    int exports = 0;
    bool buffer_size_ok = true; // the export buffer is the fixed 2,048 B bound
    std::uint32_t start_flags = 0xFFFFFFFFu;
    Bytes start_bytes;
    Bytes blob;
    std::uint32_t start_result = RoutingResultOk;
    std::atomic<bool> active_bit{false};
};

/// A fresh scratch directory under the system temp dir.
struct ScratchDir {
    std::filesystem::path path;
    ScratchDir() {
        static std::atomic<int> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("eden-routing-test-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                std::to_string(counter++));
        std::filesystem::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

Bytes ReadAll(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteAll(const std::filesystem::path& path, const Bytes& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void SetColdEnv(bool on) {
#ifdef _WIN32
    _putenv_s("EDEN_P2P_COLD", on ? "1" : "");
#else
    if (on) {
        setenv("EDEN_P2P_COLD", "1", 1);
    } else {
        unsetenv("EDEN_P2P_COLD");
    }
#endif
}

/// Cleans the cold environment switch even when a REQUIRE throws.
struct ColdEnvGuard {
    ColdEnvGuard() {
        SetColdEnv(true);
    }
    ~ColdEnvGuard() {
        SetColdEnv(false);
    }
};

} // namespace

TEST_CASE("Routing cache: the read is capped at 2 KiB", "[network][p2p][routing]") {
    static_assert(RoutingCacheMax == 2048);
    ScratchDir dir;
    const auto file = dir.path / std::string{RoutingFileName};
    auto storage = MakeFileRoutingStorage(file);

    SECTION("a 4 KiB file reads exactly one byte over the cap and is rejected") {
        WriteAll(file, Pattern(4096, 1));
        Bytes raw;
        REQUIRE(storage->Read(raw, RoutingCacheMax + 1) == RoutingStorage::ReadResult::Ok);
        REQUIRE(raw.size() == RoutingCacheMax + 1); // never more than asked for
        RoutingStore store{storage};
        REQUIRE(store.Load().empty()); // oversized: a cold start
    }
    SECTION("a file of exactly the cap is accepted whole") {
        const auto bytes = Pattern(RoutingCacheMax, 3);
        WriteAll(file, bytes);
        RoutingStore store{storage};
        REQUIRE(store.Load() == bytes);
    }
    SECTION("the store always asks for cap + 1") {
        auto counting = std::make_shared<CountingStorage>();
        counting->content = Pattern(100, 9);
        RoutingStore store{counting};
        REQUIRE(store.Load().size() == 100);
        REQUIRE(counting->last_limit == RoutingCacheMax + 1);
        REQUIRE(counting->reads == 1);
    }
    SECTION("missing, empty and unreadable files are a cold start") {
        RoutingStore store{storage};
        REQUIRE(store.Load().empty()); // missing
        WriteAll(file, {});
        REQUIRE(store.Load().empty());
        std::filesystem::remove(file);
        std::filesystem::create_directory(file); // a directory where the file should be: unreadable
        REQUIRE(store.Load().empty());
    }
}

TEST_CASE("Routing cache: replacement is atomic, an interrupted write keeps the old file", "[network][p2p][routing]") {
    ScratchDir dir;
    const auto file = dir.path / std::string{RoutingFileName};
    const auto temp = std::filesystem::path{file.string() + ".tmp"};
    const auto old_bytes = Pattern(300, 11);
    const auto new_bytes = Pattern(500, 22);
    REQUIRE(MakeFileRoutingStorage(file)->Replace(old_bytes));
    REQUIRE(ReadAll(file) == old_bytes);
    REQUIRE_FALSE(std::filesystem::exists(temp));

    SECTION("another process cannot substitute its temporary file before rename") {
        bool contended = false;
        bool nested = false;
        auto first = MakeFileRoutingStorage(file, [&](std::string_view stage) {
            if (stage == "temp_written") {
                contended = true;
                nested = MakeFileRoutingStorage(file)->Replace(Pattern(20, 3));
            }
            return false;
        });
        REQUIRE(first->Replace(new_bytes));
        REQUIRE(contended);
        REQUIRE_FALSE(nested);
        REQUIRE(ReadAll(file) == new_bytes);
        REQUIRE_FALSE(std::filesystem::exists(temp));
    }
    SECTION("a stale temporary hard link cannot truncate an unrelated file") {
        const auto sentinel = dir.path / "untouched";
        WriteAll(sentinel, old_bytes);
        std::error_code error;
        std::filesystem::create_hard_link(sentinel, temp, error);
        if (!error) {
            REQUIRE(MakeFileRoutingStorage(file)->Replace(new_bytes));
            REQUIRE(ReadAll(sentinel) == old_bytes);
            REQUIRE(ReadAll(file) == new_bytes);
        }
    }

    for (const char* stage : {"temp_written", "temp_synced"}) {
        DYNAMIC_SECTION("a crash after " << stage) {
            auto crashing = MakeFileRoutingStorage(file, [&](std::string_view at) { return at == stage; });
            REQUIRE_FALSE(crashing->Replace(new_bytes));
            REQUIRE(ReadAll(file) == old_bytes); // the old file survives intact
            REQUIRE(std::filesystem::exists(temp)); // what a crash leaves behind
            // The reader still gets the old bytes, and the next write cleans up and replaces.
            RoutingStore store{MakeFileRoutingStorage(file)};
            REQUIRE(store.Load() == old_bytes);
            REQUIRE(MakeFileRoutingStorage(file)->Replace(new_bytes));
            REQUIRE(ReadAll(file) == new_bytes);
            REQUIRE_FALSE(std::filesystem::exists(temp));
        }
    }
    SECTION("a failed rename leaves the old file and no temporary file") {
        // The target is a non-empty directory: rename cannot replace it.
        const auto blocked = dir.path / "blocked.bin";
        std::filesystem::create_directory(blocked);
        WriteAll(blocked / "x", Pattern(4, 1));
        REQUIRE_FALSE(MakeFileRoutingStorage(blocked)->Replace(new_bytes));
        REQUIRE_FALSE(std::filesystem::exists(blocked.string() + ".tmp"));
    }
}

#ifndef _WIN32
TEST_CASE("Routing cache: the file is private (0600) on Linux", "[network][p2p][routing]") {
    ScratchDir dir;
    const auto file = dir.path / std::string{RoutingFileName};
    const auto old_umask = ::umask(0); // the worst case: the umask must not widen the mode
    REQUIRE(MakeFileRoutingStorage(file)->Replace(Pattern(64, 5)));
    REQUIRE(MakeFileRoutingStorage(file)->Replace(Pattern(65, 6))); // a replacement too
    ::umask(old_umask);
    struct stat info{};
    REQUIRE(::stat(file.c_str(), &info) == 0);
    REQUIRE((info.st_mode & 0777) == 0600);
}
#endif

TEST_CASE("Routing cache: writes coalesce to one per 60 s and only when the bytes changed",
          "[network][p2p][routing]") {
    ManualClock clock;
    auto storage = std::make_shared<CountingStorage>();
    RoutingStore store{storage, clock.Fn()};
    const auto a = Pattern(200, 1);
    const auto b = Pattern(210, 2);
    const auto c = Pattern(220, 3);

    SECTION("two exports within 60 s write once; the newer waits and is written at the next permitted time") {
        REQUIRE(store.Submit(a));
        clock.Advance(10'000);
        REQUIRE_FALSE(store.Submit(b)); // too soon: pending
        clock.Advance(20'000);
        REQUIRE_FALSE(store.Submit(c)); // the newest replaces the pending one
        REQUIRE(storage->writes == 1);
        REQUIRE(*storage->content == a);
        clock.Advance(30'001); // 60 s since the write
        REQUIRE(store.Submit({})); // an attempt with no snapshot still flushes the pending one
        REQUIRE(storage->writes == 2);
        REQUIRE(*storage->content == c); // the newest, not b
        clock.Advance(120'000);
        REQUIRE_FALSE(store.Submit({})); // nothing pending
        REQUIRE(storage->writes == 2);
    }
    SECTION("sequential rooms import the most recent export across throttled writes") {
        REQUIRE(store.Submit(a));
        auto expected = a;
        for (int cycle = 1; cycle <= 200; ++cycle) {
            clock.Advance(40'000);
            REQUIRE(store.Load() == expected);
            const auto next = cycle % 3 == 0 ? a : (cycle % 3 == 1 ? b : c);
            REQUIRE(store.Submit(next) == (cycle % 2 == 0));
            if (cycle % 2 == 0) {
                REQUIRE(*storage->content == next);
            } else {
                REQUIRE(*storage->content == expected);
            }
            expected = next;
        }
        REQUIRE(storage->writes == 101);
    }
    SECTION("a transient read failure preserves the pending snapshot for the next successful read") {
        REQUIRE(store.Submit(a));
        clock.Advance(40'000);
        REQUIRE_FALSE(store.Submit(b));
        storage->fail_reads = true;
        REQUIRE(store.Load().empty());
        storage->fail_reads = false;
        REQUIRE(store.Load() == b);
        clock.Advance(20'000);
        REQUIRE(store.Submit(b));
        REQUIRE(*storage->content == b);
    }
    SECTION("no existing file remains a stable baseline after a failed first write") {
        REQUIRE(store.Load().empty());
        storage->fail_writes = true;
        REQUIRE_FALSE(store.Submit(a));
        storage->fail_writes = false;
        clock.Advance(20'000);
        REQUIRE(store.Load().empty());
        REQUIRE_FALSE(store.Submit(b));
        REQUIRE(store.Load() == b);
        REQUIRE_FALSE(storage->content.has_value());
        clock.Advance(40'000);
        REQUIRE(store.Submit(c));
        REQUIRE(*storage->content == c);
    }
    SECTION("external replacement or removal invalidates the pending snapshot") {
        REQUIRE(store.Submit(a));
        REQUIRE_FALSE(store.Submit(b));
        storage->content = c;
        REQUIRE(store.Load() == c);
        clock.Advance(60'000);
        REQUIRE_FALSE(store.Submit({}));
        REQUIRE(*storage->content == c);
        REQUIRE(store.Submit(a));
        REQUIRE_FALSE(store.Submit(b));
        storage->content.reset();
        REQUIRE(store.Load().empty());
        clock.Advance(60'000);
        REQUIRE_FALSE(store.Submit({}));
        REQUIRE_FALSE(storage->content.has_value());
    }
    SECTION("unchanged bytes write nothing, even long after") {
        REQUIRE(store.Submit(a));
        clock.Advance(600'000);
        REQUIRE_FALSE(store.Submit(a));
        REQUIRE(storage->writes == 1);
    }
    SECTION("bytes equal to what was read are not written back") {
        storage->content = a;
        REQUIRE(store.Load() == a);
        REQUIRE_FALSE(store.Submit(a));
        REQUIRE(storage->writes == 0);
        REQUIRE(store.Submit(b));
        REQUIRE(storage->writes == 1);
    }
    SECTION("an empty snapshot never touches the file") {
        storage->content = a;
        REQUIRE_FALSE(store.Submit({}));
        REQUIRE(storage->writes == 0);
        REQUIRE(*storage->content == a);
    }
    SECTION("a failed write keeps the old file and drops that snapshot") {
        storage->content = a;
        store.Load();
        storage->fail_writes = true;
        REQUIRE_FALSE(store.Submit(b));
        REQUIRE(*storage->content == a);
        storage->fail_writes = false;
        clock.Advance(61'000);
        REQUIRE_FALSE(store.Submit({})); // the dropped snapshot is gone
        REQUIRE(storage->writes == 1);
        REQUIRE(store.GetStats().write_failures == 1);
    }
    SECTION("a corrupt or oversized old file is replaced by the first good snapshot") {
        storage->content = Pattern(4096, 4);
        REQUIRE(store.Load().empty());
        REQUIRE(store.Submit(a));
        REQUIRE(*storage->content == a);
    }
}

TEST_CASE("Routing cache: the cold switch makes no storage call at all", "[network][p2p][routing]") {
    auto storage = std::make_shared<CountingStorage>();
    storage->content = Pattern(100, 1);
    auto store = std::make_shared<RoutingStore>(storage);
    auto adapter = std::make_shared<FakeAdapter>();
    adapter->blob = Pattern(80, 2);

    SECTION("the option") {
        {
            RoutingAttempt attempt{store, adapter, true, {}};
            attempt.Begin(&attempt, 1'700'000'000);
            attempt.Export(1'700'000'001);
            attempt.Export(1'700'000'002);
            REQUIRE(attempt.GetMode() == RoutingAttempt::Mode::Cold);
            REQUIRE((attempt.ObserveProgressFlags(0xFF) & RoomV3CacheBootstrapActive) == 0);
        }
        REQUIRE(storage->Calls() == 0);
        REQUIRE(adapter->starts == 1);
        REQUIRE(adapter->start_flags == RoutingFlagCold);
        REQUIRE(adapter->start_bytes.empty());
        REQUIRE(adapter->exports == 0);
        REQUIRE(*storage->content == Pattern(100, 1));
    }
    SECTION("the environment, even with the option off and a store given") {
        ColdEnvGuard cold;
        {
            RoutingAttempt attempt{store, adapter, false, {}};
            attempt.Begin(&attempt, 1'700'000'000);
            attempt.Export(1'700'000'001);
        }
        REQUIRE(storage->Calls() == 0);
        REQUIRE(adapter->start_flags == RoutingFlagCold);
        REQUIRE(adapter->exports == 0);
    }
    SECTION("the environment set mid-run stops the write") {
        {
            RoutingAttempt attempt{store, adapter, false, {}};
            attempt.Begin(&attempt, 1'700'000'000);
            REQUIRE(attempt.GetMode() == RoutingAttempt::Mode::Active);
            attempt.Export(1'700'000'001);
            REQUIRE(adapter->exports == 1);
            SetColdEnv(true);
        }
        SetColdEnv(false);
        REQUIRE(storage->writes == 0);
    }
    SECTION("SessionOptions picks it up from EDEN_P2P_COLD=1") {
        ColdEnvGuard cold;
        SessionOptions options;
        options.ApplyTestEnvironment();
        REQUIRE(options.routing_cold);
    }
}

TEST_CASE("Routing cache: default off behaves like cold for I/O", "[network][p2p][routing]") {
    auto adapter = std::make_shared<FakeAdapter>();
    adapter->blob = Pattern(80, 2);
    SessionOptions options; // nothing set
    REQUIRE(options.routing_store == nullptr);
    REQUIRE_FALSE(options.routing_cold);
    {
        RoutingAttempt attempt{options.routing_store, adapter, options.routing_cold, {}};
        attempt.Begin(&attempt, 1'700'000'000);
        attempt.Export(1'700'000'001);
        REQUIRE(attempt.GetMode() == RoutingAttempt::Mode::Off);
        REQUIRE((attempt.ObserveProgressFlags(0xFF) & RoomV3CacheBootstrapActive) == 0);
    }
    // No startup call (storage stays disabled in the adapter), no export, no storage object even exists.
    REQUIRE(adapter->starts == 0);
    REQUIRE(adapter->exports == 0);
}

TEST_CASE("Routing cache: distinguish bad size, absence and transient read failure", "[network][p2p][routing]") {
    for (const auto size : {std::size_t{0}, std::size_t{RoutingCacheMax + 1}}) {
        auto storage = std::make_shared<CountingStorage>();
        storage->content = Bytes(size, 7);
        auto store = std::make_shared<RoutingStore>(storage);
        auto adapter = std::make_shared<FakeAdapter>();
        // The caller treats an adapter-produced zero-record envelope as 16 opaque bytes.
        adapter->blob = Pattern(16, 5);
        {
            RoutingAttempt attempt{store, adapter, false, {}};
            attempt.Begin(&attempt, 100);
            REQUIRE(adapter->start_bytes == Bytes(1, 0));
            attempt.Export(101);
        }
        REQUIRE(storage->writes == 1);
        REQUIRE(*storage->content == adapter->blob);
    }
    for (const bool failed : {false, true}) {
        auto storage = std::make_shared<CountingStorage>();
        storage->fail_reads = failed;
        if (failed) {
            storage->content = Pattern(128, 1);
        }
        auto store = std::make_shared<RoutingStore>(storage);
        auto adapter = std::make_shared<FakeAdapter>();
        adapter->blob = Pattern(16, 5);
        {
            RoutingAttempt attempt{store, adapter, false, {}};
            attempt.Begin(&attempt, 100);
            REQUIRE(adapter->start_bytes.empty());
            attempt.Export(101);
        }
        REQUIRE(storage->writes == (failed ? 0 : 1));
        REQUIRE(*storage->content == (failed ? Pattern(128, 1) : adapter->blob));
    }
}

TEST_CASE("Routing cache: an enabled attempt reads once, starts once, exports once and writes the snapshot",
          "[network][p2p][routing]") {
    ManualClock clock;
    auto storage = std::make_shared<CountingStorage>();
    storage->content = Pattern(120, 7);
    auto store = std::make_shared<RoutingStore>(storage, clock.Fn());
    auto adapter = std::make_shared<FakeAdapter>();
    adapter->blob = Pattern(300, 8);
    std::vector<std::string> notes;
    {
        RoutingAttempt attempt{store, adapter, false, [&](const std::string& n) { notes.push_back(n); }};
        attempt.Begin(&attempt, 1'700'000'000);
        attempt.Begin(&attempt, 1'700'000'000); // idempotent
        REQUIRE(attempt.GetMode() == RoutingAttempt::Mode::Active);
        REQUIRE(adapter->starts == 1);
        REQUIRE(adapter->start_flags == 0);
        REQUIRE(adapter->start_bytes == Pattern(120, 7)); // the file's bytes, passed on untouched
        REQUIRE(storage->reads == 1);
        adapter->active_bit = true;
        REQUIRE((attempt.ObserveProgressFlags(0) & RoomV3CacheBootstrapActive) != 0);
        attempt.Export(1'700'000'001);
        attempt.Export(1'700'000'002); // once
        REQUIRE(adapter->exports == 1);
        REQUIRE(adapter->buffer_size_ok);
        REQUIRE(storage->writes == 0); // written after the room is released, not at export time
    }
    REQUIRE(storage->writes == 1);
    REQUIRE(*storage->content == Pattern(300, 8));
    REQUIRE(storage->reads == 1);
    for (const auto& note : notes) {
        REQUIRE(note.rfind("routing cache:", 0) == 0); // a class, never contents
    }
}

TEST_CASE("Routing cache: a NO_RESULT export or a refused start writes nothing", "[network][p2p][routing]") {
    auto storage = std::make_shared<CountingStorage>();
    auto store = std::make_shared<RoutingStore>(storage);
    SECTION("no eligible contacts") {
        auto adapter = std::make_shared<FakeAdapter>(); // empty blob: NO_RESULT
        {
            RoutingAttempt attempt{store, adapter, false, {}};
            attempt.Begin(&attempt, 1'700'000'000);
            attempt.Export(1'700'000'001);
        }
        REQUIRE(adapter->exports == 1);
        REQUIRE(storage->writes == 0);
        REQUIRE(adapter->start_bytes.empty()); // no file: an empty payload
    }
    SECTION("a refused start is a plain cold attempt") {
        auto adapter = std::make_shared<FakeAdapter>();
        adapter->start_result = 1;
        adapter->blob = Pattern(40, 1);
        {
            RoutingAttempt attempt{store, adapter, false, {}};
            attempt.Begin(&attempt, 1'700'000'000);
            attempt.Export(1'700'000'001);
            REQUIRE(attempt.GetMode() == RoutingAttempt::Mode::Off);
        }
        REQUIRE(adapter->exports == 0);
        REQUIRE(storage->writes == 0);
    }
}

TEST_CASE("Routing cache: empty DNS is terminal only while no cache contact is at work", "[network][p2p][routing]") {
    constexpr auto active = RoomV3CacheBootstrapActive;
    static_assert(active == (1u << 6));
    // No seed, no LAN, resolver finished, cache clear, empty table, no peer: the existing terminal case.
    static_assert(RoomV3EmptyDnsIsTerminal(true, 0, false, 0, 0, false));
    // The cache-active bit (usable imported contact queued, matched request outstanding, or a validated reply)
    // keeps the attempt alive until the adapter's own deadline.
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 0, false, active, 0, false));
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 0, false, active | 0x4u, 0, false));
    // The other terms are as before.
    static_assert(!RoomV3EmptyDnsIsTerminal(false, 0, false, 0, 0, false));
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 1, false, 0, 0, false));
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 0, true, 0, 0, false));
    // Other flag bits are not cache activity.
    static_assert(RoomV3EmptyDnsIsTerminal(true, 0, false, 0x3Fu, 0, false));
    // After the cache bit has cleared, a table with contacts or a peer record already seen means the DHT
    // answered, so an empty DNS result is not terminal (warm guest and warm host with every seed unresolvable).
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 0, false, 0, 1, false));
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 0, false, 0, 57, false));
    static_assert([] {
        for (int source = 0; source < 4; ++source) {
            RoomV3DhtEvidence evidence;
            evidence.Observe(source == 0, source == 1, source == 2, source == 3 ? 1u : 0u);
            evidence.Observe(false, false, false, 0);
            if (RoomV3EmptyDnsIsTerminal(true, 0, false, 0, 0, evidence.answered)) {
                return false;
            }
        }
        return true;
    }());
    static_assert(!RoomV3EmptyDnsIsTerminal(true, 0, false, 0, 0, true));
    SUCCEED();
}

namespace {

SessionOptions Offline(const std::string& bootstrap, std::function<std::uint64_t()> clock) {
    SessionOptions options;
    options.bootstrap_nodes = {bootstrap};
    options.allow_loopback = true;
    options.clock_ms = std::move(clock);
    return options;
}

struct LocalDht {
    DhtNode node;
    std::atomic<bool> stop{false};
    std::thread server;
    std::string address;
    LocalDht() {
        std::string error;
        if (!node.Open(0, true, error)) {
            return;
        }
        address = "127.0.0.1:" + std::to_string(node.LocalPort());
        server = std::thread([this] {
            while (!stop) {
                node.Poll(10, [](const Endpoint&, std::span<const std::uint8_t>) {});
            }
        });
    }
    ~LocalDht() {
        stop = true;
        if (server.joinable()) {
            server.join();
        }
        node.Close();
    }
};

using Result = std::pair<std::optional<Connection>, Failure>;

struct Outcome {
    std::promise<Result> promise;
    std::future<Result> future = promise.get_future();
    Session::DoneFn Fn() {
        return [this](std::optional<Connection> c, Failure f) { promise.set_value({std::move(c), f}); };
    }
};

struct Trace {
    std::mutex mutex;
    std::vector<std::string> lines;
    std::function<void(const std::string&)> Sink() {
        return [this](const std::string& line) {
            std::scoped_lock lock{mutex};
            lines.push_back(line);
        };
    }
    std::ptrdiff_t IndexOf(std::string_view prefix) {
        std::scoped_lock lock{mutex};
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (lines[i].find(prefix) != std::string::npos) {
                return static_cast<std::ptrdiff_t>(i);
            }
        }
        return -1;
    }
};

std::optional<CodeDisplay> WaitForCode(const Session& host) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < until) {
        auto shown = host.CodeDisplaySnapshot();
        if (shown.HasCode()) {
            return shown;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("Routing cache: the session exports once before the hand-off, and the file is written after",
          "[network][p2p][routing][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    const auto steady = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    auto host_storage = std::make_shared<CountingStorage>();
    auto guest_storage = std::make_shared<CountingStorage>();
    auto host_adapter = std::make_shared<FakeAdapter>();
    auto guest_adapter = std::make_shared<FakeAdapter>();
    host_adapter->blob = Pattern(150, 31);
    guest_adapter->blob = Pattern(170, 32);
    Trace host_trace;
    Trace guest_trace;
    auto host_options = Offline(dht.address, steady);
    host_options.routing_store = std::make_shared<RoutingStore>(host_storage);
    host_options.routing_adapter = host_adapter;
    host_options.trace = host_trace.Sink();
    auto guest_options = Offline(dht.address, steady);
    guest_options.routing_store = std::make_shared<RoutingStore>(guest_storage);
    guest_options.routing_adapter = guest_adapter;
    guest_options.trace = guest_trace.Sink();

    Outcome host_done;
    Outcome guest_done;
    auto host = Session::Host(host_options, nullptr, host_done.Fn());
    const auto shown = WaitForCode(*host);
    REQUIRE(shown.has_value());
    auto guest = Session::Join(shown->code, guest_options, nullptr, guest_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    REQUIRE(guest_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [host_connection, host_failure] = host_done.future.get();
    auto [guest_connection, guest_failure] = guest_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(guest_failure == Failure::None);
    host_connection->socket.Close();
    guest_connection->socket.Close();

    for (auto* side : {&host_trace, &guest_trace}) {
        const auto exported = side->IndexOf("routing cache: exported");
        const auto handoff = side->IndexOf("handoff replay=");
        REQUIRE(exported >= 0);
        REQUIRE(handoff >= 0);
        REQUIRE(exported < handoff); // the snapshot precedes the hand-off
    }
    REQUIRE(host_adapter->starts == 1);
    REQUIRE(guest_adapter->starts == 1);
    REQUIRE(host_adapter->exports == 1);
    REQUIRE(guest_adapter->exports == 1);
    REQUIRE(host_storage->reads == 1);
    REQUIRE(host_storage->writes == 1);
    REQUIRE(*host_storage->content == host_adapter->blob);
    REQUIRE(*guest_storage->content == guest_adapter->blob);
    host_connection.reset();
    guest_connection.reset();
}

TEST_CASE("Routing cache: a cancelled attempt exports once before stop; a cold one never does",
          "[network][p2p][routing][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    const auto steady = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    for (const bool cold : {false, true}) {
        DYNAMIC_SECTION((cold ? "cold" : "enabled")) {
            auto storage = std::make_shared<CountingStorage>();
            storage->content = Pattern(60, 5);
            auto adapter = std::make_shared<FakeAdapter>();
            adapter->blob = Pattern(90, 6);
            auto options = Offline(dht.address, steady);
            options.routing_store = std::make_shared<RoutingStore>(storage);
            options.routing_adapter = adapter;
            options.routing_cold = cold;
            Outcome done;
            auto host = Session::Host(options, nullptr, done.Fn());
            REQUIRE(WaitForCode(*host).has_value());
            host->Cancel();
            REQUIRE(done.future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
            REQUIRE(done.future.get().second == Failure::Cancelled);
            host.reset();
            REQUIRE(adapter->starts == 1);
            if (cold) {
                REQUIRE(adapter->start_flags == RoutingFlagCold);
                REQUIRE(adapter->exports == 0);
                REQUIRE(storage->Calls() == 0); // not one filesystem call
            } else {
                REQUIRE(adapter->exports == 1);
                REQUIRE(storage->writes == 1);
                REQUIRE(*storage->content == adapter->blob);
            }
        }
    }
}

TEST_CASE("Routing cache: a guest that fails exports once before stop", "[network][p2p][routing][v3]") {
    if (!RoomV3Available()) {
        SUCCEED("built without the secure room");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    auto skew = std::make_shared<std::atomic<std::uint64_t>>(0);
    const auto clock = [skew] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count()) +
               skew->load();
    };
    auto storage = std::make_shared<CountingStorage>();
    auto adapter = std::make_shared<FakeAdapter>();
    adapter->blob = Pattern(90, 6);
    auto options = Offline(dht.address, clock);
    options.routing_store = std::make_shared<RoutingStore>(storage);
    options.routing_adapter = adapter;
    Outcome done;
    auto guest = Session::Join("23456789", options, nullptr, done.Fn());
    std::this_thread::sleep_for(std::chrono::milliseconds(1'500));
    skew->fetch_add(13'000); // the join window ends on the guest's clock
    REQUIRE(done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    REQUIRE_FALSE(done.future.get().first.has_value());
    guest.reset();
    REQUIRE(adapter->exports == 1);
    REQUIRE(storage->writes == 1);
}

TEST_CASE("Routing cache: empty bootstrap DNS ends an attempt only when the cache is idle",
          "[network][p2p][routing][v3]") {
    if (!RoomV3Available()) {
        SUCCEED("built without the secure room");
        return;
    }
    // A public-path guest (no LAN, no loopback) whose only bootstrap name never resolves.
    const auto make = [](std::shared_ptr<RoutingAdapter> adapter, std::shared_ptr<RoutingStore> store) {
        SessionOptions options;
        options.bootstrap_nodes = {"no-such-host.invalid:6881"};
        options.bootstrap_dns_timeout_ms = 300;
        options.same_nat_path = false;
        options.routing_adapter = std::move(adapter);
        options.routing_store = std::move(store);
        return options;
    };
    SECTION("no cache and no DNS: the existing unreachable error, promptly") {
        Outcome done;
        auto guest = Session::Join("23456789", make(nullptr, nullptr), nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        const auto [connection, failure] = done.future.get();
        REQUIRE_FALSE(connection.has_value());
        REQUIRE(failure == Failure::DhtUnreachable);
        REQUIRE(std::string{Describe(failure)} == std::string{Describe(Failure::DhtUnreachable)});
    }
    SECTION("cache activity keeps the attempt alive; once it is exhausted the old error returns") {
        auto storage = std::make_shared<CountingStorage>();
        storage->content = Pattern(100, 3);
        auto adapter = std::make_shared<FakeAdapter>();
        adapter->active_bit = true; // a usable imported contact is at work
        Outcome done;
        auto guest = Session::Join("23456789", make(adapter, std::make_shared<RoutingStore>(storage)), nullptr,
                                   done.Fn());
        // Far longer than the 300 ms DNS timeout plus the key derivation: still running.
        REQUIRE(done.future.wait_for(std::chrono::seconds(6)) == std::future_status::timeout);
        adapter->active_bit = false; // exhausted without a usable contact
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        REQUIRE(done.future.get().second == Failure::DhtUnreachable);
    }
    SECTION("a cold attempt ignores cache activity entirely") {
        auto adapter = std::make_shared<FakeAdapter>();
        adapter->active_bit = true;
        auto options = make(adapter, std::make_shared<RoutingStore>(std::make_shared<CountingStorage>()));
        options.routing_cold = true;
        Outcome done;
        auto guest = Session::Join("23456789", options, nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        REQUIRE(done.future.get().second == Failure::DhtUnreachable);
    }
}

TEST_CASE("Routing cache: the real adapter accepts the startup call, a garbage file is a cold start",
          "[network][p2p][routing][v3]") {
    if (!TwoPartyHost() || ProductionRoutingAdapter() == nullptr) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    const auto steady = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    for (const bool cold : {false, true}) {
        DYNAMIC_SECTION((cold ? "cold" : "enabled")) {
            ScratchDir dir;
            const auto file = dir.path / std::string{RoutingFileName};
            const auto garbage = Pattern(300, 77); // not a valid blob: the adapter must fall back to cold
            WriteAll(file, garbage);
            Trace host_trace;
            auto host_options = Offline(dht.address, steady);
            host_options.routing_store = std::make_shared<RoutingStore>(MakeFileRoutingStorage(file));
            host_options.routing_cold = cold;
            host_options.trace = host_trace.Sink();
            auto guest_options = Offline(dht.address, steady);
            Outcome host_done;
            Outcome guest_done;
            auto host = Session::Host(host_options, nullptr, host_done.Fn());
            const auto shown = WaitForCode(*host);
            REQUIRE(shown.has_value());
            auto guest = Session::Join(shown->code, guest_options, nullptr, guest_done.Fn());
            REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
            REQUIRE(guest_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
            auto [host_connection, host_failure] = host_done.future.get();
            auto [guest_connection, guest_failure] = guest_done.future.get();
            REQUIRE(host_failure == Failure::None);
            REQUIRE(guest_failure == Failure::None);
            host_connection->socket.Close();
            guest_connection->socket.Close();
            REQUIRE(host_trace.IndexOf(cold ? "routing cache: cold" : "routing cache: read") >= 0);
            REQUIRE(host_trace.IndexOf("routing cache: refused") < 0); // the real start call returned OK
            if (cold) {
                REQUIRE(ReadAll(file) == garbage); // a cold run never writes
            } else {
                // The adapter rejected the file, so its export is the canonical empty v2 envelope
                // (loopback contacts are not eligible), and that replaces the garbage after a successful room.
                const std::vector<std::uint8_t> empty{0x45, 0x44, 0x52, 0x43, 0x02, 0x00, 0x23, 0x00,
                                                      0x00, 0x00, 0x00, 0x00, 0xb0, 0x75, 0x67, 0x2c};
                REQUIRE(ReadAll(file) == empty);
            }
        }
    }
}
