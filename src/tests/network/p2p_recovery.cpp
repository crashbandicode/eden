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
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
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
    // R1250 A: these fixtures predate creator links and count their pairs without them; the creator's own pairs
    // are covered in p2p_room_routes.cpp.
    options.test_without_creator_links = true;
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

/// R1002: the member's hub route for an engine's addressed broadcast copies (MemberSink's), where the Sink has one.
/// Generic so that the same test source also builds on the base, whose Sink has none (the red run).
template <typename Sink, typename Member>
void BindRoomRoute(Sink& sink, const std::weak_ptr<Member>& weak) {
    if constexpr (requires { sink.room; }) {
        sink.room = [weak](std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
            auto m = weak.lock();
            return m && m->SendCodeRoomProxies(copies, reserve);
        };
    }
}

/// R1004 B: one-to-one packets a full direct window put on the stream lane or dropped (0 without the counters).
/// Those may be lost on a dead path, as UDP packets may be; they never arrive twice.
template <typename Counters>
std::uint64_t WindowLostAtMost(const Counters& c) {
    if constexpr (requires { c.window_streamed; }) {
        return c.window_streamed + c.window_dropped;
    }
    return 0;
}

/// R1014 A: RoomMember's raw queue as the member sees it (SendRawDatagram: at most 128 entries, a full queue runs
/// `failed`), drained onto the wire at the start of each idle pass; while `stall` is set the member's loop waits in
/// its idle hook before that drain, so what it queues meanwhile stays queued.
struct RawQueue {
    static constexpr std::size_t Limit = 128; ///< RoomMemberImpl::CodeQueueLimit
    std::mutex mutex;
    std::deque<std::pair<Endpoint, std::vector<std::uint8_t>>> queued;
    std::atomic<bool> stall{false};
};

/// AttachCodeRoomPairs, except that the pair datagrams travel on the wire as end `end`. While `hold` is set the
/// member takes no control frame (the engine keeps it queued, in order, as for a full reliable queue). With `raw`
/// the datagrams pass through a model of the member's raw queue first.
void AttachOverWire(const std::shared_ptr<Network::RoomMember>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                    const Endpoint& room, PairWire& wire, std::size_t end, ControlTap tap = {},
                    std::shared_ptr<std::atomic<bool>> hold = nullptr,
                    std::function<void(std::function<bool()>)> capture_guard = {},
                    std::shared_ptr<RawQueue> raw = nullptr) {
    std::weak_ptr<Network::RoomMember> weak = member;
    CodeRoomPairs::Sink sink;
    sink.relay = [weak, &wire](std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        if (inside_recovery_receive) {
            wire.sent_in_receive = true;
        }
        return m && m->SendCodeRoomRelay(id, frame);
    };
    sink.datagram = [&wire, end, capture_guard, raw](const Endpoint& to, std::vector<std::uint8_t> bytes,
                                                     std::function<void()> failed, std::function<bool()> allow) {
        if (capture_guard && bytes.size() >= 5 && std::memcmp(bytes.data(), "EDMR\x01", 5) == 0) {
            capture_guard(allow);
        }
        if (allow && !allow()) {
            return;
        }
        if (raw) {
            std::unique_lock lock{raw->mutex};
            if (raw->queued.size() >= RawQueue::Limit) {
                lock.unlock();
                if (failed) {
                    failed(); // as SendRawDatagram: the queue refuses it at once
                }
                return;
            }
            raw->queued.emplace_back(to, std::move(bytes));
            return;
        }
        if (inside_recovery_receive) {
            wire.sent_in_receive = true;
        }
        wire.Send(end, to, std::move(bytes));
    };
    sink.deliver = [weak](std::span<const std::uint8_t> message) {
        auto m = weak.lock();
        return m && m->DeliverCodeRoomMessage(message);
    };
    sink.control = [weak, on_control = std::move(tap), held = std::move(hold)](std::span<const std::uint8_t> frame) {
        if (held && held->load()) {
            return false;
        }
        auto m = weak.lock();
        const bool sent = m && m->SendCodeRoomControl(frame);
        if (sent && on_control) {
            on_control(frame);
        }
        return sent;
    };
    BindRoomRoute(sink, weak);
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
        std::shared_ptr<RawQueue> raw;
    };
    Network::RawIntercept outer;
    outer.context = std::make_shared<Link>(Link{std::move(hook), wire, end, std::move(raw)});
    outer.on_datagram = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t** reply, std::size_t* length) noexcept {
        auto& inner = static_cast<Link*>(ctx)->inner;
        return inner.on_datagram(inner.context.get(), ip, port, data, size, reply, length);
    };
    outer.on_idle = [](void* ctx) noexcept {
        auto& link = *static_cast<Link*>(ctx);
        if (link.raw) {
            while (link.raw->stall.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            std::deque<std::pair<Endpoint, std::vector<std::uint8_t>>> drained;
            {
                std::lock_guard lock{link.raw->mutex};
                drained.swap(link.raw->queued);
            }
            for (auto& [to, bytes] : drained) {
                link.wire.Send(link.end, to, std::move(bytes));
            }
        }
        link.inner.on_idle(link.inner.context.get());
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

/// A large room message for the forwarder's byte window (E-R5): well inside one pair frame
/// (EDEN_ROOM_M2_PAIR_PAYLOAD_MAX), so the relay carries it as one envelope. A test size, not a product figure.
constexpr std::size_t BulkSize = 700;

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
    enum class Case { Return, Stream, Blocked, Again, Flap };
    const Case which = GENERATE(Case::Return, Case::Stream, Case::Blocked, Case::Again, Case::Flap);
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
    // Runs on every exit, a failed REQUIRE included, before the members, room and wire are destroyed.
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            if (run) {
                run();
            }
        }
    } teardown{[&] {
        for (std::size_t i = 0; i < std::min(handles.size(), guests.size()); ++i) {
            guests[i]->Unbind(handles[i]);
        }
        for (auto& guest : guests) {
            guest->Leave();
        }
        creator.Leave();
        room.Destroy();
    }};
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
        guests.push_back(guest); // left by the teardown from here on, whatever follows
        AttachOverWire(guest, joined->pairs, joined->peer, wire, i);
        handles.push_back(guest->BindOnProxyPacketReceived([&log = logs[i]](const Network::ProxyPacket& packet) {
            std::lock_guard lock{log.mutex};
            log.payloads.push_back(packet.data);
        }));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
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
        // R1003 B2: after the hold, the next frame goes only straight; its own 250 ms is the second strike.
        REQUIRE(WaitFor([&] { return logs[0].Traced("hold ack timeout").has_value(); }, std::chrono::seconds(3)));
        send(0, 6, 1);
        REQUIRE(WaitFor([&] { return logs[0].Traced("fallback stall").has_value(); }, std::chrono::seconds(3)));
        send(1, 0, 3); // guest 1 is on the hub too once the control reaches it
        expect_numbered(1, 7);
        expect_numbered(0, 3);
        CHECK(engines[0]->Count().fallbacks == 1);
        CHECK(engines[1]->Count().fallbacks == 1);
        CHECK(engines[0]->Count().recovered == 0);
        // Everything made so far has arrived: nothing is outstanding when the path opens again.
        const auto hub_blocked = std::array{engines[0]->Count().sent_hub, engines[1]->Count().sent_hub};
        CHECK(hub_blocked[0] == 4); // 3, 4, 5 again after the stall, and 6
        CHECK(hub_blocked[1] == 3);

        blocked->store(false);
        INFO(logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        REQUIRE(WaitFor(recovered_both, std::chrono::seconds(20)));
        CHECK(logs[0].Traced("recovery returned to direct").has_value());
        CHECK(logs[1].Traced("recovery returned to direct").has_value());
        for (const auto& engine : engines) {
            CHECK(engine->Count().recovery_sent + engine->Count().recovery_received > 0);
        }

        // Two counts, apart. (a) Messages made before the return that went, or went again, through the host since the path
        // opened: none was outstanding, so none. (b) Messages made after the return that went through the host: none, at
        // either end, whichever end came back first (core: a_new_message_after_the_return_never_goes_through_the_host).
        const auto hub_before = std::array{engines[0]->Count().sent_hub, engines[1]->Count().sent_hub};
        for (std::size_t i = 0; i < 2; ++i) {
            CHECK(hub_before[i] - hub_blocked[i] == 0); // (a)
        }

        // Five more each way, direct. Pairs: guest 0 numbers 7..11, guest 1 numbers 3..7.
        const auto direct_before = std::array{engines[0]->Count().sent_direct, engines[1]->Count().sent_direct};
        for (std::uint16_t at = 0; at < 5; at += 1) {
            send(0, static_cast<std::uint16_t>(7 + at), 1);
            send(1, static_cast<std::uint16_t>(3 + at), 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        expect_numbered(1, 12);
        expect_numbered(0, 8);
        for (std::size_t i = 0; i < 2; ++i) {
            const auto c = engines[i]->Count();
            CHECK(c.sent_hub - hub_before[i] == 0); // (b)
            CHECK(c.sent_direct == direct_before[i] + 5);
            CHECK(c.fallbacks == 1);
            CHECK(c.recovered == 1);
            CHECK(c.refused == 0);
        }
        CHECK(engines[1]->Count().delivered == 12);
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
        // R1004 B: at 66 packets a second the window fills during the cut before the hold; the packets beyond it went
        // on the stream lane into the dead path (or were dropped): at most that many missing, none twice or unsent.
        for (std::size_t to = 0; to < 2; ++to) {
            const auto lost = WindowLostAtMost(engines[1 - to]->Count());
            (void)WaitFor([&] { return logs[to].Received() + lost >= next; }, std::chrono::seconds(10));
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::vector<std::uint16_t> got;
            {
                std::lock_guard lock{logs[to].mutex};
                for (const auto& payload : logs[to].payloads) {
                    got.push_back(static_cast<std::uint16_t>(payload[0] << 8 | payload[1]));
                }
            }
            INFO("to " << to << " sent " << next << " received " << got.size() << " streamed or dropped " << lost);
            std::sort(got.begin(), got.end());
            CHECK(std::adjacent_find(got.begin(), got.end()) == got.end());
            CHECK((got.empty() || got.back() < next));
            CHECK(got.size() + lost >= next);
        }
        for (const auto& engine : engines) {
            CHECK(engine->Count().recovered == 1);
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
            // R1003 B2: the frame after the hold goes only straight; its own 250 ms is the second strike.
            REQUIRE(WaitFor([&] { return engines[0]->Count().holds >= round; }, std::chrono::seconds(3)));
            send(0, next[0]++, 1);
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
        REQUIRE(WaitFor([&] { return logs[0].Traced("hold ack timeout").has_value(); }, std::chrono::seconds(3)));
        send(0, 3, 1); // R1003 B2: the straight-only frame that makes the second strike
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
        send(0, 4, 3);
        expect_numbered(1, 7);
        const auto c = engines[0]->Count();
        CHECK(c.fallbacks == 1);
        CHECK(c.recovered == 0);
        CHECK(c.sent_direct == 4);
        CHECK(c.sent_hub == 7);
        CHECK(c.recovery_sent == 3);
        CHECK(engines[1]->Count().recovered == 0);
        CHECK(engines[1]->Count().delivered == 7);
        break;
    }
    case Case::Flap: {
        // R828 condition: a flapping link neither probes excessively nor makes the route ping-pong. Five times the
        // path goes down for 1.5 s and up for 3 s, under paced traffic both ways (one message each way per 100 ms,
        // so the 8-frame window outlasts two ACK timeouts and the hold takes part). The bound, from existing
        // figures only:
        // - recovery datagrams per end: the core's 12-send fast budget, then at most 6 per rolling 60 s (its steady
        //   rounds), at least the 200 ms worker spacing apart: at most 18 in this run (under a minute);
        // - each down phase costs at most one hold (8 copies at most) and one fallback: no hold or fallback
        //   without a loss, and none outside a down phase (plus the two stall times a late timeout can take);
        // - each return needs both cutovers after a recovery proof over the live path, so there are no more returns
        //   than fallbacks, none while the path is down, and no fallback while it is up.
        using Clock = std::chrono::steady_clock;
        constexpr int Cycles = 5;
        const auto down_for = std::chrono::milliseconds(1500);
        const auto up_for = std::chrono::milliseconds(3000);
        std::uint16_t next = 0;
        const auto step = [&] {
            send(0, next, 1);
            send(1, next, 1);
            ++next;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        };
        const auto run_for = [&](std::chrono::milliseconds span) {
            const auto until = Clock::now() + span;
            while (Clock::now() < until) {
                step();
            }
        };
        run_for(std::chrono::milliseconds(500));
        const auto began = Clock::now();
        std::vector<std::pair<Clock::time_point, Clock::time_point>> downs;
        for (int i = 0; i < Cycles; ++i) {
            const auto from = Clock::now();
            blocked->store(true);
            run_for(down_for);
            blocked->store(false);
            downs.emplace_back(from, Clock::now());
            run_for(up_for);
        }
        INFO(logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        expect_numbered(1, next);
        expect_numbered(0, next);
        const auto ended = Clock::now();
        REQUIRE(ended - began < std::chrono::seconds(60)); // the bound below is the first minute's
        const auto at = [&](std::size_t end, const std::string& part) {
            std::vector<Clock::time_point> times;
            std::lock_guard lock{logs[end].mutex};
            for (const auto& [text, when] : logs[end].traces) {
                if (text.find(part) != std::string::npos) {
                    times.push_back(when);
                }
            }
            return times;
        };
        const auto in_down = [&](Clock::time_point t) {
            return std::any_of(downs.begin(), downs.end(), [&](const auto& down) {
                return t >= down.first && t <= down.second + std::chrono::milliseconds(1000);
            });
        };
        for (std::size_t end = 0; end < 2; ++end) {
            INFO("end " << end);
            const auto c = engines[end]->Count();
            CHECK(c.holds <= static_cast<std::uint32_t>(Cycles));
            CHECK(c.sent_hold <= std::uint64_t{8} * c.holds);
            CHECK(c.fallbacks <= static_cast<std::uint32_t>(Cycles));
            CHECK(c.recovered <= c.fallbacks);
            CHECK(c.refused == 0);
            CHECK(c.delivered == next);
            // Probing: the core's fast budget plus one minute's steady rounds, never closer than the spacing.
            std::vector<Clock::time_point> sent;
            {
                std::lock_guard lock{*flights_mutex};
                for (const auto& flight : *flights) {
                    if (flight.from == end) {
                        sent.push_back(flight.at);
                    }
                }
            }
            CHECK(sent.size() <= 18);
            CHECK(c.recovery_sent <= 18);
            for (std::size_t k = 1; k < sent.size(); ++k) {
                CHECK(sent[k] - sent[k - 1] >= std::chrono::milliseconds(180));
            }
            // No route change without a loss: every hold and fallback falls in a down phase.
            for (const auto t : at(end, "hold ack timeout")) {
                CHECK(in_down(t));
            }
            const auto fell = at(end, "fallback ");
            for (const auto t : fell) {
                CHECK(in_down(t));
            }
            // No ping-pong: a return needs a recovery proof, so it happens only while the path is up, and a returned
            // route does not fall back again while it stays up (checked above): at most two route changes per flap.
            for (const auto t : at(end, "recovery returned to direct")) {
                CHECK(std::none_of(downs.begin(), downs.end(), [&](const auto& down) {
                    // A proof finished just before the block may still complete its cutovers on the hub.
                    return t >= down.first + std::chrono::milliseconds(200) && t <= down.second;
                }));
            }
        }
        CHECK(engines[0]->Count().fallbacks + engines[1]->Count().fallbacks >= 1); // the run did lose the path
        break;
    }
    }

    std::exchange(teardown.run, {})(); // everything is down before the last check
    CHECK_FALSE(wire.sent_in_receive.load());
}

// --- Participant relay selection (R797, R801, R804, R812, R820; E-R3) --------------------------------------------
//
// Guests over the in-memory wire. A pair proves its direct path and then loses it (the wire drops its datagrams),
// so it falls back and its game data goes on the hub: the hub's own observation strands it (R812 i). Its legs are
// proved only by the core's reachability collection, which the stranded observation opens on the members' controls
// (R812 ii, R820): each guest answers from its own pairs' direct evidence. Guest 2 is the only member whose player
// consents, unless the case says otherwise. Fixture holds (a member's control sink, the coordinator's next
// collection, its consent snapshot) only delay what the product does anyway.

namespace {

constexpr std::size_t RouteReportSize = 74; ///< EDMI 15, exactly (R801).

bool RelayBuild() {
    return HubAvailable() && PairsAvailable() && HandOverAvailable() && RelayIntentAvailable();
}

/// A relay envelope (EDMR) on the wire: its sender, class (1 proof, 2 control, 3 data) and routing nonce.
struct Envelope {
    std::size_t from;
    std::uint8_t kind;
    std::array<std::uint8_t, 16> nonce;
};

/// The numbered room messages one guest received, with each sender's room address.
struct Inbox {
    std::mutex mutex;
    std::vector<std::pair<std::array<std::uint8_t, 4>, std::uint16_t>> got;
    std::size_t bulk = 0; ///< Bulk messages (BulkPayload) received, any sender.

    void Add(const Network::ProxyPacket& packet) {
        if (packet.data.size() == BulkSize && packet.data[0] == 0xB0) {
            std::lock_guard lock{mutex};
            ++bulk;
            return;
        }
        if (packet.data.size() != 3 || packet.data[2] != 0xD1) {
            return;
        }
        std::array<std::uint8_t, 4> from{};
        std::copy(packet.local_endpoint.ip.begin(), packet.local_endpoint.ip.end(), from.begin());
        std::lock_guard lock{mutex};
        got.emplace_back(from, static_cast<std::uint16_t>(packet.data[0] << 8 | packet.data[1]));
    }
    std::vector<std::uint16_t> From(const std::array<std::uint8_t, 4>& sender) {
        std::lock_guard lock{mutex};
        std::vector<std::uint16_t> numbers;
        for (const auto& [from, n] : got) {
            if (from == sender) {
                numbers.push_back(n);
            }
        }
        return numbers;
    }
    std::size_t Bulk() {
        std::lock_guard lock{mutex};
        return bulk;
    }
};

/// The control frames one guest's member took: route reports (EDMI 15, length and time) and authority messages
/// (EDMI 7, here only answers to a collection).
struct ControlLog {
    std::mutex mutex;
    std::vector<std::pair<std::size_t, std::chrono::steady_clock::time_point>> reports;
    std::size_t authority = 0;

    void Add(std::span<const std::uint8_t> frame) {
        if (frame.size() < 6 || !IsKind(frame, "EDMI\x01")) {
            return;
        }
        std::lock_guard lock{mutex};
        if (frame[5] == 15) {
            reports.emplace_back(frame.size(), std::chrono::steady_clock::now());
        } else if (frame[5] == 7) {
            ++authority;
        }
    }
    std::vector<std::pair<std::size_t, std::chrono::steady_clock::time_point>> Reports() {
        std::lock_guard lock{mutex};
        return reports;
    }
    std::size_t Authority() {
        std::lock_guard lock{mutex};
        return authority;
    }
};

bool RoutingBuildHere() {
#ifdef EDEN_P2P_ROOM_ROUTING
    return true;
#else
    return false;
#endif
}

} // namespace

TEST_CASE("Hub: a stranded guest pair is granted a consenting relay with collected legs and carries its data there "
          "(R797, R808, R812, R820)",
          "[network][p2p][hub][relay]") {
    if (!RelayBuild()) {
        SUCCEED("built without the relay calls");
        return;
    }
    enum class Case {
        Grant,
        NoConsent,
        // 0.3.2: the same room with routing-capable guests: Off covers strangers only, the room routes itself.
        NoConsentRouting,
        EndpointConsents,
        ConsentChange,
        RosterChange,
        Reports,
        Replace,
        LostDuring,
        LateSnapshot,
        IdleLegs,
        // E-R4, the endpoint path, over the consenting guest's product forwarder (E-R5).
        Carry,
        RelayLost,
        RelayOff,
        Stream,
        // R1002/R1006: the game's broadcast stream with a granted, proved relay.
        BroadcastRelay,
        // R1011 B3: the volunteer leaves mid-stream; a planned hand-over on a relay route; the sender's allowance.
        VolunteerLeaves,
        HandOverRelay,
        StreamBudget,
        // R1014 A: carried gameplay never fills the volunteer's raw queue past its own datagrams' room.
        VolunteerQueue,
        // E-R4c (R835): the pair 0-1 is blocked from the start, so it never proves direct.
        NeverDirect,
        NeverDirectNoConsent,
        NeverDirectReturn,
        DirectBeatsProof,
        // E-R5, the forwarder (R889): its bounds, replay, budget and lifecycle.
        SecondPair,
        ForwardBudget,
        ForwardReplay,
        ForwardLeave,
        ForwardFreeze,
        ForwardWindowAcrossGrants,
    };
    const Case which = GENERATE(Case::Grant, Case::NoConsent, Case::NoConsentRouting, Case::EndpointConsents, Case::ConsentChange,
                                Case::RosterChange, Case::Reports, Case::Replace, Case::LostDuring,
                                Case::LateSnapshot, Case::IdleLegs, Case::Carry, Case::RelayLost, Case::RelayOff,
                                Case::Stream, Case::BroadcastRelay, Case::VolunteerLeaves, Case::HandOverRelay,
                                Case::StreamBudget, Case::VolunteerQueue, Case::NeverDirect, Case::NeverDirectNoConsent, Case::NeverDirectReturn,
                                Case::DirectBeatsProof, Case::SecondPair, Case::ForwardBudget, Case::ForwardReplay,
                                Case::ForwardLeave, Case::ForwardFreeze, Case::ForwardWindowAcrossGrants);
    const bool race = which == Case::DirectBeatsProof;
    INFO("case " << static_cast<int>(which));
    const bool never_direct =
        race || which == Case::NeverDirect || which == Case::NeverDirectNoConsent || which == Case::NeverDirectReturn;
    if (which == Case::ForwardFreeze && !(PlannedAvailable() && PlannedVerifyAvailable())) {
        SUCCEED("built without the planned hand-over");
        return;
    }

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    const std::size_t count =
        which == Case::RosterChange || which == Case::IdleLegs || which == Case::SecondPair ? 4 : 3;
    std::array<GuestLog, 4> logs;
    GuestLog hub_log;
    std::array<ControlLog, 4> sent;
    auto queued_guard = std::make_shared<std::function<bool()>>();
    auto guard_mutex = std::make_shared<std::mutex>();
    std::array<std::shared_ptr<std::atomic<bool>>, 4> holds;
    for (auto& hold : holds) {
        hold = std::make_shared<std::atomic<bool>>(false);
    }
    const std::vector<Endpoint> ends{
        {0x0A4D0001u, 41001}, {0x0A4D0002u, 41002}, {0x0A4D0003u, 41003}, {0x0A4D0004u, 41004}};
    PairWire wire{ends};
    // The wire drops every datagram between the guests of a blocked pair (either way).
    auto blocked = std::make_shared<std::set<std::pair<std::size_t, std::size_t>>>();
    auto blocked_mutex = std::make_shared<std::mutex>();
    // Every relay envelope the wire saw, delivered or not: sender, class byte and the routing nonce (bytes 8..24).
    auto envelopes = std::make_shared<std::vector<Envelope>>();
    // From the relay to guest 0: the last proof and data envelope; from guest 0 to the relay: the last data envelope.
    auto samples = std::make_shared<std::array<std::vector<std::uint8_t>, 3>>();
    // Every recovery datagram (EDMP 2) the wire saw, delivered or not, with its destination end.
    struct Opening {
        Flight flight;
        std::size_t to;
    };
    auto openings = std::make_shared<std::vector<Opening>>();
    // Every relay envelope guest 2 put on the wire (its forwarder's dispatches; it is no endpoint): when, and its size.
    auto relay_out = std::make_shared<std::vector<std::pair<std::chrono::steady_clock::time_point, std::size_t>>>();
    // R1002: stream-lane data frames (EDMT v2 kind 9, longer than a bare feedback) per (from, to), delivered or not.
    auto stream_data = std::make_shared<std::map<std::pair<std::size_t, std::size_t>, int>>();
    // R1011 B3 (b): while `hold_stream` is set, the first relayed gameplay envelope (class 4) from the volunteer to
    // guest 1 is kept off the wire, so the test can deliver it later, from the volunteer's tuple, as a frame in flight.
    auto hold_stream = std::make_shared<std::atomic<bool>>(false);
    auto held_stream = std::make_shared<std::vector<std::uint8_t>>();
    wire.SetPolicy([blocked, blocked_mutex, envelopes, samples, openings, relay_out, stream_data, hold_stream,
                    held_stream, race](std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes) {
        std::lock_guard lock{*blocked_mutex};
        if (IsKind(bytes, "EDMT\x02") && bytes.size() > 64 && bytes[5] == 9) {
            ++(*stream_data)[{from, to}];
        }
        if (hold_stream->load() && from == 2 && to == 1 && IsKind(bytes, "EDMR\x01") && bytes.size() > 64 &&
            bytes[6] == 4 && held_stream->empty()) {
            held_stream->assign(bytes.begin(), bytes.end());
            return PairWire::Fate::Drop;
        }
        // The queued window's datagrams only: a Stream frame (byte 6 = 4, as held_stream above) spends the helper
        // allowance instead (R34 announcements and ACKs cross the relay too; core-032-slots, 18:53Z).
        if (from == 2 && IsKind(bytes, "EDMR\x01") && !(bytes.size() > 6 && bytes[6] == 4)) {
            relay_out->emplace_back(std::chrono::steady_clock::now(), bytes.size());
        }
        if (IsKind(bytes, "EDMP\x02") && bytes.size() > 5) {
            openings->push_back({{from, bytes[5], std::chrono::steady_clock::now()}, to});
        }
        if (IsKind(bytes, "EDMR\x01") && bytes.size() >= 24) {
            Envelope seen{from, bytes[6], {}};
            std::copy(bytes.begin() + 8, bytes.begin() + 24, seen.nonce.begin());
            envelopes->push_back(seen);
            if (race && seen.kind == 1) {
                return PairWire::Fate::Drop;
            }
            if (from == 2 && to == 0 && (seen.kind == 1 || seen.kind == 3)) {
                auto& sample = (*samples)[seen.kind == 1 ? 0 : 1];
                sample.assign(bytes.begin(), bytes.end());
            }
            if (from == 0 && to == 2 && seen.kind == 3) {
                (*samples)[2].assign(bytes.begin(), bytes.end());
            }
        }
        return blocked->contains({std::min(from, to), std::max(from, to)}) ? PairWire::Fate::Drop
                                                                           : PairWire::Fate::Deliver;
    });
    const auto block = [&](std::size_t a, std::size_t b, bool on) {
        std::lock_guard lock{*blocked_mutex};
        if (on) {
            blocked->insert({std::min(a, b), std::max(a, b)});
        } else {
            blocked->erase({std::min(a, b), std::max(a, b)});
        }
    };

    auto hold_collection = std::make_shared<std::atomic<bool>>(false);
    auto hold_consent = std::make_shared<std::atomic<bool>>(which == Case::LateSnapshot);
    auto by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    auto host_options = Offline(dht);
    host_options.test_pair_candidate = [by_port, by_port_mutex](const Endpoint& seen) {
        std::lock_guard lock{*by_port_mutex};
        const auto it = by_port->find(seen.port);
        return it == by_port->end() ? Endpoint{} : it->second;
    };
    host_options.test_hold_relay_collection = [hold_collection] { return hold_collection->load(); };
    host_options.test_hold_relay_consent = [hold_consent] { return hold_consent->load(); };
    auto collection_aged = std::make_shared<std::atomic<bool>>(false);
    host_options.test_relay_collection_aged = [collection_aged] { return collection_aged->load(); };
    // 0.3.2: the guest intermediary is what these cases pin; the creator's loopback legs would win any choice.
    if constexpr (requires { host_options.test_creator_not_intermediary = true; }) {
        host_options.test_creator_not_intermediary = true;
    }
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

    // Every guest has a setting; which are On depends on the case.
    std::array<std::shared_ptr<std::atomic<bool>>, 4> consent;
    for (std::size_t i = 0; i < consent.size(); ++i) {
        const bool on = which == Case::EndpointConsents
                            ? i == 0
                            : i == 2 && which != Case::NoConsent && which != Case::NoConsentRouting &&
                                  which != Case::LateSnapshot && which != Case::NeverDirectNoConsent;
        consent[i] = std::make_shared<std::atomic<bool>>(on);
    }

    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    std::array<Inbox, 4> inboxes;
    std::vector<decltype(guests[0]->BindOnProxyPacketReceived({}))> handles;
    // Runs on every exit, a failed REQUIRE included, before the members, room and wire are destroyed: a failing case
    // fails fast and never hangs in teardown.
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            if (run) {
                run();
            }
        }
    } teardown{[&] {
        for (std::size_t i = 0; i < std::min(handles.size(), guests.size()); ++i) {
            guests[i]->Unbind(handles[i]);
        }
        for (auto& guest : guests) {
            guest->Leave();
        }
        creator.Leave();
        room.Destroy();
    }};
    // R1014 A: the volunteer's raw queue, modelled (VolunteerQueue only).
    const auto volunteer_raw = std::make_shared<RawQueue>();
    const auto join = [&](std::size_t i) {
        auto options = Offline(dht);
        // 0.3.2: these cases pin the volunteer rules as an older member (SSC 0.3.0, Eden f59a383) lives them: no
        // capability bit 2, so nothing of in-room routing reaches the room. NoConsentRouting is the capable room.
        if constexpr (requires { options.test_without_room_routing = true; }) {
            options.test_without_room_routing = which != Case::NoConsentRouting;
        }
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
        guests.push_back(guest); // left by the teardown from here on, whatever follows
        AttachOverWire(
            guest, joined->pairs, joined->peer, wire, i,
            [&control_log = sent[i]](std::span<const std::uint8_t> frame) { control_log.Add(frame); }, holds[i],
            [i, queued_guard, guard_mutex](std::function<bool()> guard) {
                if (i == 2) {
                    std::lock_guard lock{*guard_mutex};
                    *queued_guard = std::move(guard);
                }
            },
            i == 2 && which == Case::VolunteerQueue ? volunteer_raw : nullptr);
        joined->pairs->SetRelayConsentSource([on = consent[i]] { return on->load(); });
        handles.push_back(guest->BindOnProxyPacketReceived(
            [&inbox = inboxes[i]](const Network::ProxyPacket& packet) { inbox.Add(packet); }));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
    };
    if (never_direct) {
        block(0, 1, true); // before the pair is introduced: its first proof never completes
    }
    // The hub introduces the pair 0-1 once, when guest 1 takes its seat.
    std::chrono::steady_clock::time_point introducing{};
    std::chrono::steady_clock::time_point introduced{};
    for (std::size_t i = 0; i < 3; ++i) {
        if (i == 1) {
            introducing = std::chrono::steady_clock::now();
        }
        join(i);
        if (i == 1) {
            introduced = std::chrono::steady_clock::now();
        }
    }
    REQUIRE(WaitFor(
        [&] {
            for (std::size_t i = 0; i < engines.size(); ++i) {
                if (engines[i]->Count().direct != (never_direct && i < 2 ? 1u : 2u)) {
                    return false;
                }
            }
            return true;
        },
        std::chrono::seconds(10)));

    std::uint16_t next = 0;
    std::array<std::uint64_t, 4> sent_to{}; ///< Room packets sent to each guest.
    std::map<std::pair<std::size_t, std::size_t>, std::vector<std::uint16_t>> numbered; ///< Sent, per direction.
    const auto send = [&](std::size_t from, std::size_t to, std::uint16_t n) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[to]->GetFakeIpAddress(), 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        for (std::uint16_t k = 0; k < n; ++k) {
            numbered[{from, to}].push_back(next);
            packet.data = Numbered(next++);
            guests[from]->SendProxyPacket(packet);
            ++sent_to[to];
        }
    };
    // Every numbered message `from` sent to `to` so far arrived at `to` once and in order, whichever carrier took it
    // (a late duplicate gets 100 ms to show).
    const auto in_order = [&](std::size_t from, std::size_t to) {
        std::array<std::uint8_t, 4> sender{};
        const auto address = guests[from]->GetFakeIpAddress();
        std::copy(address.begin(), address.end(), sender.begin());
        const auto& want = numbered[{from, to}];
        const bool arrived =
            WaitFor([&] { return inboxes[to].From(sender).size() >= want.size(); }, std::chrono::seconds(10));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        INFO("from " << from << " to " << to << " sent " << want.size() << " received "
                     << inboxes[to].From(sender).size());
        REQUIRE(arrived);
        CHECK(inboxes[to].From(sender) == want);
    };
    // R1004 B, across a cut at a rate that fills the direct window: what `from` put on the stream lane or dropped
    // may be lost; nothing arrives twice or unsent, and at most that many are missing (no order promise for them).
    const auto at_most_once = [&](std::size_t from, std::size_t to) {
        std::array<std::uint8_t, 4> sender{};
        const auto address = guests[from]->GetFakeIpAddress();
        std::copy(address.begin(), address.end(), sender.begin());
        const auto& want = numbered[{from, to}];
        const auto lost = WindowLostAtMost(engines[from]->Count());
        (void)WaitFor([&] { return inboxes[to].From(sender).size() + lost >= want.size(); }, std::chrono::seconds(10));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        auto got = inboxes[to].From(sender);
        INFO("from " << from << " to " << to << " sent " << want.size() << " received " << got.size()
                     << " window streamed or dropped " << lost);
        std::sort(got.begin(), got.end());
        CHECK(std::adjacent_find(got.begin(), got.end()) == got.end()); // never twice
        CHECK(std::all_of(got.begin(), got.end(), [&](std::uint16_t n) {
            return std::find(want.begin(), want.end(), n) != want.end();
        }));
        CHECK(got.size() + lost >= want.size());
    };
    // Game traffic both ways on every open leg, as in a match. The core counts a leg as direct evidence for a
    // collection only for 5 s after its last authenticated direct receipt (DIRECT_EVIDENCE_MS); an idle leg is not
    // proved. Run before each collection, so the answers carry the legs that are live.
    const auto warm = [&] {
        for (std::size_t a = 0; a < guests.size(); ++a) {
            for (std::size_t b = 0; b < guests.size(); ++b) {
                bool open = a != b;
                if (open) {
                    std::lock_guard lock{*blocked_mutex};
                    open = !blocked->contains({std::min(a, b), std::max(a, b)});
                }
                if (open) {
                    send(a, b, 1);
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    };
    const auto relay = [&] { return hub->Relay(); };
    const auto grants = [&](std::size_t i) { return engines[i]->Count().relay_grants; };
    const auto snapshots_held = [&] {
        return std::all_of(engines.begin(), engines.end(), [](const auto& e) { return e->Count().relay_consents > 0; });
    };
    // The hub carries more of the pair's data: a new stranded observation if the pair is not stranded already.
    const auto strand = [&](std::size_t from, std::size_t to, std::uint64_t stranded) {
        warm();
        send(from, to, 2);
        REQUIRE(WaitFor([&] { return relay().stranded == stranded; }, std::chrono::seconds(5)));
    };
    // The pair from-to loses its direct path with data awaiting delivery: it falls back, then its data is on the hub.
    // Every live leg carries traffic as the pair falls, as in a match: the fallback's own hub data opens the
    // collection before `strand` runs, and a leg idle past DIRECT_EVIDENCE_MS is not proved.
    const auto fall = [&](std::size_t from, std::size_t to, std::uint64_t stranded) {
        warm();
        const auto before = engines[from]->Count().fallbacks;
        const auto held = engines[from]->Count().holds;
        block(from, to, true);
        send(from, to, 3);
        // R1003 B2: after the hold the next frame goes only straight; its own 250 ms is the second strike.
        REQUIRE(WaitFor([&] { return engines[from]->Count().holds > held; }, std::chrono::seconds(3)));
        send(from, to, 1);
        REQUIRE(WaitFor([&] { return engines[from]->Count().fallbacks > before; }, std::chrono::seconds(3)));
        // R1172 A: always the order that failed. The fallback control is queued before any frame on the hub, so the
        // pair's next frame is fallen-pair data: the hub counts it stranded and opens the collection now, before
        // `strand` warms the legs.
        send(from, to, 1);
        REQUIRE(WaitFor([&] { return relay().stranded == stranded; }, std::chrono::seconds(5)));
        strand(from, to, stranded);
    };
    // The consenting guest 2 is granted: material to both endpoints and to it, each once.
    // Counts only (never an ID or address): what the coordinator did, for a failure's message.
    const auto summary = [&] {
        const auto c = relay();
        std::string text = "stranded=" + std::to_string(c.stranded) + " collections=" + std::to_string(c.collections) +
                           " asked=" + std::to_string(c.asked) + " reached=" + std::to_string(c.reached) +
                           " proved=" + std::to_string(c.proved) + " allocations=" + std::to_string(c.allocations) +
                           " grants_sent=" + std::to_string(c.grants_sent) + " kept=" + std::to_string(c.kept_on_hub);
        for (std::size_t i = 0; i < engines.size(); ++i) {
            text += " g" + std::to_string(i) + "=" + std::to_string(engines[i]->Count().relay_grants);
        }
        return text;
    };
    const auto granted = [&](std::uint32_t times) {
        const bool done = WaitFor(
            [&] {
                return relay().grants_sent == 3u * times && grants(0) == times && grants(1) == times &&
                       grants(2) == times;
            },
            std::chrono::seconds(10));
        INFO(summary());
        if (!done) {
            UNSCOPED_INFO(hub_log.Dump()); // the allocation's trace (R1007: round-trip sums, no identity)
        }
        REQUIRE(done);
        CHECK(relay().allocations == times);
    };
    // E-R6: the grant of a pair direct both ways again frees its pool slot exactly once, by an end's release (EDMI 16)
    // or by the hub's release with notices once the pair is no longer stranded, whichever comes first.
    const auto released_once = [&] {
        const bool done = WaitFor(
            [&] {
                const auto c = relay();
                return c.released + c.releases_taken == 1;
            },
            std::chrono::seconds(5));
        INFO(summary() << " released=" << relay().released << " taken=" << relay().releases_taken);
        REQUIRE(done);
    };
    // (collections opened, members asked, answers the core filed).
    const auto collected = [&](std::uint64_t collections, std::uint64_t asked, std::uint64_t reached) {
        const bool done = WaitFor(
            [&] {
                const auto c = relay();
                return c.collections == collections && c.asked == asked && c.reached == reached;
            },
            std::chrono::seconds(5));
        if (!done) {
            UNSCOPED_INFO(summary()); // shown with the caller's failed REQUIRE
        }
        return done;
    };
    // Every relay envelope so far carries one nonzero routing nonce: the single grant's, which each endpoint read at
    // install (R808) and the relay's forwarder kept.
    const auto one_nonce = [&] {
        std::lock_guard lock{*blocked_mutex};
        REQUIRE(!envelopes->empty());
        const auto first = envelopes->front().nonce;
        CHECK(std::any_of(first.begin(), first.end(), [](std::uint8_t b) { return b != 0; }));
        CHECK(std::all_of(envelopes->begin(), envelopes->end(), [&](const Envelope& e) { return e.nonce == first; }));
    };
    // E-R4: the stranded pair 0-1 is granted guest 2. Both endpoints install the route with its nonce, prove the path
    // through guest 2's forwarder (proof envelopes before any data), and from then on the relay carries the pair.
    const auto relayed = [&] {
        fall(0, 1, 1);
        REQUIRE(collected(1, 3, 3));
        granted(1);
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_routes == 1 && engines[1]->Count().relay_routes == 1; },
                        std::chrono::seconds(5)));
        CHECK(engines[2]->Count().relay_routes == 0); // the relay is no endpoint of it
        const bool proved = WaitFor(
            [&] { return engines[0]->Count().relay_proved == 1 && engines[1]->Count().relay_proved == 1; },
            std::chrono::seconds(10));
        if (!proved) {
            UNSCOPED_INFO(summary() << "\n" << logs[0].Dump() << "-- guest 1\n" << logs[1].Dump() << "-- guest 2\n"
                                    << logs[2].Dump());
        }
        REQUIRE(proved);
        {
            std::lock_guard lock{*blocked_mutex};
            REQUIRE(!envelopes->empty());
            CHECK(envelopes->front().kind == 1);
        }
        one_nonce();
    };

    if (which != Case::NoConsent && which != Case::NoConsentRouting && which != Case::LateSnapshot &&
        which != Case::NeverDirectNoConsent) {
        // Consent On -> the pool records the intent and every member opens the snapshot.
        REQUIRE(WaitFor([&] { return relay().intents >= 1 && relay().consents_sent >= 1 && snapshots_held(); },
                        std::chrono::seconds(10)));
        CHECK(relay().intents_refused == 0);
    } else if (which == Case::NoConsentRouting && RoutingBuildHere()) {
        // Nobody volunteers: no intent, but the routing snapshot reaches every capable member all the same.
        REQUIRE(WaitFor([&] { return relay().consents_sent >= 1 && snapshots_held(); }, std::chrono::seconds(10)));
        CHECK(relay().intents == 0);
    }
    // Nothing is collected before a pair is stranded.
    CHECK(relay().collections == 0);

    switch (which) {
    case Case::IdleLegs: {
        // No synthetic traffic to the consenting member. Run the real idle hooks
        // beyond DIRECT_EVIDENCE_MS, then send only on the pair which falls back.
        std::this_thread::sleep_for(std::chrono::seconds(6));
        REQUIRE(relay().collections == 0);
        block(0, 1, true);
        send(0, 1, 3);
        REQUIRE(WaitFor([&] { return engines[0]->Count().holds > 0; }, std::chrono::seconds(3)));
        send(0, 1, 1); // R1003 B2: the straight-only frame that makes the second strike
        REQUIRE(WaitFor([&] { return engines[0]->Count().fallbacks > 0; }, std::chrono::seconds(3)));
        send(0, 1, 2);
        REQUIRE(collected(1, 3, 3));
        const auto first = hub_log.Traced("relay collection opened");
        REQUIRE(first.has_value());
        REQUIRE(WaitFor([&] { return engines[1]->Count().delivered == sent_to[1]; }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return relay().kept_on_hub == 1; }, std::chrono::seconds(5)));
        CHECK(relay().proved == 0);
        CHECK(relay().grants_sent == 0);
        // R828 item 6 (R832, as SSC 614e9ae): a repeat collection needs the pair still stranded and carried on the
        // hub with no grant, fresh carried data, and the last collection at least a steady window (60 s) old. The
        // fixture's `collection_aged` stands in for those 60 s; nothing else about the room's time changes.
        const auto opened_at = [&] {
            std::vector<std::chrono::steady_clock::time_point> at;
            std::lock_guard lock{hub_log.mutex};
            for (const auto& [text, when] : hub_log.traces) {
                if (text.find("relay collection opened") != std::string::npos) {
                    at.push_back(when);
                }
            }
            return at;
        };
        // 1. Traffic resumes within 60 s of that collection, on every live leg and on the pair: no repeat.
        warm();
        const auto warmed = std::chrono::steady_clock::now();
        send(0, 1, 2);
        REQUIRE(WaitFor([&] { return engines[1]->Count().delivered == sent_to[1]; }, std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        CHECK(relay().collections == 1);
        CHECK(relay().recollections == 0);
        // 2. Idle with the window passed: nothing is sent. No collection, no ask, no answer, no consent snapshot.
        collection_aged->store(true);
        const auto idle_before = relay();
        std::array<std::size_t, 3> authority_before{};
        std::array<std::uint32_t, 3> answers_before{};
        for (std::size_t i = 0; i < 3; ++i) {
            authority_before[i] = sent[i].Authority();
            answers_before[i] = engines[i]->Count().relay_answers;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(relay().collections == idle_before.collections);
        CHECK(relay().asked == idle_before.asked);
        CHECK(relay().reached == idle_before.reached);
        CHECK(relay().consents_sent == idle_before.consents_sent);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(sent[i].Authority() == authority_before[i]);
            CHECK(engines[i]->Count().relay_answers == answers_before[i]);
        }
        collection_aged->store(false);
        // 3. A roster change: a new pool, with no collection time. Its first collection is not delayed, although
        //    the last one is under 60 s old: the pair's next hub data is a new observation there. The candidate's
        //    legs are idle again (over 5 s since step 1), so the pair is not granted. (The newcomer's own legs can be
        //    proved, from its fresh route proofs; it does not consent, so it is no candidate.)
        const auto intents = relay().intents;
        join(3);
        REQUIRE(WaitFor([&] { return relay().intents > intents && snapshots_held(); }, std::chrono::seconds(10)));
        std::this_thread::sleep_until(warmed + std::chrono::seconds(6));
        send(0, 1, 2);
        REQUIRE(WaitFor([&] { return relay().stranded == 2; }, std::chrono::seconds(5)));
        REQUIRE(collected(2, 7, 7));
        {
            const auto at = opened_at();
            REQUIRE(at.size() == 2);
            CHECK(at[1] - at[0] < std::chrono::seconds(60));
        }
        CHECK(relay().recollections == 0);
        REQUIRE(WaitFor([&] { return relay().kept_on_hub >= 2; }, std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(relay().allocations == 0);
        CHECK(relay().grants_sent == 0);
        // 4. Traffic resumes once that collection is a steady window old: the pair's fresh hub data asks again,
        //    the live legs are proved, the pair is granted the consenting guest 2, and its data goes by relay. The
        //    fixture's age holds for every collection while it is set, so one carried frame asks, and the age is
        //    cleared once the repeat has opened (in real time the repeat itself is the new 60 s start).
        collection_aged->store(true);
        warm();
        send(0, 1, 1);
        REQUIRE(WaitFor([&] { return relay().recollections == 1; }, std::chrono::seconds(5)));
        collection_aged->store(false);
        send(0, 1, 1); // within 60 s of the repeat: asks nothing
        REQUIRE(collected(3, 11, 11));
        CHECK(relay().recollections == 1);
        CHECK(hub_log.Traced("relay collection opened (traffic resumed)").has_value());
        CHECK(relay().stranded == 2); // a repeat, not a new observation
        granted(1);
        CHECK(grants(3) == 0);
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_proved == 1 && engines[1]->Count().relay_proved == 1; },
                        std::chrono::seconds(10)));
        in_order(0, 1);
        const auto relayed_before = engines[0]->Count().sent_relay;
        send(0, 1, 3);
        in_order(0, 1);
        CHECK(engines[0]->Count().sent_relay >= relayed_before + 3);
        // 5. Granted: whatever its traffic, and with the window counted as passed, no further collection.
        collection_aged->store(true);
        send(0, 1, 2);
        in_order(0, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(relay().collections == 3);
        CHECK(relay().recollections == 1);
        break;
    }
    case Case::Grant: {
        fall(0, 1, 1);
        // One collection for the observation; at capacity 4 it is six messages: three asked, three answers.
        REQUIRE(collected(1, 3, 3));
        granted(1);
        CHECK(relay().proved >= 2); // 0-2 and 1-2, never the fallen 0-1
        // More of the same pair's data on the hub is no new observation: no new collection.
        send(0, 1, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const auto c = relay();
        CHECK(c.collections == 1);
        CHECK(c.asked == 3);
        CHECK(c.reached == 3);
        CHECK(c.allocations == 1);
        CHECK(c.grants_sent == 3);
        CHECK(c.release_due == 0);
        CHECK(c.stranded == 1);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(engines[i]->Count().relay_answers == 1);
        }
        CHECK(hub_log.Traced("relay grant material sent to both endpoints and the relay").has_value());
        // E-R4: both endpoints install the route with its nonce at once; the relay is no endpoint. E-R5: the
        // consenting guest 2 installs the grant on its own forwarder (the coordinator never gets material: three
        // grants, two endpoints and the relay); nobody else forwards.
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_routes == 1 && engines[1]->Count().relay_routes == 1; },
                        std::chrono::seconds(5)));
        CHECK(engines[2]->Count().relay_routes == 0);
        REQUIRE(WaitFor([&] { return engines[2]->Count().forward_grants == 1; }, std::chrono::seconds(5)));
        CHECK(engines[2]->RelayingFor() == 2);
        CHECK(logs[2].Traced("relay forwarder installed").has_value());
        send(0, 1, 3);
        in_order(0, 1);
        for (std::size_t i = 0; i < 2; ++i) {
            CHECK(engines[i]->Count().forward_grants == 0);
            CHECK(engines[i]->Count().forwarded == 0);
            CHECK(engines[i]->RelayingFor() == 0);
        }
        break;
    }
    case Case::NoConsent: {
        // All Off: no intent, no snapshot, no collection, no grant, no report.
        fall(0, 1, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        const auto c = relay();
        CHECK(c.intents == 0);
        CHECK(c.consents_sent == 0);
        CHECK(c.collections == 0);
        CHECK(c.asked == 0);
        CHECK(c.allocations == 0);
        CHECK(c.grants_sent == 0);
        CHECK(c.kept_on_hub == 0); // an all-Off room selects nothing
        CHECK(c.reports == 0);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(engines[i]->Count().relay_consents == 0);
            CHECK(engines[i]->Count().relay_answers == 0);
            CHECK(engines[i]->Count().route_reports == 0);
            CHECK(engines[i]->Count().relay_routes == 0); // no grant: no route (E-R4)
            CHECK(engines[i]->Count().sent_relay == 0);
            CHECK(engines[i]->Count().forward_grants == 0); // consent Off: never a forwarder (E-R5)
            CHECK(engines[i]->RelayingFor() == 0);
        }
        // Its data still arrives, on the hub, once and in order.
        CHECK(WaitFor([&] { return engines[1]->Count().delivered == sent_to[1]; }, std::chrono::seconds(5)));
        in_order(0, 1);
        break;
    }
    case Case::NoConsentRouting: {
        // 0.3.2, nobody volunteers in a routing-capable room: no intent and no volunteer forwarder, but every member
        // holds the routing snapshot. This rig runs no match (no gameplay stream, so no live leg samples), so the
        // route step has no evidence for a room route here: the pair's data goes on the hub, once and in order. A
        // stranded pair's room route during a match is the routing test's ("a pair without a direct path gets a
        // room route through a capable member"). Without the routing build, as NoConsent.
        fall(0, 1, 1);
        if (!RoutingBuildHere()) {
            SUCCEED("built without in-room routing");
            break;
        }
        const auto c = relay();
        CHECK(c.intents == 0);       // nobody volunteered
        CHECK(c.consents_sent >= 3); // the routing snapshot, told without an intent
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(engines[i]->Count().relay_consents >= 1);
        }
        CHECK_FALSE(logs[2].Traced("relay forwarder installed").has_value()); // never the volunteer forwarder
        CHECK(WaitFor([&] { return engines[1]->Count().delivered == sent_to[1]; }, std::chrono::seconds(5)));
        in_order(0, 1);
        break;
    }
    case Case::EndpointConsents: {
        // The only consenting member is an endpoint of the stranded pair: no candidate, so no collection, and the
        // pair stays on the hub.
        fall(0, 1, 1);
        REQUIRE(WaitFor([&] { return relay().kept_on_hub == 1; }, std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const auto c = relay();
        CHECK(c.collections == 0);
        CHECK(c.asked == 0);
        CHECK(c.allocations == 0);
        CHECK(c.grants_sent == 0);
        CHECK(c.kept_on_hub == 1); // counted once per pair, not per pass
        CHECK(hub_log.Traced("the pair stays on the hub (no proved candidate)").has_value());
        CHECK(WaitFor([&] { return engines[1]->Count().delivered == sent_to[1]; }, std::chrono::seconds(5)));
        break;
    }
    case Case::ConsentChange: {
        fall(0, 1, 1);
        REQUIRE(collected(1, 3, 3));
        granted(1);
        // Off: the core drops the allocation with the old consent, and the proved legs go with it.
        const auto intents = relay().intents;
        consent[2]->store(false);
        REQUIRE(WaitFor([&] { return relay().intents == intents + 1; }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return relay().proved == 0; }, std::chrono::seconds(5)));
        CHECK(hub_log.Traced("relay consent changed; grants dropped=1").has_value());
        // The next hub data is a new observation, but nobody may relay: no collection, and no grant.
        strand(0, 1, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(relay().collections == 1);
        CHECK(relay().allocations == 1);
        // On again: a new observation opens a new collection, and the pair is granted afresh.
        consent[2]->store(true);
        REQUIRE(WaitFor([&] { return relay().intents == intents + 2; }, std::chrono::seconds(5)));
        strand(0, 1, 3);
        REQUIRE(collected(2, 6, 6));
        granted(2);
        break;
    }
    case Case::RosterChange: {
        fall(0, 1, 1);
        REQUIRE(collected(1, 3, 3));
        granted(1);
        REQUIRE(WaitFor([&] { return engines[2]->RelayingFor() == 2; }, std::chrono::seconds(5)));
        // A new member: a new roster, a new pool; the proved legs and the grant go with the old one (its release
        // is E-R6's). E-R5: the relay's forwarder ends with the roster.
        const auto intents = relay().intents;
        join(3);
        REQUIRE(WaitFor([&] { return engines[2]->RelayingFor() == 0; }, std::chrono::seconds(5)));
        CHECK(engines[2]->Count().forward_ended == 1);
        CHECK(logs[2].Traced("relay forwarder ended why=roster").has_value());
        REQUIRE(WaitFor([&] { return hub_log.Traced("relay grants left with the old roster=1").has_value(); },
                        std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return relay().proved == 0; }, std::chrono::seconds(5)));
        // Guest 2 tells the new pool its consent; the pair's next hub data strands it again, a new collection asks
        // all four guests, and the pair is reselected.
        REQUIRE(WaitFor([&] { return relay().intents > intents && snapshots_held(); }, std::chrono::seconds(10)));
        strand(0, 1, 2);
        REQUIRE(collected(2, 7, 7));
        granted(2);
        CHECK(grants(3) == 0);
        break;
    }
    case Case::Reports: {
        fall(0, 1, 1);
        granted(1);
        // Every report a member took is exactly 74 bytes, at least the core's 2 s apart per member.
        std::this_thread::sleep_for(std::chrono::milliseconds(4500));
        std::size_t total = 0;
        for (std::size_t i = 0; i < 3; ++i) {
            const auto reports = sent[i].Reports();
            CHECK(!reports.empty()); // each holds the snapshot, so each said its first report
            CHECK(reports.size() == engines[i]->Count().route_reports);
            for (std::size_t k = 0; k < reports.size(); ++k) {
                CHECK(reports[k].first == RouteReportSize);
                if (k > 0) {
                    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(reports[k].second -
                                                                                reports[k - 1].second)
                              .count() >= 1990);
                }
            }
            total += reports.size();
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
    case Case::Replace: {
        // Guest 2 answers late: its sink takes nothing.
        holds[2]->store(true);
        fall(0, 1, 1);
        REQUIRE(collected(1, 3, 2));
        // A second new observation: a new collection replaces the first and asks everyone again.
        fall(0, 2, 2);
        REQUIRE(collected(2, 6, 4));
        // Guest 2 answered both, but holds only its latest answer: one answer goes out, and it is filed.
        CHECK(engines[2]->Count().relay_answers == 2);
        const auto authority = sent[2].Authority();
        holds[2]->store(false);
        REQUIRE(collected(2, 6, 5));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(relay().reached == 5);
        CHECK(sent[2].Authority() == authority + 1);
        break;
    }
    case Case::LostDuring: {
        // Guest 2 answers late, and the coordinator opens no new collection for now.
        holds[2]->store(true);
        fall(0, 1, 1);
        REQUIRE(collected(1, 3, 2));
        CHECK(relay().proved == 0); // 0-2 and 1-2 still lack guest 2's row
        hold_collection->store(true);
        // 0-2 falls back while the collection is open; then guest 2's answer, built before, arrives. The graph is
        // cumulative and still holds 0-2, but a leg lost since the collection opened is not proved from it.
        fall(0, 2, 2);
        holds[2]->store(false);
        REQUIRE(collected(1, 3, 3));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(relay().proved == 1); // 1-2 only
        CHECK(relay().allocations == 0);
        // 0-2 returns to direct; only a fresh collection proves it again, and then 0-1 is granted.
        block(0, 2, false);
        REQUIRE(WaitFor([&] { return engines[0]->Count().recovered >= 1 && engines[2]->Count().recovered >= 1; },
                        std::chrono::seconds(20)));
        CHECK(relay().proved == 1);
        CHECK(relay().allocations == 0);
        warm();
        hold_collection->store(false);
        REQUIRE(collected(2, 6, 6));
        granted(1);
        CHECK(relay().proved >= 2);
        break;
    }
    case Case::LateSnapshot: {
        // The consent changes, but its snapshot is not told yet: the observation that comes meanwhile is kept, and
        // the collection opens once the members hold the snapshot.
        consent[2]->store(true);
        REQUIRE(WaitFor([&] { return relay().intents == 1; }, std::chrono::seconds(5)));
        fall(0, 1, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(relay().consents_sent == 0);
        CHECK(relay().collections == 0);
        warm();
        hold_consent->store(false);
        REQUIRE(collected(1, 3, 3));
        granted(1);
        break;
    }
    case Case::BroadcastRelay: {
        // The pair 0-1 is carried by guest 2's relay. Guest 0's game broadcasts go to guest 2 on their stream lane and
        // to guest 1 through the volunteer (R1006, G7: class Stream, its own allowance), or through the hub on a build
        // without it (R1002 C1); never as reliable pair data.
        relayed();
        in_order(0, 1);
        const auto before = std::array{engines[0]->Count(), engines[1]->Count()};
        const auto streamed = [&](std::size_t from, std::size_t to) {
            std::lock_guard lock{*blocked_mutex};
            const auto it = stream_data->find({from, to});
            return it == stream_data->end() ? 0 : it->second;
        };
        const auto to_2 = streamed(0, 2);
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[0]->GetFakeIpAddress(), 7000};
        auto all = guests[0]->GetFakeIpAddress();
        all[3] = 255;
        packet.remote_endpoint = {Network::Domain::INET, all, 7000};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        std::vector<std::uint16_t> want;
        for (std::uint16_t k = 0; k < 10; ++k) {
            want.push_back(static_cast<std::uint16_t>(5000 + k));
            packet.data = Numbered(want.back());
            guests[0]->SendProxyPacket(packet);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        std::array<std::uint8_t, 4> sender{};
        const auto address = guests[0]->GetFakeIpAddress();
        std::copy(address.begin(), address.end(), sender.begin());
        const auto broadcasts = [&](std::size_t to) {
            auto got = inboxes[to].From(sender);
            std::erase_if(got, [](std::uint16_t n) { return n < 5000; });
            return got;
        };
        for (const std::size_t to : {std::size_t{1}, std::size_t{2}}) {
            INFO("to " << to);
            REQUIRE(WaitFor([&] { return broadcasts(to).size() >= want.size(); }, std::chrono::seconds(5)));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // a late duplicate gets 100 ms to show
        CHECK(broadcasts(1) == want); // through the hub, once each
        CHECK(broadcasts(2) == want); // on the stream lane, once each
        CHECK(streamed(0, 2) - to_2 == 10);
        CHECK(streamed(0, 1) == 0);
        CHECK(engines[0]->Count().sent_relay == before[0].sent_relay); // no reliable frame: copies are no pair data
        CHECK(engines[1]->Count().delivered_relay == before[1].delivered_relay);
        CHECK(engines[0]->Count().relay_lost == 0);
        if (RelayStreamAvailable()) {
            // R1006 A2 (G7): the copies to guest 1 went through its pair's volunteer (guest 2), sealed end to end; only
            // the creator's copy took the hub.
            const auto c0 = engines[0]->Count();
            CHECK(c0.stream_sent_relay == 10);
            CHECK(c0.hub_copies - before[0].hub_copies == 10);
            CHECK(engines[1]->Count().stream_received_relay == 10);
            CHECK(engines[2]->Count().forward_stream >= 10);
            CHECK(engines[2]->Count().forward_stream_budget_dropped == 0);
            // The volunteer turns relaying Off: the route ends, and the next copies to guest 1 take the hub. Nobody
            // gets a frame twice.
            consent[2]->store(false);
            REQUIRE(WaitFor([&] { return engines[0]->Count().relay_lost >= 1; }, std::chrono::seconds(5)));
            for (std::uint16_t k = 10; k < 20; ++k) {
                want.push_back(static_cast<std::uint16_t>(5000 + k));
                packet.data = Numbered(want.back());
                guests[0]->SendProxyPacket(packet);
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
            REQUIRE(WaitFor([&] { return broadcasts(1).size() >= want.size(); }, std::chrono::seconds(5)));
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            CHECK(broadcasts(1) == want);
            CHECK(engines[0]->Count().stream_sent_relay == 10);
        }
        break;
    }
    case Case::VolunteerQueue: {
        // R1014 A (rc-security-delta 23:23Z): the volunteer's loop is held (its raw queue of 128 is not drained) while
        // guest 0 sends 130 small frames in a burst: each one guest 2 carries goes on its raw queue on the pass that
        // read it. Then guest 2's own game sends one frame (its own direct copies). Without the share the queue is
        // full, guest 2's own copies are refused and its pairs fall back ("send"); with it at most 64 carried
        // datagrams wait, the rest are dropped and counted, and guest 2's own copies are queued.
        if (!RelayStreamAvailable()) {
            SUCCEED("built without volunteers carrying the gameplay stream");
            break;
        }
        relayed();
        in_order(0, 1);
        const auto before = engines[2]->Count();
        volunteer_raw->stall.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // guest 2's loop waits in its idle hook now
        const auto broadcast = [&](std::size_t from, std::uint16_t first, std::uint16_t n,
                                   std::chrono::microseconds spacing) {
            Network::ProxyPacket packet{};
            packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
            auto all = guests[from]->GetFakeIpAddress();
            all[3] = 255;
            packet.remote_endpoint = {Network::Domain::INET, all, 7000};
            packet.protocol = Network::Protocol::UDP;
            packet.broadcast = true;
            for (std::uint16_t k = first; k < first + n; ++k) {
                packet.data = Numbered(k);
                guests[from]->SendProxyPacket(packet);
                std::this_thread::sleep_for(spacing);
            }
        };
        broadcast(0, 7000, 130, std::chrono::microseconds(1000)); // about 150 ms: inside the sender's first wait
        const auto carried = [&] {
            const auto c = engines[2]->Count();
            return (c.forward_stream - before.forward_stream) +
                   (c.forward_stream_send_dropped - before.forward_stream_send_dropped) +
                   (c.forward_stream_budget_dropped - before.forward_stream_budget_dropped);
        };
        REQUIRE(WaitFor([&] { return carried() >= 100; }, std::chrono::seconds(3)));
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the rest of the burst reaches guest 2
        const auto own_before = engines[2]->Count().stream_sent;
        broadcast(2, 7500, 1, std::chrono::microseconds(0)); // guest 2's own game frame: its own direct copies
        CHECK(engines[2]->Count().stream_sent > own_before);
        // Counted while the loop is still held: everything carried between these two drains.
        const auto held = engines[2]->Count();
        volunteer_raw->stall.store(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(300)); // several idle passes
        const auto c = engines[2]->Count();
        INFO("carried " << carried() << " forwarded while held " << held.forward_stream - before.forward_stream
                        << " send_dropped while held "
                        << held.forward_stream_send_dropped - before.forward_stream_send_dropped);
        CHECK_FALSE(logs[2].Traced("fallback send").has_value());
        CHECK(c.fallbacks == before.fallbacks);
        CHECK(held.forward_stream - before.forward_stream <= 64);
        CHECK(held.forward_stream_send_dropped - before.forward_stream_send_dropped >= 1);
        // Guest 2's own frame reached guest 0 (and guest 1), once.
        std::array<std::uint8_t, 4> sender{};
        const auto address = guests[2]->GetFakeIpAddress();
        std::copy(address.begin(), address.end(), sender.begin());
        for (const std::size_t to : {std::size_t{0}, std::size_t{1}}) {
            INFO("to " << to);
            REQUIRE(WaitFor(
                [&] {
                    const auto got = inboxes[to].From(sender);
                    return std::count(got.begin(), got.end(), std::uint16_t{7500}) >= 1;
                },
                std::chrono::seconds(3)));
            const auto got = inboxes[to].From(sender);
            CHECK(std::count(got.begin(), got.end(), std::uint16_t{7500}) == 1);
        }
        break;
    }
    case Case::VolunteerLeaves:
    case Case::HandOverRelay:
    case Case::StreamBudget: {
        if (!RelayStreamAvailable()) {
            SUCCEED("built without volunteers carrying the gameplay stream");
            break;
        }
        relayed();
        in_order(0, 1);
        // Guest 0's game broadcasts, numbered from 6000 (`pad` bytes more each), one every `spacing`.
        std::uint16_t numbered_next = 6000;
        const auto broadcast = [&](std::uint16_t n, std::size_t pad, std::chrono::milliseconds spacing) {
            Network::ProxyPacket packet{};
            packet.local_endpoint = {Network::Domain::INET, guests[0]->GetFakeIpAddress(), 7000};
            auto all = guests[0]->GetFakeIpAddress();
            all[3] = 255;
            packet.remote_endpoint = {Network::Domain::INET, all, 7000};
            packet.protocol = Network::Protocol::UDP;
            packet.broadcast = true;
            for (std::uint16_t k = 0; k < n; ++k) {
                packet.data = Numbered(numbered_next++);
                packet.data.resize(packet.data.size() + pad, 0x5A);
                guests[0]->SendProxyPacket(packet);
                std::this_thread::sleep_for(spacing);
            }
        };
        std::array<std::uint8_t, 4> sender{};
        const auto address = guests[0]->GetFakeIpAddress();
        std::copy(address.begin(), address.end(), sender.begin());
        const auto got = [&](std::size_t to) {
            auto numbers = inboxes[to].From(sender);
            std::erase_if(numbers, [](std::uint16_t n) { return n < 6000; });
            return numbers;
        };
        // Each of [first, last) arrived at guest 1 exactly once (`all`), or at most once.
        const auto once = [&](std::uint16_t first, std::uint16_t last, bool all) {
            if (all) {
                REQUIRE(WaitFor(
                    [&] {
                        const auto numbers = got(1);
                        const auto in_range = std::count_if(numbers.begin(), numbers.end(), [&](std::uint16_t n) {
                            return n >= first && n < last;
                        });
                        return static_cast<std::size_t>(in_range) >= static_cast<std::size_t>(last - first);
                    },
                    std::chrono::seconds(5)));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100)); // a late duplicate gets 100 ms to show
            const auto numbers = got(1);
            for (std::uint16_t n = first; n < last; ++n) {
                const auto seen = std::count(numbers.begin(), numbers.end(), n);
                INFO("frame " << n);
                CHECK(seen <= 1);
                if (all) {
                    CHECK(seen == 1);
                }
            }
        };
        if (which == Case::VolunteerLeaves) {
            // (a) The volunteer leaves mid-stream: its route ends, the copies to guest 1 take the hub (the single
            // broadcast once no guest pair is direct), and no frame arrives twice.
            broadcast(10, 0, std::chrono::milliseconds(16));
            once(6000, 6010, true);
            CHECK(engines[0]->Count().stream_sent_relay >= 10);
            guests[2]->Leave();
            broadcast(10, 0, std::chrono::milliseconds(16)); // across the leave: at most once each
            REQUIRE(WaitFor([&] { return engines[0]->Count().relay_lost >= 1; }, std::chrono::seconds(5)));
            const auto relayed_before = engines[0]->Count().stream_sent_relay;
            broadcast(10, 0, std::chrono::milliseconds(16));
            once(6010, 6020, false);
            once(6020, 6030, true);
            CHECK(engines[0]->Count().stream_sent_relay == relayed_before);
        } else if (which == Case::HandOverRelay) {
            // (b) A planned hand-over on a relay route: a gameplay frame the volunteer forwarded before the freeze
            // and that reaches guest 1 after its freeze is delivered once (R1011 B2); a replay of it is refused; the
            // sends during the hand-over take the hub (sending stays fenced). The after-the-swap old-term refusal is
            // the core's row (ebb6135); this fixture cancels before Retire.
            REQUIRE(WaitFor([&] { return hub->VoterKeys() == 3; }, std::chrono::seconds(10)));
            hold_stream->store(true);
            broadcast(1, 0, std::chrono::milliseconds(0)); // 6000: forwarded by guest 2, kept in flight
            REQUIRE(WaitFor(
                [&] {
                    std::lock_guard lock{*blocked_mutex};
                    return !held_stream->empty();
                },
                std::chrono::seconds(3)));
            REQUIRE(hub->BeginHandOver(true));
            // Guest 1 is fenced once its relay route stops sending (or, on a build without B2, drops it).
            REQUIRE(WaitFor(
                [&] {
                    return logs[1].Traced("relay route receive only").has_value() ||
                           logs[1].Traced("relay route lost: fenced").has_value();
                },
                std::chrono::seconds(10)));
            std::vector<std::uint8_t> in_flight;
            {
                std::lock_guard lock{*blocked_mutex};
                in_flight = *held_stream;
            }
            const auto received = engines[1]->Count().stream_received_relay;
            wire.Send(2, ends[1], in_flight);
            REQUIRE(WaitFor([&] { return got(1).size() >= 1; }, std::chrono::seconds(3)));
            CHECK(engines[1]->Count().stream_received_relay == received + 1);
            const auto rejected = engines[1]->Count().relay_rejected;
            wire.Send(2, ends[1], in_flight); // the same frame again: refused, never twice
            REQUIRE(WaitFor([&] { return engines[1]->Count().relay_rejected > rejected; }, std::chrono::seconds(3)));
            once(6000, 6001, true);
            // During the hand-over the copies take the hub: nothing more through the volunteer.
            const auto relayed_before = engines[0]->Count().stream_sent_relay;
            hold_stream->store(false);
            broadcast(5, 0, std::chrono::milliseconds(16));
            once(6001, 6006, true);
            CHECK(engines[0]->Count().stream_sent_relay == relayed_before);
            hub->CancelHandOver(); // before Retire: the room carries on
        } else {
            // (c) The sender's own allowance (R1007 2; 350,000 B/s each way since Ruling 1346, about 375 KB per 17 x 63 ms
            // window): large frames spread over one window spend it; the copies over it take the hub, counted apart from a
            // hold; one-to-one packets still arrive in order. 80 bursts of 10 x about 1 KB, 12 ms apart (about 720 KB in
            // 0.96 s): one burst stays under the send list's half mark (64 of RoomMember's 128 raw entries, one copy per
            // other member), where RouteBroadcast keeps a frame whole (single_for_reserve).
            const auto kept_whole = engines[0]->Count().single_for_reserve;
            std::vector<decltype(engines[0]->Count())> senders_before;
            for (const auto& engine : engines) {
                senders_before.push_back(engine->Count());
            }
            // Every Stream envelope (class 4) an endpoint put on the wire for the helper: game copies and also the bare
            // acknowledgements, probes and announcements (pair_engine.cpp relay_stream_ack), which no sender counter
            // tells apart from direct ones but the helper forwards and charges like copies.
            const auto stream_envelopes = [&] {
                std::lock_guard lock{*blocked_mutex};
                return static_cast<std::uint64_t>(std::count_if(envelopes->begin(), envelopes->end(), [](const Envelope& e) {
                    return e.from != 2 && e.kind == 4;
                }));
            };
            const auto wire_before = stream_envelopes();
            const auto helper_before = engines[2]->Count();
            // Below the limit (everything before this load) the helper declined nothing.
            CHECK(helper_before.forward_stream_budget_dropped == 0);
            for (int k = 0; k < 80; ++k) {
                broadcast(10, 900, std::chrono::milliseconds(0));
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
            }
            CHECK(engines[0]->Count().single_for_reserve == kept_whole);
            CHECK(engines[0]->Count().stream_budget_hub > 0);
            CHECK(engines[0]->Count().stream_sent_relay > 0);
            send(0, 1, 3);
            send(1, 0, 3);
            in_order(0, 1);
            in_order(1, 0);
            // Above the limit the helper may decline copies the sender let through (core c2e2f57, relay.rs
            // Bytes::spend_shared: one 374,850 B window for both directions on the helper's own ticks, so it can see up
            // to twice one sender's allowance). Every Stream envelope that reached the helper (both directions: the
            // load, the one-to-one packets, and each end's bare acknowledgements and probes) is forwarded or counted as
            // a helper drop; none is lost uncounted, and none is dropped on a full send list. The senders' own game
            // copies are part of what the wire saw, never more.
            const auto offered = [&] { return stream_envelopes() - wire_before; };
            const auto copies = [&] {
                std::uint64_t sum = 0;
                for (std::size_t i = 0; i < engines.size(); ++i) {
                    if (i == 2) {
                        continue;
                    }
                    const auto c = engines[i]->Count();
                    sum += (c.stream_sent_relay - senders_before[i].stream_sent_relay) -
                           (c.stream_relay_refused - senders_before[i].stream_relay_refused);
                }
                return sum;
            };
            const auto handled = [&] {
                const auto h = engines[2]->Count();
                return (h.forward_stream - helper_before.forward_stream) +
                       (h.forward_stream_budget_dropped - helper_before.forward_stream_budget_dropped) +
                       (h.forward_stream_send_dropped - helper_before.forward_stream_send_dropped);
            };
            CHECK(WaitFor([&] { return handled() == offered(); }, std::chrono::seconds(5)));
            INFO("offered " << offered() << " (game copies " << copies() << ") handled " << handled() << " helper drops "
                            << engines[2]->Count().forward_stream_budget_dropped - helper_before.forward_stream_budget_dropped);
            CHECK(handled() == offered());
            CHECK(copies() <= offered());
            CHECK(engines[2]->Count().forward_stream_send_dropped == helper_before.forward_stream_send_dropped);
        }
        break;
    }
    case Case::Carry: {
        relayed();
        // What the pair sent before (some of it through the relay once it proved) is delivered and acknowledged first.
        in_order(0, 1); // waits for them, then 100 ms for the acknowledgements
        const auto before = std::array{engines[0]->Count(), engines[1]->Count()};
        // Paced, as game traffic is: the core retains at most 8 unacknowledged frames per pair (its direct window,
        // which relay_stage shares), and a ninth goes to the hub with the whole unacknowledged prefix, by design.
        for (int k = 0; k < 10; ++k) {
            send(0, 1, 1);
            send(1, 0, 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        in_order(0, 1);
        in_order(1, 0);
        for (std::size_t i = 0; i < 2; ++i) {
            const auto c = engines[i]->Count();
            CHECK(c.sent_relay >= before[i].sent_relay + 10);
            CHECK(c.sent_hub == before[i].sent_hub); // all of it through the relay, none on the hub
            CHECK(c.delivered_relay >= 10);
            CHECK(c.relay_rejected == c.relay_proof_rejected + c.relay_stream_rejected);
            // Ruling 1356: an announcement that arrives before this end proved is dropped by design, never one after.
            CHECK(c.relay_stream_rejected == before[i].relay_stream_rejected);
            CHECK(c.relay_lost == 0);
            CHECK(c.relay_rewound == 0);
            CHECK(c.refused == 0);
        }
        CHECK(engines[2]->Count().forwarded >= 20);
        CHECK(engines[2]->RelayingFor() == 2);
        CHECK(relay().stranded == 1); // nothing more of the pair on the hub: no new observation
        one_nonce();
        {
            std::lock_guard lock{*blocked_mutex};
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(std::any_of(envelopes->begin(), envelopes->end(), [i](const Envelope& e) { return e.from == i; }));
            }
        }
        // Keep the real forwarding tuple and grant nonce. Corrupt one forwarded proof and
        // one data envelope. Both failures must count, and neither may deliver anything.
        std::array<std::vector<std::uint8_t>, 2> bad;
        {
            std::lock_guard lock{*blocked_mutex};
            bad = {(*samples)[0], (*samples)[1]};
        }
        const auto clean = engines[0]->Count();
        for (auto& frame : bad) {
            REQUIRE(!frame.empty());
            frame.back() ^= 1;
            wire.Send(2, ends[0], std::move(frame));
        }
        REQUIRE(WaitFor([&] {
            const auto c = engines[0]->Count();
            return c.relay_proof_rejected > clean.relay_proof_rejected &&
                   c.relay_rejected - c.relay_proof_rejected > clean.relay_rejected - clean.relay_proof_rejected;
        }, std::chrono::seconds(3)));
        in_order(1, 0);
        break;
    }
    case Case::RelayLost: {
        relayed();
        send(0, 1, 3);
        send(1, 0, 3);
        in_order(0, 1);
        in_order(1, 0);
        // The relay's leg to guest 0 goes dead: what either end hands the relay now gets no acknowledgement, and after
        // the stall time it goes to the hub, in order, once.
        const auto rewound = std::array{engines[0]->Count().relay_rewound, engines[1]->Count().relay_rewound};
        block(0, 2, true);
        send(0, 1, 3);
        send(1, 0, 3);
        in_order(0, 1);
        in_order(1, 0);
        CHECK(engines[0]->Count().relay_rewound > rewound[0]);
        CHECK(engines[1]->Count().relay_rewound > rewound[1]);
        // Guest 0's own data on that leg makes the leg fall back: the route is lost at guest 0, and the pair is on the
        // hub alone from there.
        const auto falls = engines[0]->Count().fallbacks;
        // Lose a relay frame, exhaust the leg's direct window and send again immediately,
        // without waiting for the next idle pass to notice the lost leg.
        send(0, 1, 1);
        send(0, 2, 9);
        send(0, 1, 1);
        REQUIRE(WaitFor([&] { return engines[0]->Count().fallbacks > falls; }, std::chrono::seconds(3)));
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_lost == 1; }, std::chrono::seconds(3)));
        CHECK(logs[0].Traced("relay route lost: leg").has_value());
        const auto relayed_before = engines[0]->Count().sent_relay;
        const auto hub_before = engines[0]->Count().sent_hub;
        send(0, 1, 5);
        send(1, 0, 5);
        in_order(0, 1);
        in_order(1, 0);
        // R1004 B: the ninth of the nine sent at once on the dead leg went on its stream lane (or was dropped), not
        // through a window fallback; it may be lost, never twice.
        at_most_once(0, 2);
        CHECK(engines[0]->Count().sent_relay == relayed_before);
        CHECK(engines[0]->Count().sent_hub >= hub_before + 5);
        for (std::size_t i = 0; i < 2; ++i) {
            CHECK(engines[i]->Count().refused == 0);
        }
        break;
    }
    case Case::RelayOff: {
        relayed();
        send(0, 1, 3);
        in_order(0, 1);
        // The relay's player turns relaying Off: its forwarder stops at once (local Off), its intent changes the
        // room's consent, and the new snapshot ends both endpoints' routes. Data sent across it arrives once, in
        // order; afterwards it is on the hub.
        const auto intents = relay().intents;
        // Model a forwarded envelope still in RoomMember's raw queue when the player opts out.
        std::function<bool()> pending;
        {
            std::lock_guard lock{*guard_mutex};
            pending = *queued_guard;
        }
        REQUIRE(static_cast<bool>(pending));
        REQUIRE(pending());
        consent[2]->store(false);
        CHECK_FALSE(pending());
        send(0, 1, 3);
        send(1, 0, 3);
        REQUIRE(WaitFor([&] { return relay().intents == intents + 1; }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_lost == 1 && engines[1]->Count().relay_lost == 1; },
                        std::chrono::seconds(5)));
        CHECK(logs[0].Traced("relay route lost: consent").has_value());
        CHECK(engines[2]->RelayingFor() == 0);
        in_order(0, 1);
        in_order(1, 0);
        const auto relayed_before = std::array{engines[0]->Count().sent_relay, engines[1]->Count().sent_relay};
        const auto forwarded = engines[2]->Count().forwarded;
        send(0, 1, 5);
        send(1, 0, 5);
        in_order(0, 1);
        in_order(1, 0);
        CHECK(engines[0]->Count().sent_relay == relayed_before[0]);
        CHECK(engines[1]->Count().sent_relay == relayed_before[1]);
        CHECK(engines[2]->Count().forwarded == forwarded);
        break;
    }
    case Case::Stream: {
        // Numbered messages both ways every 15 ms across the fallback, the grant, the switch to the relay and the
        // relay's Off: each arrives once and in order, whichever carrier took it.
        const auto step = [&] {
            send(0, 1, 1);
            send(1, 0, 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        };
        const auto run_until = [&](const std::function<bool()>& done, std::chrono::seconds limit) {
            const auto until = std::chrono::steady_clock::now() + limit;
            while (!done() && std::chrono::steady_clock::now() < until) {
                step();
            }
            return done();
        };
        for (int i = 0; i < 10; ++i) {
            step();
        }
        warm(); // the legs 0-2 and 1-2 are evidence for the collection the stranding opens
        block(0, 1, true);
        REQUIRE(run_until([&] { return relay().stranded == 1; }, std::chrono::seconds(5)));
        const bool proved = run_until(
            [&] { return engines[0]->Count().relay_proved == 1 && engines[1]->Count().relay_proved == 1; },
            std::chrono::seconds(10));
        if (!proved) {
            UNSCOPED_INFO(summary() << "\n" << logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        }
        REQUIRE(proved);
        for (int i = 0; i < 30; ++i) {
            step();
        }
        CHECK(engines[0]->Count().sent_relay > 0);
        CHECK(engines[1]->Count().sent_relay > 0);
        consent[2]->store(false);
        REQUIRE(run_until(
            [&] { return engines[0]->Count().relay_lost == 1 && engines[1]->Count().relay_lost == 1; },
            std::chrono::seconds(5)));
        for (int i = 0; i < 30; ++i) {
            step();
        }
        // R1004 B: at 66 packets a second the window fills during the cut before the hold; those beyond it went on
        // the stream lane into the dead path (or were dropped). At most that many are missing, none twice.
        at_most_once(0, 1);
        at_most_once(1, 0);
        for (std::size_t i = 0; i < 2; ++i) {
            CHECK(engines[i]->Count().delivered_relay > 0);
            CHECK(engines[i]->Count().refused == 0);
        }
        break;
    }
    case Case::SecondPair: {
        // E-R5, the bound (core figures only): one forwarder per member holds one current grant, and the pool never
        // gives one relay a second pair while it holds one (relay_available; "One held allocation per relay"). With the
        // pair 0-1 on guest 2, a second stranded pair 0-3 has no candidate left: it stays on the hub, and guest 2
        // keeps forwarding the first pair only.
        const auto intents = relay().intents;
        join(3);
        REQUIRE(WaitFor([&] { return relay().intents > intents && snapshots_held(); }, std::chrono::seconds(10)));
        REQUIRE(WaitFor([&] { return engines[3]->Count().direct == 3; }, std::chrono::seconds(10)));
        fall(0, 1, 1);
        REQUIRE(collected(1, 4, 4));
        granted(1);
        CHECK(grants(3) == 0);
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_proved == 1 && engines[1]->Count().relay_proved == 1; },
                        std::chrono::seconds(10)));
        REQUIRE(engines[2]->Count().forward_grants == 1);
        fall(0, 3, 2);
        // Time for a collection and a selection to run (the hub may also keep the pair off its selection, as one of
        // its members is named by a grant): either way no second allocation.
        std::this_thread::sleep_for(std::chrono::seconds(2));
        CHECK(relay().allocations == 1);
        CHECK(relay().grants_sent == 3);
        CHECK(engines[2]->Count().forward_grants == 1);
        CHECK(engines[2]->Count().forward_ended == 0);
        CHECK(engines[2]->RelayingFor() == 2);
        CHECK(engines[0]->Count().relay_routes == 1);
        CHECK(engines[3]->Count().relay_routes == 0);
        // Both pairs' data still arrives once and in order: 0-1 by the relay, 0-3 on the hub.
        send(0, 1, 3);
        send(0, 3, 3);
        in_order(0, 1);
        in_order(0, 3);
        break;
    }
    case Case::ForwardBudget: {
        // E-R5, the budget: forwarded bytes spend the core forwarder's own window (FORWARD_LIMIT, 16 KiB over 17
        // ticks of 63 ms), apart from the members' own traffic and the room allowance. A burst fills it: the
        // forwarder holds what it queued and sends on once the window reopens; no grant ends for it.
        relayed();
        in_order(0, 1);
        in_order(1, 0);
        const auto send_bulk = [&](std::size_t from, std::size_t to) {
            Network::ProxyPacket packet{};
            packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
            packet.remote_endpoint = {Network::Domain::INET, guests[to]->GetFakeIpAddress(), 7001};
            packet.protocol = Network::Protocol::UDP;
            packet.broadcast = false;
            packet.data.assign(BulkSize, 0x5A);
            packet.data[0] = 0xB0;
            guests[from]->SendProxyPacket(packet);
        };
        constexpr std::size_t Burst = 60; // per direction, every 10 ms: far over the window
        constexpr std::uint64_t Window = 16 * 1024; // the core's FORWARD_LIMIT, as a test bound only
        constexpr std::uint64_t WindowMs = 17 * 63; // the core's TICKS * TICK_MS
        const auto before = engines[2]->Count();
        const auto started = std::chrono::steady_clock::now();
        for (std::size_t k = 0; k < Burst; ++k) {
            send_bulk(0, 1);
            send_bulk(1, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(WaitFor([&] { return inboxes[1].Bulk() == Burst && inboxes[0].Bulk() == Burst; },
                        std::chrono::seconds(15)));
        const auto elapsed = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
        const auto during = engines[2]->Count();
        INFO("forwarded=" << during.forwarded - before.forwarded << " bytes="
                          << during.forwarded_bytes - before.forwarded_bytes << " window_full="
                          << during.forward_window_full - before.forward_window_full << " ms=" << elapsed);
        CHECK(during.forward_window_full > before.forward_window_full);   // it stopped while the window was full
        CHECK(during.forwarded_bytes - before.forwarded_bytes <= (elapsed / WindowMs + 2) * Window);
        CHECK(during.forward_ended == before.forward_ended);               // no grant ends for a full window
        CHECK(engines[2]->RelayingFor() == 2);
        // Past a whole window it forwards again.
        std::this_thread::sleep_for(std::chrono::milliseconds(WindowMs + 300));
        const auto rested = engines[2]->Count();
        send(0, 1, 3);
        send(1, 0, 3);
        in_order(0, 1);
        in_order(1, 0);
        REQUIRE(WaitFor([&] { return engines[2]->Count().forwarded > rested.forwarded; }, std::chrono::seconds(5)));
        for (std::size_t i = 0; i < 2; ++i) {
            CHECK(engines[i]->Count().refused == 0);
        }
        break;
    }
    case Case::ForwardReplay: {
        // E-R5, replay: an envelope guest 0 sent through the relay, sent to it again, is refused by the core's replay
        // window and forwards nothing: guest 1 receives nothing more.
        relayed();
        send(0, 1, 3);
        in_order(0, 1);
        // The core marks a sequence seen only when its forwarder queues the envelope (RelayCarrier::receive commits
        // after has_space, relay.rs:392-411). One refused at intake, as the fourth data envelope of a burst in one
        // direction can be (MAX_DIRECTION less the control reserve, relay.rs:373-380), stays new to the window, and a
        // copy of it would be queued once. So the replayed envelope is one the forwarder queued: the only one guest 0
        // sends after the queue drained, with nothing refused and the same grant in between.
        REQUIRE(WaitFor(
            [&] {
                const auto relay_now = engines[2]->Count();
                // Stream frames (R34 announcements and ACKs) count in forwarded but never in forward_queued.
                return relay_now.forwarded - relay_now.forward_stream == relay_now.forward_queued;
            },
            std::chrono::seconds(5)));
        const auto drained = engines[2]->Count();
        {
            std::lock_guard lock{*blocked_mutex};
            (*samples)[2].clear();
        }
        send(0, 1, 1);
        in_order(0, 1);
        std::vector<std::uint8_t> replay;
        {
            std::lock_guard lock{*blocked_mutex};
            replay = (*samples)[2];
        }
        REQUIRE(!replay.empty());
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto relay_before = engines[2]->Count();
        REQUIRE(relay_before.forward_queued > drained.forward_queued);
        REQUIRE(relay_before.forward_refused == drained.forward_refused);
        REQUIRE(relay_before.forward_grants == drained.forward_grants);
        REQUIRE(relay_before.forward_ended == drained.forward_ended);
        const auto far_before = engines[1]->Count();
        wire.Send(0, ends[2], replay);
        wire.Send(0, ends[2], std::move(replay));
        REQUIRE(WaitFor([&] { return engines[2]->Count().forward_refused >= relay_before.forward_refused + 2; },
                        std::chrono::seconds(3)));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(engines[2]->Count().forward_queued == relay_before.forward_queued);
        CHECK(engines[1]->Count().delivered == far_before.delivered);
        CHECK(engines[1]->Count().refused == 0);
        CHECK(engines[2]->RelayingFor() == 2); // a refused envelope ends nothing
        // The pair carries on through the relay.
        send(0, 1, 3);
        in_order(0, 1);
        break;
    }
    case Case::ForwardLeave: {
        // E-R5, an endpoint leaves: the roster drops its pair, and the relay's forwarder ends with it.
        relayed();
        send(0, 1, 3);
        in_order(0, 1);
        REQUIRE(engines[2]->RelayingFor() == 2);
        guests[1]->Leave();
        REQUIRE(WaitFor([&] { return engines[2]->RelayingFor() == 0; }, std::chrono::seconds(5)));
        CHECK(engines[2]->Count().forward_ended == 1);
        CHECK((logs[2].Traced("relay forwarder ended why=roster").has_value() ||
               logs[2].Traced("relay forwarder ended why=member").has_value()));
        const auto forwarded = engines[2]->Count().forwarded;
        send(0, 2, 3);
        in_order(0, 2);
        CHECK(engines[2]->Count().forwarded == forwarded);
        break;
    }
    case Case::ForwardFreeze: {
        // E-R5, the planned hand-over: from its freeze on (the live cohort, EDMI 10) the relay forwards nothing and
        // its grant ends; nothing is forwarded across a hand-over.
        relayed();
        send(0, 1, 3);
        in_order(0, 1);
        REQUIRE(engines[2]->RelayingFor() == 2);
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == 3; }, std::chrono::seconds(10)));
        REQUIRE(hub->BeginHandOver(true));
        const bool ended = WaitFor([&] { return engines[2]->RelayingFor() == 0; }, std::chrono::seconds(10));
        if (!ended) {
            UNSCOPED_INFO("hub stage " << static_cast<int>(hub->HandOver()) << "\n" << logs[2].Dump());
        }
        REQUIRE(ended);
        CHECK((logs[2].Traced("relay forwarder ended why=fenced").has_value() ||
               logs[2].Traced("relay forwarder ended why=handover").has_value()));
        const auto forwarded = engines[2]->Count().forwarded;
        send(0, 1, 3);
        send(1, 0, 3);
        std::this_thread::sleep_for(std::chrono::seconds(1));
        CHECK(engines[2]->Count().forwarded == forwarded);
        hub->CancelHandOver(); // before Retire: the room carries on
        break;
    }
    case Case::ForwardWindowAcrossGrants: {
        // R892: the forwarder's byte ceiling holds across a grant replacement. The core keeps one byte window per
        // seat's forwarder (FORWARD_LIMIT, 16 KiB over 17 ticks of 63 ms); a grant that ends and a new grant on the
        // same seat inside one window share it. A burst fills the window, the relay's player revokes (Off) and
        // consents again at once, the pair, still sending, is granted the same relay afresh, and the burst goes on:
        // what the relay put on the wire in any window stays within the limit.
        relayed();
        in_order(0, 1);
        in_order(1, 0);
        const auto send_bulk = [&](std::size_t from, std::size_t to) {
            Network::ProxyPacket packet{};
            packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
            packet.remote_endpoint = {Network::Domain::INET, guests[to]->GetFakeIpAddress(), 7001};
            packet.protocol = Network::Protocol::UDP;
            packet.broadcast = false;
            packet.data.assign(BulkSize, 0x5A);
            packet.data[0] = 0xB0;
            guests[from]->SendProxyPacket(packet);
        };
        // Bulk both ways on the pair every 10 ms; every 100 ms one message each way on the relay's legs, so a new
        // collection finds them live.
        std::size_t steps = 0;
        const auto step = [&] {
            send_bulk(0, 1);
            send_bulk(1, 0);
            if (++steps % 10 == 0) {
                send(0, 2, 1);
                send(2, 0, 1);
                send(1, 2, 1);
                send(2, 1, 1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        };
        const auto run_until = [&](const std::function<bool()>& done, std::chrono::seconds limit) {
            const auto until = std::chrono::steady_clock::now() + limit;
            while (!done() && std::chrono::steady_clock::now() < until) {
                step();
            }
            return done();
        };
        constexpr std::size_t Window = 16 * 1024; // the core's FORWARD_LIMIT, as a test bound only
        // Any span this long meets at most 17 of the core's 63 ms ticks (with room for a pass's own time), and the
        // core admits a spend only while its last 17 ticks stay within the limit.
        constexpr auto Span = std::chrono::milliseconds(950);
        constexpr std::size_t SpendOverhead = 28; // the core counts each frame with 28 bytes of UDP/IP overhead
        // 1. The burst fills the window under the first grant.
        const auto full = engines[2]->Count().forward_window_full;
        REQUIRE(run_until([&] { return engines[2]->Count().forward_window_full > full; }, std::chrono::seconds(5)));
        // 2. Revoke: the forwarder stops at once on the local Off, and the room's consent changes.
        const auto intents = relay().intents;
        consent[2]->store(false);
        REQUIRE(run_until([&] { return engines[2]->RelayingFor() == 0 && relay().intents == intents + 1; },
                          std::chrono::seconds(5)));
        const auto revoked = std::chrono::steady_clock::now();
        // 3. On again at once: a new grant for the same pair on the same relay, and the burst goes on through it.
        consent[2]->store(true);
        const bool regranted = run_until(
            [&] { return engines[2]->Count().forward_grants == 2 && engines[2]->RelayingFor() == 2; },
            std::chrono::seconds(15));
        if (!regranted) {
            UNSCOPED_INFO(summary() << "\n" << logs[2].Dump());
        }
        REQUIRE(regranted);
        const auto refill = engines[2]->Count().forward_window_full;
        REQUIRE(run_until([&] { return engines[2]->Count().forward_window_full > refill; }, std::chrono::seconds(5)));
        for (int k = 0; k < 100; ++k) {
            step(); // a whole window more under the new grant
        }
        std::vector<std::pair<std::chrono::steady_clock::time_point, std::size_t>> out;
        {
            std::lock_guard lock{*blocked_mutex};
            out = *relay_out;
        }
        // The replacement is inside one window only if the new grant forwarded soon enough after the old one.
        std::optional<std::chrono::steady_clock::time_point> old_last;
        std::optional<std::chrono::steady_clock::time_point> new_first;
        for (const auto& [at, size] : out) {
            if (at <= revoked) {
                old_last = at;
            } else if (!new_first) {
                new_first = at;
            }
        }
        REQUIRE(old_last.has_value());
        REQUIRE(new_first.has_value());
        const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(*new_first - *old_last);
        INFO("replacement gap ms=" << gap.count() << " relayed datagrams=" << out.size());
        if (gap >= Span) {
            SKIP("the new grant forwarded only after a whole window: the replacement did not share one");
        }
        std::size_t worst = 0;
        std::size_t sum = 0;
        std::size_t first = 0;
        for (std::size_t last = 0; last < out.size(); ++last) {
            sum += out[last].second + SpendOverhead;
            while (out[last].first - out[first].first >= Span) {
                sum -= out[first].second + SpendOverhead;
                ++first;
            }
            worst = std::max(worst, sum);
        }
        INFO("most bytes in one window=" << worst);
        CHECK(worst <= Window);
        break;
    }
    case Case::NeverDirect:
    case Case::DirectBeatsProof:
    case Case::NeverDirectReturn:
    case Case::NeverDirectNoConsent: {
        // R835 (as SSC 14ead90): the pair 0-1 never proves direct. Its probes go unanswered, and at the
        // introduction's own deadline (the hub's 10 s lifetime, after which the core takes no first flight) both ends
        // give the direct route up with the ordinary fallback. The pairs that proved in time are never marked.
        using Clock = std::chrono::steady_clock;
        const auto ms = [](Clock::time_point from, Clock::time_point to) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
        };
        const bool fell_back = WaitFor(
            [&] {
                return logs[0].Traced("fallback never direct").has_value() ||
                       logs[1].Traced("fallback never direct").has_value();
            },
            std::chrono::seconds(15));
        if (!fell_back) {
            UNSCOPED_INFO(logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        }
        REQUIRE(fell_back);
        REQUIRE(WaitFor([&] { return engines[0]->Count().fallbacks == 1 && engines[1]->Count().fallbacks == 1; },
                        std::chrono::seconds(3)));
        auto fell = Clock::time_point::max();
        for (std::size_t i = 0; i < 2; ++i) {
            if (const auto at = logs[i].Traced("fallback never direct")) {
                fell = std::min(fell, *at);
            }
        }
        CHECK(ms(introducing, fell) >= 9900); // not before the deadline (1 ms clock rounding at most)
        CHECK(ms(introduced, fell) <= 12000); // the deadline plus the introduction's delivery and one idle pass
        CHECK(engines[0]->Count().proved == 1); // 0-2 only
        CHECK(engines[1]->Count().proved == 1); // 1-2 only
        CHECK(engines[2]->Count().proved == 2);
        CHECK(engines[2]->Count().fallbacks == 0);
        CHECK(!logs[2].Traced("pairs fallback ").has_value());
        if (which == Case::NeverDirectNoConsent) {
            // Every player Off (the default): the pair stays on the hub, its data arriving there once and in order,
            // and nothing is collected or granted.
            send(0, 1, 3);
            send(1, 0, 3);
            REQUIRE(WaitFor([&] { return relay().stranded == 1; }, std::chrono::seconds(5)));
            in_order(0, 1);
            in_order(1, 0);
            // Its ends keep trying the direct path on the core's recovery schedule, toward the introduction's
            // candidate (the other end; it has no proved endpoint): watch past the fast phase's fifth opening, 31 s
            // after the first poll. The bound, from the core's figures only: its 12-send fast budget, then at most 6
            // per rolling 60 s, never closer than the 200 ms worker spacing: at most 18 within this first minute.
            std::this_thread::sleep_until(fell + std::chrono::seconds(34));
            const auto c = relay();
            CHECK(c.intents == 0);
            CHECK(c.consents_sent == 0);
            CHECK(c.collections == 0);
            CHECK(c.asked == 0);
            CHECK(c.allocations == 0);
            CHECK(c.grants_sent == 0);
            for (std::size_t end = 0; end < 2; ++end) {
                INFO("end " << end);
                const auto e = engines[end]->Count();
                CHECK(e.relay_routes == 0);
                CHECK(e.sent_relay == 0);
                CHECK(e.recovered == 0);
                CHECK(e.fallbacks == 1);
                std::vector<Clock::time_point> at;
                {
                    std::lock_guard lock{*blocked_mutex};
                    for (const auto& opening : *openings) {
                        if (opening.flight.from == end) {
                            CHECK(opening.to == 1 - end);         // the introduction's candidate: the other end
                            CHECK(opening.flight.flight == 1);    // nothing is answered on a dead path
                            at.push_back(opening.flight.at);
                        }
                    }
                }
                CHECK(at.size() == e.recovery_sent);
                REQUIRE(at.size() >= 4); // openings 1, 3, 7 and 15 s after the first poll at least
                CHECK(at.size() <= 18);
                CHECK(ms(fell, at[0]) >= 900);
                CHECK(ms(fell, at[0]) <= 1600);
                CHECK(ms(at[0], at[1]) >= 1990);
                CHECK(ms(at[0], at[1]) <= 2400);
                CHECK(ms(at[1], at[2]) >= 3990);
                CHECK(ms(at[1], at[2]) <= 4500);
                for (std::size_t k = 1; k < at.size(); ++k) {
                    CHECK(ms(at[k - 1], at[k]) >= 180);
                }
            }
            for (std::size_t i = 0; i < 3; ++i) {
                CHECK(engines[i]->Count().relay_consents == 0);
                CHECK(engines[i]->Count().relay_answers == 0);
            }
            break;
        }
        // A consenting member (guest 2): the hub's observation strands the pair, it is collected and granted, and
        // its data goes by relay.
        strand(0, 1, 1);
        REQUIRE(collected(1, 3, 3));
        granted(1);
        CHECK(relay().proved >= 2); // 0-2 and 1-2, never 0-1
        REQUIRE(WaitFor([&] { return engines[0]->Count().relay_routes == 1 && engines[1]->Count().relay_routes == 1; },
                        std::chrono::seconds(5)));
        if (race) {
            REQUIRE(WaitFor([&] {
                std::lock_guard lock{*blocked_mutex};
                return !envelopes->empty();
            }, std::chrono::seconds(2)));
            block(0, 1, false);
            REQUIRE(WaitFor([&] {
                return engines[0]->Count().recovered == 1 && engines[1]->Count().recovered == 1;
            }, std::chrono::seconds(40)));
            released_once(); // the route never proved, and its grant does not outlive the return (E-R6)
            // Drain packets already submitted before cutover, then observe the raw
            // wire, not just the gameplay counters (proofs bypass those counters).
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            {
                std::lock_guard lock{*blocked_mutex};
                envelopes->clear();
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
            CHECK(engines[0]->Count().relay_proved == 0);
            CHECK(engines[1]->Count().relay_proved == 0);
            std::lock_guard lock{*blocked_mutex};
            CHECK(envelopes->empty());
            break;
        }
        const bool proved = WaitFor(
            [&] { return engines[0]->Count().relay_proved == 1 && engines[1]->Count().relay_proved == 1; },
            std::chrono::seconds(10));
        if (!proved) {
            UNSCOPED_INFO(summary() << "\n" << logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        }
        REQUIRE(proved);
        in_order(0, 1);
        in_order(1, 0);
        const auto relayed_before = std::array{engines[0]->Count().sent_relay, engines[1]->Count().sent_relay};
        send(0, 1, 3);
        send(1, 0, 3);
        in_order(0, 1);
        in_order(1, 0);
        CHECK(engines[0]->Count().sent_relay >= relayed_before[0] + 3);
        CHECK(engines[1]->Count().sent_relay >= relayed_before[1] + 3);
        CHECK(engines[2]->Count().forwarded >= 6);
        one_nonce();
        if (which == Case::NeverDirect) {
            break;
        }
        // The block lifts: the core's recovery, still opening toward the introduction's candidate, proves the path
        // and both cutovers return the pair to direct (by its fifth fast opening, 31 s after the first poll, at the
        // latest). Its data then goes direct and the relay carries none of it, and its grant is released (E-R6).
        // A returned pair is not marked again: it now has a proved endpoint.
        block(0, 1, false);
        const bool back = WaitFor([&] { return engines[0]->Count().recovered == 1 && engines[1]->Count().recovered == 1; },
                                  std::chrono::seconds(40));
        if (!back) {
            UNSCOPED_INFO(summary() << "\n" << logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        }
        REQUIRE(back);
        CHECK(logs[0].Traced("recovery returned to direct").has_value());
        released_once();
        in_order(0, 1);
        in_order(1, 0);
        const auto before = std::array{engines[0]->Count(), engines[1]->Count()};
        const auto forwarded = engines[2]->Count().forwarded;
        send(0, 1, 3);
        send(1, 0, 3);
        in_order(0, 1);
        in_order(1, 0);
        std::this_thread::sleep_for(std::chrono::seconds(1));
        for (std::size_t i = 0; i < 2; ++i) {
            INFO("end " << i);
            const auto c = engines[i]->Count();
            CHECK(c.sent_direct >= before[i].sent_direct + 3);
            CHECK(c.sent_relay == before[i].sent_relay);
            CHECK(c.sent_hub == before[i].sent_hub);
            CHECK(c.fallbacks == 1); // no ping-pong
            CHECK(c.recovered == 1);
            CHECK(c.refused == 0);
        }
        CHECK(engines[2]->Count().forwarded == forwarded);
        {
            std::lock_guard lock{*blocked_mutex};
            for (const auto& opening : *openings) {
                CHECK(opening.to == 1 - opening.flight.from); // only the pair 0-1 recovered
            }
        }
        // E-R6: the released slot is free for its endpoints and its relay. The pair falls again, is stranded anew, and
        // is granted again by the same relay (the core holds one allocation per relay; the hub keeps a pair whose
        // member a grant names off the hub's selection). Held, the old grant would block both.
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(!logs[i].Traced("relay release notice refused").has_value());
        }
        fall(0, 1, 2);
        REQUIRE(collected(2, 6, 6));
        granted(2);
        CHECK(relay().released + relay().releases_taken == 1);
        // E-R5: the relay's one forwarder took the second grant only once the first had ended (the core's one current
        // grant per forwarder; the pool's one allocation per relay).
        REQUIRE(WaitFor([&] { return engines[2]->Count().forward_grants == 2; }, std::chrono::seconds(5)));
        CHECK(engines[2]->Count().forward_ended == 1);
        CHECK(engines[2]->RelayingFor() == 2);
        CHECK(!logs[2].Traced("relay forwarder installed (replaced the current grant)").has_value());
        break;
    }
    }

    for (std::size_t i = 0; i < guests.size(); ++i) {
        if (which == Case::ForwardFreeze || which == Case::HandOverRelay || (which == Case::ForwardLeave && i == 1) ||
            (which == Case::VolunteerLeaves && i == 2 && RelayStreamAvailable())) {
            continue; // left on purpose, or in a cancelled hand-over
        }
        CHECK(Admitted(*guests[i]));
    }
    CHECK(guests.size() == count);
}
