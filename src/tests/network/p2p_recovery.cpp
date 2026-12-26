// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct-path recovery of a code-room guest pair (R797, E-R1): two guests prove a direct route, the route is blocked
// (the in-memory wire drops every datagram, as a dead path would) so the pair falls back to the hub, and the core's
// recovery brings it back once the path is open again. The block lives in the test's wire only; the product has no
// fault switch. Builds without the adapter's recovery calls skip. The same rig strands a pair on the hub for the
// participant-relay selection (E-R3), further down.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "network/code_room_gate.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"
#include "network/p2p/session.h"

import network;

using namespace Network::P2P;

namespace {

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

SessionOptions Offline(const LocalDht& dht) {
    SessionOptions options;
    options.bootstrap_nodes = {dht.address};
    options.allow_loopback = true;
    return options;
}

using Result = std::pair<std::optional<Connection>, Failure>;

struct Outcome {
    std::promise<Result> promise;
    std::future<Result> future = promise.get_future();
    Session::DoneFn Fn() {
        return [this](std::optional<Connection> c, Failure f) { promise.set_value({std::move(c), f}); };
    }
};

bool WaitFor(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

bool Admitted(const Network::RoomMember& member) {
    const auto state = member.GetState();
    return state == Network::RoomMember::State::Joined || state == Network::RoomMember::State::Moderator;
}

std::string DottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

struct NetworkScope {
    bool ok = Network::Init();
    ~NetworkScope() {
        Network::Shutdown();
    }
};

thread_local bool inside_recovery_receive = false;

/// The guests' pair datagrams between two non-loopback test endpoints, carried in memory with a per-datagram policy.
/// Delivery runs on the wire's own thread, as a socket's would.
class PairWire {
public:
    enum class Fate { Deliver, Drop };
    using Policy = std::function<Fate(std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes)>;

    explicit PairWire(std::vector<Endpoint> ends_) : ends{std::move(ends_)}, hooks(ends.size()) {
        pump = std::thread([this] { Run(); });
    }
    ~PairWire() {
        {
            std::lock_guard lock{mutex};
            stop = true;
        }
        wake.notify_all();
        pump.join();
    }
    PairWire(const PairWire&) = delete;
    PairWire& operator=(const PairWire&) = delete;

    std::atomic<bool> sent_in_receive{false};

    void Install(std::size_t end, Network::RawIntercept hook) {
        std::lock_guard lock{mutex};
        hooks[end] = std::move(hook);
    }
    void SetPolicy(Policy next) {
        std::lock_guard lock{mutex};
        policy = std::move(next);
    }
    void Send(std::size_t from, const Endpoint& to, std::vector<std::uint8_t> bytes) {
        {
            std::lock_guard lock{mutex};
            const auto it = std::find(ends.begin(), ends.end(), to);
            if (it == ends.end()) {
                return; // nobody listens there
            }
            const auto dest = static_cast<std::size_t>(it - ends.begin());
            if (policy && policy(from, dest, bytes) == Fate::Drop) {
                return;
            }
            queue.push_back({from, dest, std::move(bytes)});
        }
        wake.notify_all();
    }

private:
    struct InFlight {
        std::size_t from;
        std::size_t to;
        std::vector<std::uint8_t> bytes;
    };

    void Run() {
        std::unique_lock lock{mutex};
        while (!stop) {
            if (queue.empty()) {
                wake.wait(lock);
                continue;
            }
            InFlight item = std::move(queue.front());
            queue.pop_front();
            const auto hook = hooks[item.to];
            const auto from = ends[item.from];
            lock.unlock();
            if (hook) {
                const std::uint8_t* reply = nullptr;
                std::size_t reply_size = 0;
                inside_recovery_receive = item.bytes.size() >= 5 && item.bytes[0] == 'E' && item.bytes[1] == 'D' &&
                                          item.bytes[2] == 'M' && item.bytes[3] == 'P' && item.bytes[4] == 2;
                (void)hook.on_datagram(hook.context.get(), from.ip, from.port, item.bytes.data(), item.bytes.size(),
                                       &reply, &reply_size);
                if (inside_recovery_receive && reply_size != 0) {
                    sent_in_receive = true;
                }
                inside_recovery_receive = false;
            }
            lock.lock();
        }
    }

    const std::vector<Endpoint> ends;
    std::vector<Network::RawIntercept> hooks;
    Policy policy;
    std::deque<InFlight> queue;
    bool stop = false;
    std::mutex mutex;
    std::condition_variable wake;
    std::thread pump;
};

/// Sees each control frame the engine handed to its member and the member took.
using ControlTap = std::function<void(std::span<const std::uint8_t> frame)>;

/// AttachCodeRoomPairs, except that the pair datagrams travel on the wire as end `end`.
void AttachOverWire(const std::shared_ptr<Network::RoomMember>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                    const Endpoint& room, PairWire& wire, std::size_t end, ControlTap tap = {}) {
    std::weak_ptr<Network::RoomMember> weak = member;
    CodeRoomPairs::Sink sink;
    sink.relay = [weak, &wire](std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        if (inside_recovery_receive) {
            wire.sent_in_receive = true;
        }
        return m && m->SendCodeRoomRelay(id, frame);
    };
    sink.datagram = [&wire, end](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()>) {
        if (inside_recovery_receive) {
            wire.sent_in_receive = true;
        }
        wire.Send(end, to, std::move(bytes));
    };
    sink.deliver = [weak](std::span<const std::uint8_t> message) {
        auto m = weak.lock();
        return m && m->DeliverCodeRoomMessage(message);
    };
    sink.control = [weak, on_control = std::move(tap)](std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        const bool sent = m && m->SendCodeRoomControl(frame);
        if (sent && on_control) {
            on_control(frame);
        }
        return sent;
    };
    pairs->Bind(std::move(sink));
    member->SetNextCodeRoomHooks(
        [pairs](std::uint8_t type, std::span<const std::uint8_t> body) { pairs->OnFrame(type, body); },
        [pairs](std::span<const std::uint8_t> message) { return pairs->Route(message); }, pairs.get());
    auto hook = pairs->MakeIntercept(room);
    wire.Install(end, hook);
    // Exercise the real post-flush poll on the member loop. Substitute the physical send only.
    struct Link {
        Network::RawIntercept inner;
        PairWire& wire;
        std::size_t end;
    };
    Network::RawIntercept outer;
    outer.context = std::make_shared<Link>(Link{std::move(hook), wire, end});
    outer.on_datagram = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t** reply, std::size_t* length) noexcept {
        auto& inner = static_cast<Link*>(ctx)->inner;
        return inner.on_datagram(inner.context.get(), ip, port, data, size, reply, length);
    };
    outer.on_idle = [](void* ctx) noexcept {
        auto& inner = static_cast<Link*>(ctx)->inner;
        inner.on_idle(inner.context.get());
    };
    outer.on_spare = [](void* ctx, Network::RawIntercept::Spare& out) noexcept {
        auto& link = *static_cast<Link*>(ctx);
        if (link.inner.on_spare) {
            link.inner.on_spare(link.inner.context.get(), out);
            if (out.size) {
                link.wire.Send(link.end, Endpoint{out.ip, out.port},
                               std::vector<std::uint8_t>(out.bytes.begin(), out.bytes.begin() + out.size));
                out.size = 0;
            }
        }
    };
    member->SetRawIntercept(std::move(outer));
}

bool IsKind(std::span<const std::uint8_t> bytes, const char (&magic)[6]) {
    return bytes.size() >= 5 && std::equal(magic, magic + 5, bytes.begin());
}

/// What one guest received from the room, with its pair trace lines.
struct GuestLog {
    std::mutex mutex;
    std::vector<std::vector<std::uint8_t>> payloads;
    std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> traces;

    std::size_t Received() {
        std::lock_guard lock{mutex};
        return payloads.size();
    }
    std::optional<std::chrono::steady_clock::time_point> Traced(const std::string& line) {
        std::lock_guard lock{mutex};
        for (const auto& [text, at] : traces) {
            if (text.find(line) != std::string::npos) {
                return at;
            }
        }
        return std::nullopt;
    }
    std::string Dump() {
        std::lock_guard lock{mutex};
        std::string all;
        for (const auto& [text, at] : traces) {
            all += text + "\n";
        }
        return all;
    }
};

std::vector<std::uint8_t> Numbered(std::uint16_t n) {
    return {static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n), 0xD1};
}

/// A recovery datagram the wire saw (kind only: the flight byte, never an address or key).
struct Flight {
    std::size_t from;
    std::uint8_t flight;
    std::chrono::steady_clock::time_point at;
};

} // namespace

TEST_CASE("Hub: a guest pair that fell back returns to its direct path by recovery (R797)",
          "[network][p2p][hub][recovery]") {
    if (!HubAvailable() || !PairsAvailable() || !RecoveryAvailable()) {
        SUCCEED("built without the adapter's recovery calls");
        return;
    }
    enum class Case { Return, Stream, Blocked, Again };
    const Case which = GENERATE(Case::Return, Case::Stream, Case::Blocked, Case::Again);
    INFO("case " << static_cast<int>(which));

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    std::array<GuestLog, 2> logs;
    const std::vector<Endpoint> ends{{0x0A4D0001u, 41001}, {0x0A4D0002u, 41002}};
    PairWire wire{ends};

    // The path is blocked while `blocked` is set: every datagram between the two guests is lost, recovery's too. The
    // hub (the room's reliable channel) is not part of the wire and stays up. Recovery flights are recorded.
    auto blocked = std::make_shared<std::atomic<bool>>(false);
    auto flights = std::make_shared<std::vector<Flight>>();
    auto flights_mutex = std::make_shared<std::mutex>();
    wire.SetPolicy([blocked, flights, flights_mutex](std::size_t from, std::size_t,
                                                     std::span<const std::uint8_t> bytes) {
        if (IsKind(bytes, "EDMP\x02") && bytes.size() > 5) {
            std::lock_guard lock{*flights_mutex};
            flights->push_back({from, bytes[5], std::chrono::steady_clock::now()});
        }
        return blocked->load() ? PairWire::Fate::Drop : PairWire::Fate::Deliver;
    });

    auto by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    auto host_options = Offline(dht);
    host_options.test_pair_candidate = [by_port, by_port_mutex](const Endpoint& seen) {
        std::lock_guard lock{*by_port_mutex};
        const auto it = by_port->find(seen.port);
        return it == by_port->end() ? Endpoint{} : it->second;
    };

    Outcome host_done;
    auto host = Session::Host(host_options, nullptr, host_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [opened, host_failure] = host_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(opened.has_value());
    const auto hub = opened->hub;
    REQUIRE(hub != nullptr);

    Network::Room room;
    REQUIRE(room.SetCodeRoomGate(hub));
    REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
    room.SetRawIntercept(hub->MakeIntercept());
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity, "Host",
                        {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password, "", {},
                 [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<decltype(guests[0]->BindOnProxyPacketReceived({}))> handles;
    const auto join = [&](std::size_t i) {
        auto options = Offline(dht);
        options.trace = [&log = logs[i]](const std::string& line) {
            std::lock_guard lock{log.mutex};
            log.traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        Outcome done;
        sessions.push_back(Session::Join(code, options, nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        {
            std::lock_guard lock{*by_port_mutex};
            (*by_port)[joined->local_port] = ends[i];
        }
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachOverWire(guest, joined->pairs, joined->peer, wire, i);
        handles.push_back(guest->BindOnProxyPacketReceived([&log = logs[i]](const Network::ProxyPacket& packet) {
            std::lock_guard lock{log.mutex};
            log.payloads.push_back(packet.data);
        }));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
    };
    join(0);
    join(1);

    REQUIRE(WaitFor([&] { return engines[0]->Count().direct == 1 && engines[1]->Count().direct == 1; },
                    std::chrono::seconds(10)));

    const auto send = [&](std::size_t from, std::uint16_t first, std::uint16_t count) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[1 - from]->GetFakeIpAddress(), 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        for (std::uint16_t n = first; n < first + count; ++n) {
            packet.data = Numbered(n);
            guests[from]->SendProxyPacket(packet);
        }
    };
    // Exactly `count` numbered messages, in order, each once (a late duplicate gets 100 ms to show).
    const auto expect_numbered = [&](std::size_t to, std::size_t count) {
        REQUIRE(WaitFor([&] { return logs[to].Received() >= count; }, std::chrono::seconds(10)));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::lock_guard lock{logs[to].mutex};
        REQUIRE(logs[to].payloads.size() == count);
        for (std::size_t n = 0; n < count; ++n) {
            CHECK(logs[to].payloads[n] == Numbered(static_cast<std::uint16_t>(n)));
        }
    };
    const auto recovered_both = [&] {
        return engines[0]->Count().recovered == 1 && engines[1]->Count().recovered == 1;
    };

    switch (which) {
    case Case::Return: {
        // Direct, then blocked: guest 0's three frames vanish, its pair falls back (stall) and resends them on the
        // hub, in order; guest 1 follows on the fallback control. The path opens again and recovery returns both
        // ends; later frames go direct, none through the hub, none lost or twice.
        send(0, 0, 3);
        expect_numbered(1, 3);
        const auto before = engines[0]->Count();
        CHECK(before.sent_direct == 3);

        blocked->store(true);
        send(0, 3, 3);
        REQUIRE(WaitFor([&] { return logs[0].Traced("fallback stall").has_value(); }, std::chrono::seconds(3)));
        send(1, 0, 3); // guest 1 is on the hub too once the control reaches it
        expect_numbered(1, 6);
        expect_numbered(0, 3);
        CHECK(engines[0]->Count().fallbacks == 1);
        CHECK(engines[1]->Count().fallbacks == 1);
        CHECK(engines[0]->Count().recovered == 0);
        const auto hub_before = std::array{engines[0]->Count().sent_hub, engines[1]->Count().sent_hub};

        blocked->store(false);
        INFO(logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        REQUIRE(WaitFor(recovered_both, std::chrono::seconds(20)));
        CHECK(logs[0].Traced("recovery returned to direct").has_value());
        CHECK(logs[1].Traced("recovery returned to direct").has_value());
        for (const auto& engine : engines) {
            CHECK(engine->Count().recovery_sent + engine->Count().recovery_received > 0);
        }

        // Five more each way, direct. Pairs: guest 0 numbers 6..10, guest 1 numbers 3..7.
        const auto direct_before = std::array{engines[0]->Count().sent_direct, engines[1]->Count().sent_direct};
        for (std::uint16_t at = 0; at < 5; at += 1) {
            send(0, static_cast<std::uint16_t>(6 + at), 1);
            send(1, static_cast<std::uint16_t>(3 + at), 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        expect_numbered(1, 11);
        expect_numbered(0, 8);
        for (std::size_t i = 0; i < 2; ++i) {
            const auto c = engines[i]->Count();
            CHECK(c.sent_hub == hub_before[i]);        // the hub carries nothing after the return
            CHECK(c.sent_direct == direct_before[i] + 5);
            CHECK(c.fallbacks == 1);
            CHECK(c.recovered == 1);
            CHECK(c.refused == 0);
        }
        CHECK(engines[1]->Count().delivered == 11);
        CHECK(engines[0]->Count().delivered == 8);
        break;
    }
    case Case::Stream: {
        // Numbered messages both ways every 15 ms across the block, the fallback, the return and after it: each
        // arrives once and in order, whichever carrier took it.
        std::uint16_t next = 0;
        const auto step = [&] {
            send(0, next, 1);
            send(1, next, 1);
            ++next;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        };
        for (int i = 0; i < 30; ++i) {
            step();
        }
        blocked->store(true);
        for (int i = 0; i < 40; ++i) {
            step();
        }
        CHECK(engines[0]->Count().fallbacks + engines[1]->Count().fallbacks >= 1);
        blocked->store(false);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!recovered_both() && std::chrono::steady_clock::now() < until) {
            step();
        }
        INFO(logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        REQUIRE(recovered_both());
        for (int i = 0; i < 30; ++i) {
            step();
        }
        expect_numbered(1, next);
        expect_numbered(0, next);
        for (const auto& engine : engines) {
            CHECK(engine->Count().recovered == 1);
            CHECK(engine->Count().delivered == next);
            CHECK(engine->Count().refused == 0);
        }
        break;
    }
    case Case::Again: {
        // A second loss after sustained direct traffic. The core re-arms its fast schedule only after 30 s of
        // authenticated direct receipt (gaps under 5 s): so the second fallback's first recovery datagram follows it
        // by about 1 s again, the pair returns a second time, and every message arrives once and in order.
        std::array<std::uint16_t, 2> next{0, 0}; // per sender
        const auto each_way = [&] {
            send(0, next[0]++, 1);
            send(1, next[1]++, 1);
        };
        const auto fallbacks_traced = [&](std::size_t end) {
            std::lock_guard lock{logs[end].mutex};
            return std::count_if(logs[end].traces.begin(), logs[end].traces.end(),
                                 [](const auto& t) { return t.first.find("fallback stall") != std::string::npos; });
        };
        const auto recovered = [&](std::uint64_t times) {
            return engines[0]->Count().recovered == times && engines[1]->Count().recovered == times;
        };
        const auto lose = [&](std::uint64_t round) -> std::chrono::steady_clock::time_point {
            blocked->store(true);
            send(0, next[0], 3);
            next[0] += 3;
            REQUIRE(WaitFor([&] { return fallbacks_traced(0) == static_cast<std::ptrdiff_t>(round); },
                            std::chrono::seconds(3)));
            {
                std::lock_guard lock{logs[0].mutex};
                for (auto it = logs[0].traces.rbegin(); it != logs[0].traces.rend(); ++it) {
                    if (it->first.find("fallback stall") != std::string::npos) {
                        return it->second;
                    }
                }
            }
            FAIL("no fallback trace");
            return std::chrono::steady_clock::time_point{};
        };

        each_way();
        expect_numbered(1, next[0]);
        expect_numbered(0, next[1]);
        lose(1);
        blocked->store(false);
        INFO(logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        REQUIRE(WaitFor([&] { return recovered(1); }, std::chrono::seconds(20)));

        // Sustained direct traffic both ways for 32 s, one message each way every 400 ms.
        const auto hub_before = std::array{engines[0]->Count().sent_hub, engines[1]->Count().sent_hub};
        const auto steady_until = std::chrono::steady_clock::now() + std::chrono::seconds(32);
        while (std::chrono::steady_clock::now() < steady_until) {
            each_way();
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
        expect_numbered(1, next[0]);
        expect_numbered(0, next[1]);
        for (std::size_t i = 0; i < 2; ++i) {
            CHECK(engines[i]->Count().sent_hub == hub_before[i]); // all of it direct
            CHECK(engines[i]->Count().fallbacks == 1);
        }

        // The second loss: the first recovery datagram from guest 0 comes on the fast schedule again.
        const auto fell = lose(2);
        const auto first_after = [&]() -> std::optional<std::chrono::steady_clock::time_point> {
            std::lock_guard lock{*flights_mutex};
            for (const auto& flight : *flights) {
                if (flight.from == 0 && flight.at > fell) {
                    return flight.at;
                }
            }
            return std::nullopt;
        };
        REQUIRE(WaitFor([&] { return first_after().has_value(); }, std::chrono::seconds(3)));
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(*first_after() - fell).count();
        CHECK(ms >= 900);
        CHECK(ms <= 1600);
        blocked->store(false);
        REQUIRE(WaitFor([&] { return recovered(2); }, std::chrono::seconds(20)));

        // Five more each way, direct; everything once and in order.
        const auto direct_before = std::array{engines[0]->Count().sent_direct, engines[1]->Count().sent_direct};
        for (int i = 0; i < 5; ++i) {
            each_way();
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        expect_numbered(1, next[0]);
        expect_numbered(0, next[1]);
        for (std::size_t i = 0; i < 2; ++i) {
            const auto c = engines[i]->Count();
            CHECK(c.sent_direct == direct_before[i] + 5);
            CHECK(c.fallbacks == 2);
            CHECK(c.recovered == 2);
            CHECK(c.refused == 0);
        }
        break;
    }
    case Case::Blocked: {
        // The path never opens: the pair stays on the hub and each end's probes follow the core's schedule (1, 3, 7 s
        // after its fallback), one datagram per opening, at least the 200 ms slot apart.
        blocked->store(true);
        send(0, 0, 3);
        REQUIRE(WaitFor([&] { return logs[0].Traced("fallback stall").has_value(); }, std::chrono::seconds(3)));
        const auto fell = *logs[0].Traced("fallback stall");
        const auto probes = [&](std::size_t end) {
            std::vector<std::chrono::steady_clock::time_point> at;
            std::lock_guard lock{*flights_mutex};
            for (const auto& flight : *flights) {
                if (flight.from == end) {
                    CHECK(flight.flight == 1); // nothing is answered on a dead path
                    at.push_back(flight.at);
                }
            }
            return at;
        };
        REQUIRE(WaitFor([&] { return probes(0).size() >= 3 && probes(1).size() >= 3; }, std::chrono::seconds(14)));
        std::this_thread::sleep_for(std::chrono::seconds(1)); // the fourth opening is 8 s after the third
        for (std::size_t end = 0; end < 2; ++end) {
            const auto at = probes(end);
            REQUIRE(at.size() == 3);
            const auto ms = [](auto from, auto to) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
            };
            CHECK(ms(fell, at[0]) >= 900);
            CHECK(ms(fell, at[0]) <= 1600);
            CHECK(ms(at[0], at[1]) >= 1990);
            CHECK(ms(at[0], at[1]) <= 2400);
            CHECK(ms(at[1], at[2]) >= 3990);
            CHECK(ms(at[1], at[2]) <= 4500);
        }
        // Still on the hub: later messages arrive there, in order, and nothing returned.
        send(0, 3, 3);
        expect_numbered(1, 6);
        const auto c = engines[0]->Count();
        CHECK(c.fallbacks == 1);
        CHECK(c.recovered == 0);
        CHECK(c.sent_direct == 3);
        CHECK(c.sent_hub == 6);
        CHECK(c.recovery_sent == 3);
        CHECK(engines[1]->Count().recovered == 0);
        CHECK(engines[1]->Count().delivered == 6);
        break;
    }
    }

    for (std::size_t i = 0; i < guests.size(); ++i) {
        guests[i]->Unbind(handles[i]);
    }
    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
    CHECK_FALSE(wire.sent_in_receive.load());
}

// --- Participant relay selection (R797, R801, R804, R812; E-R3) ---------------------------------------------------
//
// Guests over the in-memory wire. The pair 0-1 proves its direct path and then loses it (the wire drops 0<->1), so
// it falls back and its game data goes on the hub: the hub's own observation strands it (R812 i). The direct legs
// 0-2 and 1-2 are "proved" by the fixture hook, which stands in for the core's reachability graph (R812 ii: the
// adapter does not expose it yet, so a product build proves nothing and keeps every pair on the hub). Guest 2 is the
// only member whose player consents.

namespace {

constexpr std::size_t RouteReportSize = 74; ///< EDMI 15, exactly (R801).

bool RelayBuild() {
    return HubAvailable() && PairsAvailable() && HandOverAvailable() && RelayIntentAvailable();
}

/// The route reports (EDMI 15) one guest's member took: length and time only.
struct ReportTap {
    std::mutex mutex;
    std::vector<std::pair<std::size_t, std::chrono::steady_clock::time_point>> sent;

    void Add(std::span<const std::uint8_t> frame) {
        if (frame.size() >= 6 && IsKind(frame, "EDMI\x01") && frame[5] == 15) {
            std::lock_guard lock{mutex};
            sent.emplace_back(frame.size(), std::chrono::steady_clock::now());
        }
    }
    std::vector<std::pair<std::size_t, std::chrono::steady_clock::time_point>> Sent() {
        std::lock_guard lock{mutex};
        return sent;
    }
};

} // namespace

TEST_CASE("Hub: a stranded guest pair is granted a consenting relay with proved legs (R797, R812)",
          "[network][p2p][hub][relay]") {
    if (!RelayBuild()) {
        SUCCEED("built without the relay calls");
        return;
    }
    enum class Case { Grant, NoConsent, NotProved, ConsentChange, RosterChange, Reports };
    const Case which =
        GENERATE(Case::Grant, Case::NoConsent, Case::NotProved, Case::ConsentChange, Case::RosterChange, Case::Reports);
    INFO("case " << static_cast<int>(which));

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    const std::size_t count = which == Case::RosterChange ? 4 : 3;
    std::array<GuestLog, 4> logs;
    GuestLog hub_log;
    std::array<ReportTap, 4> taps;
    const std::vector<Endpoint> ends{
        {0x0A4D0001u, 41001}, {0x0A4D0002u, 41002}, {0x0A4D0003u, 41003}, {0x0A4D0004u, 41004}};
    PairWire wire{ends};
    auto blocked = std::make_shared<std::atomic<bool>>(false);
    wire.SetPolicy([blocked](std::size_t from, std::size_t to, std::span<const std::uint8_t>) {
        return blocked->load() && from < 2 && to < 2 ? PairWire::Fate::Drop : PairWire::Fate::Deliver;
    });

    // Room addresses of the guests in join order, for the leg-proof stand-in: only 0-2 and 1-2 are proved.
    auto addresses = std::make_shared<std::vector<std::array<std::uint8_t, 4>>>();
    auto addresses_mutex = std::make_shared<std::mutex>();
    const bool prove = which != Case::NotProved;
    auto by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    auto host_options = Offline(dht);
    host_options.test_pair_candidate = [by_port, by_port_mutex](const Endpoint& seen) {
        std::lock_guard lock{*by_port_mutex};
        const auto it = by_port->find(seen.port);
        return it == by_port->end() ? Endpoint{} : it->second;
    };
    host_options.test_relay_leg_proved = [addresses, addresses_mutex, prove](const std::array<std::uint8_t, 4>& a,
                                                                             const std::array<std::uint8_t, 4>& b) {
        std::lock_guard lock{*addresses_mutex};
        const auto index = [&](const std::array<std::uint8_t, 4>& address) {
            return static_cast<std::size_t>(std::find(addresses->begin(), addresses->end(), address) -
                                            addresses->begin());
        };
        const auto x = std::min(index(a), index(b));
        const auto y = std::max(index(a), index(b));
        return prove && x < 2 && y == 2;
    };
    host_options.trace = [&hub_log](const std::string& line) {
        std::lock_guard lock{hub_log.mutex};
        hub_log.traces.emplace_back(line, std::chrono::steady_clock::now());
    };

    Outcome host_done;
    auto host = Session::Host(host_options, nullptr, host_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [opened, host_failure] = host_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(opened.has_value());
    const auto hub = opened->hub;
    REQUIRE(hub != nullptr);

    Network::Room room;
    REQUIRE(room.SetCodeRoomGate(hub));
    REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
    room.SetRawIntercept(hub->MakeIntercept());
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity, "Host",
                        {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password, "", {},
                 [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    // Every guest has a setting; only guest 2's is On (except where the case says otherwise).
    std::array<std::shared_ptr<std::atomic<bool>>, 4> consent;
    for (std::size_t i = 0; i < consent.size(); ++i) {
        consent[i] = std::make_shared<std::atomic<bool>>(i == 2 && which != Case::NoConsent);
    }

    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    const auto join = [&](std::size_t i) {
        auto options = Offline(dht);
        options.trace = [&log = logs[i]](const std::string& line) {
            std::lock_guard lock{log.mutex};
            log.traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        Outcome done;
        sessions.push_back(Session::Join(code, options, nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        {
            std::lock_guard lock{*by_port_mutex};
            (*by_port)[joined->local_port] = ends[i];
        }
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachOverWire(guest, joined->pairs, joined->peer, wire, i,
                       [&tap = taps[i]](std::span<const std::uint8_t> frame) { tap.Add(frame); });
        joined->pairs->SetRelayConsentSource([on = consent[i]] { return on->load(); });
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        {
            std::lock_guard lock{*addresses_mutex};
            addresses->push_back(guest->GetFakeIpAddress());
        }
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
    };
    for (std::size_t i = 0; i < 3; ++i) {
        join(i);
    }
    REQUIRE(WaitFor(
        [&] {
            return std::all_of(engines.begin(), engines.end(), [](const auto& e) { return e->Count().direct == 2; });
        },
        std::chrono::seconds(10)));

    const auto send = [&](std::size_t from, std::size_t to, std::uint16_t first, std::uint16_t n) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[to]->GetFakeIpAddress(), 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        for (std::uint16_t k = first; k < first + n; ++k) {
            packet.data = Numbered(k);
            guests[from]->SendProxyPacket(packet);
        }
    };
    const auto relay = [&] { return hub->Relay(); };
    const auto grants = [&](std::size_t i) { return engines[i]->Count().relay_grants; };
    const auto snapshots_held = [&] {
        return std::all_of(engines.begin(), engines.end(), [](const auto& e) { return e->Count().relay_consents > 0; });
    };
    if (which != Case::NoConsent) {
        // Consent On -> the pool records guest 2's intent and every member opens the snapshot.
        REQUIRE(WaitFor([&] { return relay().intents >= 1 && relay().consents_sent >= 1 && snapshots_held(); },
                        std::chrono::seconds(10)));
        CHECK(relay().intents_refused == 0);
    }

    // Strand 0-1: its direct path dies with data awaiting delivery; it falls back; its later data goes on the hub.
    std::uint16_t next = 0;
    const auto hub_data = [&](std::uint16_t n) {
        send(0, 1, next, n);
        next = static_cast<std::uint16_t>(next + n);
    };
    const auto strand = [&](std::uint64_t times) {
        hub_data(2);
        REQUIRE(WaitFor([&] { return relay().stranded == times; }, std::chrono::seconds(5)));
    };
    blocked->store(true);
    hub_data(3);
    REQUIRE(WaitFor([&] { return logs[0].Traced("fallback stall").has_value(); }, std::chrono::seconds(3)));
    strand(1);

    // The consenting guest 2 is granted: material to both endpoints and to it, each once.
    const auto granted = [&](std::uint32_t times) {
        REQUIRE(WaitFor(
            [&] {
                return relay().grants_sent == 3u * times && grants(0) == times && grants(1) == times &&
                       grants(2) == times;
            },
            std::chrono::seconds(10)));
        CHECK(relay().allocations == times);
    };

    switch (which) {
    case Case::Grant: {
        granted(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(500)); // later passes add nothing
        const auto c = relay();
        CHECK(c.allocations == 1);
        CHECK(c.grants_sent == 3);
        CHECK(c.kept_on_hub == 0);
        CHECK(c.release_due == 0);
        CHECK(c.stranded == 1);
        CHECK(hub_log.Traced("relay grant material sent to both endpoints and the relay").has_value());
        break;
    }
    case Case::NoConsent:
    case Case::NotProved: {
        // No consenting candidate, or no proved legs: the pair stays on the hub, the last resort.
        REQUIRE(WaitFor([&] { return relay().kept_on_hub == 1; }, std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const auto c = relay();
        CHECK(c.kept_on_hub == 1); // counted once per pair, not per pass
        CHECK(c.allocations == 0);
        CHECK(c.grants_sent == 0);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(grants(i) == 0);
        }
        if (which == Case::NoConsent) {
            // Default Off everywhere: no intent, so no snapshot, no consent held and no report.
            CHECK(c.intents == 0);
            CHECK(c.consents_sent == 0);
            CHECK(c.reports == 0);
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(engines[i]->Count().relay_consents == 0);
                CHECK(engines[i]->Count().route_reports == 0);
            }
            CHECK(hub_log.Traced("the pair stays on the hub (no allocation)").has_value());
        } else {
            CHECK(hub_log.Traced("the pair stays on the hub (no proved candidate)").has_value());
        }
        // Its data still arrives, on the hub.
        CHECK(WaitFor([&] { return engines[1]->Count().delivered == next; }, std::chrono::seconds(5)));
        break;
    }
    case Case::ConsentChange: {
        granted(1);
        // Off: the core drops the allocation with the old consent; the next hub data finds no candidate.
        const auto intents = relay().intents;
        consent[2]->store(false);
        REQUIRE(WaitFor([&] { return relay().intents == intents + 1; }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return hub_log.Traced("relay consent changed; grants dropped=1").has_value(); },
                        std::chrono::seconds(5)));
        strand(2);
        REQUIRE(WaitFor([&] { return relay().kept_on_hub == 1; }, std::chrono::seconds(5)));
        CHECK(relay().allocations == 1);
        // On again: reselected, and granted afresh.
        consent[2]->store(true);
        REQUIRE(WaitFor([&] { return relay().intents == intents + 2; }, std::chrono::seconds(5)));
        strand(3);
        granted(2);
        CHECK(relay().kept_on_hub == 1);
        break;
    }
    case Case::RosterChange: {
        granted(1);
        // A new member: a new roster, a new pool; the grant stays with the old one (its release is E-R6's).
        const auto intents = relay().intents;
        join(3);
        REQUIRE(WaitFor([&] { return hub_log.Traced("relay grants left with the old roster=1").has_value(); },
                        std::chrono::seconds(5)));
        // Guest 2 tells the new pool its consent; the pair is stranded again by its next hub data and reselected.
        REQUIRE(WaitFor([&] { return relay().intents > intents; }, std::chrono::seconds(10)));
        strand(2);
        granted(2);
        CHECK(grants(3) == 0);
        CHECK(relay().kept_on_hub == 0);
        break;
    }
    case Case::Reports: {
        granted(1);
        // Every report a member took is exactly 74 bytes, at least the core's 2 s apart per member.
        std::this_thread::sleep_for(std::chrono::milliseconds(4500));
        std::size_t total = 0;
        for (std::size_t i = 0; i < 3; ++i) {
            const auto sent = taps[i].Sent();
            CHECK(!sent.empty()); // each holds the snapshot, so each said its first report
            CHECK(sent.size() == engines[i]->Count().route_reports);
            for (std::size_t k = 0; k < sent.size(); ++k) {
                CHECK(sent[k].first == RouteReportSize);
                if (k > 0) {
                    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(sent[k].second - sent[k - 1].second)
                              .count() >= 1990);
                }
            }
            total += sent.size();
        }
        REQUIRE(WaitFor([&] { return relay().reports + relay().reports_refused == total; }, std::chrono::seconds(5)));
        CHECK(relay().reports >= 1);

        // A kind-15 frame of the wrong length is checked at dispatch: refused, nothing else changes.
        const auto before = relay();
        std::vector<std::uint8_t> wrong(RouteReportSize - 1, 0);
        std::copy_n("EDMI\x01", 5, wrong.begin());
        wrong[5] = 15;
        REQUIRE(guests[0]->SendCodeRoomControl(wrong));
        REQUIRE(WaitFor([&] { return relay().reports_refused >= before.reports_refused + 1; },
                        std::chrono::seconds(5)));
        CHECK(relay().allocations == before.allocations);
        CHECK(relay().intents_refused == before.intents_refused);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(Admitted(*guests[0]));
        CHECK(room.GetRoomMemberList().size() == 4);
        break;
    }
    }

    for (std::size_t i = 0; i < guests.size(); ++i) {
        CHECK(Admitted(*guests[i]));
    }
    CHECK(guests.size() == count);
    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}
