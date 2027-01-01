// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// In-room latency-aware routing (0.3.2): guests over an in-memory wire that can delay or drop each direct leg. A
// match's game broadcasts run on every pair, so each member's route report v2 carries live leg timing; one pair is
// made slow and the coordinator's route step (the core's, from those reports) gives it a detour through a faster
// member: a room route, automatic, without consent. The delay lives in the test's wire only; the product has no
// fault or latency switch. Builds without the 0.3.2 core calls (EDEN_P2P_ROOM_ROUTING) skip.
//
// Every wait for the core's decision is generous: a detour needs three qualifying reports (2 s apart), and a pair
// switches its route at most once per 30 s (the core's constants, not ours).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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
#include <tuple>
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
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

/// Whether this generated case runs: every case, or with EDEN_ROUTES_CASE=<n> only case n (as printed in "case n"),
/// so that a runner can give each case its own process and one abort cannot hide the others.
template <typename E>
bool CaseWanted(E which) {
    const char* only = std::getenv("EDEN_ROUTES_CASE");
    return only == nullptr || *only == '\0' || std::atoi(only) == static_cast<int>(which);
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
    const auto until = Clock::now() + timeout;
    while (!done()) {
        if (Clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(10ms);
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

/// True when this build runs in-room routing (the 0.3.2 core calls; network_p2p's EDEN_P2P_ROOM_ROUTING, which the
/// test CMake list mirrors onto this target).
bool RoutingBuild() {
#ifdef EDEN_P2P_ROOM_ROUTING
    return HubAvailable() && PairsAvailable() && RelayIntentAvailable() && RelayStreamAvailable();
#else
    return false;
#endif
}

/// True when the creator also carries a detour's stream (R1234; network_p2p's EDEN_P2P_ROOM_CHAIR_STREAM, mirrored).
bool ChairBuild() {
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
    return RoutingBuild();
#else
    return false;
#endif
}

constexpr std::size_t ReportV1Size = 74;  ///< EDMI 15, route report v1 (R801).
constexpr std::size_t ReportV2Size = 108; ///< EDMI 15, route report v2 (EDEN_ROOM_M3B_ROUTE_REPORT_V2).

/// An older member in a routing build: one whose session does not offer room routing (handshake capability bit 2),
/// so its control is not routing-capable (SessionOptions::test_without_room_routing, with allow_loopback). Generic,
/// so that this source also builds on a base without the field; the cases that need it SUCCEED there.
template <typename Options = SessionOptions>
constexpr bool OldMemberHook() {
    return requires(Options options) { options.test_without_room_routing = true; };
}
template <typename Options>
void MakeOldMember(Options& options) {
    if constexpr (requires { options.test_without_room_routing = true; }) {
        options.test_without_room_routing = true;
    }
}
/// The creator still routes but is never an intermediary candidate (SessionOptions::test_creator_not_intermediary on
/// the host's options, with allow_loopback): the cases that expect a guest as the intermediary set it, so that the
/// creator's faster loopback legs cannot win the choice. Generic, so that this source builds on a base without it.
template <typename Options>
void KeepCreatorOut(Options& options) {
    if constexpr (requires { options.test_creator_not_intermediary = true; }) {
        options.test_creator_not_intermediary = true;
    }
}

constexpr const char* OldMemberNeeds =
    "built without SessionOptions::test_without_room_routing (an older, non-capable member in a routing build)";

/// The guests' pair datagrams between non-loopback test endpoints, carried in memory. A per-datagram policy drops
/// it or holds it for a delay (one way); delivery runs on the wire's own thread, in due order, as a socket's would.
class DelayWire {
public:
    struct Verdict {
        bool drop = false;
        std::chrono::milliseconds delay{0};
    };
    using Policy = std::function<Verdict(std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes)>;

    explicit DelayWire(std::vector<Endpoint> ends_) : ends{std::move(ends_)}, hooks(ends.size()) {
        pump = std::thread([this] { Run(); });
    }
    ~DelayWire() {
        {
            std::lock_guard lock{mutex};
            stop = true;
        }
        wake.notify_all();
        pump.join();
    }
    DelayWire(const DelayWire&) = delete;
    DelayWire& operator=(const DelayWire&) = delete;

    void Install(std::size_t end, Network::RawIntercept hook) {
        std::lock_guard lock{mutex};
        hooks[end] = std::move(hook);
    }
    void SetPolicy(Policy next) {
        std::lock_guard lock{mutex};
        policy = std::move(next);
    }
    /// The endpoint that end nd sends from and receives at, from now on (a socket bound after the wire started).
    void Rebind(std::size_t end, const Endpoint& at) {
        std::lock_guard lock{mutex};
        ends[end] = at;
    }
    void Send(std::size_t from, const Endpoint& to, std::vector<std::uint8_t> bytes) {
        {
            std::lock_guard lock{mutex};
            const auto it = std::find(ends.begin(), ends.end(), to);
            if (it == ends.end()) {
                return; // nobody listens there
            }
            const auto dest = static_cast<std::size_t>(it - ends.begin());
            Verdict verdict{};
            if (policy) {
                verdict = policy(from, dest, bytes);
            }
            if (verdict.drop) {
                return;
            }
            // Equal due times keep their send order (multimap inserts after equal keys).
            queue.emplace(Clock::now() + verdict.delay, InFlight{from, dest, std::move(bytes)});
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
            const auto due = queue.begin()->first;
            if (Clock::now() < due) {
                wake.wait_until(lock, due);
                continue;
            }
            InFlight item = std::move(queue.begin()->second);
            queue.erase(queue.begin());
            const auto hook = hooks[item.to];
            const auto from = ends[item.from];
            lock.unlock();
            if (hook) {
                const std::uint8_t* reply = nullptr;
                std::size_t reply_size = 0;
                (void)hook.on_datagram(hook.context.get(), from.ip, from.port, item.bytes.data(), item.bytes.size(),
                                       &reply, &reply_size);
            }
            lock.lock();
        }
    }

    std::vector<Endpoint> ends; ///< Guarded by mutex (Rebind).
    std::vector<Network::RawIntercept> hooks;
    Policy policy;
    std::multimap<Clock::time_point, InFlight> queue;
    bool stop = false;
    std::mutex mutex;
    std::condition_variable wake;
    std::thread pump;
};

/// Sees each control frame the engine handed to its member and the member took.
using ControlTap = std::function<void(std::span<const std::uint8_t> frame)>;

/// R1002: the member's hub route for an engine's addressed broadcast copies, where the Sink has one.
template <typename Sink, typename Member>
void BindRoomRoute(Sink& sink, const std::weak_ptr<Member>& weak) {
    if constexpr (requires { sink.room; }) {
        sink.room = [weak](std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
            auto m = weak.lock();
            return m && m->SendCodeRoomProxies(copies, reserve);
        };
    }
}

/// Sees the member each carried pair frame (`0x1b`) was addressed to (the hub's word for it, never an address).
using RelayTap = std::function<void(std::span<const std::uint8_t, 16> member)>;

/// AttachCodeRoomPairs, except that the pair datagrams travel on the wire as end `end`.
void AttachOverWire(const std::shared_ptr<Network::RoomMember>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                    const Endpoint& room, DelayWire& wire, std::size_t end, ControlTap tap, RelayTap relay_tap = {}) {
    std::weak_ptr<Network::RoomMember> weak = member;
    CodeRoomPairs::Sink sink;
    sink.relay = [weak, relay_tap](std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        if (relay_tap) {
            relay_tap(id);
        }
        auto m = weak.lock();
        return m && m->SendCodeRoomRelay(id, frame);
    };
    sink.datagram = [&wire, end](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()>,
                                 std::function<bool()> allow) {
        if (allow && !allow()) {
            return;
        }
        wire.Send(end, to, std::move(bytes));
    };
    // 0.3.2: the direct stream frames' timing note starts where the wire accepts the datagram (the socket's place).
    sink.datagram_sent = [&wire, end](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()>,
                                      std::function<bool()> allow, std::function<void()> sent) {
        if (allow && !allow()) {
            return;
        }
        wire.Send(end, to, std::move(bytes));
        if (sent) {
            sent();
        }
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
    BindRoomRoute(sink, weak);
    pairs->Bind(std::move(sink));
    member->SetNextCodeRoomHooks(
        [pairs](std::uint8_t type, std::span<const std::uint8_t> body) { pairs->OnFrame(type, body); },
        [pairs](std::span<const std::uint8_t> message) { return pairs->Route(message); }, pairs.get());
    auto hook = pairs->MakeIntercept(room);
    wire.Install(end, hook);
    // The real post-flush poll on the member loop; only the physical send is substituted.
    struct Link {
        Network::RawIntercept inner;
        DelayWire& wire;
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

/// One party's trace lines (counts and kinds only).
struct GuestLog {
    std::mutex mutex;
    std::vector<std::pair<std::string, Clock::time_point>> traces;

    void Add(const std::string& line) {
        std::lock_guard lock{mutex};
        traces.emplace_back(line, Clock::now());
    }
    bool Traced(const std::string& part) {
        return Count(part) != 0;
    }
    std::size_t Count(const std::string& part) {
        std::lock_guard lock{mutex};
        return static_cast<std::size_t>(std::count_if(traces.begin(), traces.end(), [&](const auto& t) {
            return t.first.find(part) != std::string::npos;
        }));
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

/// The route reports (EDMI 15) one guest's member took: length and time.
struct ControlLog {
    std::mutex mutex;
    std::vector<std::pair<std::size_t, Clock::time_point>> reports;

    void Add(std::span<const std::uint8_t> frame) {
        if (frame.size() < 6 || !IsKind(frame, "EDMI\x01") || frame[5] != 15) {
            return;
        }
        std::lock_guard lock{mutex};
        reports.emplace_back(frame.size(), Clock::now());
    }
    std::vector<std::pair<std::size_t, Clock::time_point>> Reports() {
        std::lock_guard lock{mutex};
        return reports;
    }
};

std::vector<std::uint8_t> Numbered(std::uint16_t n) {
    return {static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n), 0xD1};
}

/// Numbers below this are one-to-one room messages; from it on, game broadcasts.
constexpr std::uint16_t FirstBroadcast = 10000;

/// The numbered room messages one guest received (padding allowed), with each sender's room address.
struct Inbox {
    std::mutex mutex;
    std::vector<std::pair<std::array<std::uint8_t, 4>, std::uint16_t>> got;

    void Add(const Network::ProxyPacket& packet) {
        if (packet.data.size() < 3 || packet.data[2] != 0xD1) {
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
};

/// One-way delay of every guest leg (so that each leg has a nonzero smoothed round trip), and of a slow leg.
constexpr auto BaseDelay = 5ms;
constexpr auto SlowDelay = 80ms;
/// A detour: three qualifying reports after the delay shows in the samples. A return: the 30 s switch interval
/// after the detour, then three more. Generous bounds, not product figures.
constexpr auto DetourWithin = 45s;
constexpr auto ReturnWithin = 90s;

/// What the wire does to each guest leg, and what it saw.
struct Links {
    std::mutex mutex;
    std::map<std::pair<std::size_t, std::size_t>, std::chrono::milliseconds> delay; ///< One way; BaseDelay if absent.
    std::set<std::pair<std::size_t, std::size_t>> blocked;
    /// Guests whose relay envelopes (EDMR, either way) the wire drops: a dead intermediary whose own legs stay live.
    std::set<std::size_t> relay_cut;
    /// Relay envelopes (EDMR) per (from, to, class): 1 proof, 2 control, 3 data, 4 gameplay stream.
    std::map<std::tuple<std::size_t, std::size_t, std::uint8_t>, std::uint64_t> relayed;
    /// Direct stream-lane data frames (EDMT v2 kind 9, longer than a bare acknowledgement) per (from, to).
    std::map<std::pair<std::size_t, std::size_t>, std::uint64_t> streamed;
    /// The newest recovery datagram (EDMP v2) each end sent each other end, as sealed (seen before any drop).
    std::map<std::pair<std::size_t, std::size_t>, std::vector<std::uint8_t>> recovery_seen;
};

using ReceiveHandle = decltype(std::declval<Network::RoomMember&>().BindOnProxyPacketReceived({}));

/// A code room of `count` guests over the delay wire, every guest relaying Off unless a case turns one On.
/// A load over the sender's stream allowance at the helper limit (350,000 B/s each way, Ruling 1346; the core's window
/// is 17 x 63 ms, about 375 KB): 80 bursts of 10 frames of about 900 B, 12 ms apart (about 720 KB in 0.96 s).
/// One burst stays under the send list's half mark, where RouteBroadcast keeps a frame whole (single_for_reserve):
/// the mark is half of RoomMember's raw queue (64 of 128), tested at one copy per other member, so 10 frames to
/// three others take 30 entries.
constexpr int SpreadBursts = 80;
constexpr std::uint16_t SpreadEach = 10;
constexpr auto SpreadGap = std::chrono::milliseconds(12);
constexpr std::uint64_t AllowanceBurst = SpreadBursts * SpreadEach;

struct RoutingRoom {
    static constexpr std::size_t Most = 5;
    static constexpr std::size_t CreatorEnd = Most; ///< R1250 A: the creator's end of the wire (after the guests').

    /// 0.3.2: creator and guests offer member admission (capability bit 4); set before Open.
    bool admitting = false;

    explicit RoutingRoom(std::size_t count_, std::set<std::size_t> old_ = {}) : count{count_}, old{std::move(old_)} {
        for (auto& on : consent) {
            on = std::make_shared<std::atomic<bool>>(false);
        }
        for (auto& n : next_broadcast) {
            n = FirstBroadcast;
        }
        for (auto& p : paused) {
            p = false;
        }
        wire.SetPolicy([links = links](std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes) {
            std::lock_guard lock{links->mutex};
            if (IsKind(bytes, "EDMR\x01") && bytes.size() > 6) {
                ++links->relayed[{from, to, bytes[6]}];
            }
            if (IsKind(bytes, "EDMT\x02") && bytes.size() > 64 && bytes[5] == 9) {
                ++links->streamed[{from, to}];
            }
            if (IsKind(bytes, "EDMP\x02")) {
                links->recovery_seen[{from, to}].assign(bytes.begin(), bytes.end());
            }
            const auto key = std::pair{std::min(from, to), std::max(from, to)};
            DelayWire::Verdict verdict;
            verdict.drop = links->blocked.contains(key) ||
                           (IsKind(bytes, "EDMR\x01") &&
                            (links->relay_cut.contains(from) || links->relay_cut.contains(to)));
            const auto it = links->delay.find(key);
            verdict.delay = it == links->delay.end() ? std::chrono::milliseconds{BaseDelay} : it->second;
            return verdict;
        });
    }
    ~RoutingRoom() {
        StopGame();
        for (std::size_t i = 0; i < std::min(handles.size(), guests.size()); ++i) {
            guests[i]->Unbind(handles[i]);
        }
        for (auto& guest : guests) {
            guest->Leave();
        }
        if (hub) {
            hub->AttachCreatorMember({}, {}); // nothing reaches the creator's member from here on
        }
        if (creator_handle) {
            creator.Unbind(*creator_handle);
        }
        if (creator_joined) {
            creator.Leave();
        }
        if (created) {
            room.Destroy();
        }
    }
    RoutingRoom(const RoutingRoom&) = delete;
    RoutingRoom& operator=(const RoutingRoom&) = delete;

    /// R1250 A: the creator's end of the wire is the room's own address (what each guest's room connection names), and
    /// what arrives there goes to the creator's pair engine. The creator's member takes what the engine delivers.
    void AttachCreatorOverWire(std::uint16_t room_port) {
        wire.Rebind(CreatorEnd, Endpoint{0x7F000001u, room_port});
        Network::RawIntercept hook;
        hook.context = hub;
        hook.on_datagram = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                              std::size_t size, const std::uint8_t**, std::size_t*) noexcept {
            static_cast<CodeRoomHub*>(ctx)->CreatorDatagram(Endpoint{ip, port}, std::span<const std::uint8_t>{data, size});
            return true;
        };
        hook.on_idle = [](void*) noexcept {};
        wire.Install(CreatorEnd, std::move(hook));
        hub->AttachCreatorMember(
            [this](std::span<const std::uint8_t> message) { return creator.DeliverCodeRoomMessage(message); },
            [this](std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
                return creator.SendCodeRoomProxies(copies, reserve);
            });
        creator.SetCreatorRouter([weak = std::weak_ptr<CodeRoomHub>{hub}](std::span<const std::uint8_t> message) {
            const auto h = weak.lock();
            const auto engine = h ? h->CreatorEngine() : nullptr;
            if (!engine) {
                return false;
            }
            const bool routed = engine->Route(message);
            h->FlushCreatorDatagrams(); // as the product's router (AttachCreatorPairs)
            return routed;
        });
        creator_handle = creator.BindOnProxyPacketReceived(
            [this](const Network::ProxyPacket& packet) { creator_inbox.Add(packet); });
    }

    /// The room, its creator and every guest, each guest pair direct.
    void Open() {
        REQUIRE(network.ok);
        REQUIRE(!dht.address.empty());
        auto host_options = Offline(dht);
        host_options.member_admission = admitting; // 0.3.2: bit 4 everywhere (the blocked-pair marker needs it)
        host_options.test_pair_candidate = [by_port = by_port, by_port_mutex = by_port_mutex](const Endpoint& seen) {
            std::lock_guard lock{*by_port_mutex};
            const auto it = by_port->find(seen.port);
            return it == by_port->end() ? Endpoint{} : it->second;
        };
        host_options.trace = [this](const std::string& line) { hub_log.Add(line); };
        if (!creator_intermediary) {
            KeepCreatorOut(host_options);
        }
        if (old_host) {
            MakeOldMember(host_options);
        }
        if (creator_links) {
            // R1250 A: the creator's own pair datagrams travel on the wire as end CreatorEnd (test builds only).
            host_options.test_creator_datagram = [this](const Endpoint& to, std::vector<std::uint8_t> bytes) {
                {
                    std::lock_guard lock{creator_sent_mutex};
                    creator_sent_to.emplace(to.ip, to.port);
                }
                wire.Send(CreatorEnd, to, std::move(bytes));
            };
        } else {
            host_options.test_without_creator_links = true; // every case before creator links
        }
        host_options.test_route_trace = route_trace; // Ruling 1263 B
        Outcome host_done;
        host = Session::Host(host_options, nullptr, host_done.Fn());
        REQUIRE(host_done.future.wait_for(20s) == std::future_status::ready);
        auto [opened, host_failure] = host_done.future.get();
        REQUIRE(host_failure == Failure::None);
        REQUIRE(opened.has_value());
        hub = opened->hub;
        REQUIRE(hub != nullptr);
        REQUIRE(room.SetCodeRoomGate(hub));
        REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
        room.SetRawIntercept(hub->MakeIntercept());
        REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                            "Host", {}, {}, std::move(opened->socket)));
        created = true;
        const auto shared_hub = hub;
        if (creator_links && creator_attached) {
            AttachCreatorOverWire(opened->local_port);
        } else if (creator_links) {
            creator_handle = creator.BindOnProxyPacketReceived(
                [this](const Network::ProxyPacket& packet) { creator_inbox.Add(packet); });
        }
        creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password, "",
                     {}, [shared_hub](std::uint16_t port) { return shared_hub->BindCreator(port); });
        creator_joined = true;
        REQUIRE(WaitFor([&] { return Admitted(creator); }, 5s));
        REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, 20s));
        code = hub->Display().code;
        for (std::size_t i = 0; i < count; ++i) {
            Join(i);
        }
        // Each guest's pairs with the other guests, and with the creator when both offer creator links.
        const auto expected = [&](std::size_t i) {
            return static_cast<std::uint32_t>(
                count - 1 + (creator_links && creator_attached && !without_creator_links.contains(i) ? 1 : 0));
        };
        const bool direct = WaitFor(
            [&] {
                for (std::size_t i = 0; i < engines.size(); ++i) {
                    if (engines[i]->Count().direct != expected(i)) {
                        return false;
                    }
                }
                return true;
            },
            15s);
        INFO(Summary());
        REQUIRE(direct);
    }

    void Join(std::size_t i) {
        auto options = Offline(dht);
        options.member_admission = admitting;
        options.trace = [&log = logs[i]](const std::string& line) { log.Add(line); };
        if (old.contains(i)) {
            MakeOldMember(options);
        }
        if (without_creator_links.contains(i)) {
            options.test_without_creator_links = true; // a 0.3.1 build before creator links
        }
        Outcome done;
        sessions.push_back(Session::Join(code, options, nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(30s) == std::future_status::ready);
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
        guests.push_back(guest); // left by the destructor from here on, whatever follows
        AttachOverWire(guest, joined->pairs, joined->peer, wire, i,
                       [&control_log = sent[i]](std::span<const std::uint8_t> frame) { control_log.Add(frame); },
                       [this, i](std::span<const std::uint8_t, 16> member) {
                           std::lock_guard lock{carried_mutex};
                           carried_to[i].emplace();
                           std::copy(member.begin(), member.end(), carried_to[i]->begin());
                       });
        joined->pairs->SetRelayConsentSource([on = consent[i]] { return on->load(); });
        handles.push_back(guest->BindOnProxyPacketReceived(
            [&inbox = inboxes[i]](const Network::ProxyPacket& packet) { inbox.Add(packet); }));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, 10s));
        engines.push_back(joined->pairs);
    }

    CodeRoomHub::RelayCounts Relay() const {
        return hub->Relay();
    }
    CodeRoomPairs::Counters Count(std::size_t i) const {
        return engines[i]->Count();
    }

    void SetDelay(std::size_t a, std::size_t b, std::chrono::milliseconds one_way) {
        std::lock_guard lock{links->mutex};
        links->delay[{std::min(a, b), std::max(a, b)}] = one_way;
    }
    void CutRelay(std::size_t member, bool on) {
        std::lock_guard lock{links->mutex};
        if (on) {
            links->relay_cut.insert(member);
        } else {
            links->relay_cut.erase(member);
        }
    }
    void Block(std::size_t a, std::size_t b, bool on) {
        std::lock_guard lock{links->mutex};
        if (on) {
            links->blocked.insert({std::min(a, b), std::max(a, b)});
        } else {
            links->blocked.erase({std::min(a, b), std::max(a, b)});
        }
    }
    std::uint64_t Relayed(std::size_t from, std::size_t to, std::uint8_t kind) {
        std::lock_guard lock{links->mutex};
        const auto it = links->relayed.find({from, to, kind});
        return it == links->relayed.end() ? 0 : it->second;
    }
    std::uint64_t Streamed(std::size_t from, std::size_t to) {
        std::lock_guard lock{links->mutex};
        const auto it = links->streamed.find({from, to});
        return it == links->streamed.end() ? 0 : it->second;
    }

    /// The coordinator tells a consent snapshot only when an intent changes its pool's consent. Guest `i` turns
    /// relaying On and Off again, so every member holds the snapshot of a pool in which nobody consents.
    void TellSnapshot(std::size_t i) {
        const auto intents = Relay().intents;
        std::vector<std::uint32_t> held;
        for (const auto& engine : engines) {
            held.push_back(engine->Count().relay_consents);
        }
        const auto all_held = [&](std::uint32_t more) {
            for (std::size_t k = 0; k < engines.size(); ++k) {
                if (engines[k]->Count().relay_consents < held[k] + more) {
                    return false;
                }
            }
            return true;
        };
        consent[i]->store(true);
        REQUIRE(WaitFor([&] { return Relay().intents >= intents + 1 && all_held(1); }, 10s));
        consent[i]->store(false);
        REQUIRE(WaitFor([&] { return Relay().intents >= intents + 2 && all_held(2); }, 10s));
    }

    /// One game broadcast from guest `i` (its stream: one addressed copy per other member). Returns its number.
    std::uint16_t BroadcastOne(std::size_t i, std::size_t pad = 0) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[i]->GetFakeIpAddress(), 7000};
        auto all = guests[i]->GetFakeIpAddress();
        all[3] = 255;
        packet.remote_endpoint = {Network::Domain::INET, all, 7000};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        const std::uint16_t n = next_broadcast[i]++;
        packet.data = Numbered(n);
        packet.data.resize(packet.data.size() + pad, 0x5A);
        guests[i]->SendProxyPacket(packet);
        return n;
    }
    /// The creator's own match broadcast (R1250 A rooms only), numbered from 0x7400.
    void CreatorBroadcastOne() {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, creator.GetFakeIpAddress(), 7000};
        auto all = creator.GetFakeIpAddress();
        all[3] = 255;
        packet.remote_endpoint = {Network::Domain::INET, all, 7000};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        packet.data = Numbered(next_creator_broadcast++);
        creator.SendProxyPacket(packet);
    }
    /// A match: every guest not paused broadcasts once per 16 ms, so each pair's stream (and its live timing) runs.
    void StartGame() {
        game = std::thread([this] {
            while (!game_stop) {
                {
                    std::lock_guard lock{game_mutex};
                    for (std::size_t i = 0; i < guests.size(); ++i) {
                        if (!paused[i]) {
                            (void)BroadcastOne(i);
                        }
                    }
                    if (creator_links && !creator_paused) {
                        CreatorBroadcastOne(); // R1250 A: the creator plays too, so its own pairs carry and sample
                    }
                }
                std::this_thread::sleep_for(16ms);
            }
        });
    }
    /// Guest `i`'s match traffic stops (or resumes) after the pass in progress, so a case can count its own sends.
    void Pause(std::size_t i, bool on) {
        paused[i] = on;
        std::lock_guard lock{game_mutex};
    }
    void StopGame() {
        game_stop = true;
        if (game.joinable()) {
            game.join();
        }
    }
    /// Guest `i` leaves the room (its match traffic first).
    void Leave(std::size_t i) {
        Pause(i, true);
        guests[i]->Leave();
    }
    /// `n` broadcasts from guest `i` on the test thread (its match traffic paused), one per `spacing`: [first, last).
    std::pair<std::uint16_t, std::uint16_t> Broadcast(std::size_t i, std::uint16_t n, std::chrono::milliseconds spacing,
                                                      std::size_t pad = 0) {
        Pause(i, true);
        const std::uint16_t first = next_broadcast[i];
        for (std::uint16_t k = 0; k < n; ++k) {
            (void)BroadcastOne(i, pad);
            std::this_thread::sleep_for(spacing);
        }
        return {first, static_cast<std::uint16_t>(first + n)};
    }

    /// `bursts` bursts of `each` broadcasts of `pad` extra bytes from guest `i`, `gap` apart: a load spread over time.
    /// One burst stays under the send list's half mark (RouteBroadcast keeps a frame whole above it, single_for_reserve);
    /// the bursts together can run over the sender's stream allowance within one window.
    std::pair<std::uint16_t, std::uint16_t> SpreadBroadcast(std::size_t i, int bursts, std::uint16_t each,
                                                           std::chrono::milliseconds gap, std::size_t pad) {
        const auto first = Broadcast(i, each, 0ms, pad).first;
        for (int k = 1; k < bursts; ++k) {
            std::this_thread::sleep_for(gap);
            (void)Broadcast(i, each, 0ms, pad);
        }
        return {first, next_broadcast[i].load()};
    }

    /// Ruling 1356: a route opens a pass or two after both its ends proved (an end takes the far end's announcement
    /// only once its own end proved). Traffic both ways between `a` and `b` until each has received over its route,
    /// every warm-up message exactly once; `a` stays paused afterwards, `b` runs on.
    void OpenRoute(std::size_t a, std::size_t b) {
        const auto wa = Count(a).stream_received_relay;
        const auto wb = Count(b).stream_received_relay;
        bool open = false;
        const auto warm = Across(
            a, b, [&] { return Count(a).stream_received_relay > wa && Count(b).stream_received_relay > wb; }, 5s, 100ms,
            open);
        REQUIRE(open);
        Once(a, b, warm[0]);
        Once(b, a, warm[1]);
        OnceEach(a, b);
        OnceEach(b, a);
        Pause(b, false);
    }

    /// Guests `a` and `b` (match traffic paused) each send one broadcast and one one-to-one message to the other every
    /// 16 ms until `done` holds (at most `within`), then for `after` more: traffic straddling a route change. Returns
    /// each guest's broadcast range; false in `ok` when `done` never held.
    std::array<std::pair<std::uint16_t, std::uint16_t>, 2> Across(std::size_t a, std::size_t b,
                                                                   const std::function<bool()>& done,
                                                                   std::chrono::milliseconds within,
                                                                   std::chrono::milliseconds after, bool& ok) {
        Pause(a, true);
        Pause(b, true);
        const std::array first{next_broadcast[a].load(), next_broadcast[b].load()};
        const auto step = [&] {
            (void)BroadcastOne(a);
            (void)BroadcastOne(b);
            Send(a, b, 1);
            Send(b, a, 1);
            std::this_thread::sleep_for(16ms);
        };
        const auto deadline = Clock::now() + within;
        ok = false;
        while (Clock::now() < deadline) {
            step();
            if (done()) {
                ok = true;
                break;
            }
        }
        const auto end = Clock::now() + after;
        while (ok && Clock::now() < end) {
            step();
        }
        return {std::pair{first[0], next_broadcast[a].load()}, std::pair{first[1], next_broadcast[b].load()}};
    }

    /// `n` numbered one-to-one messages (reliable pair data) from `from` to `to`.
    void Send(std::size_t from, std::size_t to, std::uint16_t n) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[to]->GetFakeIpAddress(), 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        for (std::uint16_t k = 0; k < n; ++k) {
            numbered[{from, to}].push_back(next_unicast);
            packet.data = Numbered(next_unicast++);
            guests[from]->SendProxyPacket(packet);
        }
    }
    std::array<std::uint8_t, 4> Address(std::size_t i) {
        std::array<std::uint8_t, 4> sender{};
        const auto address = guests[i]->GetFakeIpAddress();
        std::copy(address.begin(), address.end(), sender.begin());
        return sender;
    }
    /// How many one-to-one messages `from` has sent to `to` so far (InOrder's `since`).
    std::size_t SentSoFar(std::size_t from, std::size_t to) {
        return numbered[{from, to}].size();
    }
    /// Every one-to-one message `from` sent to `to` arrived once and in order (a late duplicate gets 100 ms); with
    /// `since`, only those sent after the first `since` (earlier ones may have ridden a detour without order).
    void InOrder(std::size_t from, std::size_t to, std::size_t since = 0) {
        const auto sender = Address(from);
        const auto& all = numbered[{from, to}];
        const std::vector<std::uint16_t> want(all.begin() + static_cast<std::ptrdiff_t>(std::min(since, all.size())),
                                              all.end());
        const auto unicast = [&] {
            auto got = inboxes[to].From(sender);
            std::erase_if(got, [&](std::uint16_t n) {
                return n >= FirstBroadcast || std::find(want.begin(), want.end(), n) == want.end();
            });
            return got;
        };
        const bool arrived = WaitFor([&] { return unicast().size() >= want.size(); }, 10s);
        std::this_thread::sleep_for(100ms);
        INFO("from " << from << " to " << to << " sent " << want.size() << " received " << unicast().size());
        REQUIRE(arrived);
        CHECK(unicast() == want);
    }
    /// Every one-to-one message `from` sent to `to` arrived exactly once, in any order: on a detour they ride the
    /// pair's stream lane, which promises no order (R1248, as R1004 B).
    void OnceEach(std::size_t from, std::size_t to) {
        const auto sender = Address(from);
        const auto unicast = [&] {
            auto got = inboxes[to].From(sender);
            std::erase_if(got, [](std::uint16_t n) { return n >= FirstBroadcast; });
            std::sort(got.begin(), got.end());
            return got;
        };
        auto want = numbered[{from, to}];
        std::sort(want.begin(), want.end());
        const bool arrived = WaitFor([&] { return unicast().size() >= want.size(); }, 10s);
        std::this_thread::sleep_for(100ms);
        INFO("from " << from << " to " << to << " sent " << want.size() << " received " << unicast().size());
        REQUIRE(arrived);
        CHECK(unicast() == want);
    }
    /// Each broadcast of [first, last) from `from` reached `to` exactly once (`all`), or at most once.
    void Once(std::size_t from, std::size_t to, std::pair<std::uint16_t, std::uint16_t> range, bool all = true) {
        const auto sender = Address(from);
        const auto [first, last] = range;
        const auto in_range = [&] {
            auto got = inboxes[to].From(sender);
            std::erase_if(got, [&](std::uint16_t n) { return n < first || n >= last; });
            return got;
        };
        if (all) {
            INFO("from " << from << " to " << to);
            REQUIRE(WaitFor([&] { return in_range().size() >= static_cast<std::size_t>(last - first); }, 5s));
        }
        std::this_thread::sleep_for(100ms);
        const auto got = in_range();
        for (std::uint16_t n = first; n < last; ++n) {
            const auto seen = std::count(got.begin(), got.end(), n);
            INFO("from " << from << " to " << to << " frame " << n);
            CHECK(seen <= 1);
            if (all) {
                CHECK(seen == 1);
            }
        }
    }

    /// Room routes allocated by the route step so far: at least `grants`, each told to both endpoints and the member.
    bool Granted(std::uint64_t grants, std::chrono::milliseconds within = DetourWithin) {
        const bool done = WaitFor(
            [&] {
                const auto c = Relay();
                return c.allocations >= grants && c.grants_sent >= 3 * grants;
            },
            within);
        if (!done) {
            UNSCOPED_INFO(Summary() << "\n-- hub\n" << hub_log.Dump());
        }
        return done;
    }

    /// Counts only (never an ID or address), for a failure's message.
    std::string Summary() {
        const auto c = Relay();
        std::string text = "allocations=" + std::to_string(c.allocations) +
                           " grants_sent=" + std::to_string(c.grants_sent) + " released=" + std::to_string(c.released) +
                           " release_due=" + std::to_string(c.release_due) +
                           " notices=" + std::to_string(c.release_notices) + " taken=" + std::to_string(c.releases_taken) +
                           " reports=" + std::to_string(c.reports) + " refused=" + std::to_string(c.reports_refused) +
                           " stranded=" + std::to_string(c.stranded) + " collections=" + std::to_string(c.collections);
        for (std::size_t i = 0; i < engines.size(); ++i) {
            const auto g = engines[i]->Count();
            text += "\n g" + std::to_string(i) + " direct=" + std::to_string(g.direct) +
                    " fallbacks=" + std::to_string(g.fallbacks) + " reports=" + std::to_string(g.route_reports) +
                    " grants=" + std::to_string(g.relay_grants) + " routes=" + std::to_string(g.relay_routes) +
                    " proved=" + std::to_string(g.relay_proved) + " lost=" + std::to_string(g.relay_lost) +
                    " notices=" + std::to_string(g.relay_notices) + " fwd_grants=" + std::to_string(g.forward_grants) +
                    " fwd_ended=" + std::to_string(g.forward_ended) +
                    " relaying=" + std::to_string(engines[i]->RelayingFor()) +
                    " stream_relay=" + std::to_string(g.stream_sent_relay);
            // 0.3.2 route timing: whether this member's live sample advanced and why a report was or was not sealed.
            if constexpr (requires { g.route_notes; }) {
                text += "\n    timing notes=" + std::to_string(g.route_notes) +
                        " notes_refused=" + std::to_string(g.route_notes_refused) +
                        " sampled_at=" + std::to_string(g.route_sampled_at) +
                        " sampled_moved_at=" + std::to_string(g.route_sampled_moved) +
                        " report_skips=" + std::to_string(g.route_report_skips) +
                        " unsampled=" + std::to_string(g.route_unsampled);
            }
        }
        return text;
    }

    const std::size_t count;
    const std::set<std::size_t> old;
    /// Set before Open() where the creator may be the intermediary (the chair cases); otherwise it is kept out.
    bool creator_intermediary = false;
    /// Set before Open(): the creator's hub is an older host that does not offer in-room routing.
    bool old_host = false;
    NetworkScope network;
    LocalDht dht;
    const std::vector<Endpoint> ends{{0x0A4D0001u, 41001},
                                     {0x0A4D0002u, 41002},
                                     {0x0A4D0003u, 41003},
                                     {0x0A4D0004u, 41004},
                                     {0x0A4D0005u, 41005},
                                     {0x0A4D00FFu, 41255}}; ///< [CreatorEnd]: rebound to the room's address
    /// R1250 A: set before Open(): the creator plays as a pair member (creator links) over the wire as end CreatorEnd,
    /// at the room's own address. False: the creator's hub offers no creator links (every case before them).
    bool creator_links = false;
    bool route_trace = false; ///< Set before Open(): the hub traces its route steps (Ruling 1263 B).
    /// Set before Open(): false = a host whose creator member never attaches to its pair engine (a tool or frontend
    /// without AttachCreatorPairs).
    bool creator_attached = true;
    std::atomic<bool> creator_paused{false}; ///< R1250 A: the creator's own match traffic stops (StartGame).
    std::uint16_t next_creator_broadcast = 0x7400;
    std::set<std::size_t> without_creator_links; ///< Set before Open(): guests that do not offer creator links.
    Inbox creator_inbox;  ///< What the creator's member received from the guests.
    std::optional<ReceiveHandle> creator_handle;
    std::mutex creator_sent_mutex;
    std::set<std::pair<std::uint32_t, std::uint16_t>> creator_sent_to; ///< Every address the creator's pairs sent to.
    std::shared_ptr<Links> links = std::make_shared<Links>();
    std::array<GuestLog, Most> logs;
    GuestLog hub_log;
    std::array<ControlLog, Most> sent;
    std::array<Inbox, Most> inboxes;
    std::array<std::shared_ptr<std::atomic<bool>>, Most> consent;
    std::shared_ptr<std::map<std::uint16_t, Endpoint>> by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    std::shared_ptr<std::mutex> by_port_mutex = std::make_shared<std::mutex>();
    std::unique_ptr<Session> host;
    std::shared_ptr<CodeRoomHub> hub;
    Network::Room room;
    Network::RoomMember creator;
    bool created = false;
    bool creator_joined = false;
    std::string code;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<ReceiveHandle> handles;
    std::map<std::pair<std::size_t, std::size_t>, std::vector<std::uint16_t>> numbered; ///< Sent, per direction.
    std::uint16_t next_unicast = 0;
    std::array<std::atomic<std::uint16_t>, Most> next_broadcast;
    std::array<std::atomic<bool>, Most> paused;
    std::mutex game_mutex;
    std::atomic<bool> game_stop{false};
    std::thread game;
    std::mutex carried_mutex;
    /// Per guest, the member its last carried pair frame was addressed to (with two guests: the other one).
    std::array<std::optional<std::array<std::uint8_t, 16>>, Most> carried_to;
    /// Declared last, so destroyed first: its intercepts may hold the last reference to an engine, whose destructor
    /// still traces into `logs` and whose callbacks reach `sent` and `carried_to`; all of those must outlive it.
    DelayWire wire{ends};
};

} // namespace

// --- 0. The handshake: the hub offers in-room routing as every guest does ---------------------------------------
//
// Capability bit 2 is agreed by AND in the join handshake, so the creator's hub must offer it as well (hub.cpp opens
// its host through RoomAbi::OfferRoomRouting, as room_v3.cpp opens a guest). Read from both ends after real joins:
// the hub's seats and each guest's own control. An older host (test_without_room_routing on the creator) agrees
// with nobody, even though every guest offers it.

TEST_CASE("Hub: the creator's hub and joined guests agree in-room routing; an older host agrees with nobody (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { Current, OlderHost };
    const Case which = GENERATE(Case::Current, Case::OlderHost);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }
    if (which == Case::OlderHost && !OldMemberHook()) {
        SUCCEED(OldMemberNeeds);
        return;
    }

    RoutingRoom r{2};
    r.old_host = which == Case::OlderHost;
    r.Open();
    const bool current = which == Case::Current;
    const std::uint64_t seats = current ? 2 : 0; // the guests' seats on the hub (the creator holds none)
    const std::uint32_t own = current ? 1 : 0;   // each guest's own control
    // Both guests are seated with a control on the hub; the hub's count follows on its next pass.
    const bool settled = WaitFor(
        [&] {
            return r.Relay().routing_capable == seats && r.Count(0).room_routing == own &&
                   r.Count(1).room_routing == own;
        },
        5s);
    INFO(r.Summary() << "\nrouting_capable=" << r.Relay().routing_capable << " g0=" << r.Count(0).room_routing
                     << " g1=" << r.Count(1).room_routing << "\n-- hub\n"
                     << r.hub_log.Dump());
    CHECK(settled);
    CHECK(r.Relay().routing_capable == seats);
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK(r.Count(i).room_routing == own);
    }
    CHECK(r.hub_log.Traced("room routing not offered") == !current);
}

// --- 1. The coordinator's route step ------------------------------------------------------------------------------
//
// Three guests, guest 0-1 slow (80 ms each way), every other leg 5 ms: the core's step asks for a detour of 0-1
// through guest 2, which the hub allocates as a room route (RelayGrant::room_route) and distributes like any grant.
// Nobody consents. RETURN_DIRECT releases it with notices once the pair is fast again; a party leaving its seat ends
// it; a direct pair's room route is never released as "no longer stranded".

TEST_CASE("Hub: the route step gives a slow direct pair a room route through a faster member (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { Detour, ReturnDirect, RelayLeaves, EndpointLeaves, NobodyEverConsents };
    const Case which =
        GENERATE(Case::Detour, Case::ReturnDirect, Case::RelayLeaves, Case::EndpointLeaves, Case::NobodyEverConsents);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }

    RoutingRoom r{3};
    r.Open();
    if (which != Case::NobodyEverConsents) {
        // A snapshot of a pool in which nobody consents: relaying is Off on every guest from here on.
        r.TellSnapshot(0);
    }
    r.StartGame();
    r.SetDelay(0, 1, SlowDelay);

    INFO(r.Summary());
    REQUIRE(r.Granted(1));
    CHECK(r.hub_log.Traced("room route: detour allocated"));
    // Material to both endpoints and the member, and each installs its part: a room route at the endpoints, a room
    // grant on the member's own forwarder (its volunteer setting is Off).
    REQUIRE(WaitFor(
        [&] {
            return r.Count(0).relay_routes == 1 && r.Count(1).relay_routes == 1 && r.Count(2).forward_grants == 1;
        },
        10s));
    CHECK(r.logs[0].Traced("relay route installed (room route)"));
    CHECK(r.logs[1].Traced("relay route installed (room route)"));
    CHECK(r.logs[2].Traced("room route forwarder installed grants=1"));
    CHECK(r.Count(2).relay_routes == 0); // the member is no endpoint of it
    CHECK(r.engines[2]->RelayingFor() == 2);
    // No consent machinery took part: nothing stranded, nothing collected, nothing kept on the hub.
    CHECK(r.Relay().stranded == 0);
    CHECK(r.Relay().collections == 0);
    CHECK(r.Relay().kept_on_hub == 0);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(r.Count(i).relay_answers == 0);
        CHECK(r.Count(i).fallbacks == 0); // the pair stays direct beneath its detour
    }
    REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));
    // NEEDS: a hub counter of declined room-route requests (eden_room_m3b_relay_allocate_room_route refusing the
    // step's request). The core revalidates the request against the same evidence in the same pass, so a decline
    // cannot be provoked over the wire; "ends the pass without a second ask" is pinned only as: one allocation for
    // the pair, and no decline trace repeated within one pass.
    CHECK(r.hub_log.Count("room route: request not allocated") <= r.hub_log.Count("room route: detour allocated"));

    switch (which) {
    case Case::Detour:
    case Case::NobodyEverConsents: {
        // The route stays while the pair is direct and still slow: never released as "no longer stranded" (the pair
        // never was), never released by an endpoint as direct both ways, and never asked for twice.
        std::this_thread::sleep_for(5s);
        const auto c = r.Relay();
        CHECK(c.allocations == 1);
        CHECK(c.released == 0);
        CHECK(c.release_due == 0);
        CHECK(c.releases_taken == 0);
        CHECK_FALSE(r.hub_log.Traced("pair no longer stranded"));
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(r.Count(i).relay_released == 0);
            CHECK(r.Count(i).relay_lost == 0);
        }
        CHECK(r.engines[2]->RelayingFor() == 2);
        break;
    }
    case Case::ReturnDirect: {
        // The pair is fast again: the step returns it (RETURN_DIRECT, after the core's switch interval) and the hub
        // releases the room route with one notice per participant. Each ends its part on the notice.
        const auto before = r.Relay();
        r.SetDelay(0, 1, BaseDelay);
        const bool returned = WaitFor([&] { return r.Relay().released == before.released + 1; }, ReturnWithin);
        if (!returned) {
            UNSCOPED_INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
        }
        REQUIRE(returned);
        CHECK(r.hub_log.Traced("relay grant released: room route: direct again"));
        CHECK(r.Relay().release_notices - before.release_notices == 3);
        CHECK(r.Relay().releases_taken == before.releases_taken); // the hub released it, no endpoint did
        CHECK(r.Relay().release_due == before.release_due);
        REQUIRE(WaitFor(
            [&] {
                return r.Count(0).relay_notices >= 1 && r.Count(1).relay_notices >= 1 &&
                       r.engines[2]->RelayingFor() == 0;
            },
            10s));
        // The stream resumes on the direct lane at the notice. Updated on purpose for R1250 B: a healthy return was
        // counted as a lost route (relay_lost 1, forwarder why=released); with the drain it is a return (relay_lost 0,
        // relay_returned 1 once the drain ended, forwarder why=returned). Built without the drain, as before.
#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
        CHECK(WaitFor([&] { return r.Count(0).relay_returned == 1 && r.Count(1).relay_returned == 1; }, 5s));
        CHECK(r.Count(0).relay_lost == 0);
        CHECK(r.Count(1).relay_lost == 0);
        CHECK(r.logs[0].Traced("relay route returned: stream back on the direct lane"));
        CHECK(r.Count(2).forward_ended == 1);
        CHECK(r.logs[2].Traced("room route forwarder ended why=returned"));
#else
        CHECK(r.Count(0).relay_lost == 1);
        CHECK(r.Count(1).relay_lost == 1);
        CHECK(r.logs[0].Traced("stream back on the direct lane"));
        CHECK(r.Count(2).forward_ended == 1);
        CHECK(r.logs[2].Traced("room route forwarder ended why=released"));
#endif
        CHECK(r.Relay().allocations == 1);
        // R1248: after the return, one-to-one packets are on the reliable direct lane again, once and in order.
        const auto c0 = r.Count(0);
        const auto since = r.SentSoFar(0, 1);
        r.Send(0, 1, 5);
        r.InOrder(0, 1, since);
        CHECK(r.Count(0).sent_direct - c0.sent_direct == 5);
        CHECK(r.Count(0).unicast_detoured == c0.unicast_detoured);
        break;
    }
    case Case::RelayLeaves:
    case Case::EndpointLeaves: {
        // A party leaves its seat: the room route ends at once. The hub releases it as "party left" on its next pass,
        // unless the new roster's pool came first (its grants go with the old pool); never as "no longer stranded".
        const auto before = r.Relay();
        const auto stays = which == Case::RelayLeaves ? std::size_t{0} : std::size_t{2};
        const auto before_stays = r.Count(stays);
        r.Leave(which == Case::RelayLeaves ? 2 : 1);
        if (which == Case::RelayLeaves) {
            REQUIRE(WaitFor([&] { return r.Count(0).relay_lost == 1 && r.Count(1).relay_lost == 1; }, 10s));
        } else {
            REQUIRE(WaitFor(
                [&] {
                    return r.Count(0).relay_lost == 1 && r.Count(2).forward_ended == before_stays.forward_ended + 1 &&
                           r.engines[2]->RelayingFor() == 0;
                },
                10s));
        }
        REQUIRE(WaitFor(
            [&] {
                return r.Relay().release_due > before.release_due ||
                       r.hub_log.Traced("relay grants left with the old roster");
            },
            10s));
        if (r.Relay().release_due > before.release_due) {
            CHECK(r.hub_log.Traced("relay grant released: room route party left"));
        }
        CHECK_FALSE(r.hub_log.Traced("pair no longer stranded"));
        CHECK_FALSE(r.hub_log.Traced("room route: direct again"));
        break;
    }
    }
}

// --- 2. Route report v2 -------------------------------------------------------------------------------------------
//
// A routing-capable control queues route report v2 (108 bytes, live leg timing) in place of v1, at the core's
// interval, and the coordinator takes it. An older member's control is not capable and still sends v1.

TEST_CASE("Hub: a routing-capable member reports v2 with live legs; an older member still reports v1 (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { Capable, Old };
    const Case which = GENERATE(Case::Capable, Case::Old);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }
    if (which == Case::Old && !OldMemberHook()) {
        SUCCEED(OldMemberNeeds);
        return;
    }
    const std::set<std::size_t> old = which == Case::Old ? std::set<std::size_t>{1} : std::set<std::size_t>{};

    RoutingRoom r{3, old};
    r.Open();
    r.TellSnapshot(0);
    r.StartGame(); // live gameplay ACKs on every leg: the samples the v2 rows carry
    std::this_thread::sleep_for(7s);
    INFO(r.Summary());

    std::size_t total = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        INFO("guest " << i);
        const auto reports = r.sent[i].Reports();
        const auto size = old.contains(i) ? ReportV1Size : ReportV2Size;
        CHECK(reports.size() >= 2); // each holds the snapshot, so each reports, at least 2 s apart
        CHECK(reports.size() == r.Count(i).route_reports);
        for (std::size_t k = 0; k < reports.size(); ++k) {
            CHECK(reports[k].first == size); // never the other version
            if (k > 0) {
                CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(reports[k].second -
                                                                            reports[k - 1].second)
                          .count() >= 1990);
            }
        }
        total += reports.size();
    }
    // The coordinator takes both versions beside each other: every frame is counted once. A row that reaches it less
    // than 2 s after the same member's previous one counts as refused but is held and taken when its slot opens (the
    // core's store_route_row, pending_report_v2), so how many are refused depends on timing and is not checked.
    // What cannot depend on timing: each member's first report has no predecessor, so each member has at least one
    // taken; the version of every frame is checked above (v1 only from the older member).
    REQUIRE(WaitFor([&] { return r.Relay().reports + r.Relay().reports_refused == total; }, 5s));
    CHECK(r.Relay().reports >= 3);
    // NEEDS: an observable of the leg samples a v2 report carried (for instance a per-engine count of the roster
    // places sampled in the last report, or the core's admitted row). Live legs are pinned indirectly: a slow leg is
    // seen by the core only through these samples, and test 1 shows it detoured.
    if (which == Case::Capable) {
        r.SetDelay(0, 1, SlowDelay);
        REQUIRE(r.Granted(1));
    } else {
        // The old member's pairs keep today's rules: 0-1 involves it, so a slow 0-1 is not detoured.
        r.SetDelay(0, 1, SlowDelay);
        std::this_thread::sleep_for(15s);
        CHECK(r.Relay().allocations == 0);
        CHECK(r.Count(1).relay_routes == 0);
    }
}
// --- 3. The room-grant forwarder (this member as the intermediary) ------------------------------------------------
//
// Four guests: 0-1 and 0-3 slow, every other leg fast. Only guest 2 offers a faster way for either pair, so the
// route step gives both room routes through it: guest 2 holds two room grants on its own forwarder (relaying Off),
// guest 0 is an endpoint of both.

namespace {

/// Two room routes through guest 2, for 0-1 and 0-3, installed and proved at every party.
void TwoRoutesThroughTwo(RoutingRoom& r) {
    r.SetDelay(0, 1, SlowDelay);
    r.SetDelay(0, 3, SlowDelay);
    INFO(r.Summary());
    REQUIRE(r.Granted(2));
    const bool installed = WaitFor(
        [&] {
            return r.Count(0).relay_routes == 2 && r.Count(1).relay_routes == 1 && r.Count(3).relay_routes == 1 &&
                   r.Count(2).forward_grants == 2;
        },
        10s);
    if (!installed) {
        UNSCOPED_INFO(r.Summary());
    }
    REQUIRE(installed);
    const bool proved = WaitFor(
        [&] { return r.Count(0).relay_proved == 2 && r.Count(1).relay_proved == 1 && r.Count(3).relay_proved == 1; },
        10s);
    if (!proved) {
        UNSCOPED_INFO(r.Summary() << "\n-- guest 0\n" << r.logs[0].Dump() << "-- guest 2\n" << r.logs[2].Dump());
    }
    REQUIRE(proved);
    CHECK(r.Relay().allocations == 2);
    CHECK(r.Count(2).relay_routes == 0);
    CHECK(r.Count(2).relay_consents >= 2); // it holds the snapshot, but its own setting stayed Off throughout
}

} // namespace

TEST_CASE("Hub: a member named the intermediary of two room grants forwards both on its own forwarder (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{4};
    r.Open();
    r.TellSnapshot(0); // guest 2 never turns relaying On: room grants do not depend on the volunteer setting
    r.StartGame();
    TwoRoutesThroughTwo(r);
    INFO(r.Summary());
    CHECK(r.engines[2]->RelayingFor() == 3); // guests 0, 1 and 3: the two grants share guest 0
    CHECK(r.logs[2].Traced("room route forwarder installed grants=2"));
    CHECK_FALSE(r.logs[2].Traced("relay forwarder installed")); // the volunteer forwarder took no part

    // Both grants carry, each with its own two legs: guest 0's copies reach 1 and 3 through guest 2, and guests 1
    // and 3's copies reach guest 0 through it (their match traffic keeps running).
    const std::array before{r.Relayed(2, 1, 4), r.Relayed(2, 3, 4), r.Relayed(2, 0, 4)};
    const auto forwarded = r.Count(2).forwarded;
    const auto range = r.Broadcast(0, 20, 16ms);
    r.Once(0, 1, range);
    r.Once(0, 3, range);
    CHECK(r.Relayed(2, 1, 4) - before[0] >= 20);
    CHECK(r.Relayed(2, 3, 4) - before[1] >= 20);
    REQUIRE(WaitFor([&] { return r.Relayed(2, 0, 4) - before[2] >= 20; }, 5s));
    CHECK(r.Count(2).forwarded - forwarded >= 60);

    // Its own gameplay first: guest 2's own broadcasts go direct to each member, once each, and none of its pairs
    // falls back or stalls while it forwards for two grants.
    r.Pause(2, true);
    const auto own_before = r.Count(2);
    const auto own = r.Broadcast(2, 20, 16ms);
    for (const std::size_t to : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) {
        r.Once(2, to, own);
    }
    const auto own_after = r.Count(2);
    CHECK(own_after.stream_sent - own_before.stream_sent == 60);
    CHECK(own_after.stream_sent_relay == own_before.stream_sent_relay);
    CHECK(own_after.fallbacks == 0);
    CHECK(own_after.stream_stalls == 0);
    // NEEDS: an observable of the room forwarder's share of a pass (forwarded datagrams per pass against
    // ForwardPerPass, or the room grants' forward_backpressure / forward_window_full apart from the volunteer's), so
    // that "own gameplay first within ForwardPerPass" can be asserted directly rather than through no fallback.
    r.Pause(0, false);
    r.Pause(2, false);

    // 0-1 is fast again: its room route is returned and released with notices. The member ends exactly that grant
    // (read back by nonce) and keeps forwarding the other.
    const auto held = r.Count(2);
    const auto released = r.Relay().released;
    r.SetDelay(0, 1, BaseDelay);
    const bool returned = WaitFor([&] { return r.Relay().released == released + 1; }, ReturnWithin);
    if (!returned) {
        UNSCOPED_INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    }
    REQUIRE(returned);
    REQUIRE(WaitFor([&] { return r.Count(2).forward_ended == held.forward_ended + 1; }, 10s));
    std::this_thread::sleep_for(1s);
    CHECK(r.Count(2).forward_ended == held.forward_ended + 1); // the noticed grant only
    CHECK(r.Count(2).forward_grants == held.forward_grants);
    CHECK(r.engines[2]->RelayingFor() == 2);
#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
    // R1250 B, updated on purpose: a healthy return drains, and the grant ends as returned.
    CHECK(r.logs[2].Count("room route forwarder ended why=returned") == 1);
#else
    CHECK(r.logs[2].Count("room route forwarder ended why=released") == 1);
#endif
    CHECK(r.Relay().released == released + 1);

    const std::array kept{r.Relayed(2, 3, 4), r.Relayed(2, 1, 4)};
    const auto direct_01 = r.Streamed(0, 1);
    const auto after = r.Broadcast(0, 10, 16ms);
    r.Once(0, 1, after);
    r.Once(0, 3, after);
    CHECK(r.Relayed(2, 3, 4) - kept[0] >= 10); // 0-3 still through guest 2
    CHECK(r.Relayed(2, 1, 4) == kept[1]);      // 0-1 no longer
    CHECK(r.Streamed(0, 1) - direct_01 >= 10); // its copies on the direct lane again
}
// --- 4. The endpoint under a room route ---------------------------------------------------------------------------
//
// Three guests, 0-1 detoured through guest 2 (test 1's room). On the still-direct pair only the gameplay stream
// moves to the detour; reliable data and its acknowledgements stay on the direct lane, and the direct lane's stream
// stall check does not fire for the stream it no longer carries. A lost detour drops the route and the stream
// resumes direct, never through the hub. A copy the route's allowance refuses goes on the direct lane; on a
// stranded pair (no direct lane) it still goes to the hub.

TEST_CASE("Hub: a proved room route on a direct pair carries its gameplay stream only (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { Carry, LostLeave, LostLeg, Budget, StrandedBudget };
    const Case which = GENERATE(Case::Carry, Case::LostLeave, Case::LostLeg, Case::Budget, Case::StrandedBudget);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }

    RoutingRoom r{3};
    r.Open();
    r.StartGame();

    if (which == Case::StrandedBudget) {
        // A stranded pair: guest 2 relays (On), 0-1 loses its direct path with data waiting, falls back and its data
        // is on the hub. Whichever grant carries it then, it has no direct lane.
        const auto intents = r.Relay().intents;
        r.consent[2]->store(true);
        REQUIRE(WaitFor(
            [&] {
                return r.Relay().intents > intents &&
                       std::all_of(r.engines.begin(), r.engines.end(),
                                   [](const auto& e) { return e->Count().relay_consents > 0; });
            },
            10s));
        const auto warm = [&] {
            for (std::size_t a = 0; a < 3; ++a) {
                for (std::size_t b = 0; b < 3; ++b) {
                    bool open = a != b;
                    if (open) {
                        std::lock_guard lock{r.links->mutex};
                        open = !r.links->blocked.contains({std::min(a, b), std::max(a, b)});
                    }
                    if (open) {
                        r.Send(a, b, 1);
                    }
                }
            }
            std::this_thread::sleep_for(200ms);
        };
        warm();
        r.Block(0, 1, true);
        r.Send(0, 1, 4);
        REQUIRE(WaitFor([&] { return r.Count(0).fallbacks > 0; }, 10s));
        REQUIRE(WaitFor(
            [&] {
                r.Send(0, 1, 1); // fallen-pair data on the hub: the hub's stranded observation
                return r.Relay().stranded >= 1;
            },
            10s));
        warm();
        INFO(r.Summary());
        REQUIRE(r.Granted(1, 20s));
        REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));
        r.OpenRoute(0, 1); // Ruling 1356: the route opens after both ends proved
        r.Pause(0, true);
        const auto a0 = r.Count(0);
        // Over the sender's allowance at the helper limit (350,000 B/s, Ruling 1346), spread over one window.
        const auto range = r.SpreadBroadcast(0, SpreadBursts, SpreadEach, SpreadGap, 900);
        std::this_thread::sleep_for(300ms);
        const auto c0 = r.Count(0);
        CHECK(c0.single_for_reserve == a0.single_for_reserve); // every frame went as copies, none kept whole
        CHECK(c0.stream_budget_hub > a0.stream_budget_hub);
        CHECK(c0.stream_sent_relay > a0.stream_sent_relay);
        // The creator's copy of each, and every copy to guest 1 the allowance refused: to the hub.
        CHECK(c0.hub_copies - a0.hub_copies >= AllowanceBurst + (c0.stream_budget_hub - a0.stream_budget_hub));
        r.Once(0, 1, range, false);
        return;
    }

    r.TellSnapshot(0); // nobody consents
    r.SetDelay(0, 1, SlowDelay);
    INFO(r.Summary());
    REQUIRE(r.Granted(1));
    REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));

    switch (which) {
    case Case::Carry: {
        // Ruling 1356: an end takes the far end's route announcement only once its own end has proved, so the route
        // opens a pass or two after both proved; until then the copies go the pair's old way. Traffic both ways until
        // each end has received over the route, every warm-up message exactly once; then the route carries all.
        {
            const auto w0 = r.Count(0).stream_received_relay;
            const auto w1 = r.Count(1).stream_received_relay;
            bool open = false;
            const auto warm = r.Across(
                0, 1,
                [&] { return r.Count(0).stream_received_relay > w0 && r.Count(1).stream_received_relay > w1; }, 5s,
                100ms, open);
            REQUIRE(open);
            r.Once(0, 1, warm[0]);
            r.Once(1, 0, warm[1]);
            r.OnceEach(0, 1);
            r.OnceEach(1, 0);
            r.Pause(1, false);
        }
        // Guest 0's broadcasts: the copy to guest 1 through guest 2 (stream class), the copy to guest 2 on its own
        // direct lane. R1248: one-to-one messages both ways follow the detour too, sealed on the pair's stream lane
        // through guest 2, each delivered exactly once (no order promise, as R1004 B); none on the reliable lane.
        r.Pause(0, true);
        const auto b0 = r.Count(0);
        const auto b1 = r.Count(1);
        const std::array data_before{r.Relayed(0, 2, 3), r.Relayed(1, 2, 3), r.Relayed(2, 0, 3), r.Relayed(2, 1, 3)};
        const auto to_2 = r.Streamed(0, 2);
        const auto range = r.Broadcast(0, 20, 16ms);
        r.Send(0, 1, 5);
        r.Send(1, 0, 5);
        r.Once(0, 1, range);
        r.Once(0, 2, range);
        r.OnceEach(0, 1);
        r.OnceEach(1, 0);
        const auto c0 = r.Count(0);
        const auto c1 = r.Count(1);
        CHECK(c0.unicast_detoured - b0.unicast_detoured == 5);
        CHECK(c1.unicast_detoured - b1.unicast_detoured == 5);
        CHECK(c0.stream_sent_relay - b0.stream_sent_relay == 25); // 20 broadcast copies + 5 one-to-one
        CHECK(c1.stream_sent_relay - b1.stream_sent_relay >= 5); // guest 1's match broadcasts ride it too (not paused)
        CHECK(c0.stream_sent - b0.stream_sent == 45); // 25 through the detour, 20 direct to guest 2
        CHECK(r.Streamed(0, 2) - to_2 >= 20);
        CHECK(c1.stream_received_relay - b1.stream_received_relay >= 25);
        // Reliable data takes no relay and no hub: no relay data frame, no relay delivery, nothing on the hub. Updated
        // on purpose for R1248: sent_direct was 5 each way here (one-to-one on the reliable direct lane); now 0.
        CHECK(c0.sent_relay == b0.sent_relay);
        CHECK(c1.sent_relay == b1.sent_relay);
        CHECK(c0.sent_direct - b0.sent_direct == 0);
        CHECK(c1.sent_direct - b1.sent_direct == 0);
        CHECK(c0.delivered_relay == b0.delivered_relay);
        CHECK(c1.delivered_relay == b1.delivered_relay);
        CHECK(c0.sent_hub == b0.sent_hub);
        CHECK(c1.sent_hub == b1.sent_hub);
        CHECK(r.Relayed(0, 2, 3) == data_before[0]);
        CHECK(r.Relayed(1, 2, 3) == data_before[1]);
        CHECK(r.Relayed(2, 0, 3) == data_before[2]);
        CHECK(r.Relayed(2, 1, 3) == data_before[3]);
        // NEEDS: a counter of delivery ACKs (and other pair control) sent through a relay route, per engine, so that
        // "the ACKs stay direct" is asserted directly; today only the absence of relay data frames and relay
        // deliveries shows it (a route's own control envelopes share the wire class with ACKs).

        // Sustained: four more seconds of match traffic on the detour. The direct lane carries no stream for the
        // pair, and its stall check does not take the pair off it.
        r.Pause(0, false);
        std::this_thread::sleep_for(4s);
        for (const std::size_t i : {std::size_t{0}, std::size_t{1}}) {
            INFO("guest " << i);
            CHECK(r.Count(i).fallbacks == 0);
            CHECK(r.Count(i).stream_stalls == 0);
            CHECK(r.Count(i).relay_lost == 0);
            CHECK(r.Count(i).relay_rewound == 0);
        }
        CHECK(r.Count(0).stream_sent_relay > c0.stream_sent_relay);
        break;
    }
    case Case::LostLeave:
    case Case::LostLeg: {
        // The detour is lost: guest 2 leaves, or the leg 0-2 dies (it falls back). Guest 0 drops the route once;
        // nothing is rewound (nothing reliable went that way); its next copies to guest 1 go on the direct lane.
        const auto b0 = r.Count(0);
        if (which == Case::LostLeave) {
            r.Leave(2);
        } else {
            r.Block(0, 2, true); // match traffic on 0-2 continues: the pair falls back
        }
        // A leave loses the route, exactly once. On a dead leg it ends either way first: lost, when the leg falls back,
        // or released by guest 0 as a dead route (its stream through guest 2 stalls, core dc4a1e0) a moment before.
        const bool leg = which == Case::LostLeg;
        const auto ends = [&](const CodeRoomPairs::Counters& c) {
            return leg ? c.relay_lost + c.relay_released : c.relay_lost;
        };
        const bool lost = WaitFor([&] { return ends(r.Count(0)) == ends(b0) + 1; }, 15s);
        if (!lost) {
            UNSCOPED_INFO(r.Summary() << "\n-- guest 0\n" << r.logs[0].Dump());
        }
        REQUIRE(lost);
        if (leg) {
            CHECK((r.logs[0].Traced("stream back on the direct lane") || r.logs[0].Traced("relay route released")));
        } else {
            CHECK(r.logs[0].Traced("stream back on the direct lane"));
        }
        std::this_thread::sleep_for(1s); // a leave's new roster settles
        r.Pause(0, true);
        const auto a0 = r.Count(0);
        const auto direct_01 = r.Streamed(0, 1);
        const auto range = r.Broadcast(0, 10, 16ms);
        r.Once(0, 1, range);
        const auto c0 = r.Count(0);
        CHECK(ends(c0) == ends(b0) + 1);
        CHECK(c0.relay_rewound == b0.relay_rewound);
        CHECK(r.Streamed(0, 1) - direct_01 >= 10); // to guest 1, on the direct lane
        if (which == Case::LostLeave) {
            CHECK(c0.stream_sent_relay == a0.stream_sent_relay);
            CHECK(c0.stream_sent - a0.stream_sent == 10); // to guest 1 only
            CHECK(c0.hub_copies - a0.hub_copies == 10);   // the creator's copy of each only
            CHECK(c0.fallbacks == b0.fallbacks);
        } else {
            r.Once(0, 2, range);
            // 0-2 has no direct path now. Its copies take the hub until the room's automatic connectivity fallback
            // routes the pair through guest 1 (three capable members, no volunteer needed); either may hold here.
            const auto hub = c0.hub_copies - a0.hub_copies;
            CHECK(hub >= 10); // the creator's copy of each
            CHECK(hub <= 20); // and guest 2's while its pair is on the hub
            CHECK(c0.fallbacks == b0.fallbacks + 1); // 0-2 only: 0-1 stays direct
        }
        CHECK(r.Count(1).fallbacks == 0);
        // R1248: one-to-one packets to guest 1 are back on the reliable direct lane within the same bound as the
        // stream (the wait above), once and in order.
        const auto since = r.SentSoFar(0, 1);
        r.Send(0, 1, 5);
        r.InOrder(0, 1, since);
        CHECK(r.Count(0).sent_direct - c0.sent_direct == 5);
        CHECK(r.Count(0).unicast_detoured == c0.unicast_detoured);
        break;
    }
    case Case::Budget: {
        // A burst over the sender's relay allowance on the detour: the copies the route gives nothing go on the
        // still-proved direct lane (counted in stream_budget_hub, a name kept from the stranded case), never to the
        // hub. Each arrives at most once.
        r.OpenRoute(0, 1); // Ruling 1356: the route opens after both ends proved
        r.Pause(0, true);
        const auto a0 = r.Count(0);
        // Over the 350,000 B/s allowance (Ruling 1346), spread over one window.
        const auto range = r.SpreadBroadcast(0, SpreadBursts, SpreadEach, SpreadGap, 900);
        std::this_thread::sleep_for(300ms);
        const auto c0 = r.Count(0);
        CHECK(c0.single_for_reserve == a0.single_for_reserve); // every frame went as copies, none kept whole
        CHECK(c0.stream_budget_hub > a0.stream_budget_hub);
        CHECK(c0.stream_sent_relay > a0.stream_sent_relay);
        CHECK(c0.stream_sent - a0.stream_sent == 2u * AllowanceBurst); // to guest 1 (detour or direct) and to guest 2
        CHECK(c0.hub_copies - a0.hub_copies == AllowanceBurst); // the creator's copy of each only
        r.Once(0, 1, range, false);
        CHECK(c0.fallbacks == a0.fallbacks);
        break;
    }
    case Case::StrandedBudget:
        break;
    }
}
// --- 5. Routes per pair -------------------------------------------------------------------------------------------
//
// An endpoint keeps one route per far member (EndpointPath is one pair incarnation): guest 0 holds room routes to 1
// and to 3 at once (test 3's room), each carried and released on its own. A legacy consent grant still replaces any
// other legacy route, as in an older room.

namespace {

/// Guest `relay` turns relaying On (and keeps it), and the pair a-b loses its direct path with data waiting: it falls
/// back, its data is on the hub (stranded), and the legs are warm for the collection.
void StrandWithConsent(RoutingRoom& r, std::size_t relay, std::size_t a, std::size_t b) {
    const auto intents = r.Relay().intents;
    r.consent[relay]->store(true);
    REQUIRE(WaitFor(
        [&] {
            return r.Relay().intents > intents &&
                   std::all_of(r.engines.begin(), r.engines.end(),
                               [](const auto& e) { return e->Count().relay_consents > 0; });
        },
        10s));
    const auto warm = [&] {
        for (std::size_t x = 0; x < r.engines.size(); ++x) {
            for (std::size_t y = 0; y < r.engines.size(); ++y) {
                bool open = x != y;
                if (open) {
                    std::lock_guard lock{r.links->mutex};
                    open = !r.links->blocked.contains({std::min(x, y), std::max(x, y)});
                }
                if (open) {
                    r.Send(x, y, 1);
                }
            }
        }
        std::this_thread::sleep_for(200ms);
    };
    warm();
    const auto fallbacks = r.Count(a).fallbacks;
    const auto stranded = r.Relay().stranded;
    r.Block(a, b, true);
    r.Send(a, b, 4);
    REQUIRE(WaitFor([&] { return r.Count(a).fallbacks > fallbacks; }, 10s));
    REQUIRE(WaitFor(
        [&] {
            r.Send(a, b, 1);
            std::this_thread::sleep_for(20ms);
            return r.Relay().stranded > stranded;
        },
        10s));
    warm();
}

} // namespace

TEST_CASE("Hub: an endpoint holds one route per far member, each carried and released on its own (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { TwoPeers, LegacyOldRoom };
    const Case which = GENERATE(Case::TwoPeers, Case::LegacyOldRoom);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }

    if (which == Case::LegacyOldRoom) {
        if (!OldMemberHook()) {
            SUCCEED(OldMemberNeeds);
            return;
        }
        // An older room (no member capable): slow pairs are never detoured, and a stranded pair with a consenting
        // member gets today's single legacy route.
        RoutingRoom r{4, {0, 1, 2, 3}};
        r.Open();
        r.StartGame();
        r.SetDelay(0, 1, SlowDelay);
        r.SetDelay(0, 3, SlowDelay);
        std::this_thread::sleep_for(15s);
        INFO(r.Summary());
        CHECK(r.Relay().allocations == 0);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(r.Count(i).relay_routes == 0);
            CHECK(r.Count(i).forward_grants == 0);
        }
        StrandWithConsent(r, 2, 0, 1);
        REQUIRE(r.Granted(1, 20s));
        REQUIRE(WaitFor([&] { return r.Count(0).relay_routes == 1 && r.Count(1).relay_routes == 1; }, 10s));
        CHECK(r.logs[0].Traced("relay route installed"));
        CHECK_FALSE(r.logs[0].Traced("(room route)"));
        CHECK(r.logs[2].Traced("relay forwarder installed")); // the volunteer's forwarder, by consent
        CHECK_FALSE(r.logs[2].Traced("room route forwarder installed"));
        // NEEDS: a way to hand an endpoint a second legacy grant while its first is held (the hub keeps both
        // endpoints of a grant exclusive until release, so it never does; a test hook injecting grant material, or a
        // hub fixture that skips the exclusivity, would do). Then: relay_routes +1, relay_lost +1 for the first
        // ("replaced"), and only the second pair carried.
        return;
    }

    RoutingRoom r{4};
    r.Open();
    r.TellSnapshot(1); // nobody consents
    r.StartGame();
    TwoRoutesThroughTwo(r);
    INFO(r.Summary());
    CHECK(r.logs[0].Count("relay route installed (room route)") == 2);
    CHECK(r.Count(0).relay_lost == 0);

    // Both carry at once: each broadcast of guest 0 goes through guest 2 to 1 and to 3, direct to 2.
    const auto carried = [&](bool to_1, bool to_3) {
        r.Pause(0, true);
        const std::array b{r.Count(0), r.Count(1), r.Count(2), r.Count(3)};
        const auto range = r.Broadcast(0, 20, 16ms);
        for (const std::size_t to : {std::size_t{1}, std::size_t{2}, std::size_t{3}}) {
            r.Once(0, to, range);
        }
        const std::array c{r.Count(0), r.Count(1), r.Count(2), r.Count(3)};
        CHECK(c[0].stream_sent_relay - b[0].stream_sent_relay == 20u * ((to_1 ? 1u : 0u) + (to_3 ? 1u : 0u)));
        CHECK(c[0].stream_sent - b[0].stream_sent == 60);
        if (to_1) {
            CHECK(c[1].stream_received_relay - b[1].stream_received_relay >= 20);
        } else {
            CHECK(c[1].stream_received_relay == b[1].stream_received_relay);
        }
        if (to_3) {
            CHECK(c[3].stream_received_relay - b[3].stream_received_relay >= 20);
        } else {
            CHECK(c[3].stream_received_relay == b[3].stream_received_relay);
        }
        CHECK(c[0].hub_copies - b[0].hub_copies == 20); // the creator's copy of each only
        r.Pause(0, false);
    };
    // Ruling 1356: each route opens a pass or two after both its ends proved; until then guest 0's copies go the old
    // way. Broadcasts until guests 1 and 3 have each received over their route, every one exactly once to all.
    {
        const auto w1 = r.Count(1).stream_received_relay;
        const auto w3 = r.Count(3).stream_received_relay;
        r.Pause(0, true);
        const auto first = r.Broadcast(0, 1, 16ms).first;
        auto last = static_cast<std::uint16_t>(first + 1);
        const bool open = WaitFor(
            [&] {
                if (r.Count(1).stream_received_relay > w1 && r.Count(3).stream_received_relay > w3) {
                    return true;
                }
                last = r.Broadcast(0, 1, 16ms).second;
                return false;
            },
            5s);
        REQUIRE(open);
        for (const std::size_t to : {std::size_t{1}, std::size_t{2}, std::size_t{3}}) {
            r.Once(0, to, {first, last});
        }
        r.Pause(0, false);
    }
    carried(true, true);

    // 0-3 is fast again: only its route is returned and released; 0-1 keeps its detour. R1250 B, updated on purpose:
    // with the drain a healthy return ends the route as returned (relay_returned), not as lost (relay_lost).
#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
    const auto ended = [&](std::size_t i) { return r.Count(i).relay_returned; };
#else
    const auto ended = [&](std::size_t i) { return r.Count(i).relay_lost; };
#endif
    const auto lost = ended(0);
    r.SetDelay(0, 3, BaseDelay);
    const bool first = WaitFor([&] { return ended(0) == lost + 1 && ended(3) == 1; }, ReturnWithin);
    if (!first) {
        UNSCOPED_INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    }
    REQUIRE(first);
    std::this_thread::sleep_for(1s);
    CHECK(ended(0) == lost + 1);
    CHECK(ended(1) == 0);
    CHECK(r.Count(1).relay_lost == 0);
    CHECK(r.Count(2).forward_ended == 1);
    CHECK(r.engines[2]->RelayingFor() == 2);
    carried(true, false);

    // Then 0-1 as well, on its own.
    r.SetDelay(0, 1, BaseDelay);
    REQUIRE(WaitFor([&] { return ended(0) == lost + 2 && ended(1) == 1; }, ReturnWithin));
    REQUIRE(WaitFor([&] { return r.engines[2]->RelayingFor() == 0; }, 10s));
    carried(false, false);
    CHECK(r.Relay().allocations == 2);
    CHECK(r.Relay().released == 2);
}
// --- 6. A mixed room ----------------------------------------------------------------------------------------------
//
// Four guests, guest 3 an older member (not routing-capable). Its pairs stay on today's rules: no detour however
// slow, and a relay only by consent once stranded. The capable pairs may still detour.

TEST_CASE("Hub: in a mixed room only capable pairs detour; an older member's pairs keep today's rules (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    if (!OldMemberHook()) {
        SUCCEED(OldMemberNeeds);
        return;
    }
    RoutingRoom r{4, {3}};
    r.Open();
    r.TellSnapshot(0); // nobody consents
    r.StartGame();
    // 0-1 (both capable) and 0-3 (with the older member) are slow; every way through guest 2 is fast.
    r.SetDelay(0, 1, SlowDelay);
    r.SetDelay(0, 3, SlowDelay);
    INFO(r.Summary());
    REQUIRE(r.Granted(1));
    REQUIRE(WaitFor([&] { return r.Count(0).relay_routes == 1 && r.Count(1).relay_routes == 1; }, 10s));
    CHECK(r.logs[0].Traced("relay route installed (room route)"));
    // Long enough for a second detour, were 0-3 eligible: there is none.
    std::this_thread::sleep_for(15s);
    CHECK(r.Relay().allocations == 1);
    CHECK(r.Count(3).relay_routes == 0);
    CHECK(r.Count(3).relay_grants == 0);
    CHECK(r.Count(2).forward_grants == 1);
    CHECK(r.engines[2]->RelayingFor() == 2);
    // The older member reports v1, the others v2.
    for (std::size_t i = 0; i < 4; ++i) {
        INFO("guest " << i);
        const auto reports = r.sent[i].Reports();
        CHECK(!reports.empty());
        for (const auto& report : reports) {
            CHECK(report.first == (i == 3 ? ReportV1Size : ReportV2Size));
        }
    }

    // 2-3 loses its direct path: with nobody consenting it stays on the hub (no collection, no grant, no detour).
    const auto fallbacks = r.Count(3).fallbacks;
    const auto stranded = r.Relay().stranded;
    r.Block(2, 3, true);
    r.Send(3, 2, 4);
    REQUIRE(WaitFor([&] { return r.Count(3).fallbacks > fallbacks; }, 10s));
    REQUIRE(WaitFor(
        [&] {
            r.Send(3, 2, 1);
            std::this_thread::sleep_for(20ms);
            return r.Relay().stranded > stranded;
        },
        10s));
    std::this_thread::sleep_for(5s);
    CHECK(r.Relay().collections == 0);
    CHECK(r.Relay().allocations == 1);
    CHECK(r.Count(3).relay_routes == 0);
    r.InOrder(3, 2); // on the hub, once each and in order

    // The path opens and the pair recovers. Then guest 1 turns relaying On and 2-3 loses its path again: today's
    // consent relay strands, collects and grants it a legacy route through guest 1.
    r.Block(2, 3, false);
    REQUIRE(WaitFor([&] { return r.Count(2).recovered >= 1 && r.Count(3).recovered >= 1; }, 20s));
    StrandWithConsent(r, 1, 3, 2);
    REQUIRE(r.Granted(2, 20s));
    REQUIRE(WaitFor([&] { return r.Count(2).relay_routes == 1 && r.Count(3).relay_routes == 1; }, 10s));
    CHECK(r.Relay().collections >= 1);
    CHECK(r.logs[3].Traced("relay route installed"));
    CHECK_FALSE(r.logs[3].Traced("(room route)"));
    CHECK(r.logs[1].Traced("relay forwarder installed")); // the volunteer forwarder, by consent
    // The capable pair's detour is untouched by it: the consent change (guest 1 turned relaying On) ends no room
    // grant, at the hub or at a member, and guest 2 still routes for guests 0 and 1.
    CHECK(r.Count(0).relay_lost == 0);
    CHECK(r.Count(2).forward_ended == 0);
    CHECK(r.engines[2]->RelayingFor() == 2);
}
// --- 6b. Connectivity fallback without a volunteer ----------------------------------------------------------------
//
// Three capable guests, nobody volunteers. 0-1 loses its direct path with data waiting: the hub's stranded
// observation opens a reachability collection for the room's own routing (three routing-capable members), the legs
// through guest 2 are proved, and the core's route step gives the pair a room route through it. No intent, no
// volunteer forwarder. (A pair with an older member gets no collection without a volunteer: test 6.)

TEST_CASE("Hub: a pair without a direct path gets a room route through a capable member, nobody volunteering (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{3};
    r.Open();
    r.StartGame();
    CHECK(r.Relay().collections == 0);
    r.Block(0, 1, true);
    r.Send(0, 1, 4);
    REQUIRE(WaitFor([&] { return r.Count(0).fallbacks > 0; }, 10s));
    REQUIRE(WaitFor(
        [&] {
            r.Send(0, 1, 1); // fallen-pair data on the hub: the hub's stranded observation
            std::this_thread::sleep_for(20ms);
            return r.Relay().stranded >= 1;
        },
        10s));
    INFO(r.Summary());
    REQUIRE(WaitFor([&] { return r.Relay().collections >= 1; }, 10s));
    REQUIRE(r.Granted(1, 20s));
    REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));
    CHECK(r.logs[0].Traced("relay route installed (room route)"));
    CHECK(r.logs[2].Traced("room route forwarder installed grants=1"));
    CHECK_FALSE(r.logs[2].Traced("relay forwarder installed"));
    CHECK(r.Relay().intents == 0);
}

// 0.3.2 reclaim (Ruling 1292, CONTRACT-volunteer.md line 45): in a room whose three recipients agreed bit 4, the
// intermediary of a grant for a BLOCKED pair is told to reclaim its outside place; the intermediary of a LATENCY
// detour is not. Read only through the core's marker, with the installed grant's own nonce.
TEST_CASE("Hub: a blocked pair's room grant reclaims the outside place, a latency detour does not (0.3.2)",
          "[network][p2p][hub][routing][volunteer]") {
#ifndef EDEN_P2P_VOLUNTEER_RECLAIM
    SUCCEED("built without the blocked-pair marker (core a04230c or later)");
#else
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    const bool blocked = GENERATE(true, false);
    INFO((blocked ? "blocked pair" : "latency detour")); // parenthesized: INFO streams its argument with <<
    RoutingRoom r{3};
    r.admitting = true;
    r.Open();
    r.StartGame();
    if (blocked) {
        r.Block(0, 1, true);
        r.Send(0, 1, 4);
        REQUIRE(WaitFor([&] { return r.Count(0).fallbacks > 0; }, 10s));
        REQUIRE(WaitFor(
            [&] {
                r.Send(0, 1, 1); // fallen-pair data on the hub: the hub's stranded observation
                std::this_thread::sleep_for(20ms);
                return r.Relay().stranded >= 1;
            },
            10s));
    } else {
        r.SetDelay(0, 1, SlowDelay);
    }
    INFO(r.Summary());
    REQUIRE(r.Granted(1, 20s));
    REQUIRE(WaitFor([&] { return r.Count(2).forward_grants >= 1; }, 10s));
    CHECK(r.Count(2).volunteer_reclaim_refused == 0);
    if (blocked) {
        CHECK(r.Count(2).volunteer_reclaims >= 1);
        CHECK(r.logs[2].Traced("room route forwarder serves a blocked pair: outside route reclaimed"));
        CHECK(r.engines[2]->TakeVolunteerReclaim()); // what the volunteer's next pass takes, once
        CHECK_FALSE(r.engines[2]->TakeVolunteerReclaim());
    } else {
        CHECK(r.Count(2).volunteer_reclaims == 0);
        CHECK_FALSE(r.engines[2]->TakeVolunteerReclaim());
    }
#endif
}
// 0.3.2 reclaim with a member consenting (as every Eden member does in product; a11f's question to Ruling 1292). Since
// Ruling 1342 1 a blocked pair of the room takes the room-route step even then, never the consent path: the
// intermediary installs the room grant, which reclaims the outside place as before. The own room still comes first.
TEST_CASE("Hub: with a member consenting, a blocked pair's room grant still reclaims the outside place (0.3.2)",
          "[network][p2p][hub][routing][volunteer]") {
#ifndef EDEN_P2P_VOLUNTEER_RECLAIM
    SUCCEED("built without the blocked-pair marker (core a04230c or later)");
#else
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{3};
    r.admitting = true;
    r.Open();
    r.StartGame();
    r.Block(0, 1, true);
    StrandWithConsent(r, 2, 0, 1); // guest 2 consents: the pair 0-1 is stranded and collected
    INFO(r.Summary());
    REQUIRE(r.Granted(1, 20s));
    REQUIRE(WaitFor([&] { return r.logs[2].Traced("room route forwarder installed"); }, 10s));
    CHECK_FALSE(r.logs[2].Traced("relay forwarder installed")); // no consent grant for a pair of the room
    CHECK_FALSE(r.hub_log.Traced("relay allocated candidates"));
    CHECK(r.Count(2).volunteer_reclaims >= 1);
    CHECK(r.logs[2].Traced("room route forwarder serves a blocked pair: outside route reclaimed"));
    CHECK(r.engines[2]->TakeVolunteerReclaim());
    CHECK_FALSE(r.engines[2]->TakeVolunteerReclaim());
#endif
}
// Ruling 1342 2 (as SSC bf6f470): a consent grant its intermediary does not install. A room of older members (the
// consent path is the only way); guests 2 and 3 both consent. The hub's first choice is not steered: both share one
// one-shot refusal (test hook: as a member whose places are taken), so whichever is named first installs nothing and
// sends the existing release once; the hub frees the slot, does not name that member again for the pair before it
// reports again, and the pair gets the other one.
TEST_CASE("Hub: a consent grant its intermediary refuses goes to the next consenting member (0.3.2, Ruling 1342)",
          "[network][p2p][hub][relay]") {
    // No guard on EDEN_P2P_PLANNED_FIXTURES here: that definition is private to network_p2p, never this target's, so
    // a guard compiled the whole case out. The library has the hook in every build that builds the tests (YUZU_TESTS).
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    if (!OldMemberHook()) {
        SUCCEED(OldMemberNeeds);
        return;
    }
    RoutingRoom r{4, {0, 1, 2, 3}};
    r.Open();
    r.StartGame();
    // One shared one-shot refusal for both consenting guests: the first grant either of them gets is refused.
    const auto refuse_once = std::make_shared<std::atomic<bool>>(true);
    for (const std::size_t guest : {std::size_t{2}, std::size_t{3}}) {
        r.engines[guest]->SetRelayRefusalForTest([refuse_once] { return refuse_once->exchange(false); });
    }
    r.consent[3]->store(true);
    StrandWithConsent(r, 2, 0, 1);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    constexpr const char* Refused = "relay grant refused: release sent";
    REQUIRE(WaitFor([&] { return r.logs[2].Traced(Refused) || r.logs[3].Traced(Refused); }, 40s));
    const std::size_t refuser = r.logs[2].Traced(Refused) ? 2 : 3;
    const std::size_t other = refuser == 2 ? 3 : 2;
    INFO("refused by guest " << refuser << ", the other is guest " << other);
    REQUIRE(WaitFor([&] { return r.logs[other].Traced("relay forwarder installed"); }, 40s));
    CHECK(r.logs[refuser].Count(Refused) == 1); // named once, not again before it reports
    CHECK_FALSE(r.logs[other].Traced(Refused));
    CHECK(r.hub_log.Traced("relay release taken"));
    CHECK(r.Relay().releases_taken >= 1);
    REQUIRE(WaitFor([&] { return r.Count(0).relay_routes >= 1 && r.Count(1).relay_routes >= 1; }, 10s));
    CHECK_FALSE(r.logs[refuser].Traced("relay forwarder installed"));
}

// --- 7. The creator as intermediary (chair detour, R1234) ---------------------------------------------------------
//
// The creator and two guests, A (0) and B (1), no third guest: A-B direct is slow (80 ms each way) and each guest's
// room connection to the creator is fast (loopback ENet, the creator's own reading of each seat). The only faster
// way is through the creator, so the route step names it: both endpoints get the grant, nobody installs a forwarder,
// and the pair's gameplay STREAM copies ride the admitted room carrier pair-sealed, each authorized and charged by
// the core (RelayAdmit). DATA and ACKs stay on the direct lane; no copy to the far guest is a plain hub copy.

TEST_CASE("Hub: the creator carries a slow pair's gameplay stream when no other member is faster (0.3.2 chair)",
          "[network][p2p][hub][routing][chair]") {
    if (!ChairBuild()) {
        SUCCEED("built without the chair stream (EDEN_P2P_ROOM_CHAIR_STREAM)");
        return;
    }
    RoutingRoom r{2};
    r.creator_intermediary = true; // the only faster way is through the creator
    r.Open();
    // A routing room tells its all-Off snapshot without any intent: nobody consents here, ever.
    REQUIRE(WaitFor(
        [&] {
            return std::all_of(r.engines.begin(), r.engines.end(),
                               [](const auto& e) { return e->Count().relay_consents >= 1; });
        },
        10s));

    // A pair STREAM frame (EDMT v2 kind 9) on the carrier without a chair grant: the hub refuses it before the room
    // queues it, and the far guest opens nothing.
    std::optional<std::array<std::uint8_t, 16>> to_b;
    {
        std::lock_guard lock{r.carried_mutex};
        to_b = r.carried_to[0]; // the pair's switch offers went on the carrier during Open
    }
    REQUIRE(to_b.has_value());
    const auto refused = r.Relay().chair_refused;
    const auto received_b = r.Count(1).stream_received;
    std::vector<std::uint8_t> stray(96, 0x5A);
    std::copy_n("EDMT\x02", 5, stray.begin());
    stray[5] = 9;
    REQUIRE(r.guests[0]->SendCodeRoomRelay(std::span<const std::uint8_t, 16>{*to_b}, stray));
    REQUIRE(WaitFor([&] { return r.Relay().chair_refused == refused + 1; }, 5s));
    std::this_thread::sleep_for(200ms);
    CHECK(r.Relay().chair_forwarded == 0);
    CHECK(r.Count(1).stream_received == received_b);

    r.StartGame();
    r.SetDelay(0, 1, SlowDelay);
    // The creator's legs are the room's ENet reading of each seat (SeatLink), given to the core as its local row with a
    // spare within the core's forwarding limit; a refused row would leave the creator no candidate.
    const bool granted = WaitFor(
        [&] {
            const auto c = r.Relay();
            return c.allocations >= 1 && c.grants_sent >= 2;
        },
        DetourWithin);
    INFO(r.Summary());
    if (!granted) {
        UNSCOPED_INFO(r.hub_log.Dump());
    }
    CHECK_FALSE(r.hub_log.Traced("chair row refused"));
    REQUIRE(granted);
    CHECK(r.hub_log.Traced("room route: detour allocated (chair)"));
    REQUIRE(WaitFor([&] { return r.logs[0].Traced("chair stream installed") && r.logs[1].Traced("chair stream installed"); },
                    10s));
    CHECK(r.Relay().grants_sent == 2); // the endpoints only: the creator holds no forwarder
    CHECK(r.Count(0).forward_grants == 0);
    CHECK(r.Count(1).forward_grants == 0);

    // An installed chair stream carries no gameplay before each end has heard the other through it (the core holds an
    // unproved route: a copy sent then goes on the direct lane, once). Count only from there.
    REQUIRE(WaitFor([&] { return r.Count(0).stream_sent_relay >= 1 && r.Count(1).stream_sent_relay >= 1; }, 10s));

    // Guest A's broadcasts: each copy to B through the creator, pair-sealed and authorized. R1248: one-to-one messages
    // both ways ride the chair stream too, each delivered exactly once (no order promise); none on the reliable lane.
    r.Pause(0, true);
    const auto hub_before = r.Relay();
    const auto a0 = r.Count(0);
    const auto b0 = r.Count(1);
    const auto range = r.Broadcast(0, 20, 16ms);
    r.Send(0, 1, 5);
    r.Send(1, 0, 5);
    r.Once(0, 1, range);
    r.OnceEach(0, 1);
    r.OnceEach(1, 0);
    const auto a1 = r.Count(0);
    const auto b1 = r.Count(1);
    CHECK(a1.unicast_detoured - a0.unicast_detoured == 5);
    CHECK(b1.unicast_detoured - b0.unicast_detoured == 5);
    CHECK(a1.stream_sent_relay - a0.stream_sent_relay == 25); // 20 broadcast copies + 5 one-to-one
    CHECK(a1.stream_sent - a0.stream_sent == 25);
    CHECK(b1.stream_sent_relay - b0.stream_sent_relay >= 5); // B's match broadcasts ride the chair too (not paused)
    CHECK(r.Relay().chair_forwarded - hub_before.chair_forwarded >= 30);
    CHECK(r.Relay().chair_refused == hub_before.chair_refused);
    // Nothing is lost on the chair, so B's stream shows nothing missing: the copies the creator carried belong to the
    // same per-pair stream as the frames on the direct lane and are accounted with them.
    CHECK(b1.stream_missing == b0.stream_missing);
    // The creator's own copy of each is its usual plain hub copy; none for B (its copies are the chair's).
    CHECK(a1.hub_copies - a0.hub_copies == 20);
    CHECK(a1.sent_relay == a0.sent_relay);
    CHECK(b1.sent_relay == b0.sent_relay);
    // Updated on purpose for R1248: sent_direct was 5 each way here (one-to-one on the reliable direct lane); now 0.
    CHECK(a1.sent_direct - a0.sent_direct == 0);
    CHECK(b1.sent_direct - b0.sent_direct == 0);
    CHECK(a1.sent_hub == a0.sent_hub);
    CHECK(b1.delivered_relay == b0.delivered_relay);
    CHECK(a1.fallbacks == 0);
    CHECK(b1.fallbacks == 0);
    r.Pause(0, false);

    // A-B is fast again: after the core's switch interval the pair returns direct, both handles end, and the
    // creator carries nothing more.
    // The coordinator's release notice names the grant's nonce and ends exactly that handle at each endpoint: a
    // release, not a loss (relay_lost stays), and neither endpoint seals a release of its own for it.
    const auto lost = std::array{r.Count(0).relay_lost, r.Count(1).relay_lost};
    r.SetDelay(0, 1, BaseDelay);
    const bool returned = WaitFor(
        [&] {
            return r.logs[0].Traced("chair stream released") && r.logs[1].Traced("chair stream released");
        },
        ReturnWithin);
    if (!returned) {
        UNSCOPED_INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    }
    REQUIRE(returned);
    CHECK(r.Count(0).relay_lost == lost[0]);
    CHECK(r.Count(1).relay_lost == lost[1]);
    CHECK_FALSE(r.logs[0].Traced("chair stream release sealed"));
    CHECK_FALSE(r.logs[1].Traced("chair stream release sealed"));
    CHECK(r.Relay().released >= 1);
    std::this_thread::sleep_for(1s);
    r.Pause(0, true);
    // Copies already on their way when the creator released are refused there (R1248 B; a loss-free return needs the
    // core, 0.3.2 list): the refusal count is read once the return has settled, and must not grow after it.
    const auto refused_settled = r.Relay().chair_refused;
    const auto forwarded = r.Relay().chair_forwarded;
    const auto a2 = r.Count(0);
    const auto b2 = r.Count(1);
    const auto after = r.Broadcast(0, 20, 16ms);
    // R1248: after the return, one-to-one messages are on the reliable direct lane again, once and in order.
    const std::array since{r.SentSoFar(0, 1), r.SentSoFar(1, 0)};
    r.Send(0, 1, 5);
    r.Send(1, 0, 5);
    r.Once(0, 1, after);
    r.InOrder(0, 1, since[0]);
    r.InOrder(1, 0, since[1]);
    std::this_thread::sleep_for(1s);
    CHECK(r.Relay().chair_forwarded == forwarded);
    CHECK(r.Count(0).stream_sent_relay == a2.stream_sent_relay);
    CHECK(r.Count(0).stream_sent - a2.stream_sent == 20); // direct again
    CHECK(r.Count(0).sent_direct - a2.sent_direct == 5);
    CHECK(r.Count(1).sent_direct - b2.sent_direct == 5);
    CHECK(r.Count(0).unicast_detoured == a2.unicast_detoured);
    CHECK(r.Count(1).unicast_detoured == b2.unicast_detoured);
    CHECK(r.Relay().chair_refused == refused_settled);
}
// --- 8. The creator's leg loss on the core's grid (p2p-dht-libs FINDING 00:42Z) -----------------------------------
//
// RelayLegSample::valid accepts loss only in multiples of 10 basis points (or unknown); one off-grid value rejected
// the creator's whole local row. ENet's reliable loss (65536 = all lost) is rounded up onto that grid.

TEST_CASE("Room: a seat's ENet loss reads as basis points on the core's grid of 10 (0.3.2)", "[network][p2p][routing]") {
    using Network::CodeRoomLink;
    constexpr std::uint64_t scale = 65536;
    STATIC_REQUIRE(CodeRoomLink::SeatLossBasisPoints(0, scale) == 0);           // none stays none
    STATIC_REQUIRE(CodeRoomLink::SeatLossBasisPoints(1, scale) == 10);          // the smallest loss is never none
    STATIC_REQUIRE(CodeRoomLink::SeatLossBasisPoints(scale / 100, scale) == 100); // 655/65536 = 0.9995 % -> 1.0 %
    STATIC_REQUIRE(CodeRoomLink::SeatLossBasisPoints(scale / 2, scale) == 5000);
    STATIC_REQUIRE(CodeRoomLink::SeatLossBasisPoints(scale, scale) == 10000);   // all lost
    STATIC_REQUIRE(CodeRoomLink::SeatLossBasisPoints(scale * 2, scale) == 10000); // clamped
    for (std::uint64_t raw = 0; raw <= scale; raw += 97) {
        const auto bp = CodeRoomLink::SeatLossBasisPoints(raw, scale);
        CHECK(bp % 10 == 0);
        CHECK(bp <= 10000);
        CHECK(bp * scale >= raw * 10000); // rounded up, never below the measured loss
    }
}

// --- 8. A dead room route is released ------------------------------------------------------------------------------
//
// Three guests, 0-1 slow, a detour through guest 2 (test 1's room). An endpoint releases its room route (the exact
// sealed release, relay_released) when the core says it failed: never proved before the grant's expiry, or its
// gameplay stream stalled. The pair stays direct throughout. The intermediary is "dead" by its relay envelopes only
// (the wire drops every EDMR to or from it): cutting its legs instead would end the route on the leg loss first.

TEST_CASE("Hub: an endpoint releases a room route that never proves or whose stream stalls (0.3.2)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { Unproved, Stalled, Healthy };
    const Case which = GENERATE(Case::Unproved, Case::Stalled, Case::Healthy);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }

    RoutingRoom r{3};
    r.Open();
    r.StartGame();
    if (which == Case::Unproved) {
        r.CutRelay(2, true); // no proof through guest 2 ever completes
    }
    r.SetDelay(0, 1, SlowDelay);
    INFO(r.Summary());
    REQUIRE(r.Granted(1));
    REQUIRE(WaitFor([&] { return r.Count(0).relay_routes == 1 && r.Count(1).relay_routes == 1; }, 10s));
    const auto installed = Clock::now();

    switch (which) {
    case Case::Unproved: {
        // The grant's proof window (10 s) passes without a proof: the route ends at both endpoints, not before. Each
        // releases it itself, or, when the other endpoint's release came first, ends it on the hub's release notice
        // (counted as lost); at least one released it.
        const auto ended = [&](std::size_t i) { return r.Count(i).relay_released + r.Count(i).relay_lost == 1; };
        const bool released = WaitFor(
            [&] {
                return ended(0) && ended(1) && r.Count(0).relay_released + r.Count(1).relay_released >= 1;
            },
            20s);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - installed);
        if (!released) {
            UNSCOPED_INFO(r.Summary() << "\n-- guest 0\n" << r.logs[0].Dump());
        }
        REQUIRE(released);
        INFO("released " << elapsed.count() << " ms after the install");
        CHECK(elapsed >= 9s);
        CHECK(elapsed <= 15s);
        CHECK((r.logs[0].Traced("relay route released: direct both ways") ||
               r.logs[1].Traced("relay route released: direct both ways")));
        // The endpoint's EDMI 16 reaches the hub on the control channel after the endpoint ended its route: wait for
        // it rather than read the hub's count in the same instant.
        INFO("hub releases refused " << r.Relay().releases_refused);
        CHECK(WaitFor([&] { return r.Relay().releases_taken >= 1; }, 2s));
        for (const std::size_t i : {std::size_t{0}, std::size_t{1}}) {
            INFO("guest " << i);
            CHECK(r.Count(i).relay_proved == 0);
            CHECK(r.Count(i).relay_released + r.Count(i).relay_lost == 1); // ended once, either way
            CHECK(r.Count(i).fallbacks == 0);
        }
        // The pair stayed direct: one-to-one messages both ways, once each and in order.
        r.Send(0, 1, 5);
        r.Send(1, 0, 5);
        r.InOrder(0, 1);
        r.InOrder(1, 0);
        break;
    }
    case Case::Stalled: {
        REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));
        const auto carried = r.Count(0).stream_sent_relay;
        REQUIRE(WaitFor([&] { return r.Count(0).stream_sent_relay >= carried + 20; }, 5s));
        // The intermediary dies for the route: its stream stalls, and the endpoints release the route.
        const auto before = std::array{r.Count(0), r.Count(1)};
        r.CutRelay(2, true);
        const bool released = WaitFor(
            [&] {
                return r.Count(0).relay_released == before[0].relay_released + 1 &&
                       r.Count(1).relay_released == before[1].relay_released + 1;
            },
            20s);
        if (!released) {
            UNSCOPED_INFO(r.Summary() << "\n-- guest 0\n" << r.logs[0].Dump());
        }
        REQUIRE(released);
        CHECK(r.logs[0].Traced("relay route released: direct both ways"));
        // The stream resumes on the direct lane: nothing through the dead route, nothing on the hub for guest 1.
        std::this_thread::sleep_for(500ms);
        r.Pause(0, true);
        const auto a0 = r.Count(0);
        const auto range = r.Broadcast(0, 10, 16ms);
        r.Once(0, 1, range);
        const auto c0 = r.Count(0);
        CHECK(c0.stream_sent_relay == a0.stream_sent_relay);
        CHECK(c0.stream_sent - a0.stream_sent == 20); // to guest 1 and to guest 2, both direct
        CHECK(c0.hub_copies - a0.hub_copies == 10);   // the creator's copy of each only
        CHECK(c0.relay_lost == before[0].relay_lost); // released, not lost
        CHECK(c0.relay_rewound == before[0].relay_rewound);
        CHECK(c0.fallbacks == 0);
        CHECK(r.Count(1).fallbacks == 0);
        break;
    }
    case Case::Healthy: {
        // A proved detour that carries: no release over 25 s of match traffic.
        REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));
        const auto before = std::array{r.Count(0), r.Count(1)};
        std::this_thread::sleep_for(25s);
        for (std::size_t i = 0; i < 2; ++i) {
            INFO("guest " << i);
            const auto c = r.Count(i);
            CHECK(c.relay_released == before[i].relay_released);
            CHECK(c.relay_lost == before[i].relay_lost);
            CHECK(c.stream_sent_relay > before[i].stream_sent_relay); // still carrying
            CHECK(c.fallbacks == 0);
        }
        CHECK_FALSE(r.logs[0].Traced("relay route released"));
        CHECK(r.Relay().releases_taken == 0);
        break;
    }
    }
}
// --- 9. A healthy return loses nothing (R1250 B, make before break) ----------------------------------------------
//
// A pair on a detour returns to direct because the direct path is fast again. Gameplay sent across the return, both
// ways, arrives exactly once: broadcast copies and one-to-one packets (R1248) that were on the route when the
// coordinator released it are still delivered (the endpoints stop sending on the route at once but keep receiving,
// and the carrier keeps forwarding that one scope for a bounded drain). Through a guest carrier and through the
// creator. A route that is lost (a member leaves) still ends at once: the stream-only LostLeave case.

TEST_CASE("Hub: a healthy return to direct loses no gameplay copy, through a guest or the creator (0.3.1 R1250 B)",
          "[network][p2p][hub][routing]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    enum class Case { GuestCarrier, CreatorCarrier };
    const Case which = GENERATE(Case::GuestCarrier, Case::CreatorCarrier);
    INFO("case " << static_cast<int>(which));
    if (!CaseWanted(which)) {
        SUCCEED("case not selected (EDEN_ROUTES_CASE)");
        return;
    }
    if (which == Case::CreatorCarrier && !ChairBuild()) {
        SUCCEED("built without the chair stream (EDEN_P2P_ROOM_CHAIR_STREAM)");
        return;
    }
    const bool creator = which == Case::CreatorCarrier;
    RoutingRoom r{creator ? std::size_t{2} : std::size_t{3}};
    r.creator_intermediary = creator; // with two guests the only faster way is through the creator
    r.Open();
    if (creator) {
        REQUIRE(WaitFor(
            [&] {
                return std::all_of(r.engines.begin(), r.engines.end(),
                                   [](const auto& e) { return e->Count().relay_consents >= 1; });
            },
            10s));
    } else {
        r.TellSnapshot(0); // nobody consents
    }
    r.StartGame();
    r.SetDelay(0, 1, SlowDelay);
    INFO(r.Summary());
    if (creator) {
        // A chair grant goes to the two endpoints only (no forwarder), so Granted's three-recipient count is not it.
        REQUIRE(WaitFor(
            [&] {
                const auto c = r.Relay();
                return c.allocations >= 1 && c.grants_sent >= 2;
            },
            DetourWithin));
        REQUIRE(WaitFor(
            [&] { return r.logs[0].Traced("chair stream installed") && r.logs[1].Traced("chair stream installed"); },
            10s));
    } else {
        REQUIRE(r.Granted(1));
        REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).relay_proved == 1; }, 10s));
    }
    const auto lost = std::array{r.Count(0).relay_lost, r.Count(1).relay_lost};
    const auto released = r.Relay().released;

    // The pair is fast again: traffic both ways straddles the coordinator's release and the return to direct.
    r.SetDelay(0, 1, BaseDelay);
    const auto returned = [&] {
        return creator ? r.logs[0].Traced("chair stream released") && r.logs[1].Traced("chair stream released")
                       : r.Relay().released > released && r.Count(0).relay_notices >= 1 &&
                             r.Count(1).relay_notices >= 1;
    };
    bool ok = false;
    const auto ranges = r.Across(0, 1, returned, ReturnWithin, 1500ms, ok);
    if (!ok) {
        UNSCOPED_INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    }
    REQUIRE(ok);
    r.Once(0, 1, ranges[0]); // every broadcast copy exactly once, none lost at the return
    r.Once(1, 0, ranges[1]);
    r.OnceEach(0, 1); // every one-to-one packet exactly once
    r.OnceEach(1, 0);
    CHECK(r.Count(0).relay_lost == lost[0]); // a return, not a loss
    CHECK(r.Count(1).relay_lost == lost[1]);
    CHECK(r.Count(0).fallbacks == 0);
    CHECK(r.Count(1).fallbacks == 0);
}

// --- 10. The creator as a pair member (R1250 A, CONTRACT-creator-links section 7) ------------------------------------
//
// With creator links (capability bit 3, test option creator_links) the creator holds a pair session with each guest
// whose seat agreed them, on the room's established connection only: the seat's observed address at the creator and
// the room's address at the guest (the wire's end CreatorEnd is the room's own address). Its one-to-one packets and
// its broadcast copies then go on those pairs like a guest's, and a guest's packets to the creator likewise. A guest
// without the bit keeps the room connection with the creator, exactly as today.

namespace {

/// `n` numbered one-to-one messages between guest `i` and the creator; `to_creator` picks the direction.
void CreatorUnicast(RoutingRoom& r, std::size_t i, bool to_creator, std::uint16_t n, std::vector<std::uint16_t>& sent) {
    Network::ProxyPacket packet{};
    const auto guest = r.guests[i]->GetFakeIpAddress();
    const auto creator = r.creator.GetFakeIpAddress();
    packet.local_endpoint = {Network::Domain::INET, to_creator ? guest : creator, 7000};
    packet.remote_endpoint = {Network::Domain::INET, to_creator ? creator : guest, 7001};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    for (std::uint16_t k = 0; k < n; ++k) {
        const std::uint16_t number = r.next_unicast++;
        sent.push_back(number);
        packet.data = Numbered(number);
        if (to_creator) {
            r.guests[i]->SendProxyPacket(packet);
        } else {
            r.creator.SendProxyPacket(packet);
        }
    }
}

std::array<std::uint8_t, 4> AddressOfMember(Network::RoomMember& member) {
    std::array<std::uint8_t, 4> out{};
    const auto ip = member.GetFakeIpAddress();
    std::copy(ip.begin(), ip.end(), out.begin());
    return out;
}

} // namespace

TEST_CASE("Hub: the creator's pair proves on the room address only and carries one-to-one both ways (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.Open();
    // Each guest's seat agreed creator links: the creator introduced itself to both, and every pair proved,
    // the creator's included (a guest's direct pairs: the other guest and the creator).
    const bool proved = WaitFor(
        [&] {
            const auto engine = r.hub->CreatorEngine();
            return engine && engine->Count().proved >= 2 && r.Count(0).direct == 2 && r.Count(1).direct == 2;
        },
        15s);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    REQUIRE(proved);
    CHECK(r.hub_log.Count("creator link introduced") == 2);
    {
        // Contract 4.2: the creator's pairs sent only to the seats' observed addresses (the guests' wire ends).
        std::lock_guard lock{r.creator_sent_mutex};
        CHECK_FALSE(r.creator_sent_to.empty());
        for (const auto& [ip, port] : r.creator_sent_to) {
            INFO("creator sent to " << ip << ":" << port);
            CHECK(std::any_of(r.ends.begin(), r.ends.begin() + 2,
                              [&](const Endpoint& e) { return e.ip == ip && e.port == port; }));
        }
    }

    // One-to-one both ways on the creator's pairs: each delivered once and in order, the reliable lane direct.
    const auto engine = r.hub->CreatorEngine();
    const auto c0 = engine->Count();
    const auto g0 = r.Count(0);
    std::vector<std::uint16_t> up;
    std::vector<std::uint16_t> down;
    CreatorUnicast(r, 0, true, 5, up);
    CreatorUnicast(r, 0, false, 5, down);
    const auto guest_address = AddressOfMember(*r.guests[0]);
    const auto creator_address = AddressOfMember(r.creator);
    const auto unicast_from = [](Inbox& inbox, const std::array<std::uint8_t, 4>& sender) {
        auto got = inbox.From(sender);
        std::erase_if(got, [](std::uint16_t n) { return n >= FirstBroadcast; });
        return got;
    };
    REQUIRE(WaitFor([&] { return unicast_from(r.creator_inbox, guest_address).size() >= up.size(); }, 10s));
    REQUIRE(WaitFor([&] { return unicast_from(r.inboxes[0], creator_address).size() >= down.size(); }, 10s));
    std::this_thread::sleep_for(100ms);
    CHECK(unicast_from(r.creator_inbox, guest_address) == up);
    CHECK(unicast_from(r.inboxes[0], creator_address) == down);
    CHECK(r.Count(0).sent_direct - g0.sent_direct == 5);
    CHECK(engine->Count().sent_direct - c0.sent_direct == 5);
}

TEST_CASE("Hub: the creator's broadcast splits onto its direct pairs and arrives once (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.Open();
    REQUIRE(WaitFor(
        [&] {
            const auto engine = r.hub->CreatorEngine();
            return engine && engine->Count().proved >= 2;
        },
        15s));
    const auto engine = r.hub->CreatorEngine();
    const auto before = engine->Count();
    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, r.creator.GetFakeIpAddress(), 7000};
    auto all = r.creator.GetFakeIpAddress();
    all[3] = 255;
    packet.remote_endpoint = {Network::Domain::INET, all, 7000};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = true;
    const std::uint16_t first = 0x7000;
    constexpr std::uint16_t n = 20;
    for (std::uint16_t k = 0; k < n; ++k) {
        packet.data = Numbered(static_cast<std::uint16_t>(first + k));
        r.creator.SendProxyPacket(packet);
        std::this_thread::sleep_for(16ms);
    }
    const auto creator_address = AddressOfMember(r.creator);
    for (std::size_t i = 0; i < 2; ++i) {
        INFO("guest " << i);
        const auto in_range = [&] {
            auto got = r.inboxes[i].From(creator_address);
            std::erase_if(got, [&](std::uint16_t v) { return v < first || v >= first + n; });
            return got;
        };
        REQUIRE(WaitFor([&] { return in_range().size() >= n; }, 5s));
        std::this_thread::sleep_for(100ms);
        const auto got = in_range();
        for (std::uint16_t k = 0; k < n; ++k) {
            CHECK(std::count(got.begin(), got.end(), static_cast<std::uint16_t>(first + k)) == 1);
        }
    }
    // Every copy rode a direct creator pair's stream lane: one per guest per broadcast, none through the room.
    CHECK(engine->Count().stream_sent - before.stream_sent == 2 * n);
}

TEST_CASE("Hub: a guest without creator links keeps the room path with the creator (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.without_creator_links = {1};
    r.Open();
    REQUIRE(WaitFor(
        [&] {
            const auto engine = r.hub->CreatorEngine();
            return engine && engine->Count().proved >= 1 && r.Count(0).direct == 2;
        },
        15s));
    std::this_thread::sleep_for(2s);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    CHECK(r.hub_log.Count("creator link introduced") == 1); // guest 0 only
    CHECK(r.Count(1).direct == 1);                           // guest 1: the other guest only
    CHECK(r.hub->CreatorEngine()->Count().pairs == 1);
    // Its one-to-one with the creator stays the room's: delivered once and in order, no pair involved.
    const auto g1 = r.Count(1);
    std::vector<std::uint16_t> up;
    CreatorUnicast(r, 1, true, 5, up);
    const auto guest_address = AddressOfMember(*r.guests[1]);
    const auto unicast_from = [&] {
        auto got = r.creator_inbox.From(guest_address);
        std::erase_if(got, [](std::uint16_t n) { return n >= FirstBroadcast; });
        return got;
    };
    REQUIRE(WaitFor([&] { return unicast_from().size() >= up.size(); }, 10s));
    CHECK(unicast_from() == up);
    CHECK(r.Count(1).sent_direct == g1.sent_direct);
    CHECK(r.Count(1).sent_hub == g1.sent_hub);
}

TEST_CASE("Hub: a planned hand-over takes the creator pairs back to the hub path first (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.Open();
    REQUIRE(WaitFor(
        [&] {
            const auto engine = r.hub->CreatorEngine();
            return engine && engine->Count().proved >= 2;
        },
        15s));
    REQUIRE(WaitFor([&] { return r.hub->VoterKeys() == 2; }, 10s));
    const auto engine = r.hub->CreatorEngine();
    const auto before = engine->Count().fallbacks;
    const std::array<std::uint32_t, 2> guest_before{r.Count(0).fallbacks, r.Count(1).fallbacks};
    REQUIRE(r.hub->BeginHandOver(true));
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    // The creator's end: both its pairs leave the direct path at once (the existing fallback), and none recovers
    // while the hand-over runs.
    REQUIRE(WaitFor([&] { return engine->Count().fallbacks >= before + 2; }, 10s));
    CHECK(r.hub_log.Count("creator links: hand-over, creator pairs back on the hub path") == 1);
    const auto none_direct = [&] {
        const auto now = engine->PairsNow();
        return std::none_of(now.begin(), now.end(), [](const auto& pair) { return pair.direct; });
    };
    CHECK(none_direct());
    // Each guest's end, once its cohort is registered (the planned flow got that far): its pair with the creator
    // falls back too. A hand-over this fixture refuses earlier still leaves the creator's end on the hub path.
    if (r.hub_log.Count("planned") != 0 && r.hub->HandOver() != Network::P2P::HubHandOver::Refused) {
        REQUIRE(WaitFor([&] { return r.Count(0).fallbacks > guest_before[0] && r.Count(1).fallbacks > guest_before[1]; },
                        10s));
    }
    std::this_thread::sleep_for(1s);
    if (r.hub->HandOver() != Network::P2P::HubHandOver::Refused &&
        r.hub->HandOver() != Network::P2P::HubHandOver::Cancelled) {
        CHECK(none_direct());
    }
}

TEST_CASE("Hub: the creator's late frames to a member that left are dropped and end nothing (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    // a0d9's SSC finding, ruled out here: the creator's game keeps sending to a member for a moment after it left.
    // Those frames are counted and dropped (or take the room path as today); no member is sent away, the room stays,
    // and the sending turn never waits on them.
    RoutingRoom r{2};
    r.creator_links = true;
    r.Open();
    REQUIRE(WaitFor(
        [&] {
            const auto engine = r.hub->CreatorEngine();
            return engine && engine->Count().proved >= 2;
        },
        15s));
    const auto gone = r.guests[1]->GetFakeIpAddress();
    const auto creator = r.creator.GetFakeIpAddress();
    r.Leave(1);
    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, creator, 7000};
    packet.remote_endpoint = {Network::Domain::INET, gone, 7001};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    const auto started = std::chrono::steady_clock::now();
    for (std::uint16_t k = 0; k < 50; ++k) {
        packet.data = Numbered(r.next_unicast++);
        r.creator.SendProxyPacket(packet);
        std::this_thread::sleep_for(2ms);
    }
    CHECK(std::chrono::steady_clock::now() - started < 2s); // the sending turn never waits on them
    REQUIRE(WaitFor([&] { return r.hub->Seats().members == 2; }, 10s)); // the creator and guest 0 stay
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    // The room and the other guest go on: the creator's one-to-one with guest 0 still arrives, once and in order.
    std::vector<std::uint16_t> down;
    CreatorUnicast(r, 0, false, 5, down);
    const auto creator_address = AddressOfMember(r.creator);
    const auto unicast_from = [&] {
        auto got = r.inboxes[0].From(creator_address);
        std::erase_if(got, [](std::uint16_t n) { return n >= FirstBroadcast; });
        return got;
    };
    REQUIRE(WaitFor([&] { return unicast_from().size() >= down.size(); }, 10s));
    CHECK(unicast_from() == down);
    CHECK(r.hub_log.Count("disconnecting") == 0);
    CHECK(r.guests[0]->IsConnected());
}

namespace {
/// Whether every pair of the creator's engine is direct now.
bool CreatorAllDirect(RoutingRoom& r) {
    const auto engine = r.hub->CreatorEngine();
    if (!engine) {
        return false;
    }
    const auto now = engine->PairsNow();
    return !now.empty() && std::all_of(now.begin(), now.end(), [](const auto& pair) { return pair.direct; });
}
} // namespace

TEST_CASE("Hub: a creator pair returns to its direct path by recovery after a fallback (0.3.1 Ruling 1264)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    // Guest 1 has no creator links: the creator never sends it a recovery datagram, and it never takes one.
    RoutingRoom r{2};
    r.creator_links = true;
    r.without_creator_links = {1};
    r.Open();
    const auto engine = r.hub->CreatorEngine();
    REQUIRE(engine);
    REQUIRE(WaitFor([&] { return CreatorAllDirect(r); }, 15s));
    r.StartGame();
    const auto before = engine->Count();
    const auto guest_before = r.Count(0);
    r.Block(0, RoutingRoom::CreatorEnd, true);
    REQUIRE(WaitFor([&] { return engine->Count().fallbacks > before.fallbacks; }, 20s));
    r.Block(0, RoutingRoom::CreatorEnd, false);
    const bool back = WaitFor(
        [&] { return CreatorAllDirect(r) && engine->Count().recovered > before.recovered; }, 30s);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    CHECK(back);
    CHECK(engine->Count().recovery_sent > before.recovery_sent); // the creator's own polls, on the room socket
    CHECK(r.Count(0).recovered > guest_before.recovered);
    CHECK(r.Count(1).recovery_received == 0); // no creator pair: nothing of the creator's recovery reaches it
    CHECK(r.Count(1).fallbacks == 0);
}

// The drop branch, directly (Ruling 1264): the room's address is a guest's creator pair's address and nobody
// else's. The guests' own pair 0-1 has fallen back and its recovery cannot cross the blocked link, so neither guest
// takes a recovery datagram of that pair by itself. Each guest's genuine recovery datagram for the other (as sealed,
// seen on the wire before the drop) is then injected from the room's own address, the creator's end of the wire:
// guest 1, which holds no creator pair, drops it; guest 0, whose creator pair does live at that address, offers
// it to that pair only, never to its pair with guest 1.
TEST_CASE("Hub: a recovery datagram from the room's address reaches a guest's creator pair only (0.3.1 Ruling 1264)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.without_creator_links = {1};
    r.Open();
    REQUIRE(r.hub->CreatorEngine());
    REQUIRE(WaitFor([&] { return CreatorAllDirect(r); }, 15s));
    r.StartGame();
    r.Block(0, 1, true); // match traffic on 0-1 continues: the pair falls back at both ends
    REQUIRE(WaitFor([&] { return r.Count(0).fallbacks >= 1 && r.Count(1).fallbacks >= 1; }, 20s));
    // One recovery datagram each way, as each guest sealed it for the other (the wire saw it and dropped it).
    std::array<std::vector<std::uint8_t>, 2> sealed; // [0]: guest 0's for guest 1; [1]: guest 1's for guest 0
    const bool polled = WaitFor(
        [&] {
            std::lock_guard lock{r.links->mutex};
            const auto to_1 = r.links->recovery_seen.find({std::size_t{0}, std::size_t{1}});
            const auto to_0 = r.links->recovery_seen.find({std::size_t{1}, std::size_t{0}});
            if (to_1 == r.links->recovery_seen.end() || to_0 == r.links->recovery_seen.end()) {
                return false;
            }
            sealed = {to_1->second, to_0->second};
            return true;
        },
        40s);
    INFO(r.Summary());
    REQUIRE(polled);
    const std::array before{r.Count(0), r.Count(1)};
    CHECK(before[0].recovery_received == 0);
    CHECK(before[1].recovery_received == 0);
    for (int i = 0; i < 3; ++i) {
        r.wire.Send(RoutingRoom::CreatorEnd, r.ends[1], sealed[0]); // to the guest without a creator pair
        r.wire.Send(RoutingRoom::CreatorEnd, r.ends[0], sealed[1]); // to the guest whose creator pair lives there
        std::this_thread::sleep_for(100ms);
    }
    std::this_thread::sleep_for(500ms);
    for (const std::size_t i : {std::size_t{0}, std::size_t{1}}) {
        INFO("guest " << i);
        const auto after = r.Count(i);
        CHECK(after.recovery_received == before[i].recovery_received); // dropped: no pair took it
        CHECK(after.recovered == before[i].recovered);
        CHECK(after.direct == before[i].direct); // 0-1 still on the hub path, the creator pair untouched
    }
    CHECK(CreatorAllDirect(r));
}

TEST_CASE("Hub: creator pairs stay on the room path during a hand-over and recover after it is cancelled "
          "(0.3.1 Ruling 1264)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.Open();
    const auto engine = r.hub->CreatorEngine();
    REQUIRE(engine);
    REQUIRE(WaitFor([&] { return CreatorAllDirect(r); }, 15s));
    REQUIRE(WaitFor([&] { return r.hub->VoterKeys() == 2; }, 10s));
    const auto before = engine->Count();
    REQUIRE(r.hub->BeginHandOver(true));
    REQUIRE(WaitFor([&] { return engine->Count().fallbacks >= before.fallbacks + 2; }, 10s));
    // While it runs nothing of the creator's recovery leaves.
    const auto held = engine->Count().recovery_sent;
    std::this_thread::sleep_for(2s);
    const auto stage = r.hub->HandOver();
    const bool running = stage != Network::P2P::HubHandOver::None && stage != Network::P2P::HubHandOver::Refused &&
                         stage != Network::P2P::HubHandOver::Cancelled;
    if (running) {
        CHECK(engine->Count().recovery_sent == held);
        r.hub->CancelHandOver();
    }
    REQUIRE(WaitFor(
        [&] {
            const auto now = r.hub->HandOver();
            return now == Network::P2P::HubHandOver::Cancelled || now == Network::P2P::HubHandOver::Refused;
        },
        30s));
    // Off again: both creator pairs return to direct by recovery.
    const bool back = WaitFor([&] { return CreatorAllDirect(r) && engine->Count().recovered >= before.recovered + 2; },
                              30s);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    CHECK(back);
}

TEST_CASE("Hub: a creator member that never attached to its engine gets no creator pairs; guests keep the room path "
          "(0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    // Both sides offer creator links, but the hosting member never called AttachCreatorPairs: nothing would read the
    // pair lane. The hub introduces no creator pair, so every guest's one-to-one with the creator stays the room's.
    RoutingRoom r{2};
    r.creator_links = true;
    r.creator_attached = false;
    r.Open();
    std::this_thread::sleep_for(2s);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    CHECK(r.hub->CreatorEngine() == nullptr);
    CHECK(r.hub_log.Count("creator link introduced") == 0);
    CHECK(r.Count(0).pairs == 1);
    CHECK(r.Count(1).pairs == 1);
    std::vector<std::uint16_t> up;
    CreatorUnicast(r, 0, true, 5, up);
    const auto guest_address = AddressOfMember(*r.guests[0]);
    const auto unicast_from = [&] {
        auto got = r.creator_inbox.From(guest_address);
        std::erase_if(got, [](std::uint16_t n) { return n >= FirstBroadcast; });
        return got;
    };
    REQUIRE(WaitFor([&] { return unicast_from().size() >= up.size(); }, 10s));
    CHECK(unicast_from() == up);
}

TEST_CASE("Hub: without a seat that agreed creator links the creator's engine never starts (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    // The creator offers creator links; neither guest does. Nothing of the creator's own pairs may run: no engine, no
    // introduction, no datagram of its own, and the guests' pair with each other as before.
    RoutingRoom r{2};
    r.creator_links = true;
    r.without_creator_links = {0, 1};
    r.Open();
    REQUIRE(WaitFor([&] { return r.Count(0).direct == 1 && r.Count(1).direct == 1; }, 15s));
    std::this_thread::sleep_for(2s);
    INFO(r.Summary() << "\n-- hub\n" << r.hub_log.Dump());
    CHECK(r.hub->CreatorEngine() == nullptr);
    CHECK(r.hub_log.Count("creator link") == 0);
    CHECK(r.hub_log.Count("creator links:") == 0);
    CHECK(r.creator_sent_to.empty());
    CHECK(r.Count(0).pairs == 1);
    CHECK(r.Count(1).pairs == 1);
}

TEST_CASE("Hub: a slow creator pair takes a detour through a guest and returns losing nothing (0.3.1 R1250 A)",
          "[network][p2p][hub][routing][creator]") {
    if (!RoutingBuild()) {
        SUCCEED("built without in-room routing (EDEN_P2P_ROOM_ROUTING)");
        return;
    }
    RoutingRoom r{2};
    r.creator_links = true;
    r.route_trace = true;
    r.Open();
    REQUIRE(WaitFor(
        [&] {
            const auto engine = r.hub->CreatorEngine();
            return engine && engine->Count().proved >= 2;
        },
        15s));
    r.StartGame();
    // The creator's link to guest 0 is slow; guest 1 is fast to both: the route step gives the creator pair a
    // detour through guest 1 under the same rules as any pair.
    r.SetDelay(0, RoutingRoom::CreatorEnd, SlowDelay);
    const auto creator_count = [&] {
        const auto c = r.hub->CreatorEngine()->Count();
        return "creator direct=" + std::to_string(c.direct) + " fallbacks=" + std::to_string(c.fallbacks) +
               " proved=" + std::to_string(c.relay_proved) + " routes=" + std::to_string(c.relay_routes) +
               " sent_direct=" + std::to_string(c.sent_direct) + " sent_hub=" + std::to_string(c.sent_hub) +
               " stream_sent=" + std::to_string(c.stream_sent) + " stream_received=" + std::to_string(c.stream_received) +
               " single=" + std::to_string(c.single_broadcasts) + " hub_copies=" + std::to_string(c.hub_copies) +
               " sampled_at=" + std::to_string(c.route_sampled_at);
    };
    const auto state = [&] {
        return r.Summary() + "\n" + creator_count() + "\n-- hub\n" + r.hub_log.Dump() + "\n-- g0\n" + r.logs[0].Dump() +
               "\n-- g1\n" + r.logs[1].Dump();
    };
    // The creator opens its own end locally (no grant material to itself): the guest endpoint and the carrier get it.
    if (!WaitFor([&] { return r.Relay().allocations >= 1 && r.Relay().grants_sent >= 2; }, DetourWithin)) {
        FAIL("no detour of the creator pair\n" << state());
    }
    REQUIRE(WaitFor([&] { return r.Count(0).relay_proved == 1 && r.Count(1).forward_grants == 1; }, 10s));
    const auto engine = r.hub->CreatorEngine();
    REQUIRE(WaitFor([&] { return engine->Count().relay_proved == 1; }, 10s));
    const auto lost = engine->Count().relay_lost;
    r.SetDelay(0, RoutingRoom::CreatorEnd, BaseDelay);
    REQUIRE(WaitFor([&] { return engine->Count().relay_returned >= 1 && r.Count(0).relay_returned >= 1; },
                    ReturnWithin));
    CHECK(engine->Count().relay_lost == lost); // a return, not a loss
    // Ruling 1263 B: the hub's route steps are printed on a pass too (their inputs and why there was no decision).
    std::string steps;
    {
        std::lock_guard lock{r.hub_log.mutex};
        for (const auto& [line, at] : r.hub_log.traces) {
            if (line.find("route step") != std::string::npos) {
                steps += line + "\n";
            }
        }
    }
    WARN("route steps\n" << steps);
}
