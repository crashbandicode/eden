// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Secure room through the adapter's eden_room_v3 API, offline: host and guest sessions in this process on
// loopback, with one local DHT node (Eden's jech node) as their only bootstrap. Rotation and grace use an injected
// monotonic clock (SessionOptions::clock_ms), so no test waits for a code window.
//
// The adapter owns the code timing (300 s display, next code prepared 8 s before the deadline, 60 s
// grace for the previous code). These tests check that behaviour through the API; the product never copies it.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "network/adopted_socket.h"
#include "network/ldn_session_hook.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/hub.h"
#include "network/p2p/room_v3.h"
#include "network/p2p/session.h"
#ifdef EDEN_P2P_ROOM_V3
#include "network/p2p/room_v3_abi.h"
#endif

using namespace Network::P2P;

namespace {

/// A two-party host session (a hub build hands the host the multi-member room at once; see p2p_hub.cpp).
bool TwoPartyHost() {
    return RoomV3Available() && !HubAvailable();
}

// The adapter's code timing under test (see the header comment), on the host's injected clock.
constexpr std::uint32_t kDisplaySeconds = 300;
constexpr std::uint64_t kBeforeDeadlineMs = (kDisplaySeconds - 7) * 1'000ULL; // inside the 8 s preview
constexpr std::uint64_t kGraceMs = 60'000;

std::uint64_t SteadyMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

/// The port a native socket (fd or SOCKET, as the adapter ABI carries it) is bound to; 0 when it is not.
std::uint16_t BoundPort(Network::AdoptedSocket::Native native) {
    sockaddr_in address{};
#ifdef _WIN32
    int size = sizeof(address);
    const auto s = static_cast<SOCKET>(native);
#else
    socklen_t size = sizeof(address);
    const auto s = static_cast<int>(native);
#endif
    if (getsockname(s, reinterpret_cast<sockaddr*>(&address), &size) != 0 || address.sin_family != AF_INET) {
        return 0;
    }
    return ntohs(address.sin_port);
}

/// One jech node on loopback, served on its own thread.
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

/// A monotonic clock the test can move forward.
struct TestClock {
    std::shared_ptr<std::atomic<std::uint64_t>> skew = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::function<std::uint64_t()> Fn() const {
        return [offset = skew] { return SteadyMs() + offset->load(); };
    }
    void Advance(std::uint64_t ms) const {
        skew->fetch_add(ms);
    }
};

struct Marks {
    std::mutex mutex;
    std::vector<std::pair<std::string, std::uint64_t>> list;
    auto Sink() {
        return [this](std::string_view step, std::uint64_t ms, std::string_view) {
            std::scoped_lock lock{mutex};
            list.emplace_back(std::string{step}, ms);
        };
    }
    std::vector<std::string> Names() {
        std::scoped_lock lock{mutex};
        std::vector<std::string> out;
        for (const auto& [name, ms] : list) {
            out.push_back(name);
        }
        return out;
    }
    std::optional<std::uint64_t> At(std::string_view name) {
        std::scoped_lock lock{mutex};
        for (const auto& [n, ms] : list) {
            if (n == name) {
                return ms;
            }
        }
        return std::nullopt;
    }
};

SessionOptions Offline(const LocalDht& dht, const TestClock& clock, Marks* marks) {
    SessionOptions options;
    options.bootstrap_nodes = {dht.address};
    options.allow_loopback = true;
    options.clock_ms = clock.Fn();
    if (marks != nullptr) {
        options.on_mark = marks->Sink();
    }
    return options;
}

struct Outcome {
    std::promise<std::pair<std::optional<Connection>, Failure>> promise;
    std::future<std::pair<std::optional<Connection>, Failure>> future = promise.get_future();
    Session::DoneFn Fn() {
        return [this](std::optional<Connection> c, Failure f) { promise.set_value({std::move(c), f}); };
    }
};

/// Polls the host's snapshot until it shows a code other than `not_this` (real time).
std::optional<CodeDisplay> WaitForCode(const Session& host, const std::string& not_this = {},
                                       std::chrono::milliseconds limit = std::chrono::seconds(15)) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < until) {
        auto shown = host.CodeDisplaySnapshot();
        if (shown.HasCode() && shown.code != not_this) {
            return shown;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("P2P secure room: connect on loopback, same room password, marks in order", "[network][p2p][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    TestClock host_clock;
    TestClock guest_clock;
    Marks host_marks;
    Marks guest_marks;
    Outcome host_done;
    Outcome guest_done;

    auto host = Session::Host(Offline(dht, host_clock, &host_marks), nullptr, host_done.Fn());
    REQUIRE(host->SecureRoom());
    REQUIRE(host->Code().empty()); // the adapter draws the code; only the snapshot shows it
    const auto first = host->CodeDisplaySnapshot();
    REQUIRE_FALSE(first.HasCode()); // Refreshing until the first close ACK
    const auto shown = WaitForCode(*host);
    REQUIRE(shown.has_value());
    REQUIRE(shown->code.size() == 8);
    REQUIRE(shown->remaining_seconds.has_value());
    REQUIRE(*shown->remaining_seconds >= kDisplaySeconds - 1);
    REQUIRE(*shown->remaining_seconds <= kDisplaySeconds);
    host->Timeline()->Mark("code_shown", "ui");

    auto guest = Session::Join(shown->code, Offline(dht, guest_clock, &guest_marks), nullptr, guest_done.Fn());
    REQUIRE(guest->SecureRoom());
    REQUIRE(guest->CodeDisplaySnapshot().state == CodeDisplay::State::Inactive);
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    REQUIRE(guest_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [host_connection, host_failure] = host_done.future.get();
    auto [guest_connection, guest_failure] = guest_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(guest_failure == Failure::None);
    REQUIRE(host_connection.has_value());
    REQUIRE(guest_connection.has_value());
    REQUIRE(host_connection->room_password.size() == 32);
    REQUIRE(host_connection->room_password == guest_connection->room_password);
    REQUIRE(guest_connection->peer.port == host_connection->local_port);
    REQUIRE(host_connection->peer.port == guest_connection->local_port);
    REQUIRE(host_connection->responder != nullptr); // the final-reply repair rides on the room's socket
    REQUIRE(guest_connection->responder == nullptr);
    // Each side holds the adapter's own socket, still bound to the port it punched from, for the room to
    // adopt. Here nobody adopts it, so the owners close each exactly once.
    REQUIRE(host_connection->socket.Valid());
    REQUIRE(guest_connection->socket.Valid());
    REQUIRE(BoundPort(host_connection->socket.Get()) == host_connection->local_port);
    REQUIRE(BoundPort(guest_connection->socket.Get()) == guest_connection->local_port);
    const auto closed = Network::AdoptedSocket::ClosedCount();
    host_connection->socket.Close();
    guest_connection->socket.Close();
    host_connection->socket.Close(); // already empty: no second close
    REQUIRE(Network::AdoptedSocket::ClosedCount() == closed + 2);
    REQUIRE(host_connection->timeline == host->Timeline());
    // The code stops before the result is reported.
    REQUIRE(host->CodeDisplaySnapshot().state == CodeDisplay::State::Inactive);

    host_connection->timeline->MarkOnce("room_admitted", "room");
    host_connection->timeline->MarkOnce("room_admitted", "room"); // once only
    for (auto* marks : {&host_marks, &guest_marks}) {
        const auto names = marks->Names();
        REQUIRE(!names.empty());
        REQUIRE(names.front() == "accepted");
        REQUIRE(marks->At("accepted") == std::optional<std::uint64_t>{0});
        // Product order: acceptance, open (the carried offset), derivation, ..., confirmation.
        const auto position = [&](std::string_view name) {
            return std::find(names.begin(), names.end(), name) - names.begin();
        };
        const auto open = position("open");
        const auto derive = position("derive");
        const auto confirmed = position("confirmed");
        REQUIRE(open < static_cast<std::ptrdiff_t>(names.size()));
        REQUIRE(derive < static_cast<std::ptrdiff_t>(names.size()));
        REQUIRE(confirmed < static_cast<std::ptrdiff_t>(names.size()));
        REQUIRE(open < confirmed);
        REQUIRE(derive < confirmed);
        REQUIRE(*marks->At("open") <= *marks->At("derive"));
        REQUIRE(*marks->At("derive") <= *marks->At("confirmed"));
        REQUIRE(std::count(names.begin(), names.end(), "overflow") == 0);
        // Exactly one port-class mark, carried at the open offset.
        const auto port_marks = std::count_if(names.begin(), names.end(), [](const std::string& n) {
            return n == "port_lan" || n == "port_set" || n == "port_os";
        });
        REQUIRE(port_marks == 1);
    }
    REQUIRE(host_marks.At("published").has_value());
    REQUIRE(host_marks.At("code_ready").has_value());
    REQUIRE(*host_marks.At("published") <= *host_marks.At("code_ready"));
    REQUIRE(*host_marks.At("code_ready") <= *host_marks.At("code_shown"));
    REQUIRE(*host_marks.At("code_shown") <= *host_marks.At("room_admitted"));
    const auto host_names = host_marks.Names();
    REQUIRE(std::count(host_names.begin(), host_names.end(), "room_admitted") == 1);
    REQUIRE(guest_marks.At("peer_seen").has_value());
}

TEST_CASE("P2P secure room: a wrong code is refused as invalid or expired", "[network][p2p][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    TestClock host_clock;
    TestClock guest_clock;
    Outcome host_done;
    Outcome guest_done;
    auto host = Session::Host(Offline(dht, host_clock, nullptr), nullptr, host_done.Fn());
    const auto shown = WaitForCode(*host);
    REQUIRE(shown.has_value());
    std::string wrong = shown->code;
    wrong[7] = wrong[7] == '9' ? '0' : static_cast<char>(wrong[7] + 1);

    auto guest = Session::Join(wrong, Offline(dht, guest_clock, nullptr), nullptr, guest_done.Fn());
    // The guest's 12 s join window runs on its own clock: let it search briefly, then end the window.
    std::this_thread::sleep_for(std::chrono::milliseconds(1'500));
    guest_clock.Advance(13'000);
    REQUIRE(guest_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [connection, failure] = guest_done.future.get();
    REQUIRE_FALSE(connection.has_value());
    REQUIRE(failure == Failure::CodeInvalidOrExpired);
    REQUIRE(std::string{Describe(failure)} == "Room not found. Check code and version.");
    // The room is untouched: still waiting, still showing its code.
    REQUIRE(host->CodeDisplaySnapshot().HasCode());
    REQUIRE(host_done.future.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    host->Cancel();
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    REQUIRE(host_done.future.get().second == Failure::Cancelled);
}

TEST_CASE("P2P secure room: the code rotates after its window and the old one ends after its grace",
          "[network][p2p][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    TestClock host_clock;
    Marks host_marks;
    Outcome host_done;
    auto host = Session::Host(Offline(dht, host_clock, &host_marks), nullptr, host_done.Fn());
    const auto first = WaitForCode(*host);
    REQUIRE(first.has_value());

    // 7 s before the deadline: the next code is prepared (8 s preview) and published; the old one is still shown.
    host_clock.Advance(kBeforeDeadlineMs);
    std::this_thread::sleep_for(std::chrono::milliseconds(1'000));
    {
        const auto shown = host->CodeDisplaySnapshot();
        REQUIRE(shown.HasCode());
        REQUIRE(shown.code == first->code);
        REQUIRE(shown.remaining_seconds.has_value());
        REQUIRE(*shown.remaining_seconds <= 7);
        REQUIRE(*shown.remaining_seconds >= 1);
    }
    // Past the deadline: the acknowledged next code is promoted with a fresh window.
    host_clock.Advance(7'500);
    const auto second = WaitForCode(*host, first->code, std::chrono::seconds(10));
    REQUIRE(second.has_value());
    REQUIRE(second->code != first->code);
    REQUIRE(second->remaining_seconds.has_value());
    REQUIRE(*second->remaining_seconds >= kDisplaySeconds - 1);

    // A guest with the old code after its grace: refused (its record may still be cached).
    host_clock.Advance(kGraceMs + 1'000);
    TestClock guest_clock;
    Outcome guest_done;
    auto guest = Session::Join(first->code, Offline(dht, guest_clock, nullptr), nullptr, guest_done.Fn());
    std::this_thread::sleep_for(std::chrono::milliseconds(2'000));
    guest_clock.Advance(13'000);
    REQUIRE(guest_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [connection, failure] = guest_done.future.get();
    REQUIRE_FALSE(connection.has_value());
    REQUIRE((failure == Failure::NoSecureAnswer || failure == Failure::CodeInvalidOrExpired));
    REQUIRE(host_done.future.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);

    host->Cancel();
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    const auto names = host_marks.Names();
    REQUIRE(std::count(names.begin(), names.end(), "code_ready") == 1);
    REQUIRE(std::count(names.begin(), names.end(), "next_ready") >= 1);
}

TEST_CASE("P2P secure room: a guest with the previous code inside the grace still gets in", "[network][p2p][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    TestClock host_clock;
    TestClock guest_clock;
    Outcome host_done;
    Outcome guest_done;
    auto host = Session::Host(Offline(dht, host_clock, nullptr), nullptr, host_done.Fn());
    const auto first = WaitForCode(*host);
    REQUIRE(first.has_value());
    host_clock.Advance(kBeforeDeadlineMs);
    std::this_thread::sleep_for(std::chrono::milliseconds(1'000));
    host_clock.Advance(7'500);
    REQUIRE(WaitForCode(*host, first->code, std::chrono::seconds(10)).has_value());

    // 0.5 s past the old code's deadline: well inside its grace. Either path may admit the guest: an
    // adapter with route labels (EDP3 rev 4) answers the first attempt from the host's retained grace label; an
    // older one leaves it unanswered and the previous-slot attempt follows at the guest's local deadline (the
    // guest clock moves it on). The test pins the outcome, not which attempt won.
    auto guest = Session::Join(first->code, Offline(dht, guest_clock, nullptr), nullptr, guest_done.Fn());
    bool advanced = false;
    for (int i = 0; i < 40 && guest_done.future.wait_for(std::chrono::milliseconds(250)) !=
                                  std::future_status::ready;
         ++i) {
        if (i == 8) {
            guest_clock.Advance(5'100);
            advanced = true;
        }
    }
    INFO("previous-slot deadline reached: " << advanced);
    REQUIRE(guest_done.future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    auto [connection, failure] = guest_done.future.get();
    REQUIRE(failure == Failure::None);
    REQUIRE(connection.has_value());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    REQUIRE(host_done.future.get().first.has_value());
}

TEST_CASE("P2P secure room: cancel stops a waiting host at once", "[network][p2p][v3]") {
    if (!TwoPartyHost()) {
        SUCCEED("built without the two-party secure room host (the hub replaces it)");
        return;
    }
    LocalDht dht;
    TestClock clock;
    Outcome done;
    auto host = Session::Host(Offline(dht, clock, nullptr), nullptr, done.Fn());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto t0 = std::chrono::steady_clock::now();
    host->Cancel();
    REQUIRE(done.future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
    REQUIRE(done.future.get().second == Failure::Cancelled);
    REQUIRE(host->CodeDisplaySnapshot().state == CodeDisplay::State::Inactive);
}

TEST_CASE("P2P secure room mark names", "[network][p2p][v3]") {
    REQUIRE(RoomV3MarkName(0) == "overflow");
    REQUIRE(RoomV3MarkName(1) == "derive");
    REQUIRE(RoomV3MarkName(7) == "confirmed");
    REQUIRE(RoomV3MarkName(11) == "refreshing");
    REQUIRE(RoomV3MarkName(12) == "main_token");
    REQUIRE(RoomV3MarkName(14) == "main_ack");
    REQUIRE(RoomV3MarkName(18) == "hello_direct");
    REQUIRE(RoomV3MarkName(19) == "hello_after_ready");
    REQUIRE(RoomV3MarkName(22) == "hello_retry_advanced");
    REQUIRE(RoomV3MarkName(23) == "unknown");
    REQUIRE(RoomV3MarkName(28) == "unknown");
    REQUIRE(RoomV3MarkName(29) == "hello_retry_sent");
    REQUIRE(RoomV3MarkName(30) == "hello_retry_deferred");
    REQUIRE(RoomV3MarkName(31) == "hello_retry_refused");
    REQUIRE(RoomV3MarkName(32) == "lan_solicit_sent");
    REQUIRE(RoomV3MarkName(33) == "lan_solicit_refused");
    REQUIRE(RoomV3MarkName(34) == "lan_solicit_challenge");
    REQUIRE(RoomV3MarkName(35) == "duplicate_join_group");
    REQUIRE(RoomV3MarkName(36) == "unknown");
}

TEST_CASE("P2P first gameplay frame waits for admission and the LDN session", "[network][p2p][v3]") {
    Marks marks;
    std::uint64_t now = 100;
    auto timeline = std::make_shared<StepTimeline>(marks.Sink(), [&now] { return now; });
    const auto count = [&] {
        const auto names = marks.Names();
        return std::count(names.begin(), names.end(), "first_gameplay_frame");
    };

    // Not armed: neither frames nor an LDN session mark anything.
    Network::LdnSessionHook::NotifyConnected();
    MarkFirstGameplayFrame();
    REQUIRE(count() == 0);

    // Admitted, but the game has not connected its LDN session in the room yet (menus): no mark.
    SetGameplayTimeline(timeline);
    now = 150;
    MarkFirstGameplayFrame();
    MarkFirstGameplayFrame();
    REQUIRE(count() == 0);

    // The LDN session connects; the next presented frame is the mark, once.
    now = 400;
    Network::LdnSessionHook::NotifyConnected();
    REQUIRE(count() == 0);
    now = 416;
    MarkFirstGameplayFrame();
    now = 432;
    MarkFirstGameplayFrame();
    Network::LdnSessionHook::NotifyConnected(); // later LDN syncs do not re-arm
    MarkFirstGameplayFrame();
    REQUIRE(count() == 1);
    REQUIRE(marks.At("first_gameplay_frame") == std::optional<std::uint64_t>{316});

    // A new admission disarmed by nullptr never marks.
    Marks other;
    SetGameplayTimeline(std::make_shared<StepTimeline>(other.Sink(), [&now] { return now; }));
    SetGameplayTimeline(nullptr);
    Network::LdnSessionHook::NotifyConnected();
    MarkFirstGameplayFrame();
    REQUIRE(other.Names().empty());
}


#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
TEST_CASE("Local pair hints are supplemental and scoped to the admitted interface", "[network][p2p][sh1]") {
    const Endpoint observed_a{0x0B000001u, 40000};
    const Endpoint observed_b{observed_a.ip, 40001};
    const Endpoint local_a{0xC0A83202u, 48000};
    const Endpoint local_b{0xC0A83203u, 48001};
    const InterfaceInfo selected{local_a.ip, 0xFFFFFF00u, true, true, false, false, 0xC0A83201u, true};
    const std::array interfaces{selected, InterfaceInfo{0xC0A83204u}};
    const auto broker = [&](const Endpoint& seen, const Endpoint& report) -> Endpoint {
        eden_dht_endpoint hint{};
        (void)eden_room_local_pair_candidate(RoomAbi::ToAbi(observed_a), RoomAbi::ToAbi(seen),
                                             RoomAbi::ToAbi(local_a), RoomAbi::ToAbi(report), &hint);
        return RoomAbi::FromAbi(hint);
    };
    const auto allowed = [&](const Endpoint& hint) {
        return RoomAbi::LocalPairAllowed(interfaces, selected, selected.ip, hint);
    };
    REQUIRE_FALSE(RoomAbi::LocalPairReportsEnabled);
    REQUIRE(broker(observed_b, local_b) == local_b);
    CHECK(allowed(local_b));

    // The model supplies path delivery, not an interface or firewall override. A local route is selected
    // only if the same tuple's authenticated proof completed. The original route gets the first turn.
    enum class Path { Hub, PublicDirect, LocalDirect, Relay, NoPath };
    struct Row {
        const char* name;
        Endpoint peer_observed;
        Endpoint report;
        bool slot_zero_proves;
        bool local_proof;
        Path fallback;
        Path expected;
    };
    const std::array rows{
        Row{"same router no hairpin", observed_b, local_b, false, true, Path::Hub, Path::LocalDirect},
        Row{"same router hairpin", observed_b, local_b, true, true, Path::Hub, Path::PublicDirect},
        Row{"equal exit separate LAN", observed_b, local_b, false, false, Path::Hub, Path::Hub},
        Row{"VPN", {observed_b.ip + 1, observed_b.port}, local_b, true, false, Path::Hub, Path::PublicDirect},
        Row{"S21 Wi-Fi", local_b, local_b, true, true, Path::Hub, Path::LocalDirect},
        Row{"S21 mobile", {observed_b.ip + 2, observed_b.port}, local_b, true, false, Path::Hub, Path::PublicDirect},
        Row{"fixed EIF", {observed_b.ip + 3, observed_b.port}, local_b, true, false, Path::Hub, Path::PublicDirect},
        Row{"fixed ADF", {observed_b.ip + 3, observed_b.port}, local_b, true, false, Path::Hub, Path::PublicDirect},
        Row{"fixed APDF", {observed_b.ip + 3, observed_b.port}, local_b, true, false, Path::Hub, Path::PublicDirect},
        Row{"random APDF", {observed_b.ip + 3, observed_b.port}, local_b, false, false, Path::NoPath, Path::NoPath},
        Row{"never direct", observed_b, {0xC0A83303u, local_b.port}, false, false, Path::Hub, Path::Hub},
        Row{"participant relay", observed_b, local_b, false, false, Path::Relay, Path::Relay},
        Row{"legacy", observed_b, {}, true, false, Path::Hub, Path::PublicDirect},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        const auto first = row.peer_observed == local_b ? Path::LocalDirect : Path::PublicDirect;
        const auto before = row.slot_zero_proves ? first : row.fallback;
        const auto hint = broker(row.peer_observed, row.report);
        const auto after = row.slot_zero_proves ? before
                         : allowed(hint) && row.local_proof ? Path::LocalDirect : before;
        CHECK(after == row.expected);
        CHECK((before != after) == (row.expected == Path::LocalDirect && !row.slot_zero_proves));
    }

    for (const Endpoint unsafe : {local_a, Endpoint{0xC0A83204u, local_b.port},
                                  Endpoint{selected.gateway, local_b.port}, Endpoint{0xC0A83200u, local_b.port},
                                  Endpoint{0xC0A832FFu, local_b.port}, Endpoint{local_b.ip, 1023},
                                  Endpoint{0xC0A83303u, local_b.port}}) {
        CHECK_FALSE(allowed(unsafe));
    }
    auto current = interfaces;
    current[0].gateway = 0;
    CHECK_FALSE(RoomAbi::LocalPairAllowed(current, selected, selected.ip, local_b));
    current[0] = selected;
    current[0].physical = false;
    CHECK_FALSE(RoomAbi::LocalPairAllowed(current, selected, selected.ip, local_b));
    CHECK_FALSE(RoomAbi::LocalPairAllowed(interfaces, selected, 0, local_b));
}
#endif
