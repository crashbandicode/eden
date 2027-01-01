// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A multi-member room by code end to end on loopback: a host session opens the hub, the room adopts its socket
// with the hub as its code gate, and guest sessions found by the published code join by their seats' proofs.
// One jech DHT node on 127.0.0.1 stands in for the public DHT. Builds without the multi-member adapter skip.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <tuple>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <array>
#include <functional>
#include <map>
#include <span>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <enet/enet.h>

#include "network/code_room_channels.h"
#include "network/code_room_gate.h"
#include "network/standby_leg_enet.h"
#include "network/tunnel_budget.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/early_frames.h"
#include "network/p2p/hand_over_swap.h"
#include "network/p2p/hub.h"
#ifdef EDEN_P2P_MEMBER_ADMISSION
#include "network/p2p/admission_guest.h"
#endif
#include "network/p2p/pair_engine.h"
#include "network/p2p/session.h"

import common.settings;
import network;

using namespace Network::P2P;

namespace {

/// One jech node on loopback, served on its own thread.
/// Ruling 1318 2 (diagnostics): a trace for the next LocalDht, set before its server thread starts.
std::optional<DhtNode::TraceConfig>& NextLocalDhtTrace() {
    static std::optional<DhtNode::TraceConfig> next;
    return next;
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
        if (auto& trace = NextLocalDhtTrace()) {
            node.SetTrace(std::move(*trace));
            trace.reset();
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

/// The guests' pair datagrams between two non-loopback test endpoints, carried in memory (never on a socket) with
/// per-datagram faults. Delivery runs on the wire's own thread, as a socket's would, never inside the sender's call.
class PairWire {
public:
    enum class Fate { Deliver, Drop, Fail };
    struct Verdict {
        Fate fate = Fate::Deliver;
        std::chrono::milliseconds delay{0};
    };
    /// from/to are end indexes; bytes is the whole datagram.
    using Policy = std::function<Verdict(std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes)>;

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

    void Install(std::size_t end, Network::RawIntercept hook) {
        std::lock_guard lock{mutex};
        hooks[end] = std::move(hook);
    }
    void SetPolicy(Policy next) {
        std::lock_guard lock{mutex};
        policy = std::move(next);
    }
    void Send(std::size_t from, const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed) {
        std::function<void()> refuse;
        {
            std::lock_guard lock{mutex};
            const auto it = std::find(ends.begin(), ends.end(), to);
            if (it == ends.end()) {
                return; // nobody listens there
            }
            const auto dest = static_cast<std::size_t>(it - ends.begin());
            const auto verdict = policy ? policy(from, dest, bytes) : Verdict{};
            if (verdict.fate == Fate::Drop) {
                return;
            }
            if (verdict.fate == Fate::Fail) {
                refuse = std::move(failed);
            } else {
                queue.push_back({std::chrono::steady_clock::now() + verdict.delay, from, dest, std::move(bytes)});
            }
        }
        if (refuse) {
            refuse(); // the socket's hard error: the datagram never leaves
        }
        wake.notify_all();
    }

private:
    struct InFlight {
        std::chrono::steady_clock::time_point due;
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
            // The earliest due datagram; equal times keep their sending order.
            const auto next = std::min_element(queue.begin(), queue.end(),
                                               [](const InFlight& a, const InFlight& b) { return a.due < b.due; });
            if (std::chrono::steady_clock::now() < next->due) {
                wake.wait_until(lock, next->due);
                continue;
            }
            InFlight item = std::move(*next);
            queue.erase(next);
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

    const std::vector<Endpoint> ends;
    std::vector<Network::RawIntercept> hooks;
    Policy policy;
    std::deque<InFlight> queue;
    bool stop = false;
    std::mutex mutex;
    std::condition_variable wake;
    std::thread pump;
};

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

/// R1005: single broadcasts sent because the hub copies would pass the half mark (0 without the counter).
template <typename Counters>
std::uint64_t SingleForReserveOf(const Counters& c) {
    if constexpr (requires { c.single_for_reserve; }) {
        return c.single_for_reserve;
    }
    return 0;
}

/// A stream-lane frame (EDMT v2 kind 9, R1002 C4) on the wire.
bool IsStreamFrame(std::span<const std::uint8_t> bytes) {
    return bytes.size() > 5 && std::equal(bytes.begin(), bytes.begin() + 5, "EDMT\x02") && bytes[5] == 9;
}

/// R1004 B: one-to-one packets sent on the stream lane on a full direct window (0 on a build without the counter).
template <typename Counters>
std::uint64_t WindowStreamedOf(const Counters& c) {
    if constexpr (requires { c.window_streamed; }) {
        return c.window_streamed;
    }
    return 0;
}
/// R1004 B: such packets the stream lane did not seal (dropped); 0 on a build without the counter.
template <typename Counters>
std::uint64_t WindowDroppedOf(const Counters& c) {
    if constexpr (requires { c.window_dropped; }) {
        return c.window_dropped;
    }
    return 0;
}

/// AttachCodeRoomPairs, except that the pair datagrams travel on the wire as end `end`. While `stall` is set the
/// member's loop waits in its idle hook (R1005: a held loop, its send list filling).
void AttachOverWire(const std::shared_ptr<Network::RoomMember>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                    const Endpoint& room, PairWire& wire, std::size_t end,
                    std::shared_ptr<std::atomic<bool>> stall = nullptr) {
    std::weak_ptr<Network::RoomMember> weak = member;
    CodeRoomPairs::Sink sink;
    sink.relay = [weak](std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        return m && m->SendCodeRoomRelay(id, frame);
    };
    sink.datagram = [&wire, end](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed, std::function<bool()> allow) {
        if (allow && !allow()) {
            return;
        }
        wire.Send(end, to, std::move(bytes), std::move(failed));
    };
    sink.deliver = [weak](std::span<const std::uint8_t> message) {
        auto m = weak.lock();
        return m && m->DeliverCodeRoomMessage(message);
    };
    sink.control = [weak](std::span<const std::uint8_t> frame) {
        auto m = weak.lock();
        return m && m->SendCodeRoomControl(frame);
    };
    BindRoomRoute(sink, weak);
    pairs->Bind(std::move(sink));
    member->SetNextCodeRoomHooks(
        [pairs](std::uint8_t type, std::span<const std::uint8_t> body) { pairs->OnFrame(type, body); },
        [pairs](std::span<const std::uint8_t> message) { return pairs->Route(message); }, pairs.get());
    auto hook = pairs->MakeIntercept(room);
    wire.Install(end, hook);
    // The member loop's spare slot (recovery and the hand-over check, kind 19) sends physically: on this wire it must
    // travel as end `end` too, or a check's challenge and echo go to the fake tuple on the real socket and are lost.
    struct Link {
        Network::RawIntercept inner;
        PairWire& wire;
        std::size_t end;
        std::shared_ptr<std::atomic<bool>> stall;
    };
    Network::RawIntercept outer;
    outer.context = std::make_shared<Link>(Link{std::move(hook), wire, end, std::move(stall)});
    outer.on_datagram = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t** reply, std::size_t* length) noexcept {
        auto& inner = static_cast<Link*>(ctx)->inner;
        return inner.on_datagram(inner.context.get(), ip, port, data, size, reply, length);
    };
    outer.on_idle = [](void* ctx) noexcept {
        auto& link = *static_cast<Link*>(ctx);
        while (link.stall && link.stall->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        link.inner.on_idle(link.inner.context.get());
    };
    outer.on_spare = [](void* ctx, Network::RawIntercept::Spare& out) noexcept {
        auto& link = *static_cast<Link*>(ctx);
        if (link.inner.on_spare) {
            link.inner.on_spare(link.inner.context.get(), out);
            if (out.size) {
                link.wire.Send(link.end, Endpoint{out.ip, out.port},
                               std::vector<std::uint8_t>(out.bytes.begin(), out.bytes.begin() + out.size), nullptr);
                out.size = 0;
            }
        }
    };
    member->SetRawIntercept(std::move(outer));
}

bool IsKind(std::span<const std::uint8_t> bytes, const char (&magic)[6]) {
    return bytes.size() >= 5 && std::equal(magic, magic + 5, bytes.begin());
}

/// What one guest received from the room, with the time each pair trace line was written.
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
    /// The first trace line containing `part`, whole.
    std::optional<std::string> TracedLine(const std::string& part) {
        std::lock_guard lock{mutex};
        for (const auto& [text, at] : traces) {
            if (text.find(part) != std::string::npos) {
                return text;
            }
        }
        return std::nullopt;
    }
    /// How many trace lines so far contain `part`.
    std::size_t Count(const std::string& part) {
        std::lock_guard lock{mutex};
        return static_cast<std::size_t>(std::count_if(traces.begin(), traces.end(), [&](const auto& entry) {
            return entry.first.find(part) != std::string::npos;
        }));
    }
    /// Every trace line so far, one per line (for a failure message; traces carry no ID, address or key).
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

/// Counts the room messages (proxy packets) a guest receives. The callback owns only the count.
std::shared_ptr<std::atomic<std::size_t>> CountReceived(Network::RoomMember& guest) {
    auto count = std::make_shared<std::atomic<std::size_t>>(0);
    (void)guest.BindOnProxyPacketReceived([count](const Network::ProxyPacket&) { count->fetch_add(1); });
    return count;
}

/// Game traffic as the product sends it: room messages from every guest to every other, which a proved pair carries
/// direct. A pair's direct evidence is only its own authenticated direct data or ACK (5 s fresh; no keepalive), so a
/// planned Leave tested on a warm room needs this shortly before. Returns once every message arrived.
void Exchange(const std::vector<std::shared_ptr<Network::RoomMember>>& guests,
              const std::vector<std::shared_ptr<std::atomic<std::size_t>>>& received) {
    REQUIRE(guests.size() == received.size());
    constexpr std::size_t Each = 4;
    std::vector<std::size_t> before;
    for (const auto& count : received) {
        before.push_back(count->load());
    }
    Network::ProxyPacket packet{};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    for (std::size_t i = 0; i < guests.size(); ++i) {
        for (std::size_t j = 0; j < guests.size(); ++j) {
            if (i == j) {
                continue;
            }
            packet.local_endpoint = {Network::Domain::INET, guests[i]->GetFakeIpAddress(), 7000};
            packet.remote_endpoint = {Network::Domain::INET, guests[j]->GetFakeIpAddress(), 7001};
            for (std::size_t k = 0; k < Each; ++k) {
                packet.data = {static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(j),
                               static_cast<std::uint8_t>(k), 0xE1};
                guests[i]->SendProxyPacket(packet);
            }
        }
    }
    REQUIRE(WaitFor(
        [&] {
            for (std::size_t j = 0; j < received.size(); ++j) {
                if (received[j]->load() < before[j] + Each * (guests.size() - 1)) {
                    return false;
                }
            }
            return true;
        },
        std::chrono::seconds(5)));
}

} // namespace

TEST_CASE("Hub: a room by code admits several guests by their seats' proofs", "[network][p2p][hub]") {
    if (!HubAvailable()) {
        SUCCEED("built without the multi-member adapter");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    // The host session hands over at once: the hub, its bound socket and the creator's password.
    Outcome host_done;
    auto host = Session::Host(Offline(dht), nullptr, host_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [opened, host_failure] = host_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(opened.has_value());
    REQUIRE(opened->hub != nullptr);
    REQUIRE(opened->capacity == HubCapacity);
    REQUIRE(opened->socket.Valid());
    const auto hub = opened->hub;

    Network::Room room;
    REQUIRE(room.SetCodeRoomGate(hub));
    REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
    room.SetRawIntercept(hub->MakeIntercept());
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    CHECK_FALSE(hub->BindCreator(1));
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));

    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;
    REQUIRE(code.size() == 8);
    CHECK(hub->Admission() == HubAdmission::Open);

    constexpr std::size_t Guests = 2;
    std::vector<std::unique_ptr<Network::RoomMember>> guests;
    std::vector<std::unique_ptr<Session>> sessions;
    for (std::size_t i = 0; i < Guests; ++i) {
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        INFO("guest " << i << " failure " << Describe(failure));
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(static_cast<bool>(joined->prover)); // a member of a hub answers the challenge with its seat
        REQUIRE(joined->peer.port == opened->local_port);

        auto guest = std::make_unique<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        guest->SetRawIntercept(MakeGuestDemux(joined->peer));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        guests.push_back(std::move(guest));
    }

    REQUIRE(WaitFor([&] { return creator.GetMemberCount() == 1 + Guests; }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Seats().members == 1 + Guests; }, std::chrono::seconds(5)));
    CHECK(hub->Seats().capacity == HubCapacity);

    // A departure frees its seat in the adapter's count.
    guests.front()->Leave();
    REQUIRE(WaitFor([&] { return creator.GetMemberCount() == Guests; }, std::chrono::seconds(10)));
    REQUIRE(WaitFor([&] { return hub->Seats().members == Guests; }, std::chrono::seconds(10)));

    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}

TEST_CASE("Hub: the host gets a new code while the old one is valid; members stay and the old code still works (0.3.4)",
          "[network][p2p][hub]") {
    if (!HubAvailable()) {
        SUCCEED("built without the multi-member adapter");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    Outcome host_done;
    auto host = Session::Host(Offline(dht), nullptr, host_done.Fn());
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
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));

    std::vector<std::unique_ptr<Network::RoomMember>> guests;
    std::vector<std::unique_ptr<Session>> sessions;
    const auto join = [&](const std::string& code) {
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        INFO("guest " << guests.size() << " failure " << Describe(failure));
        REQUIRE(joined.has_value());
        auto guest = std::make_unique<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        guest->SetRawIntercept(MakeGuestDemux(joined->peer));
        guest->Join("Guest" + std::to_string(guests.size()), DottedIp(joined->peer.ip).c_str(), joined->peer.port,
                    joined->local_port, Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        guests.push_back(std::move(guest));
    };

    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string first = hub->Display().code;
    // Not more than one renewal in 10 s: a request on a new code changes nothing, then or later.
    CHECK_FALSE(hub->CanRequestCode());
    hub->RequestReopen();
    join(first);
    REQUIRE(WaitFor([&] { return hub->Display().remaining_seconds.value_or(300) <= 289; }, std::chrono::seconds(15)));
    CHECK(hub->Display().code == first);

    CHECK(hub->CanRequestCode());
    hub->RequestReopen();
    CHECK(hub->Display().state == CodeDisplay::State::Refreshing); // from the press on
    CHECK_FALSE(hub->CanRequestCode());
    hub->RequestReopen(); // pressed again meanwhile: still one renewal
    REQUIRE(WaitFor([&] { return hub->Display().HasCode() && hub->Display().code != first; }, std::chrono::seconds(20)));
    const auto second = hub->Display();
    CHECK(second.remaining_seconds.value_or(0) > 290);
    CHECK_FALSE(hub->CanRequestCode());
    CHECK(hub->Admission() == HubAdmission::Open);
    CHECK(creator.GetMemberCount() == 2);
    join(first); // the old code works on as after a timed renewal
    join(second.code);
    CHECK(WaitFor([&] { return creator.GetMemberCount() == 4; }, std::chrono::seconds(5)));
    CHECK(hub->Display().code == second.code);

    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}

TEST_CASE("Hub: two guests carry their room messages on their pair", "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    Outcome host_done;
    auto host = Session::Host(Offline(dht), nullptr, host_done.Fn());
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
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    constexpr std::size_t Guests = 2;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    for (std::size_t i = 0; i < Guests; ++i) {
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(guest, joined->pairs, joined->peer);
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
    }
    // Each guest was introduced to the other (over loopback there is no direct candidate: the pair uses the hub).
    REQUIRE(WaitFor([&] { return engines[0]->Count().pairs == 1 && engines[1]->Count().pairs == 1; },
                    std::chrono::seconds(5)));
    // M3 enrolment: each guest registered one voting key on its own control; the unarmed room waited for none.
    if (HandOverAvailable()) {
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == Guests; }, std::chrono::seconds(5)));
        CHECK(engines[0]->VoterKeySent());
        CHECK(engines[1]->VoterKeySent());
        CHECK(hub->Admission() == HubAdmission::Open);
        // Unarmed: no cohort was sealed to anybody and no hand-over is under way.
        CHECK(hub->HandOver() == HubHandOver::None);
        CHECK_FALSE(engines[0]->HandOver().cohort);
        CHECK_FALSE(engines[1]->HandOver().cohort);
    } else {
        CHECK(hub->VoterKeys() == 0);
    }

    std::mutex mutex;
    std::vector<Network::ProxyPacket> received;
    const auto handle = guests[1]->BindOnProxyPacketReceived([&](const Network::ProxyPacket& packet) {
        std::lock_guard lock{mutex};
        received.push_back(packet);
    });
    Network::ProxyPacket packet{};
    packet.local_endpoint = {Network::Domain::INET, guests[0]->GetFakeIpAddress(), 7000};
    packet.remote_endpoint = {Network::Domain::INET, guests[1]->GetFakeIpAddress(), 7001};
    packet.protocol = Network::Protocol::UDP;
    packet.broadcast = false;
    for (std::uint8_t i = 0; i < 20; ++i) {
        packet.data = {i, 0xAB};
        guests[0]->SendProxyPacket(packet);
    }
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return received.size() == 20;
        },
        std::chrono::seconds(5)));
    {
        std::lock_guard lock{mutex};
        for (std::uint8_t i = 0; i < 20; ++i) {
            CHECK(received[i].data == std::vector<std::uint8_t>{i, 0xAB}); // in order, each once
        }
    }
    CHECK(engines[0]->Count().sent_hub == 20);
    CHECK(engines[1]->Count().delivered == 20);
    CHECK(engines[1]->Count().refused == 0);

    // A broadcast stays one room broadcast while no pair is direct (R1002 C2), and is no pair data.
    packet.broadcast = true;
    guests[0]->SendProxyPacket(packet);
    REQUIRE(WaitFor(
        [&] {
            std::lock_guard lock{mutex};
            return received.size() == 21;
        },
        std::chrono::seconds(5)));
    CHECK(engines[1]->Count().delivered == 20);

    // A departure ends the pair on the other side; the guest stays in the room.
    guests[0]->Leave();
    REQUIRE(WaitFor([&] { return engines[1]->Count().pairs == 0; }, std::chrono::seconds(10)));
    CHECK(Admitted(*guests[1]));
    // The departed seat's key goes with it.
    REQUIRE(WaitFor([&] { return hub->VoterKeys() == (HandOverAvailable() ? 1u : 0u); }, std::chrono::seconds(5)));

    guests[1]->Unbind(handle);
    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}

// M3, planned hand-over on the creator's side, in the contract's order: freeze, the live cohort to every guest, the
// lease with the guests' ballots, the live snapshot while leased, retirement, and (after the vote holds) the joint
// removal of the creator, signed by the old cohort and by the guests alone. Two members need both old votes.
TEST_CASE("Hub: a planned hand-over leases, snapshots, retires and removes the creator", "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    enum class Case { FirstLink, RelinkAfterRollback, TwoGuests };
    const auto scenario = GENERATE(Case::FirstLink, Case::RelinkAfterRollback, Case::TwoGuests);
    CAPTURE(static_cast<int>(scenario));
    const std::size_t Guests = scenario == Case::TwoGuests ? 2 : 1;
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    Outcome host_done;
    auto host = Session::Host(Offline(dht), nullptr, host_done.Fn());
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
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    if (!HandOverAvailable()) {
        CHECK_FALSE(hub->BeginHandOver());
        creator.Leave();
        room.Destroy();
        return;
    }
    // Nobody to hand over to: refused by the precheck, nothing froze, and the creator may ask again.
    REQUIRE(hub->BeginHandOver());
    REQUIRE(WaitFor([&] { return hub->HandOver() == HubHandOver::Refused; }, std::chrono::seconds(5)));
    CHECK(hub->Admission() == HubAdmission::Open);

    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<std::shared_ptr<StepTimeline>> timelines;
    std::vector<std::uint16_t> ports;
    for (std::size_t i = 0; i < Guests; ++i) {
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(guest, joined->pairs, joined->peer);
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
        timelines.push_back(joined->timeline);
        ports.push_back(joined->local_port);
    }
    REQUIRE(WaitFor([&] { return hub->VoterKeys() == Guests; }, std::chrono::seconds(5)));
    for (const auto& engine : engines) {
        CHECK_FALSE(engine->HandOver().cohort); // unarmed until the creator leaves
    }

    REQUIRE(hub->BeginHandOver());
    CHECK_FALSE(hub->BeginHandOver()); // one at a time
    // Leased with every ballot, snapshot queued, term retired: each guest pinned the cohort, voted and holds the
    // snapshot, and admission is over.
    REQUIRE(WaitFor(
        [&] {
            const auto stage = hub->HandOver();
            return stage == HubHandOver::Retired || stage == HubHandOver::Removing || stage == HubHandOver::Removed;
        },
        std::chrono::seconds(5)));
    for (const auto& engine : engines) {
        REQUIRE(WaitFor([&] { return engine->HandOver().snapshot; }, std::chrono::seconds(2)));
        const auto view = engine->HandOver();
        CHECK(view.cohort);
        CHECK(view.voted);
        CHECK_FALSE(view.removal_committed); // the lease vote is still held
    }
    REQUIRE(WaitFor([&] { return hub->Admission() == HubAdmission::Ended; }, std::chrono::seconds(3)));
    // After the 5 s hold: the creator signed its removal, every guest signed it and verified both halves.
    // (A lone survivor may report its lease within the same millisecond: Removed then Attached.)
    REQUIRE(WaitFor(
        [&] {
            const auto stage = hub->HandOver();
            return stage == HubHandOver::Removed || stage == HubHandOver::Attached;
        },
        std::chrono::seconds(12)));
    for (const auto& engine : engines) {
        REQUIRE(WaitFor([&] { return engine->HandOver().removal_committed; }, std::chrono::seconds(3)));
        CHECK(engine->HandOver().removal_voted);
    }
    // The retired room keeps its members and their links until a successor takes over.
    CHECK(creator.GetMemberCount() == 1 + Guests);
    for (const auto& guest : guests) {
        CHECK(Admitted(*guest));
    }
    if (Guests == 1) {
        // Two to one: the lone survivor's lease needs only its own vote and no route.
        REQUIRE(WaitFor([&] { return engines[0]->HandOver().leased; }, std::chrono::seconds(3)));
        CHECK(engines[0]->HandOver().asked);
        // Its room is restored on its own socket first; only then does it report to the creator (EDAE 7).
        CHECK(hub->HandOver() == HubHandOver::Removed);
        const auto kept = guests[0]->GetFakeIpAddress();
        Failure failure = Failure::None;
        auto next = engines[0]->OpenSuccessor(Offline(dht), timelines[0], guests[0]->NativeSocket(), failure);
        REQUIRE(failure == Failure::None);
        REQUIRE(next != nullptr);
        CHECK(engines[0]->HandOver().restored);
        CHECK(next->Returning() == 0);
        // Returning members only (Ruling 710), from the start: before its first tick it admits nobody and shows
        // no code.
        CHECK_FALSE(next->AdmitsNewPlayers());
        CHECK_FALSE(next->CanRequestCode());
        CHECK(next->Admission() == HubAdmission::Ended);
        CHECK_FALSE(next->Display().HasCode());
        Failure again = Failure::None;
        CHECK(engines[0]->OpenSuccessor(Offline(dht), timelines[0], guests[0]->NativeSocket(), again) == nullptr);
        const auto loan = guests[0]->NativeSocket();
        Network::Room successor_room;
        auto prepare = [&] {
            return successor_room.SetCodeRoomGate(next) &&
                   successor_room.SetAllowedPeers({{"127.0.0.1", 0}}) &&
                   successor_room.SetRawIntercept(next->MakeIntercept());
        };
        bool reached = false;
        auto transfer = [&]() -> Network::AdoptedSocket {
            reached = true;
            if (!engines[0]->ReportInstalled()) {
                return {};
            }
            return guests[0]->DetachSocket();
        };
        if (scenario == Case::RelinkAfterRollback) {
            // Reject a mismatched bound port before reporting or consuming the loan.
            REQUIRE(prepare());
            const auto wrong_port = static_cast<std::uint16_t>(ports[0] == 1 ? 2 : 1);
            CHECK_FALSE(successor_room.Create("Room by code", "", "", wrong_port, next->CreatorPassword(),
                                              next->Capacity(), "Guest", {}, {}, {}, loan, transfer));
            CHECK_FALSE(reached);
            CHECK(guests[0]->NativeSocket() == loan);
            CHECK(Admitted(*guests[0]));
            CHECK(hub->HandOver() == HubHandOver::Removed);
            // Roll back a declined transfer after thread creation without closing the old socket.
            REQUIRE(prepare());
            CHECK_FALSE(successor_room.Create("Room by code", "", "", ports[0], next->CreatorPassword(),
                                              next->Capacity(), "Guest", {}, {}, {}, loan,
                                              [] { return Network::AdoptedSocket{}; }));
            CHECK(guests[0]->NativeSocket() == loan);
            CHECK(hub->HandOver() == HubHandOver::Removed);
            CHECK(next->Admission() == HubAdmission::Stopped);
        }
        REQUIRE(prepare());
        REQUIRE(successor_room.Create("Room by code", "", "", ports[0], next->CreatorPassword(), next->Capacity(),
                                      "Guest", {}, {}, {}, loan, transfer));
        CHECK(reached);
        CHECK(next->Admission() == HubAdmission::Ended);
        CHECK_FALSE(engines[0]->ReportInstalled());
        REQUIRE(WaitFor([&] { return hub->HandOver() == HubHandOver::Attached; }, std::chrono::seconds(3)));
        REQUIRE(WaitFor([&] { return creator.GetMemberCount() == 1; }, std::chrono::seconds(3)));
        Network::RoomMember successor;
        successor.Join("Guest", "127.0.0.1", ports[0], 0, kept, next->CreatorPassword(), "", {},
                       [next](std::uint16_t port) { return next->BindCreator(port); });
        REQUIRE(WaitFor([&] { return Admitted(successor); }, std::chrono::seconds(5)));
        CHECK(successor.GetFakeIpAddress() == kept);
        REQUIRE(next->RestoredCreatorAddress().has_value());
        CHECK(*next->RestoredCreatorAddress() == kept);
        CHECK_FALSE(next->CanHandOver());
        CHECK_FALSE(next->BeginHandOver());
        CHECK(next->HandOver() == HubHandOver::None); // the new room is unarmed
        // No fresh code on request, and a third player who tries the room's code is admitted nowhere: not by the
        // successor (an inherited invite may answer while the lease holds, but gets no seat) and not by the
        // retired creator.
        next->RequestReopen();
        std::this_thread::sleep_for(std::chrono::milliseconds(1'500));
        CHECK_FALSE(next->Display().HasCode());
        CHECK(next->Admission() == HubAdmission::Ended);
        {
            Outcome late_done;
            auto late_session = Session::Join(code, Offline(dht), nullptr, late_done.Fn());
            REQUIRE(late_done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
            auto [late, late_failure] = late_done.future.get();
            if (late_failure == Failure::None && late.has_value()) {
                auto third = std::make_shared<Network::RoomMember>();
                third->SetCodeRoomProver(late->prover);
                if (late->pairs) {
                    AttachCodeRoomPairs(third, late->pairs, late->peer);
                }
                third->Join("Late", DottedIp(late->peer.ip).c_str(), late->peer.port, late->local_port,
                            Network::NoPreferredIP, "", "", std::move(late->socket));
                CHECK_FALSE(WaitFor([&] { return Admitted(*third); }, std::chrono::seconds(5)));
                third->Leave();
            } else {
                CHECK(late_failure != Failure::None);
            }
        }
        CHECK(successor.GetMemberCount() == 1);
        CHECK(next->Seats().members <= 1);
        successor.Leave();
        successor_room.Destroy();
        CHECK(next->Admission() == HubAdmission::Stopped);
        next->RequestReopen();
        CHECK(next->Admission() == HubAdmission::Stopped);
    } else {
        // Over loopback the guests' pair has no proved direct route: neither is ever the successor (the creator's
        // side gives up 20 s after the freeze; not waited for here).
        std::this_thread::sleep_for(std::chrono::milliseconds(2'500));
        for (const auto& engine : engines) {
            CHECK_FALSE(engine->HandOver().asked);
            CHECK_FALSE(engine->HandOver().followed);
        }
        CHECK(hub->HandOver() == HubHandOver::Removed);
    }

    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}

TEST_CASE("Hub: the electorate is certified in the background and a hand-over takes it (R753)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable()) {
        SUCCEED("built without the hand-over calls");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    auto host_options = Offline(dht);
    auto hub_log = std::make_shared<GuestLog>();
    host_options.trace = [hub_log](const std::string& line) {
        std::lock_guard lock{hub_log->mutex};
        hub_log->traces.emplace_back(line, std::chrono::steady_clock::now());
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
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    if (hub_log->Count("certification start=genesis enabled=1") == 0) {
        // An adapter without the certification calls: the cohort is still taken at the hand-over.
        CHECK(hub_log->Count("certification start=genesis enabled=0") == 1);
        creator.Leave();
        room.Destroy();
        SUCCEED("built without the certification calls");
        return;
    }

    constexpr std::size_t Guests = 3;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    const auto installed = [&] { return hub_log->Count("certification installed"); };
    for (std::size_t i = 0; i < Guests; ++i) {
        const auto before = installed();
        Outcome done;
        sessions.push_back(Session::Join(code, Offline(dht), nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(guest, joined->pairs, joined->peer);
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == i + 1; }, std::chrono::seconds(5)));
        // Each join is certified in the background: nothing waited for it, and the room stayed open.
        if (!WaitFor([&] { return installed() > before; }, std::chrono::seconds(5))) {
            FAIL("join " << i << " not certified\n" << hub_log->Dump());
        }
        CHECK(hub->Admission() == HubAdmission::Open);
        CHECK(hub->HandOver() == HubHandOver::None);
        CHECK_FALSE(engines.back()->HandOver().cohort); // still unarmed
    }

    // One graceful leave: the three that stay still hold the old majority, so the smaller electorate is certified
    // without the departed member.
    {
        const auto before = installed();
        guests.back()->Leave();
        guests.pop_back();
        engines.pop_back();
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == Guests - 1; }, std::chrono::seconds(5)));
        if (!WaitFor([&] { return installed() > before; }, std::chrono::seconds(5))) {
            FAIL("leave not certified\n" << hub_log->Dump());
        }
    }

    // The hand-over takes the certified electorate: every guest's voter already holds it and accepts the same one
    // again, votes the lease and holds the snapshot.
    REQUIRE(hub->BeginHandOver());
    if (!WaitFor(
            [&] {
                const auto stage = hub->HandOver();
                return stage == HubHandOver::Retired || stage == HubHandOver::Removing ||
                       stage == HubHandOver::Removed;
            },
            std::chrono::seconds(8))) {
        FAIL("hand-over stage " << static_cast<int>(hub->HandOver()) << "\n" << hub_log->Dump());
    }
    CHECK(hub_log->Count("electorate not certified") == 0);
    CHECK(hub_log->Count("cohort not opened") == 0);
    for (const auto& engine : engines) {
        REQUIRE(WaitFor([&] { return engine->HandOver().snapshot; }, std::chrono::seconds(2)));
        CHECK(engine->HandOver().cohort);
        CHECK(engine->HandOver().voted);
    }
    // Certification pauses while the hand-over runs.
    const auto frozen_installs = installed();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(installed() == frozen_installs);

    for (auto& guest : guests) {
        guest->Leave();
    }
    creator.Leave();
    room.Destroy();
}

TEST_CASE("Hub: a graceful leave carries the departure vote; the front end does not wait (R753 carrier)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable()) {
        SUCCEED("built without the hand-over calls");
        return;
    }
    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    auto host_options = Offline(dht);
    auto hub_log = std::make_shared<GuestLog>();
    host_options.trace = [hub_log](const std::string& line) {
        std::lock_guard lock{hub_log->mutex};
        hub_log->traces.emplace_back(line, std::chrono::steady_clock::now());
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
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;
    if (hub_log->Count("certification start=genesis enabled=1") == 0) {
        creator.Leave();
        room.Destroy();
        SUCCEED("built without the certification calls");
        return;
    }
    const auto installed = [&] { return hub_log->Count("certification installed"); };

    // Two voters: the creator and one guest. Without the guest's own old-half vote, one of two is no strict
    // majority, so the electorate without it can be certified only through the departure carrier.
    const auto before_join = installed();
    Outcome done;
    auto session = Session::Join(code, Offline(dht), nullptr, done.Fn());
    REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    auto [joined, failure] = done.future.get();
    REQUIRE(failure == Failure::None);
    REQUIRE(joined.has_value());
    auto guest = std::make_shared<Network::RoomMember>();
    guest->SetCodeRoomProver(joined->prover);
    AttachCodeRoomPairs(guest, joined->pairs, joined->peer);
    guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                Network::NoPreferredIP, "", "", std::move(joined->socket));
    REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
    REQUIRE(WaitFor([&] { return hub->VoterKeys() == 1; }, std::chrono::seconds(5)));
    if (!WaitFor([&] { return installed() > before_join; }, std::chrono::seconds(5))) {
        FAIL("join not certified\n" << hub_log->Dump());
    }

    // The leave returns at once and the member is gone for everyone; only its old control stays, for the vote.
    const auto before_leave = installed();
    const auto started = std::chrono::steady_clock::now();
    guest->Leave();
    const auto took = std::chrono::steady_clock::now() - started;
    CHECK(took < std::chrono::milliseconds(500));
    CHECK_FALSE(guest->IsConnected());
    CHECK(guest->CodeRoomControlCounts().departures == 1);
    REQUIRE(WaitFor([&] { return room.GetRoomMemberList().size() == 1; }, std::chrono::seconds(2)));
    REQUIRE(WaitFor([&] { return hub->VoterKeys() == 0; }, std::chrono::seconds(2)));
    if (!WaitFor([&] { return installed() > before_leave; }, std::chrono::seconds(5))) {
        FAIL("departure not certified\n" << hub_log->Dump());
    }
    CHECK(hub_log->Count("departure carrier open") == 1);
    CHECK(hub_log->Count("departure vote heard") >= 1);
    // The carrier closes on the delivered vote, well before its deadline.
    REQUIRE(WaitFor([&] { return !guest->CodeRoomControlCounts().lingering; }, std::chrono::seconds(6)));
    CHECK(guest->CodeRoomControlCounts().departure_votes == 1);
    REQUIRE(WaitFor([&] { return hub_log->Count("departure carrier closed") == 1; }, std::chrono::seconds(6)));
    CHECK(room.ControlWrongChannel() == 0);

    guest.reset();
    creator.Leave();
    room.Destroy();
}

namespace {

/// Carrier fault injection, in the fixture only: the guest's ENet socket hook with a switch that drops every
/// datagram from the room before ENet parses it, so the room's acknowledgements (retransmitted ones included) of
/// the leaver's vote never arrive. Armed by the test before the leave, it starts withholding at the first room
/// datagram after the guest's pair engine queued its vote, so the proposal itself still gets through.
struct WithholdRoom {
    Network::RawIntercept inner;
    std::shared_ptr<CodeRoomPairs> pairs;
    Endpoint room;
    std::atomic<bool> armed{false};
    std::atomic<bool> lifted{false};
    std::atomic<bool> withholding{false};
    std::shared_ptr<Network::RoomMember> last_owner;
    std::atomic<bool> release_on_idle{false};
    std::atomic<std::uint64_t> dropped{0};

    static bool OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t** reply, std::size_t* reply_size) noexcept {
        auto* self = static_cast<WithholdRoom*>(context);
        if (ip == self->room.ip && port == self->room.port && self->armed.load() && !self->lifted.load()) {
            if (!self->withholding.load() && self->pairs->DepartureVoted()) {
                self->withholding = true;
            }
            if (self->withholding.load()) {
                self->dropped.fetch_add(1);
                return true; // consumed: ENet never sees it
            }
        }
        return self->inner.on_datagram(self->inner.context.get(), ip, port, data, size, reply, reply_size);
    }
    static void OnSent(void* context, bool ok) noexcept {
        auto* self = static_cast<WithholdRoom*>(context);
        if (self->inner.on_sent) {
            self->inner.on_sent(self->inner.context.get(), ok);
        }
    }
    static void OnIdle(void* context) noexcept {
        auto* self = static_cast<WithholdRoom*>(context);
        if (self->release_on_idle.exchange(false)) {
            self->last_owner.reset();
        }
        if (self->inner.on_idle) {
            self->inner.on_idle(self->inner.context.get());
        }
    }
    static void OnAdmitted(void* context) noexcept {
        auto* self = static_cast<WithholdRoom*>(context);
        if (self->inner.on_admitted) {
            self->inner.on_admitted(self->inner.context.get());
        }
    }
    static Network::RawIntercept Hook(const std::shared_ptr<WithholdRoom>& self) {
        Network::RawIntercept hook;
        hook.on_datagram = &OnDatagram;
        hook.on_sent = &OnSent;
        hook.on_idle = &OnIdle;
        hook.on_admitted = &OnAdmitted;
        hook.context = self;
        return hook;
    }
};

/// A certified room by code with its creator and one guest, as in the carrier case above, with the guest's pair
/// trace kept and the WithholdRoom switch on the guest's socket.
struct CarrierRig {
    NetworkScope network;
    LocalDht dht;
    std::shared_ptr<GuestLog> hub_log = std::make_shared<GuestLog>();
    std::shared_ptr<GuestLog> guest_log = std::make_shared<GuestLog>();
    std::unique_ptr<Session> host;
    std::shared_ptr<CodeRoomHub> hub;
    Network::Room room;
    Network::RoomMember creator;
    std::string code;
    std::unique_ptr<Session> session;
    std::shared_ptr<Network::RoomMember> guest;
    std::shared_ptr<WithholdRoom> fault;
    /// The planned flow's test_hold_collection: while set, an attempt stays collecting.
    std::shared_ptr<std::atomic<bool>> hold_collection = std::make_shared<std::atomic<bool>>(false);
    /// While set, the creator's Abort names a stale manifest digest (one byte changed).
    std::shared_ptr<std::atomic<bool>> stale_abort = std::make_shared<std::atomic<bool>>(false);
    /// While set, the creator sends a nonce Abort and a digest Abort right after a verified Retire.
    std::shared_ptr<std::atomic<bool>> abort_after_retire = std::make_shared<std::atomic<bool>>(false);
    /// Set before Open: the hub's test_pair_candidate, so guests on a PairWire can prove their pairs.
    std::function<Endpoint(const Endpoint&)> pair_candidate;
    bool created = false;

    ~CarrierRig() {
        guest.reset();
        creator.Leave();
        if (created) {
            room.Destroy();
        }
    }

    std::size_t Installed() {
        return hub_log->Count("certification installed");
    }

    /// False when this build has no certification (then the case is skipped).
    bool Open() {
        REQUIRE(network.ok);
        REQUIRE(!dht.address.empty());
        auto options = Offline(dht);
        options.trace = [log = hub_log](const std::string& line) {
            std::lock_guard lock{log->mutex};
            log->traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        options.test_hold_collection = [hold = hold_collection] { return hold->load(); };
        options.test_abort_body = [stale = stale_abort](std::span<std::uint8_t> body) {
            if (stale->load() && body.size() > 1 && body[0] == 1) {
                body[1] ^= 0x01;
            }
        };
        options.test_abort_after_retire = [after = abort_after_retire] { return after->load(); };
        options.test_pair_candidate = pair_candidate;
        Outcome done;
        host = Session::Host(options, nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
        auto [opened, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(opened.has_value());
        hub = opened->hub;
        REQUIRE(hub != nullptr);
        REQUIRE(room.SetCodeRoomGate(hub));
        REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
        room.SetRawIntercept(hub->MakeIntercept());
        REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                            "Host", {}, {}, std::move(opened->socket)));
        created = true;
        creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password, "",
                     {}, [h = hub](std::uint16_t port) { return h->BindCreator(port); });
        REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
        code = hub->Display().code;
        return hub_log->Count("certification start=genesis enabled=1") != 0;
    }

    /// One guest visit (on the same RoomMember after the first), certified, with the fault switch installed but off.
    void Visit() {
        const auto before = Installed();
        auto options = Offline(dht);
        options.trace = [log = guest_log](const std::string& line) {
            std::lock_guard lock{log->mutex};
            log->traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        Outcome done;
        session = Session::Join(code, options, nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        if (!guest) {
            guest = std::make_shared<Network::RoomMember>();
        }
        guest->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(guest, joined->pairs, joined->peer);
        fault = std::make_shared<WithholdRoom>();
        fault->inner = joined->pairs->MakeIntercept(joined->peer);
        fault->pairs = joined->pairs;
        fault->room = joined->peer;
        guest->SetRawIntercept(WithholdRoom::Hook(fault));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == 1; }, std::chrono::seconds(5)));
        if (!WaitFor([&] { return Installed() > before; }, std::chrono::seconds(5))) {
            FAIL("join not certified\n" << hub_log->Dump());
        }
    }

    /// Leaves with the switch armed; returns when the vote was heard and the room's answers are being withheld.
    std::chrono::steady_clock::time_point LeaveWithheld() {
        const auto before = Installed();
        fault->armed = true;
        const auto left = std::chrono::steady_clock::now();
        guest->Leave();
        CHECK(guest->CodeRoomControlCounts().departures >= 1);
        REQUIRE(WaitFor([&] { return room.GetRoomMemberList().size() == 1; }, std::chrono::seconds(2)));
        if (!WaitFor([&] { return Installed() > before; }, std::chrono::seconds(4))) {
            FAIL("departure not certified\n" << hub_log->Dump());
        }
        REQUIRE(WaitFor([&] { return fault->withholding.load() && fault->dropped.load() > 0; },
                        std::chrono::seconds(2)));
        return left;
    }
};

} // namespace

TEST_CASE("Hub: last owner released by the departure loop frees its intercept before shutdown",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable()) {
        SUCCEED("built without the hand-over calls");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    rig.Visit();
    (void)rig.LeaveWithheld();
    REQUIRE(rig.guest->CodeRoomControlCounts().lingering);
    std::weak_ptr<Network::RoomMember> member = rig.guest;
    std::weak_ptr<WithholdRoom> hook = rig.fault;
    rig.fault->last_owner = std::move(rig.guest);
    rig.fault->release_on_idle = true;
    rig.fault.reset();
    Network::RoomMember::DrainDepartureLoops();
    CHECK(member.expired());
    CHECK(hook.expired());
}

TEST_CASE("Hub: a withheld acknowledgement of the departure vote ends at the carrier deadline (R753 carrier)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable()) {
        SUCCEED("built without the hand-over calls");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    rig.Visit();
    const auto left = rig.LeaveWithheld();

    // The vote reached the hub once at application level; the leaver never saw its delivery acknowledged.
    CHECK(rig.hub_log->Count("departure carrier open") == 1);
    CHECK(rig.guest_log->Count("departure: vote queued") == 1);
    std::this_thread::sleep_until(left + std::chrono::milliseconds(3500));
    CHECK(rig.guest->CodeRoomControlCounts().lingering);
    CHECK(rig.guest->CodeRoomControlCounts().departure_votes == 0);

    // The original five-second deadline forces cleanup on both sides: one close, no reconnect.
    REQUIRE(WaitFor([&] { return !rig.guest->CodeRoomControlCounts().lingering; }, std::chrono::seconds(4)));
    CHECK(std::chrono::steady_clock::now() - left >= std::chrono::milliseconds(4500));
    REQUIRE(WaitFor([&] { return rig.hub_log->Count("departure carrier closed") == 1; }, std::chrono::seconds(4)));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(rig.hub_log->Count("departure vote heard") == 1);
    CHECK(rig.hub_log->Count("departure carrier closed") == 1);
    CHECK(rig.hub_log->Count("departure carrier open") == 1);
    CHECK(rig.guest->CodeRoomControlCounts().departure_votes == 0);
    CHECK_FALSE(rig.guest->IsConnected());
    CHECK(rig.guest->GetState() == Network::RoomMember::State::Idle);
    CHECK(rig.room.GetRoomMemberList().size() == 1);
    CHECK(rig.hub->VoterKeys() == 0);
}

TEST_CASE("Hub: a departure vote acknowledged after a lifted block counts once and disconnects in order "
          "(R753 carrier)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable()) {
        SUCCEED("built without the hand-over calls");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    rig.Visit();
    const auto left = rig.LeaveWithheld();
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    CHECK(rig.guest->CodeRoomControlCounts().departure_votes == 0);
    CHECK(rig.guest->CodeRoomControlCounts().lingering);

    // Lift the block before the deadline: ENet's retransmission is acknowledged and the carrier closes in order.
    rig.fault->lifted = true;
    REQUIRE(WaitFor([&] { return !rig.guest->CodeRoomControlCounts().lingering; }, std::chrono::seconds(4)));
    CHECK(std::chrono::steady_clock::now() - left < std::chrono::milliseconds(4500));
    CHECK(rig.guest->CodeRoomControlCounts().departure_votes == 1);
    REQUIRE(WaitFor([&] { return rig.hub_log->Count("departure carrier closed") == 1; }, std::chrono::seconds(4)));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(rig.hub_log->Count("departure vote heard") == 1);
    CHECK(rig.hub_log->Count("departure carrier closed") == 1);
    CHECK(rig.guest_log->Count("departure: vote queued") == 1);
    CHECK(rig.room.GetRoomMemberList().size() == 1);
}

TEST_CASE("Hub: leaving again or detaching while the vote ACK is withheld ends the carrier at once; "
          "the next visit gets no stale vote (R753 carrier)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable()) {
        SUCCEED("built without the hand-over calls");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    const bool detach = GENERATE(false, true);
    CAPTURE(detach);
    rig.Visit();
    const auto original = rig.guest->NativeSocket();
    REQUIRE(original != Network::AdoptedSocket::Invalid);
    (void)rig.LeaveWithheld();
    REQUIRE(rig.guest->CodeRoomControlCounts().lingering);

    // Keep the detached socket alive through the next visit. The member must relinquish it exactly once.
    Network::AdoptedSocket retained;
    const auto stop = std::chrono::steady_clock::now();
    if (detach) {
        retained = rig.guest->DetachSocket();
    } else {
        rig.guest->Leave();
    }
    CHECK(std::chrono::steady_clock::now() - stop < std::chrono::milliseconds(500));
    CHECK(rig.guest->NativeSocket() == Network::AdoptedSocket::Invalid);
    if (detach) {
        REQUIRE(retained.Valid());
        CHECK(retained.Get() == original);
    }
    CHECK_FALSE(rig.guest->CodeRoomControlCounts().lingering);
    CHECK(rig.guest->CodeRoomControlCounts().departure_votes == 0);
    REQUIRE(WaitFor([&] { return rig.hub_log->Count("departure carrier closed") == 1; }, std::chrono::seconds(4)));

    // A new visit on the same member: admitted and certified with no vote, carrier or stale frame from the old one.
    const auto queued_before = rig.guest_log->Count("departure: vote queued");
    rig.Visit();
    if (detach) {
        CHECK(rig.guest->NativeSocket() != retained.Get());
        retained.Close();
        CHECK_FALSE(retained.Valid());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    CHECK(rig.hub_log->Count("departure vote heard") == 1);
    CHECK(rig.hub_log->Count("departure carrier open") == 1);
    CHECK(rig.hub_log->Count("departure carrier closed") == 1);
    CHECK(rig.guest_log->Count("departure: vote queued") == queued_before);
    CHECK_FALSE(rig.guest->CodeRoomControlCounts().lingering);
    CHECK(rig.guest->CodeRoomControlCounts().control_gap == 0);
    CHECK(rig.room.GetRoomMemberList().size() == 2);
    CHECK(rig.hub->VoterKeys() == 1);
    CHECK(rig.room.ControlWrongChannel() == 0);
}

TEST_CASE("Hub: a planned M3b attempt freezes, collects every report, prepares, then cancels before Retire and "
          "keeps the room (R760 b part 1)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable()) {
        SUCCEED("built without the planned-flow calls");
        return;
    }
    std::vector<std::shared_ptr<CodeRoomPairs>> planned_guests;
    // How the attempt ends before Retire: the host cancels it, or the window passes with no Installed report.
    const bool by_window = GENERATE(false, true);
    CAPTURE(by_window);
    // The Leave needs a successor with a fresh proved direct edge to every other survivor (R842), so the guests'
    // pairs prove over a wire (loopback has no direct candidate) and carry game traffic before each attempt. No
    // standby transport is bound: a stage is refused, so no Installed report comes (as part 1 wants).
    const std::vector<Endpoint> ends{{0x0A4D0001u, 41001}, {0x0A4D0002u, 41002}, {0x0A4D0003u, 41003}};
    auto by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    CarrierRig rig;
    rig.pair_candidate = [by_port, by_port_mutex](const Endpoint& seen) {
        std::lock_guard lock{*by_port_mutex};
        const auto it = by_port->find(seen.port);
        return it == by_port->end() ? Endpoint{} : it->second;
    };
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    PairWire wire{ends}; // before the guests: their sinks send on it
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<std::atomic<std::size_t>>> received;
    const auto join = [&](std::size_t expected_keys) {
        const auto before = rig.Installed();
        auto options = Offline(rig.dht);
        options.trace = [log = rig.guest_log](const std::string& line) {
            std::lock_guard lock{log->mutex};
            log->traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        REQUIRE(WaitFor([&] { return rig.hub->Display().HasCode(); }, std::chrono::seconds(20)));
        Outcome done;
        sessions.push_back(Session::Join(rig.hub->Display().code, options, nullptr, done.Fn()));
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        const auto end = guests.size();
        REQUIRE(end < ends.size());
        {
            std::lock_guard lock{*by_port_mutex};
            (*by_port)[joined->local_port] = ends[end];
        }
        auto guest = std::make_shared<Network::RoomMember>();
        guest->SetCodeRoomProver(joined->prover);
        AttachOverWire(guest, joined->pairs, joined->peer, wire, end);
        received.push_back(CountReceived(*guest));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        guests.push_back(std::move(guest));
        planned_guests.push_back(joined->pairs);
        REQUIRE(WaitFor([&] { return rig.hub->VoterKeys() == expected_keys; }, std::chrono::seconds(5)));
        if (!WaitFor([&] { return rig.Installed() > before; }, std::chrono::seconds(5))) {
            FAIL("join not certified\n" << rig.hub_log->Dump());
        }
    };
    join(1);
    join(2);
    REQUIRE(WaitFor([&] { return planned_guests[0]->Count().proved == 1 && planned_guests[1]->Count().proved == 1; },
                    std::chrono::seconds(10)));
    Exchange(guests, received);

    REQUIRE(rig.hub->BeginHandOver(true));
    CHECK_FALSE(rig.hub->BeginHandOver()); // a losing legacy request must not switch the mode
    CHECK_FALSE(rig.hub->BeginHandOver(true)); // one at a time
    if (!WaitFor([&] { return rig.hub->HandOver() == HubHandOver::Prepared; }, std::chrono::seconds(8))) {
        FAIL("planned stage " << static_cast<int>(rig.hub->HandOver()) << "\n"
                              << rig.hub_log->Dump() << rig.guest_log->Dump());
    }
    // In the contract's order on every survivor's control: cohort, snapshot, collection, then the Prepare.
    CHECK(rig.hub_log->Count("reachability report accepted count=2") == 1);
    CHECK(rig.hub_log->Count("planned prepare sent survivors=2") == 1);
    REQUIRE(WaitFor([&] { return rig.guest_log->Count("prepare received") == 2; }, std::chrono::seconds(2)));
    CHECK(rig.guest_log->Count("planned cohort registered") == 2);
    CHECK(rig.guest_log->Count("reachability report queued") == 2);
    CHECK(rig.guest_log->Count("planned cohort refused") == 0);
    CHECK(rig.guest_log->Count("reachability report refused") == 0);
    if (PlannedVerifyAvailable()) {
        // Each survivor verified the exact Prepare: the live cohort as prior, its own Leave survivors roster.
        REQUIRE(WaitFor([&] { return rig.guest_log->Count("prepare verified disposition=leave") == 2; },
                        std::chrono::seconds(2)));
        CHECK(rig.guest_log->Count("prepare refused") == 0);
        // Two survivors: each waits for its pair drain (part 3b), so no Installed report is sent yet.
        REQUIRE(WaitFor([&] { return rig.guest_log->Count("installed waits for the pair drain survivors=2") == 2; },
                        std::chrono::seconds(2)));
        CHECK(rig.guest_log->Count("installed report queued") == 0);
    }
    // Frozen: certification pauses while the attempt runs.
    const auto frozen_installs = rig.Installed();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(rig.Installed() == frozen_installs);
    CHECK(rig.hub->HandOver() == HubHandOver::Prepared);

    if (by_window) {
        // Part 1 sends no Installed report: the attempt cancels when the 20 s window from the freeze ends.
        if (!WaitFor([&] { return rig.hub->HandOver() == HubHandOver::Cancelled; }, std::chrono::seconds(25))) {
            FAIL("planned stage " << static_cast<int>(rig.hub->HandOver()) << "\n" << rig.hub_log->Dump());
        }
        CHECK(rig.hub_log->Count("no Installed reports") == 1);
    } else {
        // This Abort names a stale manifest digest (one byte changed by the fixture).
        rig.stale_abort->store(true);
        rig.hub->CancelHandOver();
        REQUIRE(WaitFor([&] { return rig.hub->HandOver() == HubHandOver::Cancelled; }, std::chrono::seconds(2)));
        rig.stale_abort->store(false);
        CHECK(rig.hub_log->Count("cancelled by the host") == 1);
        CHECK(rig.hub_log->Count("planned cancel adapter=1 waiting=1") == 1);
    }
    const auto aborted = [&] { return rig.guest_log->Count("planned attempt aborted"); };
    const auto expired = [&] { return rig.guest_log->Count("planned state expired"); };
    if (PlannedAbortAvailable()) {
        // After the manifest is sealed the Abort names its digest.
        CHECK(rig.hub_log->Count("planned abort sent tag=1 controls=2/2") == 1);
        if (!by_window || !PlannedVerifyAvailable()) {
            // A stale digest, or any digest with no verified plan, matches nothing a survivor holds: every held
            // attempt stays exactly as it was (to its local expiry or the next attempt).
            REQUIRE(WaitFor([&] { return rig.guest_log->Count("abort ignored: not this attempt") +
                                         rig.guest_log->Count("abort ignored: no attempt") == 2; },
                            std::chrono::seconds(2)));
            CHECK(aborted() == 0);
            if (!by_window) {
                CHECK(rig.guest_log->Count("abort ignored: not this attempt") == 2);
            }
        } else {
            // The attempt's own digest rolls every verified survivor back at once (unless its own 20 s local
            // expiry, which runs alongside the incumbent's window, got there first).
            REQUIRE(WaitFor([&] { return aborted() + expired() == 2; }, std::chrono::seconds(2)));
            CHECK(rig.guest_log->Count("abort ignored: not this attempt") == 0);
        }
    }
    // The room is kept: both guests stay, the electorate is certified again, and a new player is admitted.
    CHECK(rig.hub->VoterKeys() == 2);
    CHECK(rig.hub->CanHandOver());
    for (const auto& engine : planned_guests) {
        CHECK_FALSE(engine->HandOver().snapshot);
    }
    if (by_window) {
        REQUIRE(WaitFor([&] { return aborted() + expired() == 2; }, std::chrono::seconds(5)));
    } else {
        // Supersede the first held (still verified) Prepare without a membership change or a new grant.
        Exchange(guests, received);
        REQUIRE(rig.hub->BeginHandOver(true));
        REQUIRE(WaitFor([&] { return rig.guest_log->Count("prepare received") == 4; },
                        std::chrono::seconds(8)));
        if (PlannedVerifyAvailable()) {
            REQUIRE(WaitFor([&] { return rig.guest_log->Count("prepare verified disposition=leave") == 4; },
                            std::chrono::seconds(2)));
        }
        rig.hub->CancelHandOver();
        REQUIRE(WaitFor([&] { return rig.hub->HandOver() == HubHandOver::Cancelled; },
                        std::chrono::seconds(2)));
        if (PlannedAbortAvailable() && PlannedVerifyAvailable()) {
            // This time the Abort names the current attempt's own digest: both survivors roll back at once.
            CHECK(rig.hub_log->Count("planned abort sent tag=1 controls=2/2") == 2);
            REQUIRE(WaitFor([&] { return aborted() == 2; }, std::chrono::seconds(2)));
        }
    }
    if (PlannedAbortAvailable()) {
        // Before the manifest is sealed the Abort names the collection nonce (the adapter matches it to each
        // control's current freeze anchor): every survivor drops the attempt at once, with no local expiry.
        const auto accepted = rig.hub_log->Count("reachability report accepted count=2");
        const auto aborted_before = aborted();
        rig.hold_collection->store(true);
        REQUIRE(rig.hub->BeginHandOver(true));
        if (!WaitFor([&] { return rig.hub_log->Count("reachability report accepted count=2") > accepted; },
                     std::chrono::seconds(8))) {
            FAIL("planned stage " << static_cast<int>(rig.hub->HandOver()) << "\n" << rig.hub_log->Dump());
        }
        CHECK(rig.hub->HandOver() == HubHandOver::Collecting);
        rig.hub->CancelHandOver();
        REQUIRE(WaitFor([&] { return rig.hub->HandOver() == HubHandOver::Cancelled; }, std::chrono::seconds(2)));
        rig.hold_collection->store(false);
        CHECK(rig.hub_log->Count("planned abort sent tag=0 controls=2/2") == 1);
        if (!WaitFor([&] { return aborted() == aborted_before + 2; }, std::chrono::seconds(2))) {
            FAIL(rig.guest_log->Dump());
        }
        CHECK(rig.guest_log->Count("authority frame refused") == 0);
        for (const auto& engine : planned_guests) {
            CHECK_FALSE(engine->HandOver().snapshot);
        }
    }
    join(3);
    CHECK(rig.hub->HandOver() == HubHandOver::Cancelled);
    REQUIRE(rig.hub->BeginHandOver(true));
    rig.hub->CancelHandOver(); // may arrive during Checking, before the service thread freezes
    REQUIRE(WaitFor([&] { return rig.hub->HandOver() == HubHandOver::Cancelled; },
                    std::chrono::seconds(2)));
    CHECK(rig.hub->VoterKeys() == 3);

    for (auto& guest : guests) {
        guest->Leave();
    }
}

TEST_CASE("Hub: a planned M3b sole survivor reports Installed, verifies Retire, then refuses any Abort "
          "(R760 b part 3a)",
          "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    rig.Visit();
    rig.abort_after_retire->store(true);

    REQUIRE(rig.hub->BeginHandOver(true));
    if (!WaitFor([&] { return rig.hub->HandOver() == HubHandOver::PlannedRetired; }, std::chrono::seconds(10))) {
        FAIL("planned stage " << static_cast<int>(rig.hub->HandOver()) << "\n"
                              << rig.hub_log->Dump() << rig.guest_log->Dump());
    }
    // The sole survivor verified the Prepare, needed no pair drain, and sent its Installed report.
    CHECK(rig.hub_log->Count("planned prepare sent survivors=1") == 1);
    CHECK(rig.guest_log->Count("prepare verified disposition=leave") == 1);
    CHECK(rig.guest_log->Count("installed waits for the pair drain") == 0);
    CHECK(rig.guest_log->Count("installed report queued") == 1);
    CHECK(rig.hub_log->Count("installed report accepted count=1") == 1);
    CHECK(rig.hub_log->Count("planned retire sent survivors=1/1") == 1);
    if (!WaitFor([&] { return rig.guest_log->Count("retire verified") == 1; }, std::chrono::seconds(2))) {
        FAIL(rig.guest_log->Dump());
    }
    CHECK(rig.guest_log->Count("retire refused") == 0);
    CHECK(rig.guest_log->Count("retire ignored") == 0);

    if (PlannedAbortAvailable()) {
        // A faulty incumbent's Abort after Retire, by nonce and by the attempt's own digest: both are refused and
        // the verified Retire is never rolled back.
        CHECK(rig.hub_log->Count("planned abort sent tag=0 controls=1/1") == 1);
        CHECK(rig.hub_log->Count("planned abort sent tag=1 controls=1/1") == 1);
        if (!WaitFor([&] { return rig.guest_log->Count("abort ignored: retired") == 2; },
                     std::chrono::seconds(2))) {
            FAIL(rig.guest_log->Dump());
        }
        CHECK(rig.guest_log->Count("planned attempt aborted") == 0);
    }
    // After Retire the host can neither cancel nor restart, and the survivor's state does not expire.
    rig.hub->CancelHandOver();
    CHECK_FALSE(rig.hub->BeginHandOver(true));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(rig.hub->HandOver() == HubHandOver::PlannedRetired);
    CHECK(rig.hub_log->Count("cancelled by the host") == 0);
    CHECK(rig.guest_log->Count("planned state expired") == 0);
    CHECK(rig.guest_log->Count("planned attempt aborted") == 0);
    const auto departures = rig.guest->CodeRoomControlCounts().departures;
    rig.guest->Leave();
    CHECK(rig.guest->CodeRoomControlCounts().departures == departures);
    CHECK_FALSE(rig.guest->CodeRoomControlCounts().lingering);
}

TEST_CASE("Hub: a guest's failed succession names SSC's reason", "[network][p2p][hub]") {
    CodeRoomPairs::HandOverView view;
    CHECK(std::string{SuccessionFailureReason(view)} == "state");
    view.snapshot = true;
    CHECK(std::string{SuccessionFailureReason(view)} == "change");
    view.removal_committed = true;
    CHECK(std::string{SuccessionFailureReason(view)} == "route");
    view.asked = true;
    CHECK(std::string{SuccessionFailureReason(view)} == "votes");
    view.asked = false;
    view.voted_next = true; // held by its vote for another asker that never got a majority
    CHECK(std::string{SuccessionFailureReason(view)} == "split");
    CHECK_FALSE(UnfinishedSuccession(view, true)); // no cohort
    view.cohort = true;
    CHECK_FALSE(view.ended);
    CHECK(UnfinishedSuccession(view, true)); // remote close before timeout
    CHECK_FALSE(UnfinishedSuccession(view, false)); // local leave or later visit
    view.ended = true;
    CHECK(UnfinishedSuccession(view, true));
    view.followed = true;
    CHECK_FALSE(UnfinishedSuccession(view, true));
    view.followed = false;
    view.leased = true;
    CHECK_FALSE(UnfinishedSuccession(view, true));
    // The planned flow (E-P1) pins no leased cohort and keeps its frozen snapshot apart: its removal vote stands in.
    CodeRoomPairs::HandOverView planned;
    planned.removal_voted = true;
    CHECK(std::string{SuccessionFailureReason(planned)} == "change");
    CHECK(UnfinishedSuccession(planned, true));
}

// The direct path at run time: a creator and two guests, whose pair datagrams travel between two non-loopback test
// endpoints on an in-memory wire (the hub introduces each guest by its end; all room traffic is real, on loopback).
// Each case is a fresh room and a fresh pair.
TEST_CASE("Hub: two guests prove, switch to and fall back from their direct path", "[network][p2p][hub]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    enum class Case {
        Direct,
        LateConfirmed,
        LostConfirmed,
        Stall,
        Hold,
        StrikeClear,
        SendError,
        Window,
        Replace,
        HandOver,
        HandOverRun,
        HandOverRunRefused
    };
    const Case which = GENERATE(Case::Direct, Case::LateConfirmed, Case::LostConfirmed, Case::Stall, Case::Hold,
                                Case::StrikeClear, Case::SendError, Case::Window, Case::Replace, Case::HandOver,
                                Case::HandOverRun, Case::HandOverRunRefused);
    INFO("case " << static_cast<int>(which));

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    std::array<GuestLog, 3> logs;
    // 10.77.0.1, 10.77.0.2 and, for a replacement guest, 10.77.0.3.
    const std::vector<Endpoint> ends{{0x0A4D0001u, 41001}, {0x0A4D0002u, 41002}, {0x0A4D0003u, 41003}};
    PairWire wire{ends};
    using Fate = PairWire::Fate;
    using Verdict = PairWire::Verdict;

    // Delayed proof (not an early hub offer: the end that sends Confirmed offers only after the peer's offer, so
    // Eden ends never send one). EDMP byte 5 is the flight; 4 is Confirmed, the proof's final flight, sent by
    // whichever end the pair made side 1. LateConfirmed also loses the first EDMP datagram each way and holds every
    // Confirmed for 200 ms; LostConfirmed loses the first Confirmed, which the next probe round repeats.
    constexpr std::uint8_t Confirmed = 4;
    auto confirmed_sent = std::make_shared<std::atomic<int>>(0); // Confirmed flights the wire saw (any fate)
    if (which == Case::LateConfirmed) {
        auto lost = std::make_shared<std::array<bool, 2>>();
        wire.SetPolicy([lost, confirmed_sent](std::size_t from, std::size_t, std::span<const std::uint8_t> bytes) {
            if (!IsKind(bytes, "EDMP\x01") || bytes.size() < 6) {
                return Verdict{};
            }
            if (!(*lost)[from]) {
                (*lost)[from] = true;
                return Verdict{Fate::Drop};
            }
            if (bytes[5] != Confirmed) {
                return Verdict{};
            }
            ++*confirmed_sent;
            return Verdict{Fate::Deliver, std::chrono::milliseconds(200)};
        });
    } else if (which == Case::LostConfirmed) {
        wire.SetPolicy([confirmed_sent](std::size_t, std::size_t, std::span<const std::uint8_t> bytes) {
            if (IsKind(bytes, "EDMP\x01") && bytes.size() >= 6 && bytes[5] == Confirmed) {
                if ((*confirmed_sent)++ == 0) {
                    return Verdict{Fate::Drop};
                }
            }
            return Verdict{};
        });
    }
    // Replace: keep copies of the old pair's last direct data frame and last probe datagram from guest 0.
    struct Captured {
        std::vector<std::uint8_t> data, probe;
    };
    auto captured = std::make_shared<Captured>();
    if (which == Case::Replace) {
        wire.SetPolicy([captured](std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes) {
            if (from == 0 && to == 1) {
                if (IsKind(bytes, "EDMT\x02")) {
                    captured->data.assign(bytes.begin(), bytes.end());
                } else if (IsKind(bytes, "EDMP\x01")) {
                    captured->probe.assign(bytes.begin(), bytes.end());
                }
            }
            return Verdict{};
        });
    }

    auto by_port =std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    auto host_options = Offline(dht);
    auto hub_log = std::make_shared<GuestLog>();
    host_options.trace = [hub_log](const std::string& line) {
        std::lock_guard lock{hub_log->mutex};
        hub_log->traces.emplace_back(line, std::chrono::steady_clock::now());
    };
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
    REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                        "Host", {}, {}, std::move(opened->socket)));
    Network::RoomMember creator;
    creator.Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password,
                 "", {}, [hub](std::uint16_t port) { return hub->BindCreator(port); });
    REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
    REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
    const std::string code = hub->Display().code;

    // Slot i is wire end i and log i. Two guests join; Replace adds a third in slot 2 after guest 0 leaves.
    Network::Room next_room;  // HandOver: the successor's room (destroyed after every member left)
    Network::Room other_room; // HandOverRun: the second guest's (used only if it is the one that takes over)
    std::shared_ptr<CodeRoomHub> next_hub;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::shared_ptr<StepTimeline>> timelines;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<decltype(guests[0]->BindOnProxyPacketReceived({}))> handles;
    const auto join = [&](std::size_t i, const std::string& with_code) {
        auto options = Offline(dht);
        options.trace = [&log = logs[i]](const std::string& line) {
            std::lock_guard lock{log.mutex};
            log.traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        Outcome done;
        sessions.push_back(Session::Join(with_code, options, nullptr, done.Fn()));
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
        timelines.push_back(joined->timeline);
    };
    join(0, code);
    join(1, code);

    // Both ends prove the route with probes, then each one's offer is accepted: both outgoing paths are direct.
    REQUIRE(WaitFor([&] { return engines[0]->Count().direct == 1 && engines[1]->Count().direct == 1; },
                    std::chrono::seconds(10)));
    for (const auto& engine : engines) {
        CHECK(engine->Count().pairs == 1);
        CHECK(engine->Count().proved == 1);
        CHECK(engine->Count().fallbacks == 0);
    }

    // To the other of the first two guests unless `to` names a slot.
    const auto send = [&](std::size_t from, std::uint16_t first, std::uint16_t count, bool broadcast = false,
                          std::optional<std::size_t> to = std::nullopt) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[to.value_or(1 - from)]->GetFakeIpAddress(), 7001};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = broadcast;
        for (std::uint16_t n = first; n < first + count; ++n) {
            packet.data = Numbered(n);
            guests[from]->SendProxyPacket(packet);
        }
    };
    // Exactly `count` numbered messages, in order, each once (a late duplicate gets 100 ms to show).
    const auto expect_numbered = [&](std::size_t to, std::uint16_t count) {
        REQUIRE(WaitFor([&] { return logs[to].Received() >= count; }, std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::lock_guard lock{logs[to].mutex};
        REQUIRE(logs[to].payloads.size() == count);
        for (std::uint16_t n = 0; n < count; ++n) {
            CHECK(logs[to].payloads[n] == Numbered(n));
        }
    };
    const auto data_from = [](std::size_t from) {
        return [from](std::size_t sender, std::size_t, std::span<const std::uint8_t> bytes) {
            return sender == from && IsKind(bytes, "EDMT\x02");
        };
    };

    switch (which) {
    case Case::Direct:
    case Case::LateConfirmed:
    case Case::LostConfirmed: {
        // At most four unacknowledged at a time (a ninth would rightly force the window fallback): each group waits
        // for its delivery and the ACK's way back, as paced game traffic would.
        if (which == Case::LateConfirmed) {
            CHECK(confirmed_sent->load() >= 1); // the proof ended with a Confirmed held 200 ms
        } else if (which == Case::LostConfirmed) {
            CHECK(confirmed_sent->load() >= 2); // the lost one and its repeat
        }
        const std::uint16_t count = which == Case::Direct ? 20 : 5;
        for (std::uint16_t first = 0; first < count; first += 4) {
            const auto group = static_cast<std::uint16_t>(std::min<int>(4, count - first));
            send(0, first, group);
            send(1, first, group);
            const auto upto = static_cast<std::size_t>(first + group);
            REQUIRE(WaitFor([&] { return logs[0].Received() == upto && logs[1].Received() == upto; },
                            std::chrono::seconds(5)));
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        expect_numbered(1, count);
        expect_numbered(0, count);
        for (const auto& engine : engines) {
            const auto c = engine->Count();
            CHECK(c.sent_direct == count);
            CHECK(c.sent_hub == 0);
            CHECK(c.delivered == count);
            CHECK(c.refused == 0);
            CHECK(c.fallbacks == 0);
        }
        // A broadcast arrives once, as a stream copy (R1002), and is no data of the reliable lane.
        send(0, count, 1, true);
        REQUIRE(WaitFor([&] { return logs[1].Received() == count + 1u; }, std::chrono::seconds(5)));
        CHECK(engines[1]->Count().delivered == count);
        CHECK(engines[0]->Count().sent_direct == count);
        if (which == Case::Direct) {
            // The log line for a pair that ends carries its own counts (an ordinal, no id).
            guests[1]->Leave();
            REQUIRE(WaitFor([&] { return engines[0]->Count().pairs == 0; }, std::chrono::seconds(10)));
            const auto n = std::to_string(count);
            INFO(logs[0].Dump());
            const auto left = logs[0].TracedLine("pairs counts pair=1 at=left proved=1 direct=1 fallbacks=0 sent_direct=" +
                                                 n + " sent_hub=0 delivered=" + n + " delivered_direct=" + n +
                                                 " max_gap_ms=");
            REQUIRE(left.has_value());
            // The groups were paced: each waited for its delivery and then 30 ms, so the longest gap between two
            // deliveries from this pair is at least 30 ms and well under the 5 s group limit.
            const auto gap = std::stoull(left->substr(left->rfind("max_gap_ms=") + 11));
            CHECK(gap >= 30);
            CHECK(gap < 5000);
        }
        break;
    }
    case Case::Stall: {
        // A dead direct path: every pair frame between the guests vanishes, data and ACKs (probes and the hub stay).
        // After 250 ms or more without an ACK, guest 0 holds the route (R828 item 1a): its three frames go once more,
        // the same sealed bytes, on the hub, and reach guest 1 there. Its ACK cannot come back on the dead path. The
        // next frame goes only straight (R1003 B2); 250 ms without its ACK is the second strike, which falls back
        // exactly as before: the core resends what is unacknowledged through the hub, and guest 1's watermark drops
        // the copies it already has.
        const auto dead = [](std::size_t, std::size_t, std::span<const std::uint8_t> b) {
            return IsKind(b, "EDMT\x02");
        };
        wire.SetPolicy([dead](std::size_t f, std::size_t t, std::span<const std::uint8_t> b) {
            return dead(f, t, b) ? Verdict{Fate::Drop} : Verdict{};
        });
        const auto start = std::chrono::steady_clock::now();
        send(0, 0, 3);
        REQUIRE(WaitFor([&] { return logs[0].Traced("hold ack timeout copies=3").has_value(); },
                        std::chrono::seconds(3)));
        const auto held = *logs[0].Traced("hold ack timeout copies=3");
        CHECK(held - start >= std::chrono::milliseconds(250));
        const auto straight = std::chrono::steady_clock::now();
        send(0, 3, 1);
        REQUIRE(WaitFor([&] { return logs[0].Traced("fallback stall").has_value(); }, std::chrono::seconds(3)));
        CHECK(*logs[0].Traced("fallback stall") - straight >= std::chrono::milliseconds(250));
        expect_numbered(1, 4); // once each and in order: copy, then the fallback's resend, dropped as duplicates
        send(0, 4, 3); // later messages follow on the hub
        expect_numbered(1, 7);
        const auto c = engines[0]->Count();
        CHECK(c.holds == 1);
        CHECK(c.sent_hold == 3);
        CHECK(c.fallbacks == 1);
        CHECK(c.sent_direct == 4);
        CHECK(c.sent_hub == 7);
        CHECK(engines[1]->Count().delivered == 7);
        CHECK(logs[0].Count("hold ack timeout") == 1);
        CHECK_FALSE(logs[0].Traced("fallback send").has_value());
        break;
    }
    case Case::Hold: {
        // R828 item 1a: one ACK timeout does not end the direct path. Guest 0's first three direct frames vanish
        // (guest 1's ACKs pass). The copies reach guest 1 through the hub and their ACKs empty the window. R1003 B2:
        // with nothing outstanding the timer stops and the strike stays; the next straight frame decides. Here it
        // arrives, its ACK is past the copies, and the strike clears: no fallback.
        auto lose = std::make_shared<std::atomic<int>>(3);
        wire.SetPolicy([lose](std::size_t f, std::size_t, std::span<const std::uint8_t> b) {
            if (f == 0 && IsKind(b, "EDMT\x02") && b.size() > 5 && b[5] == 1 && lose->load() > 0) {
                --*lose;
                return Verdict{Fate::Drop};
            }
            return Verdict{};
        });
        const auto start = std::chrono::steady_clock::now();
        send(0, 0, 3);
        expect_numbered(1, 3);
        const auto held = logs[0].Traced("hold ack timeout copies=3");
        REQUIRE(held.has_value());
        CHECK(*held - start >= std::chrono::milliseconds(250));
        std::this_thread::sleep_for(std::chrono::milliseconds(700)); // long past the old second deadline
        CHECK_FALSE(logs[0].Traced("fallback stall").has_value());
        send(0, 3, 1);
        expect_numbered(1, 4);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        const auto c = engines[0]->Count();
        CHECK(c.holds == 1);
        CHECK(c.sent_hold == 3);
        CHECK(c.sent_hub == 0);
        CHECK(c.fallbacks == 0);
        CHECK(c.sent_direct == 4);
        CHECK(engines[1]->Count().delivered == 4);
        break;
    }
    case Case::StrikeClear: {
        // What clears the strike (R828 item 1a, as SSC): an ACK past the frames the hub also carried, or a repeated
        // ACK (the peer acknowledges a gap or a duplicate without data). Data the peer sends direct does not.
        // `lose` drops that many of guest 0's next direct data frames; everything else passes.
        auto lose = std::make_shared<std::atomic<int>>(0);
        wire.SetPolicy([lose](std::size_t f, std::size_t, std::span<const std::uint8_t> b) {
            if (f == 0 && IsKind(b, "EDMT\x02") && b.size() > 5 && b[5] == 1 && lose->load() > 0) {
                --*lose;
                return Verdict{Fate::Drop};
            }
            return Verdict{};
        });
        const auto holds = [&] { return engines[0]->Count().holds; };
        const auto received = [&](std::size_t to, std::size_t n) {
            REQUIRE(WaitFor([&] { return logs[to].Received() == n; }, std::chrono::seconds(5)));
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); // its ACK's way back
        };
        // 1. Frame 0 vanishes: a hold, its copy is delivered, and its ACK reaches only what the hub carried.
        lose->store(1);
        send(0, 0, 1);
        REQUIRE(WaitFor([&] { return holds() == 1; }, std::chrono::seconds(3)));
        received(1, 1);
        // 2. Frame 1 goes direct, and its ACK is past the copy: the strike clears, so frame 2's loss is held again
        //    instead of falling back.
        send(0, 1, 1);
        received(1, 2);
        lose->store(1);
        send(0, 2, 1);
        REQUIRE(WaitFor([&] { return holds() == 2; }, std::chrono::seconds(3)));
        received(1, 3);
        CHECK(engines[0]->Count().fallbacks == 0);
        // 3. Frame 3 vanishes and frame 4 arrives direct, a gap: guest 1 repeats its ACK. That clears the strike, so
        //    their timeout is a third hold, not a fallback.
        lose->store(1);
        send(0, 3, 2);
        REQUIRE(WaitFor([&] { return holds() == 3; }, std::chrono::seconds(3)));
        received(1, 5);
        CHECK(engines[0]->Count().fallbacks == 0);
        // 4. Guest 1's data reaches guest 0 direct: no evidence for guest 0's own direction. Frame 5 vanishes: the
        //    strike from the third hold stands, so this timeout is the second in a row and falls back.
        send(1, 0, 1);
        received(0, 1);
        lose->store(1);
        send(0, 5, 1);
        REQUIRE(WaitFor([&] { return logs[0].Traced("fallback stall").has_value(); }, std::chrono::seconds(3)));
        expect_numbered(1, 6);
        const auto c = engines[0]->Count();
        CHECK(c.holds == 3);
        CHECK(c.fallbacks == 1);
        CHECK(c.sent_direct == 6);
        CHECK(engines[1]->Count().delivered == 6);
        CHECK(engines[1]->Count().refused == 0);
        break;
    }
    case Case::SendError: {
        // The socket refuses guest 0's direct frames: it falls back on its next pass, not after the stall time.
        const auto refuse = data_from(0);
        wire.SetPolicy([refuse](std::size_t f, std::size_t t, std::span<const std::uint8_t> b) {
            return refuse(f, t, b) ? Verdict{Fate::Fail} : Verdict{};
        });
        send(0, 0, 3);
        REQUIRE(WaitFor([&] { return logs[0].Traced("fallback send").has_value(); }, std::chrono::seconds(3)));
        CHECK_FALSE(logs[0].Traced("fallback stall").has_value());
        expect_numbered(1, 3);
        send(0, 3, 3);
        expect_numbered(1, 6);
        CHECK(engines[0]->Count().fallbacks == 1);
        CHECK(engines[1]->Count().delivered == 6);
        break;
    }
    case Case::Window: {
        // Guest 1's direct ACKs vanish: eight frames fill guest 0's window. R1004 B: the ninth goes sealed on the
        // pair's stream lane and the path stays direct (no "fallback window"); all nine arrive once (order between
        // the two lanes is not promised).
        const auto lose = data_from(1);
        wire.SetPolicy([lose](std::size_t f, std::size_t t, std::span<const std::uint8_t> b) {
            return lose(f, t, b) ? Verdict{Fate::Drop} : Verdict{};
        });
        send(0, 0, 9);
        REQUIRE(WaitFor([&] { return logs[1].Received() >= 9; }, std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::lock_guard lock{logs[1].mutex};
            REQUIRE(logs[1].payloads.size() == 9);
            for (std::uint16_t n = 0; n < 9; ++n) {
                CHECK(std::count(logs[1].payloads.begin(), logs[1].payloads.end(), Numbered(n)) == 1);
            }
        }
        CHECK_FALSE(logs[0].Traced("fallback window").has_value());
        CHECK(WindowStreamedOf(engines[0]->Count()) == 1);
        CHECK(engines[0]->Count().sent_direct == 8);
        CHECK(engines[1]->Count().delivered == 8); // the ninth came on the stream lane, not the data lane
        break;
    }
    case Case::Replace: {
        // D6: guest 0 leaves and a new guest takes a seat. Guest 1 drops the old pair, proves a fresh one with the
        // newcomer, and accepts none of the old pair's traffic, from the old end or from the newcomer's.
        send(0, 0, 3);
        expect_numbered(1, 3);
        REQUIRE_FALSE(captured->data.empty());
        REQUIRE_FALSE(captured->probe.empty());
        guests[0]->Leave();
        REQUIRE(WaitFor([&] { return engines[1]->Count().pairs == 0; }, std::chrono::seconds(10)));
        REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
        join(2, hub->Display().code);
        REQUIRE(WaitFor([&] { return engines[1]->Count().direct == 2 && engines[2]->Count().direct == 1; },
                        std::chrono::seconds(10)));
        CHECK(engines[1]->Count().pairs == 1);
        CHECK(engines[1]->Count().proved == 2);
        CHECK(engines[2]->Count().proved == 1);

        const auto before = engines[1]->Count();
        for (const std::size_t end : {std::size_t{0}, std::size_t{2}}) {
            wire.Send(end, ends[1], captured->data, {});
            wire.Send(end, ends[1], captured->probe, {});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto after = engines[1]->Count();
        CHECK(after.delivered == before.delivered);
        CHECK(after.refused == before.refused); // never opened: no pair accepts the old keys
        CHECK(after.proved == before.proved);
        CHECK(after.pairs == 1);
        CHECK(after.fallbacks == 0);
        CHECK(logs[1].Received() == 3);

        // The fresh pair carries numbered messages both ways, directly.
        for (std::uint16_t first = 3; first < 7; first += 2) {
            send(2, first, 2, false, 1);
            send(1, static_cast<std::uint16_t>(first - 3), 2, false, 2);
            const auto upto = static_cast<std::size_t>(first + 2);
            REQUIRE(WaitFor([&] { return logs[1].Received() == upto && logs[2].Received() == upto - 3; },
                            std::chrono::seconds(5)));
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        expect_numbered(1, 7);
        expect_numbered(2, 4);
        CHECK(engines[2]->Count().sent_direct == 4);
        CHECK(engines[2]->Count().sent_hub == 0);
        CHECK(engines[1]->Count().sent_direct == 4);
        CHECK(engines[1]->Count().sent_hub == 0);
        CHECK(engines[1]->Count().delivered == 7);
        break;
    }
    case Case::HandOver: {
        // M3, three to two with proved routes: the creator hands over; after the removal the first guest in member
        // order that has a route to the other asks for the next term on their pair (EDMT 6 on the proved direct
        // route), the other votes, gets the certificate in the same pass and follows; the creator hears EDAE 7.
        if (!HandOverAvailable()) {
            CHECK_FALSE(hub->BeginHandOver());
            break;
        }
        auto authority_frames = std::make_shared<std::atomic<int>>(0);
        auto stream_frames = std::make_shared<std::array<std::atomic<int>, 2>>(); // data frames sent by guest 0, 1
        wire.SetPolicy([authority_frames, stream_frames](std::size_t from, std::size_t,
                                                         std::span<const std::uint8_t> bytes) {
            if (IsKind(bytes, "EDMT\x02") && bytes.size() > 5 && bytes[5] == 6) {
                ++*authority_frames;
            }
            if (IsStreamFrame(bytes) && bytes.size() > 64 && from < 2) {
                ++(*stream_frames)[from];
            }
            return Verdict{};
        });
        // R1002: a guest's game broadcast, numbered from `first`, to the room's .255 (one every 16 ms).
        const auto broadcast = [&](std::size_t from, std::uint16_t first, std::uint16_t n) {
            Network::ProxyPacket packet{};
            packet.local_endpoint = {Network::Domain::INET, guests[from]->GetFakeIpAddress(), 7000};
            auto to = guests[from]->GetFakeIpAddress();
            to[3] = 255;
            packet.remote_endpoint = {Network::Domain::INET, to, 7000};
            packet.protocol = Network::Protocol::UDP;
            packet.broadcast = true;
            for (std::uint16_t k = first; k < first + n; ++k) {
                packet.data = Numbered(k);
                guests[from]->SendProxyPacket(packet);
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        };
        // How often each of [first, first + n) is in `to`'s log.
        const auto copies = [&](std::size_t to, std::uint16_t first, std::uint16_t n) {
            std::vector<int> seen(n, 0);
            std::lock_guard lock{logs[to].mutex};
            for (const auto& payload : logs[to].payloads) {
                const auto k = payload.size() == 3 ? static_cast<std::uint16_t>(payload[0] << 8 | payload[1]) : 0;
                if (payload.size() == 3 && k >= first && k < first + n) {
                    ++seen[k - first];
                }
            }
            return seen;
        };
        // Before the hand-over the pair is direct: guest 0's stream reaches guest 1 on its stream lane, once each.
        broadcast(0, 300, 6);
        REQUIRE(WaitFor([&] { return std::ranges::count(copies(1, 300, 6), 1) == 6; }, std::chrono::seconds(5)));
        CHECK((*stream_frames)[0].load() == 6);
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == 2; }, std::chrono::seconds(5)));
        REQUIRE(hub->BeginHandOver());
        // Failures here are reported with every trace and end the case normally (the room is torn down below).
        const auto views = [&] {
            std::string text = "hub stage " + std::to_string(static_cast<int>(hub->HandOver()));
            for (std::size_t i = 0; i < 2; ++i) {
                const auto v = engines[i]->HandOver();
                text += "\nguest " + std::to_string(i) + " cohort=" + std::to_string(v.cohort) +
                        " voted=" + std::to_string(v.voted) + " snapshot=" + std::to_string(v.snapshot) +
                        " removal_voted=" + std::to_string(v.removal_voted) +
                        " committed=" + std::to_string(v.removal_committed) + " asked=" + std::to_string(v.asked) +
                        " leased=" + std::to_string(v.leased) + " followed=" + std::to_string(v.followed) +
                        " ended=" + std::to_string(v.ended);
            }
            return text + "\n-- hub\n" + hub_log->Dump() + "-- guest 0\n" + logs[0].Dump() + "-- guest 1\n" +
                   logs[1].Dump();
        };
        const bool attached = WaitFor(
            [&] {
                const auto a = engines[0]->HandOver();
                const auto b = engines[1]->HandOver();
                return (a.leased && b.followed) || (b.leased && a.followed);
            },
            std::chrono::seconds(15));
        if (!attached) {
            FAIL_CHECK(views());
            break;
        }
        const auto a = engines[0]->HandOver();
        const auto b = engines[1]->HandOver();
        CHECK(a.asked != b.asked); // one asker: the follower had voted before its own turn came
        CHECK_FALSE(a.ended);
        CHECK_FALSE(b.ended);
        // Request, ballot and certificate, each on the proved direct route.
        CHECK(authority_frames->load() >= 3);
        const std::size_t successor = a.leased ? 0 : 1;
        CHECK(logs[successor].Traced("asked for the next term sequence=1").has_value());
        CHECK_FALSE(logs[successor].Traced("asked for the next term sequence=2").has_value());
        CHECK(logs[1 - successor].Traced("follows the successor").has_value());
        // The creator hears EDAE 7 only once the successor's room is up.
        CHECK(hub->HandOver() == HubHandOver::Removed);

        // The swap. The successor restores the room on its own socket, tells the creator, and moves there; the
        // follower leaves the old room from the same tuple, is greeted, reports, and joins at its kept address.
        const std::size_t follower = 1 - successor;
        auto swap_options = Offline(dht);
        swap_options.trace = [hub_log](const std::string& line) {
            std::lock_guard lock{hub_log->mutex};
            hub_log->traces.emplace_back("next " + line, std::chrono::steady_clock::now());
        };
        swap_options.test_room_tuple = [by_port, by_port_mutex](const Endpoint& proved) {
            std::lock_guard lock{*by_port_mutex};
            for (const auto& [port, end] : *by_port) {
                if (end == proved) {
                    return Endpoint{0x7F000001u, port};
                }
            }
            return proved;
        };
        const auto successor_kept = guests[successor]->GetFakeIpAddress();
        const auto follower_kept = guests[follower]->GetFakeIpAddress();
        // E3: neither guest ever reports another state, nor IsConnected()==false, from here to the end of the swap.
        std::array<std::atomic<int>, 2> state_events{};
        std::array<Network::RoomMember::CallbackHandle<Network::RoomMember::State>, 2> state_handles;
        for (std::size_t i = 0; i < 2; ++i) {
            state_handles[i] = guests[i]->BindOnStateChanged(
                [&state_events, i](const Network::RoomMember::State& state) {
                    // Joined -> Moderator in the successor's own room is allowed; leaving the room is not.
                    if (state != Network::RoomMember::State::Joined &&
                        state != Network::RoomMember::State::Moderator) {
                        state_events[i].fetch_add(1);
                    }
                });
        }
        std::atomic<bool> sampling{true};
        std::array<std::atomic<int>, 2> disconnected_samples{};
        std::atomic<int> samples{0};
        std::thread sampler([&] {
            while (sampling.load()) {
                for (std::size_t i = 0; i < 2; ++i) {
                    if (!guests[i]->IsConnected()) {
                        disconnected_samples[i].fetch_add(1);
                    }
                }
                samples.fetch_add(1);
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        });
        const auto stop_sampling = [&] {
            if (sampling.exchange(false)) {
                sampler.join();
                for (std::size_t i = 0; i < 2; ++i) {
                    guests[i]->Unbind(state_handles[i]);
                }
            }
        };
        struct StopSampling {
            std::function<void()> stop;
            ~StopSampling() {
                stop();
            }
        } stop_on_exit{stop_sampling};
        // R1002: the follower's game keeps broadcasting through the whole swap (the candidate becomes the hub). No
        // frame may reach the successor twice, whichever route each took.
        std::atomic<bool> streaming{true};
        std::atomic<std::uint16_t> streamed_up_to{1000};
        std::thread game([&] {
            while (streaming.load()) {
                broadcast(follower, streamed_up_to.load(), 1);
                streamed_up_to.fetch_add(1);
            }
        });
        const auto stop_game = [&] {
            if (streaming.exchange(false)) {
                game.join();
            }
        };
        struct StopGame {
            std::function<void()> stop;
            ~StopGame() {
                stop();
            }
        } stop_game_on_exit{stop_game};
        Failure failure = Failure::None;
        next_hub = TakeOverRoom(next_room, guests[successor], engines[successor], swap_options,
                                timelines[successor], "Guest", failure);
        if (next_hub == nullptr) {
            FAIL_CHECK("successor room not taken over: failure " + std::to_string(static_cast<int>(failure)) +
                       "\n" + views());
            break;
        }
        CHECK(next_hub->Returning() == 1);
        REQUIRE(WaitFor([&] { return next_hub->Seats().members == 1 && next_hub->Seats().attaching == 1; },
                        std::chrono::seconds(2)));
        if (!WaitFor([&] { return hub->HandOver() == HubHandOver::Attached; }, std::chrono::seconds(3))) {
            FAIL_CHECK("creator not told: " + views());
            break;
        }
        if (!WaitFor([&] { return Admitted(*guests[successor]); }, std::chrono::seconds(5))) {
            FAIL_CHECK("successor not in its room: failure " + std::to_string(static_cast<int>(failure)) +
                       " state " + std::to_string(static_cast<int>(guests[successor]->GetState())) + "\n" + views());
            break;
        }
        CHECK(guests[successor]->GetFakeIpAddress() == successor_kept);
        REQUIRE(ReturnToSuccessor(guests[follower], engines[follower], swap_options, "Guest", failure));
        if (!WaitFor([&] { return Admitted(*guests[follower]); }, std::chrono::seconds(10))) {
            FAIL_CHECK("follower not back: " + views());
            break;
        }
        CHECK(guests[follower]->GetFakeIpAddress() == follower_kept);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stop_game();
        {
            const auto sent = static_cast<std::uint16_t>(streamed_up_to.load() - 1000);
            const auto seen = copies(successor, 1000, sent);
            INFO("streamed through the swap " << sent);
            CHECK(sent > 0);
            CHECK(std::ranges::count_if(seen, [](int c) { return c > 1; }) == 0);
        }
        // After the swap the successor is the creator: the follower's copies to it go over the room connection,
        // and its own broadcasts are one room broadcast (C3); each arrives once.
        const auto frames_after = (*stream_frames)[0].load() + (*stream_frames)[1].load();
        broadcast(follower, 3000, 6);
        REQUIRE(WaitFor([&] { return std::ranges::count(copies(successor, 3000, 6), 1) == 6; },
                        std::chrono::seconds(5)));
        broadcast(successor, 3100, 6);
        REQUIRE(WaitFor([&] { return std::ranges::count(copies(follower, 3100, 6), 1) == 6; },
                        std::chrono::seconds(5)));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(std::ranges::count(copies(successor, 3000, 6), 1) == 6);
        CHECK(std::ranges::count(copies(follower, 3100, 6), 1) == 6);
        CHECK((*stream_frames)[0].load() + (*stream_frames)[1].load() == frames_after);
        CHECK(guests[follower]->OwnsCodeVisit(engines[follower].get()));
        bool stale_ran = false;
        CHECK_FALSE(guests[follower]->SwapCodeVisit(engines[successor].get(), [&] {
            stale_ran = true;
            return true;
        }));
        CHECK_FALSE(stale_ran);
        CHECK(next_hub->Returning() == 0);
        CHECK(logs[follower].Traced("reported the followed lease to the successor").has_value());
        // The change is over for it: its state is that of a member before the next one (0.3.4).
        CHECK(logs[follower].Traced("settled at the new host").has_value());
        CHECK_FALSE(engines[follower]->HandOver().reported);
        CHECK(hub_log->Traced("next hub successor connection seen matched=1").has_value());
        CHECK(hub_log->Traced("next hub returning greeting sent").has_value());
        CHECK(guests[successor]->GetMemberCount() == 2);
        stop_sampling();
        CHECK(failure == Failure::None);
        CHECK(samples.load() > 0);
        CHECK(state_events[0].load() == 0);
        CHECK(state_events[1].load() == 0);
        CHECK(disconnected_samples[0].load() == 0);
        CHECK(disconnected_samples[1].load() == 0);
        for (const auto who : {successor, follower}) {
            const auto counts = guests[who]->LastHandOff();
            WARN((who == successor ? "successor" : "follower")
                          << " gap_ms=" << counts.gap_ms << " diverted=" << counts.diverted
                          << " dropped=" << counts.dropped << " late_dropped=" << counts.late_dropped
                          << " held=" << counts.held << " held_dropped=" << counts.held_dropped);
            CHECK(counts.gap_ms < 200);
            CHECK(counts.held_dropped == 0);
        }
        // The new room carries room messages both ways.
        const auto at_successor = logs[successor].Received();
        const auto at_follower = logs[follower].Received();
        send(follower, 0, 3, false, successor);
        REQUIRE(WaitFor([&] { return logs[successor].Received() == at_successor + 3; }, std::chrono::seconds(5)));
        send(successor, 10, 2, false, follower);
        REQUIRE(WaitFor([&] { return logs[follower].Received() == at_follower + 2; }, std::chrono::seconds(5)));
        break;
    }
    case Case::HandOverRun:
    case Case::HandOverRunRefused: {
        // The frontends' path (Ruling 704): the creator's HandOverRoom (the control, or a leave) and each guest's
        // FollowHandOver, with nothing else driving the hand-over; the creator returns once the successor attached
        // and the follower left for it.
        // Refused (C15): the follower's return reaches a stand-in successor that answers its connection with a
        // challenge of the wrong length. Its not_admitted line names the error class, and it leaves the retired room.
        if (!HandOverAvailable()) {
            break;
        }
        const bool refused = which == Case::HandOverRunRefused;
        ENetHost* stand_in = nullptr;
        std::uint16_t stand_in_port = 0;
        if (refused) {
            for (std::uint16_t candidate = 48300; candidate < 48360 && stand_in == nullptr; candidate += 3) {
                ENetAddress bind{};
                enet_address_set_host_ip(&bind, "127.0.0.1");
                bind.port = candidate;
                stand_in = enet_host_create(&bind, 1, Network::CodeRoomChannels, 0, 0);
                stand_in_port = candidate;
            }
            REQUIRE(stand_in != nullptr);
        }
        std::unique_ptr<ENetHost, decltype(&enet_host_destroy)> stand_in_owner{stand_in, &enet_host_destroy};
        std::jthread stand_in_thread([stand_in](std::stop_token stop) {
            while (stand_in != nullptr && !stop.stop_requested()) {
                ENetEvent event{};
                if (enet_host_service(stand_in, &event, 10) <= 0) {
                    continue;
                }
                if (event.type == ENET_EVENT_TYPE_CONNECT) {
                    const std::array<std::uint8_t, 4> challenge{static_cast<std::uint8_t>(Network::IdJoinChallenge),
                                                                1, 2, 3}; // CodeRoomChallengeSize is 16
                    enet_peer_send(event.peer, Network::RoomChannel,
                                   enet_packet_create(challenge.data(), challenge.size(), ENET_PACKET_FLAG_RELIABLE));
                    enet_host_flush(stand_in);
                } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                    enet_packet_destroy(event.packet);
                }
            }
        });
        auto errors = std::make_shared<std::array<std::atomic<int>, 2>>();
        for (auto& error : *errors) {
            error = -1;
        }
        std::array<Network::RoomMember::CallbackHandle<Network::RoomMember::Error>, 2> error_handles;
        for (std::size_t i = 0; i < 2; ++i) {
            error_handles[i] = guests[i]->BindOnError([errors, i](const Network::RoomMember::Error& error) {
                (*errors)[i] = static_cast<int>(error);
            });
        }
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == 2; }, std::chrono::seconds(5)));
        auto run_options = Offline(dht);
        run_options.trace = [hub_log](const std::string& line) {
            std::lock_guard lock{hub_log->mutex};
            hub_log->traces.emplace_back("next " + line, std::chrono::steady_clock::now());
        };
        run_options.test_room_tuple = [by_port, by_port_mutex, refused, stand_in_port](const Endpoint& proved) {
            if (refused) {
                return Endpoint{0x7F000001u, stand_in_port};
            }
            std::lock_guard lock{*by_port_mutex};
            for (const auto& [port, end] : *by_port) {
                if (end == proved) {
                    return Endpoint{0x7F000001u, port};
                }
            }
            return proved;
        };
        struct Said {
            std::mutex mutex;
            std::vector<std::string> lines;
            std::vector<HandOverText> texts;
        };
        std::array<Said, 3> said; // guest 0, guest 1, the creator
        const auto logger = [&said](std::size_t who) {
            return [&said, who](const std::string& line) {
                std::lock_guard lock{said[who].mutex};
                said[who].lines.push_back(line);
            };
        };
        const auto shower = [&said](std::size_t who) {
            return [&said, who](HandOverText text) {
                std::lock_guard lock{said[who].mutex};
                said[who].texts.push_back(text);
            };
        };
        const std::array<Network::Room*, 2> rooms{&next_room, &other_room};
        std::vector<std::thread> followers;
        for (std::size_t i = 0; i < 2; ++i) {
            followers.emplace_back([&, i] {
                FollowHandOver(*rooms[i], guests[i], engines[i], run_options, timelines[i], "Guest", logger(i),
                               shower(i));
            });
        }
        const std::shared_ptr<Network::RoomMember> creator_ref{std::shared_ptr<void>{}, &creator};
        // The M3a leased flow, which production no longer reaches (R837 2(c)): kept here for its own coverage. The
        // planned flow's production entry has its own case (E-P1, "hands a planned Leave over on the production
        // entry point").
        const auto result = HandOverRoom(hub, creator_ref, logger(2), shower(2), HandOverFlow::LeasedTestsOnly);
        for (auto& thread : followers) {
            thread.join();
        }
        for (std::size_t i = 0; i < 2; ++i) {
            guests[i]->Unbind(error_handles[i]);
        }
        const auto lines = [&said](std::size_t who) {
            std::lock_guard lock{said[who].mutex};
            std::string text;
            for (const auto& line : said[who].lines) {
                text += line + "\n";
            }
            return text;
        };
        INFO("creator:\n" << lines(2) << "guest 0:\n" << lines(0) << "guest 1:\n" << lines(1) << "-- hub\n"
                          << hub_log->Dump() << "-- guest 0\n" << logs[0].Dump() << "-- guest 1\n" << logs[1].Dump());
        CHECK(result == CreatorHandOver::Done);
        CHECK(said[2].texts == std::vector<HandOverText>{HandOverText::Running, HandOverText::Done});
        REQUIRE(said[2].lines.size() == 3);
        CHECK(said[2].lines[0] == "p2p handover begun=1 members=3");
        CHECK(said[2].lines[1].starts_with("p2p handover state=running ms="));
        CHECK(said[2].lines[2].starts_with("p2p handover state=done ms="));
        const std::size_t successor = engines[0]->HandOver().leased ? 0 : 1;
        const std::size_t follower = 1 - successor;
        CHECK(said[successor].texts == std::vector<HandOverText>{HandOverText::YouHost});
        REQUIRE(said[successor].lines.size() == 1);
        CHECK(said[successor].lines[0].starts_with("p2p succession role=host ms="));
        if (refused) {
            // The shadow's end is named (UnknownError: the wrong-length challenge), with what it received.
            CHECK(hub_log->Traced("next swap role=guest step=not_admitted error=UnknownError challenge=1/4 "
                                  "greeting=0 not_greeting=0 ms=")
                      .has_value());
            CHECK(said[follower].texts.empty());
            REQUIRE(said[follower].lines.size() == 1);
            CHECK(said[follower].lines[0].starts_with("p2p succession role=guest state=failed reason=return"));
            // It left the retired room as when a room closes: no stale membership, the lost-connection state shown.
            CHECK_FALSE(guests[follower]->IsConnected());
            CHECK(guests[follower]->GetState() == Network::RoomMember::State::Idle);
            CHECK((*errors)[follower].load() == static_cast<int>(Network::RoomMember::Error::LostConnection));            CHECK(creator.GetMemberCount() == 1);
            REQUIRE(Admitted(*guests[successor]));
            break;
        }
        CHECK(said[follower].texts == std::vector<HandOverText>{HandOverText::NewHost});
        REQUIRE(said[follower].lines.size() == 1);
        CHECK(said[follower].lines[0].starts_with("p2p succession role=guest ms="));
        CHECK(hub->HandOver() == HubHandOver::Attached);
        CHECK(creator.GetMemberCount() == 1);
        REQUIRE(Admitted(*guests[successor]));
        REQUIRE(Admitted(*guests[follower]));
        CHECK(guests[successor]->GetMemberCount() == 2);
        send(follower, 0, 3, false, successor);
        REQUIRE(WaitFor([&] { return logs[successor].Received() == 3; }, std::chrono::seconds(5)));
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
    next_room.Destroy();
    other_room.Destroy();
    room.Destroy();
}

namespace {

/// The guests' standby legs (part 3b) on real UDP sockets on 127.0.0.1, one per wire end, since the wire's test
/// endpoints are not sockets. A leg made for end i runs on end i's socket, with each peer's test endpoint mapped to
/// that peer's loopback socket; the rig's own thread is each socket's one reader and offers every datagram to the
/// leg there (as a member's raw intercept does), through a per-datagram policy: how many copies (0 drops it).
class StandbyRig {
public:
    std::atomic<bool> hold_installed{false};
    std::atomic<bool> lost_after_report{false};
    std::atomic<bool> retried_after_loss{false};
    using Policy = std::function<int(std::size_t from, std::size_t to)>;

    explicit StandbyRig(std::vector<Endpoint> fakes_) : fakes{std::move(fakes_)}, ends(fakes.size()) {
        for (auto& end : ends) {
            end.socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
            REQUIRE(end.socket != ENET_SOCKET_NULL);
            ENetAddress any{};
            enet_address_set_host_ip(&any, "127.0.0.1");
            REQUIRE(enet_socket_bind(end.socket, &any) == 0);
            REQUIRE(enet_socket_set_option(end.socket, ENET_SOCKOPT_NONBLOCK, 1) == 0);
            ENetAddress bound{};
            REQUIRE(enet_socket_get_address(end.socket, &bound) == 0);
            end.real = {0x7F000001u, bound.port};
        }
        reader = std::thread([this] { Run(); });
    }
    ~StandbyRig() {
        stop = true;
        reader.join();
        for (auto& end : ends) {
            enet_socket_destroy(end.socket);
        }
    }
    StandbyRig(const StandbyRig&) = delete;
    StandbyRig& operator=(const StandbyRig&) = delete;

    void SetPolicy(Policy next) {
        std::lock_guard lock{mutex};
        policy = std::move(next);
    }

    /// The sink's standby factory for end i.
    std::function<std::unique_ptr<Network::StandbyLeg>(bool, std::vector<Network::StandbyPeer>)> Factory(
        std::size_t i) {
        return [this, i](bool candidate,
                         std::vector<Network::StandbyPeer> peers) -> std::unique_ptr<Network::StandbyLeg> {
            for (auto& peer : peers) {
                const Endpoint fake{peer.route.ip, peer.route.port};
                const auto it = std::find(fakes.begin(), fakes.end(), fake);
                if (it == fakes.end()) {
                    return nullptr;
                }
                const auto& real = ends[static_cast<std::size_t>(it - fakes.begin())].real;
                peer.route = {real.ip, real.port};
            }
            std::shared_ptr<Network::StandbyLeg> inner = Network::MakeEnetStandbyLeg(
                static_cast<Network::AdoptedSocket::Native>(ends[i].socket), candidate, std::move(peers));
            if (!inner) {
                return nullptr;
            }
            {
                std::lock_guard lock{mutex};
                ends[i].leg = inner;
                ends[i].made.push_back(inner);
            }
            return std::make_unique<Proxy>(this, i, inner);
        };
    }

    /// Every leg made for end i, oldest first (kept for their counts).
    std::vector<std::shared_ptr<Network::StandbyLeg>> Made(std::size_t i) {
        std::lock_guard lock{mutex};
        return ends[i].made;
    }
    std::uint64_t Dropped() const {
        return dropped.load();
    }
    std::uint64_t Duplicated() const {
        return duplicated.load();
    }
    /// Per direction (from end -> to end; from = ends.size() for an unknown sender): received, dropped by the
    /// policy, and received while end `to` had no leg.
    std::string Directions() {
        std::lock_guard lock{mutex};
        std::string all;
        for (const auto& [key, d] : directions) {
            all += std::to_string(key.first) + "->" + std::to_string(key.second) + " received=" +
                   std::to_string(d[0]) + " policy_dropped=" + std::to_string(d[1]) +
                   " no_leg=" + std::to_string(d[2]) + "\n";
        }
        return all;
    }

private:
    struct End {
        ENetSocket socket = ENET_SOCKET_NULL;
        Network::StandbyEndpoint real{};
        std::shared_ptr<Network::StandbyLeg> leg; ///< The live leg (reader offers to it).
        std::vector<std::shared_ptr<Network::StandbyLeg>> made;
    };

    /// What the engine owns: the leg, and on its end the reader stops offering to it.
    class Proxy final : public Network::StandbyLeg {
    public:
        Proxy(StandbyRig* rig_, std::size_t i_, std::shared_ptr<Network::StandbyLeg> inner_)
            : rig{rig_}, i{i_}, inner{std::move(inner_)} {}
        ~Proxy() override {
            std::lock_guard lock{rig->mutex};
            if (rig->ends[i].leg == inner) {
                rig->ends[i].leg.reset();
            }
        }
        bool Candidate() const override {
            return inner->Candidate();
        }
        bool Offer(const Network::StandbyEndpoint& from, const std::uint8_t* data,
                   std::size_t size) noexcept override {
            (void)from; // the engine sees the test endpoints only; the rig offers from the loopback sockets
            (void)data;
            (void)size;
            return false;
        }
        void Service(const std::function<void(const Network::StandbyMember&, std::span<const std::uint8_t>)>&
                         heard) override {
            inner->Service(heard);
        }
        bool SendLeg(const Network::StandbyMember& to, std::span<const std::uint8_t> frame) override {
            return inner->SendLeg(to, frame);
        }
        bool SendRelay(const Network::StandbyMember& to, std::span<const std::uint8_t> drain) override {
            return inner->SendRelay(to, drain);
        }
        LegState State(const Network::StandbyMember& peer) const override {
            if (i == 0 && rig->hold_installed.load()) {
                rig->lost_after_report = true;
                return LegState::Failed;
            }
            return inner->State(peer);
        }
        bool AllConnected() const override {
            return inner->AllConnected();
        }
        Counts Count() const override {
            return inner->Count();
        }
        void Close() noexcept override {
            inner->Close();
        }

    private:
        StandbyRig* rig;
        std::size_t i;
        std::shared_ptr<Network::StandbyLeg> inner;
    };

    void Run() {
        std::array<std::uint8_t, ENET_PROTOCOL_MAXIMUM_MTU> data{};
        while (!stop) {
            bool any = false;
            for (std::size_t to = 0; to < ends.size(); ++to) {
                for (;;) {
                    ENetAddress from{};
                    ENetBuffer buffer{};
                    buffer.data = data.data();
                    buffer.dataLength = data.size();
                    const int length = enet_socket_receive(ends[to].socket, &from, &buffer, 1);
                    if (length <= 0) {
                        break;
                    }
                    any = true;
                    const Network::StandbyEndpoint sender{ENET_NET_TO_HOST_32(from.host), from.port};
                    std::size_t from_end = ends.size();
                    for (std::size_t j = 0; j < ends.size(); ++j) {
                        if (ends[j].real == sender) {
                            from_end = j;
                        }
                    }
                    std::shared_ptr<Network::StandbyLeg> leg;
                    int copies = 1;
                    {
                        std::lock_guard lock{mutex};
                        leg = ends[to].leg;
                        if (policy && from_end < ends.size()) {
                            copies = policy(from_end, to);
                        }
                    }
                    if (copies == 0) {
                        ++dropped;
                    } else if (copies > 1) {
                        ++duplicated;
                    }
                    {
                        std::lock_guard lock{mutex};
                        auto& d = directions[{from_end, to}];
                        ++d[0];
                        d[1] += copies == 0 ? 1 : 0;
                        d[2] += (copies != 0 && !leg) ? 1 : 0;
                    }
                    for (int c = 0; leg && c < copies; ++c) {
                        (void)leg->Offer(sender, data.data(), static_cast<std::size_t>(length));
                    }
                }
            }
            if (!any) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }

    const std::vector<Endpoint> fakes;
    std::vector<End> ends;
    std::mutex mutex;
    Policy policy;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> dropped{0};
    std::atomic<std::uint64_t> duplicated{0};
    std::map<std::pair<std::size_t, std::size_t>, std::array<std::uint64_t, 3>> directions;
    std::thread reader;
};

} // namespace

TEST_CASE("Hub: a planned M3b Leave with members that follow drains, stages, reports and retires (R787 part 3b)",
          "[network][p2p][hub][m3b3b]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    // Three: a 3-member room (two guests survive). Four: three guests, a follower-to-follower drain through the
    // candidate, with standby datagrams lost and duplicated. Blocked: a 3-member room whose one standby leg never
    // connects: the attempt cancels with the room kept.
    enum class Case { Three, FourLossy, Blocked, LostBeforeFlush, UnansweredOffer };
    const Case which =
        GENERATE(Case::Three, Case::FourLossy, Case::Blocked, Case::LostBeforeFlush, Case::UnansweredOffer);
    const auto dropped_accept = std::make_shared<std::atomic<bool>>(false);
    const auto offers = std::make_shared<std::atomic<unsigned>>(0);
    INFO("case " << static_cast<int>(which));
    const std::size_t n = which == Case::FourLossy ? 3 : 2;

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    std::vector<Endpoint> ends;
    for (std::size_t i = 0; i < n; ++i) {
        ends.push_back({0x0A4D0001u + static_cast<std::uint32_t>(i), static_cast<std::uint16_t>(41001 + i)});
    }
    // Declared before the wire: its intercepts hold the last reference to each guest engine, whose destructor still
    // traces into these logs and releases its standby leg into the rig.
    std::vector<GuestLog> logs(n);
    StandbyRig standby{ends};
    PairWire wire{ends};
    if (which == Case::FourLossy) {
        // On every leg, in each direction, every fifth standby datagram is lost and every seventh arrives twice.
        // Counted per direction: one count over all of them phase-locks with the legs' regular interleaving and can
        // drop most of a quiet direction's datagrams (seen: 3 of 4), which is not the loss this case is about.
        auto counts = std::make_shared<std::map<std::pair<std::size_t, std::size_t>, std::uint64_t>>();
        standby.SetPolicy([counts](std::size_t from, std::size_t to) {
            const auto k = ++(*counts)[{from, to}];
            return k % 5 == 0 ? 0 : (k % 7 == 0 ? 2 : 1);
        });
    } else if (which == Case::Blocked) {
        // Nothing reaches guest 1's standby leg, and nothing from it arrives.
        standby.SetPolicy([](std::size_t from, std::size_t to) { return from == 1 || to == 1 ? 0 : 1; });
    }

    auto by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    auto hub_log = std::make_shared<GuestLog>();
    auto host_options = Offline(dht);
    host_options.trace = [hub_log](const std::string& line) {
        std::lock_guard lock{hub_log->mutex};
        hub_log->traces.emplace_back(line, std::chrono::steady_clock::now());
    };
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
    if (hub_log->Count("certification start=genesis enabled=1") == 0) {
        creator.Leave();
        room.Destroy();
        SUCCEED("built without the certification calls");
        return;
    }

    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<decltype(creator.BindOnProxyPacketReceived({}))> handles;
    std::vector<std::shared_ptr<std::atomic<std::size_t>>> received;
    // Runs on every exit, a failed REQUIRE or FAIL included, before the members, room and wire are destroyed.
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            run();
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
    for (std::size_t i = 0; i < n; ++i) {
        const auto installed = hub_log->Count("certification installed");
        auto options = Offline(dht);
        options.trace = [&log = logs[i]](const std::string& line) {
            std::lock_guard lock{log.mutex};
            log.traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        Outcome done;
        sessions.push_back(Session::Join(hub->Display().code, options, nullptr, done.Fn()));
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
        // AttachOverWire's sink has no standby factory: bind again with this end's rig leg added.
        {
            std::weak_ptr<Network::RoomMember> weak = guest;
            CodeRoomPairs::Sink sink;
            sink.relay = [weak, which, i, dropped_accept, offers](std::span<const std::uint8_t, 16> id,
                                                                  std::span<const std::uint8_t> frame) {
                if (which == Case::UnansweredOffer && frame.size() > 5) {
                    if (frame[5] == 2) {
                        ++*offers;
                    }
                    // Guest 0 committed ingress. Leave guest 1's OFFER pending on the old hub.
                    if (i == 0 && frame[5] == 3 && !dropped_accept->exchange(true)) {
                        return true;
                    }
                }
                auto m = weak.lock();
                return m && m->SendCodeRoomRelay(id, frame);
            };
            sink.datagram = [&wire, i](const Endpoint& to, std::vector<std::uint8_t> bytes,
                                       std::function<void()> failed, std::function<bool()> allow) {
                if (allow && !allow()) {
                    return;
                }
                wire.Send(i, to, std::move(bytes), std::move(failed));
            };
            sink.deliver = [weak](std::span<const std::uint8_t> message) {
                auto m = weak.lock();
                return m && m->DeliverCodeRoomMessage(message);
            };
            sink.control = [weak, i, which, &standby, &log = logs[i]](std::span<const std::uint8_t> frame) {
                // Refuse the first survivor's report until the service pass
                // observes a failed leg. From then on the sink is writable.
                if (which == Case::LostBeforeFlush && i == 0 && frame.size() > 5 && frame[5] == 7 &&
                    log.Count("stage built") != 0) {
                    standby.hold_installed = true;
                    if (!standby.lost_after_report.load()) {
                        return false;
                    }
                    standby.retried_after_loss = true;
                }
                auto m = weak.lock();
                return m && m->SendCodeRoomControl(frame);
            };
            sink.standby = standby.Factory(i);
            joined->pairs->Bind(std::move(sink));
        }
        handles.push_back(guest->BindOnProxyPacketReceived([&log = logs[i]](const Network::ProxyPacket& packet) {
            std::lock_guard lock{log.mutex};
            log.payloads.push_back(packet.data);
        }));
        received.push_back(CountReceived(*guest));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        guests.push_back(std::move(guest));
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == i + 1; }, std::chrono::seconds(5)));
        if (!WaitFor([&] { return hub_log->Count("certification installed") > installed; }, std::chrono::seconds(5))) {
            FAIL("join not certified\n" << hub_log->Dump());
        }
    }
    // Every pair proved its direct route (a leg needs it).
    REQUIRE(WaitFor(
        [&] {
            return std::all_of(engines.begin(), engines.end(),
                               [&](const auto& e) { return e->Count().proved == n - 1; });
        },
        std::chrono::seconds(10)));
    if (which == Case::UnansweredOffer) {
        REQUIRE(WaitFor([&] { return dropped_accept->load() && engines[0]->Count().direct == 1; },
                        std::chrono::seconds(5)));
        REQUIRE(engines[1]->Count().direct == 0);
        REQUIRE(offers->load() == 2);
    }
    // Game traffic just before the Leave: the qualifier needs fresh direct evidence on every survivor's edge (R842).
    Exchange(guests, received);

    const auto count_all = [&](const std::string& part) {
        std::size_t total = 0;
        for (auto& log : logs) {
            total += log.Count(part);
        }
        return total;
    };
    std::chrono::steady_clock::time_point began{};
    // Each end's stage lines with their time from BeginHandOver, then every standby leg's counts.
    const auto dump = [&] {
        std::string all = hub_log->Dump();
        for (std::size_t i = 0; i < n; ++i) {
            all += "--- guest " + std::to_string(i) + "\n";
            {
                std::lock_guard lock{logs[i].mutex};
                for (const auto& [text, at] : logs[i].traces) {
                    if (at >= began) {
                        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(at - began).count();
                        all += "+" + std::to_string(ms) + "ms " + text + "\n";
                    }
                }
            }
            for (const auto& leg : standby.Made(i)) {
                const auto c = leg->Count();
                all += std::string{"leg candidate="} + (leg->Candidate() ? "1" : "0") +
                       " all_connected=" + (leg->AllConnected() ? "1" : "0") +
                       " offered=" + std::to_string(c.offered) + " dropped=" + std::to_string(c.dropped) +
                       " injected_bad=" + std::to_string(c.injected_bad) + " heard=" + std::to_string(c.heard) +
                       " refused=" + std::to_string(c.refused) + " forwarded=" + std::to_string(c.forwarded) +
                       " sent=" + std::to_string(c.sent) + " timed_out=" + std::to_string(c.timed_out) +
                       " lost=" + std::to_string(c.lost) + "\n";
            }
        }
        all += "rig dropped=" + std::to_string(standby.Dropped()) +
               " duplicated=" + std::to_string(standby.Duplicated()) + "\n" + standby.Directions();
        return all;
    };

    began = std::chrono::steady_clock::now();
    REQUIRE(hub->BeginHandOver(true));
    if (which == Case::LostBeforeFlush) {
        REQUIRE(WaitFor([&] { return standby.lost_after_report.load(); }, std::chrono::seconds(15)));
        REQUIRE(WaitFor([&] { return hub->HandOver() == HubHandOver::Cancelled; }, std::chrono::seconds(30)));
        CHECK_FALSE(standby.retried_after_loss.load());
        CHECK(hub_log->Count("planned retire sent") == 0);
        CHECK(count_all("retire verified") == 0);
        CHECK(hub->CanHandOver());
    } else if (which == Case::Blocked) {
        // The blocked leg fails at its connect deadline; its ends cancel their stage before any Installed, so the
        // incumbent's window ends the attempt with the room kept.
        if (!WaitFor([&] { return hub->HandOver() == HubHandOver::Cancelled; }, std::chrono::seconds(30))) {
            FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
        }
        CHECK(count_all("stage built") == n);
        CHECK(count_all("stage cancelled standby leg failed") == n);
        CHECK(hub_log->Count("planned retire sent") == 0);
        CHECK(count_all("retire verified") == 0);
        CHECK(hub->VoterKeys() == n);
        CHECK(hub->CanHandOver());
    } else {
        if (!WaitFor([&] { return hub->HandOver() == HubHandOver::PlannedRetired; }, std::chrono::seconds(20))) {
            FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
        }
        const std::string all = std::to_string(n);
        CHECK(hub_log->Count("planned prepare sent survivors=" + all) == 1);
        CHECK(count_all("stage built role=candidate") == 1);
        CHECK(count_all("stage built role=follower") == n - 1);
        CHECK(count_all("installed report queued pairs=") == n);
        CHECK(hub_log->Count("installed report accepted count=" + all) == 1);
        CHECK(hub_log->Count("planned retire sent survivors=" + all + "/" + all) == 1);
        if (!WaitFor([&] { return count_all("retire verified") == n; }, std::chrono::seconds(3))) {
            FAIL(dump());
        }
        // Bilateral Installed on every leg, then each survivor's drained pairs move into the next term.
        if (!WaitFor([&] { return count_all("stage committed confirmed=1 room_route=0") == n; },
                     std::chrono::seconds(5))) {
            FAIL(dump());
        }
        CHECK(count_all("stage cancelled") == 0);
        CHECK(count_all("stage declined") == 0);
        CHECK(count_all("stage refused") == 0);
        CHECK(count_all("retire refused") == 0);
        if (which == Case::UnansweredOffer) {
            // Both installs completed. Neither the old data nor installation itself retried.
            REQUIRE(offers->load() == 2);
            Exchange(guests, received);
            REQUIRE(WaitFor([&] { return engines[1]->Count().direct == 1; }, std::chrono::seconds(5)));
            Exchange(guests, received);
            CHECK(offers->load() == 3);
            for (const auto& engine : engines) {
                const auto pairs = engine->PairsNow();
                REQUIRE(pairs.size() == 1);
                CHECK(pairs.front().retained);
                CHECK(pairs.front().direct);
            }
        }
        if (which == Case::FourLossy) {
            CHECK(standby.Dropped() > 0);
            CHECK(standby.Duplicated() > 0);
            // The two followers' pair drained through the candidate: an offer and an acknowledgement each way.
            std::uint64_t forwarded = 0;
            for (std::size_t i = 0; i < n; ++i) {
                for (const auto& leg : standby.Made(i)) {
                    if (leg->Candidate()) {
                        forwarded += leg->Count().forwarded;
                        CHECK(leg->Count().forward_capped == 0);
                    }
                }
            }
            CHECK(forwarded == 4);
        }
    }
}

// --- E-P1: the Leave's successor by reachability (R838, R842) ---------------------------------------------------
//
// The planned Leave seals a successor only if the core's shared qualifier finds one with a fresh proved direct edge
// to every other survivor, on the exact Leave roster and a fresh collection, less any edge whose fallback the hub
// carried since. Otherwise it cancels before the Prepare: the room, the creator, every guest and admission stay.

TEST_CASE("Hub: who may take a room over: Eden first, a Switch only when four or fewer stay (0.3.4)",
          "[network][p2p][hub][m3b3b]") {
    using Passes = std::array<std::uint8_t, 2>;
    // Places 1-4 stay (the creator is place 0); places 2 and 4 are Eden.
    CHECK(HandOverPasses(0b11110, 0b10100, 4) == Passes{0b10100, 0b01010});
    CHECK(HandOverPasses(0b11110, 0, 4) == Passes{0, 0b11110});
    // Five stay: only those that can host eight, and nobody when there is none.
    CHECK(HandOverPasses(0b111110, 0b10100, 5) == Passes{0b10100, 0});
    CHECK(HandOverPasses(0b111110, 0, 5) == Passes{0, 0});
    // A claim from somebody who does not stay counts for nothing.
    CHECK(HandOverPasses(0b00110, 0b11000, 2) == Passes{0, 0b00110});
}

TEST_CASE("Hub: a planned M3b Leave seals a successor every survivor reaches directly, or cancels before the "
          "Prepare and keeps the room (E-P1, R842)",
          "[network][p2p][hub][m3b3b]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    // Idle: two linked guests whose pair carried nothing for longer than the core's direct-evidence window (5 s),
    //   at the product's own cadence (the test sends nothing): the Leave cancels. With game traffic it transfers.
    // Chain4, Ring5: four guests linked 0-1-2-3, five in a ring: nobody reaches every other survivor directly.
    // Star: three guests, 0-1 never direct; only guest 2 reaches both, and it is sealed and takes over.
    // Witnessed: three linked guests; pair 0-1 falls back after the reports, before sealing: guest 2 is sealed.
    // AllFell: every pair falls back after the reports: no successor is left, so the Leave cancels before the Prepare.
    // StaleLeg: as AllFell, but the hub does not see the fallbacks: every survivor refuses its stale leg itself.
    // Production: three linked guests, on the production entry point (R837 2(c)): the creator's HandOverRoom (planned
    //   by default) and each guest's FollowHandOver, nothing else driving it. The sealed candidate takes the room
    //   over on its staged legs, the others follow it on theirs, and every survivor's messages reach every other
    //   under the new host.
    // ProductionCancelled: three guests and no direct edge: HandOverRoom returns Cancelled and the room carries on.
    // ProductionWindow (R987 D): three linked guests, but every standby datagram to or from guest 2 is lost after the
    //   Prepare, so its drain never completes and not every survivor reports Installed. The hub cancels at its own
    //   window, before Retire; HandOverRoom must report that as Cancelled (room kept), not Failed (room closed).
    // LeaseByHub (R851 item 2): three linked guests; every direct path is lost after the reports, with no game data
    //   to show it (so nothing falls back): the sealed candidate's legs are not direct when the survivors' lease
    //   runs after Retire, and its authority must go through the fenced old hub's relay.
    // Carried (R856 a, b, c, e): Production with the two followers' pair already direct. The same handle and
    //   incarnation carry on through Retire, the commit, the return and the successor's activation; messages
    //   arrive across it; a delayed old-term frame is refused; a removed member's pairs end and its tuple gets
    //   nothing. The skip of the successor's introduction (R856 d) waits for the inventory pin: pending.
    // FourSwitches, FiveSwitches, FiveOneEden (0.3.4, HandOverPasses): every pair linked. Guests that do not say they
    //   can host eight (a Switch) take a room of four; five of them keep nobody, so the Leave cancels; with one Eden
    //   among the five, that one takes it. Star has the only qualifier without the bit: Eden first, then it.
    // RoomOfFour (0.3.4): the room was made for four, as on a Switch. Eden takes it over and it stays a room of four: a
    //   fourth player gets in, a fifth does not. The other cases that transfer are rooms of eight and stay so.
    enum class Case {
        Idle,
        Chain4,
        Ring5,
        Star,
        Witnessed,
        AllFell,
        StaleLeg,
        Production,
        ProductionCancelled,
        LeaseByHub,
        Carried,
        OneWay,
        ProductionWindow,
        ProductionStopped,
        FourSwitches,
        FiveSwitches,
        FiveOneEden,
        RoomOfFour
    };
    const Case which = GENERATE(Case::Idle, Case::Chain4, Case::Ring5, Case::Star, Case::Witnessed, Case::AllFell,
                                Case::StaleLeg, Case::Production, Case::ProductionCancelled, Case::LeaseByHub,
                                Case::Carried, Case::OneWay, Case::ProductionWindow, Case::ProductionStopped,
                                Case::FourSwitches, Case::FiveSwitches, Case::FiveOneEden, Case::RoomOfFour);
    INFO("case " << static_cast<int>(which));
    const std::size_t n = which == Case::Idle || which == Case::OneWay ? 2
                          : which == Case::Chain4 || which == Case::FourSwitches ? 4
                          : which == Case::Ring5 || which == Case::FiveSwitches || which == Case::FiveOneEden ? 5
                                                                                                              : 3;
    // The direct edges the wire lets prove; every other pair never proves and stays on the hub.
    const auto linked = [which, n](std::size_t a, std::size_t b) {
        const auto lo = std::min(a, b);
        const auto hi = std::max(a, b);
        switch (which) {
        case Case::Chain4:
            return hi == lo + 1;
        case Case::Ring5:
            return hi == lo + 1 || (lo == 0 && hi == n - 1);
        case Case::Star:
            return hi == 2;
        case Case::ProductionCancelled:
            return false;
        default:
            return true;
        }
    };
    const auto degree = [&](std::size_t i) {
        std::uint32_t d = 0;
        for (std::size_t j = 0; j < n; ++j) {
            d += j != i && linked(i, j) ? 1 : 0;
        }
        return d;
    };

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    std::vector<Endpoint> ends;
    for (std::size_t i = 0; i < n; ++i) {
        ends.push_back({0x0A4D0001u + static_cast<std::uint32_t>(i), static_cast<std::uint16_t>(41001 + i)});
    }
    std::vector<GuestLog> logs(n); // before the wire, as in the part 3b case
    StandbyRig standby{ends};
    PairWire wire{ends};
    auto cut_pair = std::make_shared<std::atomic<bool>>(false); // pair 0-1 (Witnessed)
    auto cut_all = std::make_shared<std::atomic<bool>>(false);  // every pair (AllFell, StaleLeg)
    auto cut_drops = std::make_shared<std::atomic<std::size_t>>(0); // datagrams lost to cut_all
    // Carried: the latest real sealed pair frame (EDMT 2) each end sent each other end while `on`.
    struct Captured {
        std::mutex mutex;
        std::map<std::pair<std::size_t, std::size_t>, std::vector<std::uint8_t>> frames;
        std::vector<std::uint8_t> check;
        std::atomic<bool> on{false};
    };
    auto captured = std::make_shared<Captured>();
    // OneWay: every direct pair datagram from guest 1 to guest 0 is lost (since core cc88d8f a quiet proved leg keeps
    // a probe and an ACK per 1.75 s, which would be fresh evidence); guest 0's datagrams to guest 1 are delivered. So
    // guest 0's challenge arrives and its echo is lost, while guest 1's check completes.
    auto one_way = std::make_shared<std::atomic<bool>>(false);
    wire.SetPolicy([linked, cut_pair, cut_all, cut_drops, captured, one_way](std::size_t from, std::size_t to,
                                                                             std::span<const std::uint8_t> bytes) {
        if (one_way->load() && from == 0 && to == 1 && IsKind(bytes, "EDMP\x03") &&
            bytes.size() > 5 && bytes[5] == 1) {
            std::lock_guard lock{captured->mutex};
            captured->check.assign(bytes.begin(), bytes.end());
        }
        if (one_way->load() && from == 1 && to == 0) {
            return PairWire::Verdict{PairWire::Fate::Drop};
        }
        if (linked(from, to) && cut_all->load()) {
            cut_drops->fetch_add(1);
        }
        if (captured->on.load() && bytes.size() > 5 && std::memcmp(bytes.data(), "EDMT\x02", 5) == 0) {
            std::lock_guard lock{captured->mutex};
            captured->frames[{from, to}].assign(bytes.begin(), bytes.end());
        }
        const bool drop = !linked(from, to) || cut_all->load() ||
                          (cut_pair->load() && std::min(from, to) == 0 && std::max(from, to) == 1);
        return PairWire::Verdict{drop ? PairWire::Fate::Drop : PairWire::Fate::Deliver};
    });

    auto hold = std::make_shared<std::atomic<bool>>(false);
    auto blind = std::make_shared<std::atomic<bool>>(false);
    auto by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    auto by_port_mutex = std::make_shared<std::mutex>();
    auto hub_log = std::make_shared<GuestLog>();
    auto host_options = Offline(dht);
    host_options.trace = [hub_log](const std::string& line) {
        std::lock_guard lock{hub_log->mutex};
        hub_log->traces.emplace_back(line, std::chrono::steady_clock::now());
    };
    host_options.test_pair_candidate = [by_port, by_port_mutex](const Endpoint& seen) {
        std::lock_guard lock{*by_port_mutex};
        const auto it = by_port->find(seen.port);
        return it == by_port->end() ? Endpoint{} : it->second;
    };
    host_options.test_hold_collection = [hold] { return hold->load(); };
    host_options.test_blind_planned_witness = [blind] { return blind->load(); };
    // Refuse one survivor's exact Retire twice. The third submission must carry the same bytes.
    struct RetireQueue {
        std::uint64_t seat{};
        std::vector<std::uint8_t> head;
        std::atomic<unsigned> offers{};
        std::atomic<bool> identical{true};
    };
    auto retire_queue = std::make_shared<RetireQueue>();
    if (which == Case::Production) {
        host_options.test_accept_retire = [retire_queue](auto seat, auto frame) {
            auto& queue = *retire_queue;
            if (queue.head.empty()) {
                queue.seat = seat;
                queue.head.assign(frame.begin(), frame.end());
            }
            if (seat != queue.seat) {
                return true;
            }
            if (!std::equal(frame.begin(), frame.end(), queue.head.begin(), queue.head.end())) {
                queue.identical.store(false);
            }
            return ++queue.offers >= 3;
        };
    } else if (which == Case::Star) {
        host_options.test_removal_proposal = [](auto& body) {
            // A valid prefix followed by an unlisted member. The real proposal follows on the same control.
            std::fill_n(body.end() - 48, 16, 0xff);
        };
    } else if (which == Case::Witnessed) {
        host_options.test_removal_proposal = [](auto& body) {
            // Keep the roster membership and exchange two verification keys.
            std::swap_ranges(body.begin() + 25, body.begin() + 57, body.end() - 32);
        };
    }
    if (which == Case::RoomOfFour) {
        host_options.test_room_capacity = 4;
    }
    Outcome host_done;
    auto host = Session::Host(host_options, nullptr, host_done.Fn());
    REQUIRE(host_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    auto [opened, host_failure] = host_done.future.get();
    REQUIRE(host_failure == Failure::None);
    REQUIRE(opened.has_value());
    const auto hub = opened->hub;
    REQUIRE(hub != nullptr);
    REQUIRE(opened->capacity == (which == Case::RoomOfFour ? 4 : HubCapacity));
    REQUIRE(opened->capacity > n);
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
    if (hub_log->Count("certification start=genesis enabled=1") == 0) {
        creator.Leave();
        room.Destroy();
        SUCCEED("built without the certification calls");
        return;
    }

    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::shared_ptr<StepTimeline>> timelines;
    std::vector<std::shared_ptr<std::atomic<std::size_t>>> received;
    // Production: each guest's room, should it be the one that takes over (destroyed after every member left).
    std::vector<std::unique_ptr<Network::Room>> successor_rooms;
    for (std::size_t i = 0; i < n; ++i) {
        successor_rooms.push_back(std::make_unique<Network::Room>());
    }
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            run();
        }
    } teardown{[&] {
        for (auto& guest : guests) {
            guest->Leave();
        }
        creator.Leave();
        room.Destroy();
        for (auto& next : successor_rooms) {
            next->Destroy();
        }
    }};
    for (std::size_t i = 0; i < n; ++i) {
        const auto installed = hub_log->Count("certification installed");
        auto options = Offline(dht);
        options.test_without_hosts_eight = which == Case::FourSwitches || which == Case::FiveSwitches ||
                                           (which == Case::FiveOneEden && i != 4) || (which == Case::Star && i == 2);
        options.trace = [&log = logs[i]](const std::string& line) {
            std::lock_guard lock{log.mutex};
            log.traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        Outcome done;
        sessions.push_back(Session::Join(hub->Display().code, options, nullptr, done.Fn()));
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
        {
            // AttachOverWire's sink with this end's standby leg added.
            auto sink = MemberSink(guest);
            sink.datagram = [&wire, i](const Endpoint& to, std::vector<std::uint8_t> bytes,
                                       std::function<void()> failed, std::function<bool()> allow) {
                if (allow && !allow()) {
                    return;
                }
                wire.Send(i, to, std::move(bytes), std::move(failed));
            };
            sink.datagram_sent = {}; // every datagram of this end on the wire above (no timing note here)
            sink.standby = standby.Factory(i);
            joined->pairs->Bind(std::move(sink));
        }
        received.push_back(CountReceived(*guest));
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
        timelines.push_back(joined->timeline);
        guests.push_back(std::move(guest));
        REQUIRE(WaitFor([&] { return hub->VoterKeys() == i + 1; }, std::chrono::seconds(5)));
        if (!WaitFor([&] { return hub_log->Count("certification installed") > installed; }, std::chrono::seconds(5))) {
            FAIL("join not certified\n" << hub_log->Dump());
        }
    }
    // Exactly the linked pairs proved.
    REQUIRE(WaitFor(
        [&] {
            for (std::size_t i = 0; i < n; ++i) {
                if (engines[i]->Count().proved != degree(i)) {
                    return false;
                }
            }
            return true;
        },
        std::chrono::seconds(10)));

    const auto count_all = [&](const std::string& part) {
        std::size_t total = 0;
        for (auto& log : logs) {
            total += log.Count(part);
        }
        return total;
    };
    const auto dump = [&] {
        std::string all = hub_log->Dump();
        for (std::size_t i = 0; i < n; ++i) {
            all += "--- guest " + std::to_string(i) + "\n" + logs[i].Dump();
        }
        return all;
    };
    // Room messages from a to b, which a proved pair sends direct.
    const auto send = [&](std::size_t a, std::size_t b) {
        Network::ProxyPacket packet{};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        packet.local_endpoint = {Network::Domain::INET, guests[a]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[b]->GetFakeIpAddress(), 7001};
        for (std::uint8_t k = 0; k < 8; ++k) {
            packet.data = {static_cast<std::uint8_t>(a), static_cast<std::uint8_t>(b), k, 0xE2};
            guests[a]->SendProxyPacket(packet);
        }
    };
    const auto cancelled = [&] { return hub->HandOver() == HubHandOver::Cancelled; };
    // Cancelled before the Prepare for `why`, with nothing of the room lost.
    const auto kept = [&](const char* why) {
        CHECK(hub_log->Count(why) == 1);
        CHECK(hub_log->Count("planned prepare sent") == 0);
        CHECK(count_all("prepare received") == 0);
        CHECK(hub_log->Count("planned cancel adapter=1 waiting=1") >= 1);
        CHECK(Admitted(creator));
        for (const auto& guest : guests) {
            CHECK(Admitted(*guest));
        }
        CHECK(hub->VoterKeys() == n);
        CHECK(hub->CanHandOver());
        CHECK(WaitFor([&] { return hub->Admission() == HubAdmission::Open; }, std::chrono::seconds(3)));
    };
    // A prompt cancel: the reports come at once and the qualifier finds nobody (no 20 s window).
    const auto leave_cancels = [&](const char* why) {
        const auto began = std::chrono::steady_clock::now();
        REQUIRE(hub->BeginHandOver(true));
        if (!WaitFor(cancelled, std::chrono::seconds(5))) {
            FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
        }
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(5));
        CHECK(hub_log->Count("reachability report accepted count=" + std::to_string(n)) >= 1);
        kept(why);
    };
    // Through Retire to every survivor's committed stage, with `candidate` sealed when it is given.
    const auto transfers = [&](std::optional<std::size_t> candidate) {
        if (!WaitFor([&] { return hub->HandOver() == HubHandOver::PlannedRetired; }, std::chrono::seconds(20))) {
            FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
        }
        const std::string all = std::to_string(n);
        CHECK(hub_log->Count("planned prepare sent survivors=" + all) == 1);
        CHECK(count_all("stage built role=candidate") == 1);
        if (candidate) {
            CHECK(logs[*candidate].Count("stage built role=candidate") == 1);
        }
        CHECK(count_all("stage built role=follower") == n - 1);
        CHECK(hub_log->Count("planned retire sent survivors=" + all + "/" + all) == 1);
        if (!WaitFor([&] { return count_all("retire verified") == n; }, std::chrono::seconds(3))) {
            FAIL(dump());
        }
        if (!WaitFor([&] { return count_all("stage committed confirmed=1") == n; }, std::chrono::seconds(5))) {
            FAIL(dump());
        }
        CHECK(count_all("stage refused") == 0);
        CHECK(count_all("stage cancelled") == 0);
    };
    const auto reports_in = [&] {
        if (!WaitFor([&] { return hub_log->Count("reachability report accepted count=" + std::to_string(n)) == 1; },
                     std::chrono::seconds(2))) {
            FAIL("reports\n" << dump());
        }
        CHECK(hub->HandOver() == HubHandOver::Collecting);
    };

    switch (which) {
    case Case::Idle:
        // Nothing on the proved pair for longer than DIRECT_EVIDENCE_MS: the room idling in a menu. Eden has no
        // keepalive on a proved pair, so its last traffic is stale evidence.
        std::this_thread::sleep_for(std::chrono::milliseconds(6'000));
        if (HandOverCheckAvailable()) {
            // R854: the incumbent's kind-19 ask has each survivor check its stale leg on demand; the echo is the
            // collection's fresh evidence, so the idle room's Leave transfers with no game data at all.
            REQUIRE(hub->BeginHandOver(true));
            transfers(std::nullopt);
            CHECK(hub_log->Count("hand-over check asked survivors=" + std::to_string(n)) == 1);
            CHECK(count_all("hand-over check armed pairs=1") == n);
            // A report waits only if its check had not been echoed when the collection came; each wait ends.
            CHECK(count_all("hand-over check done sent=") ==
                  count_all("reachability report waits for the hand-over check"));
            CHECK(hub_log->Count("no direct Leave qualifier") == 0);
            break;
        }
        leave_cancels("no direct Leave qualifier");
        Exchange(guests, received);
        REQUIRE(hub->BeginHandOver(true));
        transfers(std::nullopt);
        break;
    case Case::OneWay: {
        // Ruling 864 item 5: an idle room (stale legs) whose check is one-way. Guest 0's report waits for an echo
        // that never comes; it files by its deadline (the collection window less one probe interval after its ask
        // armed), inside the collection. The attempt then ends on the evidence (the qualifier), never on
        // "collection expired".
        if (!HandOverCheckAvailable()) {
            SUCCEED("built without the on-demand check");
            break;
        }
        // One-way from here, so guest 0 has heard nothing from guest 1 for more than 5 s when the Leave begins.
        one_way->store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(6'000));
        const auto began = std::chrono::steady_clock::now();
        REQUIRE(hub->BeginHandOver(true));
        const bool ended = WaitFor(
            [&] {
                const auto stage = hub->HandOver();
                return stage == HubHandOver::Cancelled || stage == HubHandOver::PlannedRetired;
            },
            std::chrono::seconds(20));
        if (!ended) {
            FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
        }
        CHECK(hub_log->Count("collection expired") == 0);
        CHECK(hub_log->Count("reachability report accepted count=2") == 1);
        CHECK(logs[0].Count("reachability report waits for the hand-over check") == 1);
        CHECK(logs[0].Count("hand-over check done sent=") == 1);
        CHECK(logs[0].Count(" by_deadline=1") == 1);
        CHECK(logs[1].Count(" by_deadline=1") == 0);
        // No successor may rely on the edge between guests 0 and 1: guest 0 has no fresh evidence of it.
        CHECK(hub->HandOver() == HubHandOver::Cancelled);
        CHECK(hub_log->Count("planned retire sent") == 0);
        if (hub->HandOver() == HubHandOver::Cancelled) {
            // Guest 0 has no fresh edge to guest 1, so nobody reaches every other survivor: a prompt cancel.
            CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(5));
            kept("no direct Leave qualifier");
        }
        one_way->store(false);
        if (cancelled()) {
            REQUIRE(WaitFor([&] { return logs[1].Count("planned attempt aborted") == 1; }, std::chrono::seconds(3)));
            std::vector<std::uint8_t> check;
            {
                std::lock_guard lock{captured->mutex};
                check = captured->check;
            }
            REQUIRE_FALSE(check.empty());
            wire.Send(0, ends[1], check, {});
            wire.Send(0, ends[1], check, {});
            REQUIRE(WaitFor([&] { return engines[1]->Count().early_checks == 1; }, std::chrono::seconds(3)));
            guests[0]->Leave();
            REQUIRE(WaitFor([&] { return engines[1]->Count().pairs == 0; }, std::chrono::seconds(5)));
            CHECK(engines[1]->Count().early_checks == 0);
        }
        break;
    }
    case Case::Chain4:
    case Case::Ring5:
        Exchange(guests, received);
        leave_cancels("no direct Leave qualifier");
        break;
    case Case::FourSwitches:
        Exchange(guests, received);
        REQUIRE(hub->BeginHandOver(true));
        transfers(std::nullopt);
        break;
    case Case::FiveSwitches:
        Exchange(guests, received);
        leave_cancels("nobody who stays can host a room of this size");
        {
            // The "Hand over room" button: trying again does not help here, so it never says so.
            std::mutex texts_mutex;
            std::vector<HandOverText> texts;
            const std::shared_ptr<Network::RoomMember> creator_ref{std::shared_ptr<void>{}, &creator};
            const auto result = HandOverRoom(hub, creator_ref, [](const std::string&) {}, [&](HandOverText text) {
                std::lock_guard lock{texts_mutex};
                texts.push_back(text);
            });
            CHECK(result == CreatorHandOver::Cancelled);
            CHECK(texts == std::vector<HandOverText>{HandOverText::Running, HandOverText::NobodyFits});
            CHECK(std::string{HandOverTextOf(HandOverText::NobodyFits)} == HandOverTextOf(HandOverText::NotFinished));
        }
        break;
    case Case::FiveOneEden:
        Exchange(guests, received);
        REQUIRE(hub->BeginHandOver(true));
        transfers(4);
        break;
    case Case::Star:
        Exchange(guests, received);
        REQUIRE(hub->BeginHandOver(true));
        transfers(2);
        CHECK(count_all("removal proposal refused") == n);
        break;
    case Case::Witnessed:
        Exchange(guests, received);
        hold->store(true);
        REQUIRE(hub->BeginHandOver(true));
        reports_in();
        cut_pair->store(true);
        send(0, 1);
        send(1, 0);
        if (!WaitFor([&] { return hub_log->Count("planned: a survivor pair fell back since the collection") == 1; },
                     std::chrono::seconds(2))) {
            FAIL("no fallback\n" << dump());
        }
        hold->store(false);
        transfers(2);
        CHECK(count_all("planned removal proposal refused") == n);
        break;
    case Case::AllFell:
    case Case::StaleLeg:
        Exchange(guests, received);
        blind->store(which == Case::StaleLeg);
        hold->store(true);
        REQUIRE(hub->BeginHandOver(true));
        reports_in();
        cut_all->store(true);
        for (std::size_t a = 0; a < n; ++a) {
            for (std::size_t b = 0; b < n; ++b) {
                if (a != b) {
                    send(a, b);
                }
            }
        }
        if (!WaitFor(
                [&] {
                    return std::all_of(engines.begin(), engines.end(),
                                       [&](const auto& e) { return e->Count().fallbacks >= n - 1; });
                },
                std::chrono::seconds(2))) {
            FAIL("no fallback\n" << dump());
        }
        if (which == Case::AllFell) {
            // An engine counts its fallback when it decides it; the hub witnesses it only when it carries the pair's
            // FALLBACK, a little later. Release the collection once the hub has witnessed every pair (as Witnessed
            // does), or the qualifier rightly seals on what it knew and the late witness cancels after the Prepare.
            if (!WaitFor([&] {
                    return hub_log->Count("planned: a survivor pair fell back since the collection") ==
                           n * (n - 1) / 2;
                }, std::chrono::seconds(2))) {
                FAIL("fallbacks not witnessed\n" << dump());
            }
        }
        hold->store(false);
        if (which == Case::AllFell) {
            CHECK(hub_log->Count("planned: a survivor pair fell back since the collection") == n * (n - 1) / 2);
            if (!WaitFor(cancelled, std::chrono::seconds(2))) {
                FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
            }
            CHECK(hub_log->Count("planned: a candidate's witnessed fallback discards it") == n);
            kept("no direct Leave qualifier");
        } else {
            // Sealed on the stale graph; each survivor refuses its leg (fallen, its old route kept), so no Installed
            // report comes and the incumbent's window cancels with the room kept.
            CHECK(hub_log->Count("planned: a survivor pair fell back since the collection") == 0);
            if (!WaitFor(cancelled, std::chrono::seconds(25))) {
                FAIL("planned stage " << static_cast<int>(hub->HandOver()) << "\n" << dump());
            }
            CHECK(count_all("stage refused: a leg's pair has no direct route") == n);
            CHECK(count_all("stage built") == 0);
            CHECK(hub_log->Count("planned retire sent") == 0);
            CHECK(hub_log->Count("no Installed reports") == 1);
            CHECK(hub->VoterKeys() == n);
            CHECK(hub->CanHandOver());
        }
        break;
    case Case::LeaseByHub: {
        Exchange(guests, received);
        hold->store(true);
        REQUIRE(hub->BeginHandOver(true));
        reports_in();
        cut_all->store(true); // no pair datagram passes from here; the standby legs are the rig's, not the wire's
        hold->store(false);
        // Through Retire, the removal and the survivors' lease to every survivor's commit, which waits for the
        // lease (candidate) or the follow (followers): both ran only through the old hub.
        transfers(std::nullopt);
        CHECK(count_all("holds the next term") == 1);
        CHECK(count_all("follows the successor") == n - 1);
        CHECK(count_all("pair authority not queued") == 0);
        CHECK(engines[0]->Count().fallbacks + engines[1]->Count().fallbacks + engines[2]->Count().fallbacks == 0);
        CHECK(cut_drops->load() > 0); // the direct copies of the lease authority were lost
        CHECK(hub_log->Count("hand-over planned retired") == 1);
        break;
    }
    case Case::Production:
    case Case::RoomOfFour:
    case Case::Carried:
    case Case::ProductionCancelled:
    case Case::ProductionWindow:
    case Case::ProductionStopped: {
        captured->on.store(which == Case::Carried);
        Exchange(guests, received);
        captured->on.store(false);
        auto run_options = Offline(dht);
        run_options.trace = [hub_log](const std::string& line) {
            std::lock_guard lock{hub_log->mutex};
            hub_log->traces.emplace_back("next " + line, std::chrono::steady_clock::now());
        };
        run_options.test_room_tuple = [by_port, by_port_mutex](const Endpoint& proved) {
            std::lock_guard lock{*by_port_mutex};
            for (const auto& [port, end] : *by_port) {
                if (end == proved) {
                    return Endpoint{0x7F000001u, port};
                }
            }
            return proved;
        };
        struct Said {
            std::mutex mutex;
            std::vector<std::string> lines;
            std::vector<HandOverText> texts;
        };
        std::vector<Said> said(n + 1); // each guest, then the creator
        const auto logger = [&said](std::size_t who) {
            return [&said, who](const std::string& line) {
                std::lock_guard lock{said[who].mutex};
                said[who].lines.push_back(line);
            };
        };
        const auto shower = [&said](std::size_t who) {
            return [&said, who](HandOverText text) {
                std::lock_guard lock{said[who].mutex};
                said[who].texts.push_back(text);
            };
        };
        const auto lines = [&said](std::size_t who) {
            std::lock_guard lock{said[who].mutex};
            std::string text;
            for (const auto& line : said[who].lines) {
                text += line + "\n";
            }
            return text;
        };
        const std::shared_ptr<Network::RoomMember> creator_ref{std::shared_ptr<void>{}, &creator};
        // R902/R905: the creator's own native goodbye (here a station's Disconnect to guest 0, standing for the native
        // host) goes out only once the hand-over is committed, ahead of the Retire; a cancelled one sends none.
        std::mutex goodbye_mutex;
        std::vector<Network::LDNPacket> goodbyes_seen;
        std::atomic<int> goodbye_calls{0};
        std::atomic<bool> goodbye_prepared{false};      // the hub was Prepared (not cancelled) when it ran
        std::atomic<std::size_t> retire_lines_then{0}; // Retire frames already sent when it ran
        const auto creator_ip = creator.GetFakeIpAddress();
        const auto guest_ip = guests[0]->GetFakeIpAddress();
        const auto goodbye_seen = guests[0]->BindOnLdnPacketReceived([&](const Network::LDNPacket& seen_ldn) {
            std::lock_guard seen_lock{goodbye_mutex};
            goodbyes_seen.push_back(seen_ldn);
        });
        const int goodbye_owner = 0;
        Network::SetLdnGoodbye(&goodbye_owner, [&](const std::function<void(const Network::LDNPacket&)>& to_room) {
            ++goodbye_calls;
            goodbye_prepared = hub->HandOver() == HubHandOver::Prepared;
            retire_lines_then = hub_log->Count("planned retire sent");
            Network::LDNPacket goodbye{};
            goodbye.type = Network::LDNPacketType::Disconnect;
            goodbye.local_ip = creator_ip;
            goodbye.remote_ip = guest_ip;
            goodbye.broadcast = false;
            goodbye.data.assign(0x40, 0); // a NodeInfo's size
            to_room(goodbye);
        });
        const auto stop_goodbye = [&] {
            Network::SetLdnGoodbye(&goodbye_owner, {});
            guests[0]->Unbind(goodbye_seen);
        };
        if (which == Case::ProductionCancelled) {
            // Nobody reaches every other survivor directly: the front end's call returns Cancelled, which keeps the
            // room in the hub (a Leave then closes it: LeaveKeepsRoom, R48), and its members carry on in it until then.
            const auto result = HandOverRoom(hub, creator_ref, logger(n), shower(n));
            INFO("creator:\n" << lines(n) << dump());
            CHECK(result == CreatorHandOver::Cancelled);
            // R48: a creator that clicked Leave leaves; a cancelled hand-over does not keep the room, the frontends
            // then close it for everyone with the normal notice (as an SSC host does). What follows is the hub's own
            // state before that close.
            CHECK_FALSE(LeaveKeepsRoom(result));
            CHECK_FALSE(LeaveKeepsRoom(CreatorHandOver::NotReady));
            CHECK_FALSE(LeaveKeepsRoom(CreatorHandOver::Done));
            // 0.3.4: that creator reads that the room closes, never "try again in a moment"; the rest is unchanged.
            std::vector<HandOverText> on_leave;
            const auto leave_status = LeaveStatus([&](HandOverText text) { on_leave.push_back(text); });
            for (const auto text : {HandOverText::Running, HandOverText::NotReady, HandOverText::Done}) {
                leave_status(text);
            }
            CHECK(on_leave == std::vector<HandOverText>{HandOverText::Running, HandOverText::NotFinished,
                                                        HandOverText::Done});
            // The creator stays in the room and in its game's native session: no goodbye ran or reached anyone.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            stop_goodbye();
            CHECK(goodbye_calls.load() == 0);
            {
                std::lock_guard seen_lock{goodbye_mutex};
                CHECK(goodbyes_seen.empty());
            }
            CHECK(said[n].texts == std::vector<HandOverText>{HandOverText::Running, HandOverText::NotReady});
            REQUIRE(said[n].lines.size() == 3);
            CHECK(said[n].lines[2].starts_with("p2p handover state=cancelled ms="));
            kept("no direct Leave qualifier");
            CHECK(creator.GetMemberCount() == n + 1);
            Exchange(guests, received);
            // 0.3.4: the frontends' close after that Leave (P2PRoomWindow::HandOverOnClose, NetPlayLeaveRoom): every
            // guest gets the normal room-closed notice, and the same room and member host a new room by code at once.
            if (!LeaveKeepsRoom(result)) {
                creator.SendLdnGoodbye();
                creator.Leave();
                room.Destroy();
            }
            for (const auto& guest : guests) {
                REQUIRE(WaitFor([&] { return !guest->IsConnected(); }, std::chrono::seconds(5)));
                CHECK(guest->GetLastError() == Network::RoomMember::Error::RoomClosed);
            }
            CHECK(hub->Admission() == HubAdmission::Stopped);
            Outcome again_done;
            const auto again = Session::Host(Offline(dht), nullptr, again_done.Fn());
            REQUIRE(again_done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
            auto [reopened, again_failure] = again_done.future.get();
            REQUIRE(again_failure == Failure::None);
            REQUIRE(reopened.has_value());
            const auto new_hub = reopened->hub;
            REQUIRE(new_hub != nullptr);
            REQUIRE(room.SetCodeRoomGate(new_hub));
            REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
            room.SetRawIntercept(new_hub->MakeIntercept());
            REQUIRE(room.Create("Room by code", "", "", reopened->local_port, reopened->room_password,
                                reopened->capacity, "Host", {}, {}, std::move(reopened->socket)));
            creator.Join("Host", "127.0.0.1", reopened->local_port, 0, Network::NoPreferredIP, reopened->room_password,
                         "", {}, [new_hub](std::uint16_t port) { return new_hub->BindCreator(port); });
            REQUIRE(WaitFor([&] { return Admitted(creator); }, std::chrono::seconds(5)));
            CHECK(WaitFor([&] { return new_hub->Display().HasCode(); }, std::chrono::seconds(20)));
            break;
        }
        if (which == Case::ProductionStopped) {
            // A frontend still holds the hub after Room::Destroy has joined the service thread.
            standby.SetPolicy([](std::size_t from, std::size_t to) { return from == 2 || to == 2 ? 0 : 1; });
            const auto began = std::chrono::steady_clock::now();
            const auto result = HandOverRoom(hub, creator_ref, logger(n), [&](HandOverText text) {
                shower(n)(text);
                if (text == HandOverText::Running) {
                    room.Destroy();
                }
            });
            stop_goodbye();
            CHECK(hub->Admission() == HubAdmission::Stopped);
            CHECK(result == CreatorHandOver::Failed);
            CHECK(std::chrono::steady_clock::now() - began < HandOverWindow);
            CHECK(goodbye_calls.load() == 0);
            break;
        }
        if (which == Case::ProductionWindow) {
            // Guest 2's replacement carrier is cut both ways: its drain stalls and the attempt cannot retire. Nothing
            // drives the followers here (no FollowHandOver): the hub's own window is the only way the attempt ends.
            standby.SetPolicy([](std::size_t from, std::size_t to) { return from == 2 || to == 2 ? 0 : 1; });
            const auto began = std::chrono::steady_clock::now();
            const auto result = HandOverRoom(hub, creator_ref, logger(n), shower(n));
            const auto took = std::chrono::steady_clock::now() - began;
            standby.SetPolicy({});
            INFO("creator:\n" << lines(n) << dump());
            CHECK(result == CreatorHandOver::Cancelled);
            CHECK(hub->HandOver() == HubHandOver::Cancelled);
            CHECK(hub_log->Count("hand-over cancelled: no Installed reports") == 1);
            CHECK(hub_log->Count("planned retire sent") == 0);
            CHECK(took >= std::chrono::seconds(20));
            CHECK(took < std::chrono::seconds(30));
            stop_goodbye();
            CHECK(goodbye_calls.load() == 0);
            CHECK(said[n].texts == std::vector<HandOverText>{HandOverText::Running, HandOverText::NotReady});
            REQUIRE(said[n].lines.size() == 3);
            CHECK(said[n].lines[2].starts_with("p2p handover state=cancelled at=window ms="));
            // A concurrent Leave must see cancellation even before the status worker publishes its result.
            const std::atomic<bool> running{true}, kept_result{false};
            CHECK(KeepAfterConcurrentHandOver(hub, running, kept_result));
            CHECK(HandOverWaitLimit(*hub, std::chrono::steady_clock::now()) ==
                  HandOverWaitLimit(*hub, began));
            // The room carries on with every member, and admits again.
            CHECK(Admitted(creator));
            for (const auto& guest : guests) {
                CHECK(Admitted(*guest));
            }
            CHECK(creator.GetMemberCount() == n + 1);
            CHECK(WaitFor([&] { return hub->Admission() == HubAdmission::Open; }, std::chrono::seconds(3)));
            break;
        }
        // Carried: every engine's pairs before the hand-over, then sampled all through it.
        using Clock = std::chrono::steady_clock;
        using Seen = std::vector<CodeRoomPairs::PairView>;
        std::vector<Seen> before;
        for (const auto& engine : engines) {
            before.push_back(engine->PairsNow());
        }
        std::vector<std::vector<std::pair<Clock::time_point, Seen>>> samples(n);
        std::atomic<bool> sampling{which == Case::Carried};
        std::thread sampler{[&] {
            while (sampling.load()) {
                for (std::size_t i = 0; i < n; ++i) {
                    samples[i].emplace_back(Clock::now(), engines[i]->PairsNow());
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }};
        const auto refused_before = [&] {
            std::vector<std::uint64_t> out;
            for (const auto& engine : engines) {
                out.push_back(engine->Count().refused);
            }
            return out;
        }();
        std::vector<std::thread> followers;
        for (std::size_t i = 0; i < n; ++i) {
            followers.emplace_back([&, i] {
                FollowHandOver(*successor_rooms[i], guests[i], engines[i], run_options, timelines[i], "Guest",
                               logger(i), shower(i));
            });
        }
        const auto result = HandOverRoom(hub, creator_ref, logger(n), shower(n)); // planned: the production default
        for (auto& thread : followers) {
            thread.join();
        }
        stop_goodbye();
        CHECK(goodbye_calls.load() == 1);
        CHECK(goodbye_prepared.load());          // at the commit: past every cancel point of Prepared
        CHECK(retire_lines_then.load() == 0u);   // ahead of the Retire
        CHECK(hub_log->Count("planned retire sent") == 1);
        {
            std::lock_guard seen_lock{goodbye_mutex};
            REQUIRE(goodbyes_seen.size() == 1);
            CHECK(goodbyes_seen[0].type == Network::LDNPacketType::Disconnect);
            CHECK(goodbyes_seen[0].local_ip == creator_ip);
        }
        if (which == Case::Carried) {
            // Until the successor's introduction of the followers' pair has come (it replaces the pair once).
            (void)WaitFor([&] { return count_all("returns to the successor") == n - 1; }, std::chrono::seconds(5));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        sampling.store(false);
        sampler.join();
        std::string all_lines = "creator:\n" + lines(n);
        for (std::size_t i = 0; i < n; ++i) {
            all_lines += "guest " + std::to_string(i) + ":\n" + lines(i);
        }
        INFO(all_lines << dump());
        CHECK(result == CreatorHandOver::Done);
        CHECK(said[n].texts == std::vector<HandOverText>{HandOverText::Running, HandOverText::Done});
        if (which == Case::Production) {
            CHECK(retire_queue->offers.load() == 3);
            CHECK(retire_queue->identical.load());
        }
        CHECK(hub_log->Count("planned hand-over step removed") == 1);
        CHECK(hub_log->Count("planned retired control finished rc=0") == 1);
        CHECK(hub->HandOver() == HubHandOver::Attached);
        CHECK(count_all("planned removal proposed survivors=" + std::to_string(n)) == n);
        CHECK(count_all("holds the next term") == 1);
        CHECK(count_all("follows the successor") == n - 1);
        // The successor's hub traces through run_options ("next ") with the hub's own prefix ("hub ").
        CHECK(hub_log->Count("next hub planned successor activated seats=" + std::to_string(n - 1)) == 1);
        std::optional<std::size_t> successor;
        for (std::size_t i = 0; i < n; ++i) {
            if (engines[i]->HandOver().leased) {
                successor = i;
            }
        }
        REQUIRE(successor.has_value());
        CHECK(logs[*successor].Count("stage built role=candidate") == 1);
        for (std::size_t i = 0; i < n; ++i) {
            if (i == *successor) {
                CHECK(said[i].texts == std::vector<HandOverText>{HandOverText::YouHost});
            } else {
                CHECK(said[i].texts == std::vector<HandOverText>{HandOverText::NewHost});
            }
            REQUIRE(Admitted(*guests[i]));
        }
        CHECK(creator.GetMemberCount() == 1);
        REQUIRE(WaitFor([&] { return guests[*successor]->GetMemberCount() == n; }, std::chrono::seconds(5)));

        // Every survivor's room messages reach every other, both ways, under the new host.
        Exchange(guests, received);

        if (which == Case::Carried) {
            const auto first_at = [](GuestLog& log, const std::string& part) -> std::optional<Clock::time_point> {
                std::lock_guard lock{log.mutex};
                for (const auto& [text, at] : log.traces) {
                    if (text.find(part) != std::string::npos) {
                        return at;
                    }
                }
                return std::nullopt;
            };
            std::vector<std::size_t> follower;
            for (std::size_t i = 0; i < n; ++i) {
                if (i != *successor) {
                    follower.push_back(i);
                }
            }
            REQUIRE(follower.size() == 2);
            const auto a = follower[0];
            const auto b = follower[1];
            // The followers' pair as a held it before the hand-over: proved and direct.
            const auto on_route = [&](const Seen& seen) -> std::optional<CodeRoomPairs::PairView> {
                for (const auto& view : seen) {
                    if (view.route && *view.route == ends[b]) {
                        return view;
                    }
                }
                return std::nullopt;
            };
            const auto original = on_route(before[a]);
            REQUIRE(original.has_value());
            CHECK(original->direct);
            CHECK(original->incarnation != 0);
            CHECK_FALSE(original->retained);
            const auto activated = first_at(*hub_log, "next hub planned successor activated");
            const auto a_back = first_at(logs[a], "returns to the successor");
            const auto b_back = first_at(logs[b], "returns to the successor");
            REQUIRE(activated.has_value());
            REQUIRE(a_back.has_value());
            REQUIRE(b_back.has_value());
            CHECK(count_all("pairs carried=1") == n - 1); // each follower carries exactly its pair with the other
            // Recorded at the events themselves, not sampled: each follower kept exactly its pair at PrepareReturn
            // (retained, with an incarnation), and that same handle (instance) and incarnation, still retained, is
            // what the successor's introduction replaced, after the commit, both returns and the activation.
            const auto after = std::max({*activated, *a_back, *b_back});
            for (const auto f : {a, b}) {
                INFO("follower " << f);
                CHECK(logs[f].Count("carried pair kept retained=1 incarnation_set=1") == 1);
                CHECK(logs[f].Count("carried pair kept") == 1);
                REQUIRE(WaitFor([&] { return logs[f].Count("carried pair replaced by its introduction") == 1; },
                                std::chrono::seconds(5)));
                CHECK(logs[f].Count(
                          "carried pair replaced by its introduction same_instance=1 same_incarnation=1 retained=1") == 1);
                const auto replaced = first_at(logs[f], "carried pair replaced by its introduction");
                REQUIRE(replaced.has_value());
                CHECK(*replaced >= after);
            }
            // And never a different instance on that route before the activation (the sampled views, which can only
            // miss a short window, never show one).
            std::size_t other_instances = 0;
            for (const auto& [at, seen] : samples[a]) {
                const auto view = on_route(seen);
                if (view && view->instance != original->instance && at < after) {
                    ++other_instances;
                }
            }
            CHECK(other_instances == 0);
            CHECK(count_all("carried pairs ended") == 0);
            // Messages across the swap: the exchanges before and after it all arrived, and no pair message was
            // refused (a carried pair checks its messages against the kept addresses).
            for (std::size_t i = 0; i < n; ++i) {
                CHECK(engines[i]->Count().refused == refused_before[i]);
            }
            // R856 d (the successor skips an introduction both ends retained) needs the inventory pin (EDAE 20/21):
            // PENDING. Its assertion, kept visible and off until then:
            constexpr bool InventoryPinned = false;
            if (InventoryPinned) {
                CHECK(on_route(engines[a]->PairsNow())->instance == original->instance);
            } else {
                WARN("PENDING R856 d (inventory pin): no new introduction or initial probe for a retained leg; "
                     "today the successor introduces the pair again and the replace rule swaps it once");
            }
            // A delayed old-term frame (a's last real sealed frame to b before the hand-over) is refused.
            std::vector<std::uint8_t> old_frame;
            {
                std::lock_guard lock{captured->mutex};
                old_frame = captured->frames[{a, b}];
            }
            REQUIRE(!old_frame.empty());
            const auto b_delivered = engines[b]->Count().delivered;
            const auto b_received = received[b]->load();
            wire.Send(a, ends[b], old_frame, {});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CHECK(engines[b]->Count().delivered == b_delivered);
            CHECK(received[b]->load() == b_received);
            // Removal: a leaves. b's pair with it ends (and its carried link with it), and a's tuple reaches nothing.
            guests[a]->Leave();
            CHECK(WaitFor([&] { return !on_route(engines[b]->PairsNow()).has_value() &&
                                       engines[b]->Count().pairs == 0; },
                          std::chrono::seconds(5)));
            wire.Send(a, ends[b], old_frame, {});
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CHECK(engines[b]->Count().delivered == b_delivered);
            CHECK(received[b]->load() == b_received);
            WARN("carried: refused_b=" << engines[b]->Count().refused
                                     << " pairs_b=" << engines[b]->Count().pairs);
            break;
        }

        // R851 item 1: the successor admits as any coordinator does, from its own waiting room. It shows the code
        // it inherited while that is live; otherwise its host asks for a fresh one, as any coordinator's would.
        const auto next_hub = ActiveHub();
        REQUIRE(next_hub != nullptr);
        REQUIRE(next_hub != hub);
        CHECK(next_hub->AdmitsNewPlayers());
        // 0.3.4: it certifies on and hands the room on like any host: everybody here can move again.
        CHECK(hub_log->Count("next hub certification start=successor enabled=1") == 1);
        CHECK(WaitFor([&] { return next_hub->CanHandOver(); }, std::chrono::seconds(3)));
        CHECK(hub_log->Count("next hub planned successor waiting room observed rc=0") == 1);
        if (!WaitFor([&] { return next_hub->Display().HasCode(); }, std::chrono::seconds(5))) {
            WARN("the inherited code was not live: the successor's host asks for a fresh one");
            next_hub->RequestReopen();
            if (!WaitFor([&] { return next_hub->Display().HasCode(); }, std::chrono::seconds(20))) {
                FAIL("the successor shows no code\n" << hub_log->Dump());
            }
        }
        CHECK(next_hub->Admission() == HubAdmission::Open);
        CHECK(next_hub->Capacity() == opened->capacity);
        CHECK(WaitFor([&] { return next_hub->Seats().members == n; }, std::chrono::seconds(5)));
        CHECK(next_hub->Seats().capacity == opened->capacity);
        const std::string next_code = next_hub->Display().code;
        Outcome joined_done;
        sessions.push_back(Session::Join(next_hub->Display().code, Offline(dht), nullptr, joined_done.Fn()));
        REQUIRE(joined_done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [late, late_failure] = joined_done.future.get();
        REQUIRE(late_failure == Failure::None);
        REQUIRE(late.has_value());
        REQUIRE(late->pairs != nullptr);
        auto newcomer = std::make_shared<Network::RoomMember>();
        newcomer->SetCodeRoomProver(late->prover);
        AttachCodeRoomPairs(newcomer, late->pairs, late->peer);
        newcomer->Join("Newcomer", DottedIp(late->peer.ip).c_str(), late->peer.port, late->local_port,
                       Network::NoPreferredIP, "", "", std::move(late->socket));
        guests.push_back(newcomer); // the teardown makes it leave
        if (!WaitFor([&] { return Admitted(*newcomer); }, std::chrono::seconds(10))) {
            FAIL("the successor did not admit a new player\n" << hub_log->Dump());
        }
        CHECK(WaitFor([&] { return guests[*successor]->GetMemberCount() == n + 1; }, std::chrono::seconds(5)));
        CHECK(hub_log->Count("successor: join refused") == 0);
        if (which == Case::RoomOfFour) {
            CHECK(WaitFor([&] { return next_hub->Seats().members == 4; }, std::chrono::seconds(5)));
            Outcome fifth_done;
            sessions.push_back(Session::Join(next_code, Offline(dht), nullptr, fifth_done.Fn()));
            REQUIRE(fifth_done.future.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
            const auto [fifth, fifth_failure] = fifth_done.future.get();
            CHECK_FALSE(fifth.has_value());
            CHECK(fifth_failure == Failure::RoomFull);
            CHECK(next_hub->Seats().members == 4);
            CHECK(guests[*successor]->GetMemberCount() == 4);
        }
        break;
    }
    }
}

// --- Participant-relay consent (Ruling 797, E-R2) ----------------------------------------------------------------
//
// The player's setting reaches the engine through its consent source. Default Off sends nothing; turning it On sends
// exactly one EDMI 12 intent, sealed by the adapter, on the admitted member control. The hub records it in its relay
// pool (E-R3) and changes no admission, seat, key or hand-over state for it.

// --- 0.3.4: a room by code changes its host as often as its players like --------------------------------------------
namespace {

/// The host's word to one player comes late, as when ENet has to send it again: from the next introduction on, while
/// the members' frames, which are on the other channel, go on.
struct LateWord {
    std::atomic<int> ms{0}; ///< How late, once; 0: nothing is held.
    std::mutex mutex;
    std::set<std::array<std::uint8_t, 16>> senders; ///< Whose frames came through the host.

    static Network::RoomMember::CodeRoomMessageHandler Wrap(std::shared_ptr<LateWord> late,
                                                            Network::RoomMember::CodeRoomMessageHandler handler) {
        struct Held {
            std::vector<std::vector<std::uint8_t>> words;
            std::optional<std::chrono::steady_clock::time_point> until;
        };
        return [late = std::move(late), handler = std::move(handler),
                held = std::make_shared<Held>()](std::uint8_t type, std::span<const std::uint8_t> body) {
            constexpr std::uint8_t Word = 0x1a;
            constexpr std::uint8_t Introduction = 1;
            const auto now = std::chrono::steady_clock::now();
            if (held->until && now >= *held->until) {
                held->until.reset();
                for (const auto& word : std::exchange(held->words, {})) {
                    handler(Word, word);
                }
            }
            if (type == Word && !held->until && body.size() > 5 && body[5] == Introduction) {
                if (const int ms = late->ms.exchange(0); ms != 0) {
                    held->until = now + std::chrono::milliseconds(ms);
                }
            }
            if (type == Word && held->until) {
                held->words.emplace_back(body.begin(), body.end());
                return;
            }
            if (type != Word && body.size() > 16) {
                std::lock_guard lock{late->mutex};
                std::array<std::uint8_t, 16> from{};
                std::copy_n(body.begin(), from.size(), from.begin());
                late->senders.insert(from);
            }
            handler(type, body);
        };
    }
};

/// One player's place on the test's wire, for the member and for the shadow that joins the next host's room.
struct WirePlace {
    PairWire* wire = nullptr;
    StandbyRig* rig = nullptr;
    std::size_t end = 0;
    std::shared_ptr<LateWord> late;

    /// Whether `bytes` went on the wire; loopback addresses are real sockets.
    template <typename... Sent>
    bool Send(const std::array<std::uint8_t, 4>& ip, std::uint16_t port, std::vector<std::uint8_t>& bytes,
              std::function<void()>& failed, const std::function<bool()>& allow, const Sent&... sent) const {
        if (wire == nullptr || ip[0] == 127) {
            return false;
        }
        if (allow && !allow()) {
            return true;
        }
        const Endpoint to{(std::uint32_t{ip[0]} << 24) | (std::uint32_t{ip[1]} << 16) | (std::uint32_t{ip[2]} << 8) |
                              ip[3],
                          port};
        wire->Send(end, to, std::move(bytes), std::move(failed));
        (Tell(sent), ...);
        return true;
    }
    /// The member loop's spare slot (recovery and the hand-over check) sends on the real socket: here it travels on
    /// the wire too, as in AttachOverWire, or it would be lost at a tuple that exists only on the wire.
    Network::RawIntercept Hook(Network::RawIntercept inner) const {
        if (wire == nullptr || !inner.on_spare) {
            return inner;
        }
        struct Link {
            Network::RawIntercept inner;
            PairWire& wire;
            std::size_t end;
        };
        Network::RawIntercept outer;
        if (inner.on_datagram) {
            outer.on_datagram = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                                   std::size_t size, const std::uint8_t** reply, std::size_t* length) noexcept {
                auto& hook = static_cast<Link*>(ctx)->inner;
                return hook.on_datagram(hook.context.get(), ip, port, data, size, reply, length);
            };
        }
        if (inner.on_sent) {
            outer.on_sent = [](void* ctx, bool ok) noexcept {
                auto& hook = static_cast<Link*>(ctx)->inner;
                hook.on_sent(hook.context.get(), ok);
            };
        }
        if (inner.on_idle) {
            outer.on_idle = [](void* ctx) noexcept {
                auto& hook = static_cast<Link*>(ctx)->inner;
                hook.on_idle(hook.context.get());
            };
        }
        if (inner.on_admitted) {
            outer.on_admitted = [](void* ctx) noexcept {
                auto& hook = static_cast<Link*>(ctx)->inner;
                hook.on_admitted(hook.context.get());
            };
        }
        if (inner.on_tunnel) {
            outer.on_tunnel = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                                 std::size_t size, std::uint8_t* out, std::size_t capacity, std::size_t* written,
                                 std::uint32_t* from_ip, std::uint16_t* from_port) noexcept {
                auto& hook = static_cast<Link*>(ctx)->inner;
                return hook.on_tunnel(hook.context.get(), ip, port, data, size, out, capacity, written, from_ip,
                                      from_port);
            };
        }
        outer.on_spare = [](void* ctx, Network::RawIntercept::Spare& out) noexcept {
            auto& link = *static_cast<Link*>(ctx);
            link.inner.on_spare(link.inner.context.get(), out);
            if (out.size != 0 && (out.ip >> 24) != 127) {
                link.wire.Send(link.end, Endpoint{out.ip, out.port},
                               std::vector<std::uint8_t>(out.bytes.begin(), out.bytes.begin() + out.size), nullptr);
                out.size = 0;
            }
        };
        outer.context = std::make_shared<Link>(Link{std::move(inner), *wire, end});
        return outer;
    }

private:
    static void Tell(const std::function<void()>& sent) {
        if (sent) {
            sent();
        }
    }
};

/// What ReturnToSuccessor and TakeOverRoom use of RoomMember::PrepareNext's shadow, with that player's place on the
/// wire: the shadow's hooks stay with the connection that the commit moves into the member.
class WireNext {
public:
    using State = Network::RoomMember::State;
    using Error = Network::RoomMember::Error;
    static auto ErrorName(Error error) {
        return Network::RoomMember::ErrorName(error);
    }
    WireNext(std::shared_ptr<Network::RoomMember> real_, WirePlace place_)
        : real{std::move(real_)}, place{place_} {}

    State GetState() const {
        return real->GetState();
    }
    auto GetLastError() const {
        return real->GetLastError();
    }
    auto CodeRoomControlCounts() const {
        return real->CodeRoomControlCounts();
    }
    template <typename Prover>
    void SetCodeRoomProver(Prover prover) {
        real->SetCodeRoomProver(std::move(prover));
    }
    void SetCodeRoomJoinGate(std::function<bool()> ready) {
        real->SetCodeRoomJoinGate(std::move(ready));
    }
    void SetNextCodeRoomHooks(Network::RoomMember::CodeRoomMessageHandler handler,
                              Network::RoomMember::CodeRoomPairRouter router, const void* visit = nullptr) {
        real->SetNextCodeRoomHooks(place.late ? LateWord::Wrap(place.late, std::move(handler)) : std::move(handler),
                                   std::move(router), visit);
    }
    void SetNextCodeRoomDeparture(Network::RoomMember::CodeRoomDeparture departure) {
        real->SetNextCodeRoomDeparture(std::move(departure));
    }
    template <typename Tunnel>
    void SetNextAdmissionTunnel(std::shared_ptr<Tunnel> tunnel) {
        real->SetNextAdmissionTunnel(std::move(tunnel));
    }
    void SetRawIntercept(Network::RawIntercept hook) {
        real->SetRawIntercept(place.Hook(std::move(hook)));
    }
    void Join(const std::string& nickname, const char* address, std::uint16_t port, std::uint16_t client_port,
              const Network::IPv4Address& kept, const std::string& password, const std::string& token,
              Network::AdoptedSocket socket = {}, std::function<bool(std::uint16_t)> bind_creator = {}) {
        real->Join(nickname, address, port, client_port, kept, password, token, std::move(socket),
                   std::move(bind_creator));
    }
    bool SendCodeRoomRelay(std::span<const std::uint8_t, 16> id, std::span<const std::uint8_t> frame) {
        return real->SendCodeRoomRelay(id, frame);
    }
    bool SendCodeRoomControl(std::span<const std::uint8_t> frame) {
        return real->SendCodeRoomControl(frame);
    }
    bool SendCodeRoomProxies(std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
        return real->SendCodeRoomProxies(copies, reserve);
    }
    bool DeliverCodeRoomMessage(std::span<const std::uint8_t> message) {
        return real->DeliverCodeRoomMessage(message);
    }
    void SendRawDatagram(const std::array<std::uint8_t, 4>& ip, std::uint16_t port, std::vector<std::uint8_t> bytes,
                         std::function<void()> failed, std::function<bool()> allow,
                         std::function<void()> sent = {}) {
        if (!place.Send(ip, port, bytes, failed, allow, sent)) {
            real->SendRawDatagram(ip, port, std::move(bytes), std::move(failed), std::move(allow), std::move(sent));
        }
    }
    std::unique_ptr<Network::StandbyLeg> MakeStandbyLeg(bool candidate, std::vector<Network::StandbyPeer> peers) {
        return place.rig != nullptr ? place.rig->Factory(place.end)(candidate, std::move(peers))
                                    : real->MakeStandbyLeg(candidate, std::move(peers));
    }

private:
    std::shared_ptr<Network::RoomMember> real;
    WirePlace place;
};

/// A member whose pair datagrams, spare slot and standby legs also travel on the test's wire after a change of the
/// host, when the product binds its engine to the member again (ReturnToSuccessor, MemberSink).
class WireMember final : public Network::RoomMember {
public:
    PairWire* wire = nullptr;
    StandbyRig* rig = nullptr;
    std::size_t end = 0;
    std::shared_ptr<LateWord> late;

    void SendRawDatagram(const std::array<std::uint8_t, 4>& ip, std::uint16_t port, std::vector<std::uint8_t> bytes,
                         std::function<void()> failed, std::function<bool()> allow,
                         std::function<void()> sent = {}) {
        if (!Place().Send(ip, port, bytes, failed, allow, sent)) {
            Network::RoomMember::SendRawDatagram(ip, port, std::move(bytes), std::move(failed), std::move(allow),
                                                 std::move(sent));
        }
    }
    void SetRawIntercept(Network::RawIntercept hook) {
        Network::RoomMember::SetRawIntercept(Place().Hook(std::move(hook)));
    }
    std::shared_ptr<WireNext> PrepareNext(bool share_socket) {
        auto next = Network::RoomMember::PrepareNext(share_socket);
        return next ? std::make_shared<WireNext>(std::move(next), Place()) : nullptr;
    }
    std::unique_ptr<Network::StandbyLeg> MakeStandbyLeg(bool candidate, std::vector<Network::StandbyPeer> peers) {
        return rig != nullptr ? rig->Factory(end)(candidate, std::move(peers))
                              : Network::RoomMember::MakeStandbyLeg(candidate, std::move(peers));
    }

private:
    WirePlace Place() const {
        return {wire, rig, end, late};
    }
};

/// Four players, each on one computer of its own: one room object, one member and one place on the wire for the whole
/// case. Whoever leaves closes its room as the frontends do and can join again.
struct FourPlayers {
    static constexpr std::size_t N = 4;
    static constexpr std::size_t MatchBytes = 200;
    /// The numbers of the match's packets that one player heard from each room address, in the order heard.
    struct Heard {
        std::mutex mutex;
        std::map<std::array<std::uint8_t, 4>, std::vector<std::uint32_t>> numbers;
    };
    struct Player {
        std::shared_ptr<WireMember> member;
        std::unique_ptr<Network::Room> room = std::make_unique<Network::Room>();
        std::shared_ptr<CodeRoomPairs> engine; ///< A guest's.
        std::shared_ptr<CodeRoomHub> hub;      ///< The host's.
        std::unique_ptr<Session> session;
        std::thread follower;
        std::shared_ptr<std::atomic<std::size_t>> received;
        std::shared_ptr<Heard> heard;
        std::shared_ptr<LateWord> late = std::make_shared<LateWord>();
        std::shared_ptr<GuestLog> log = std::make_shared<GuestLog>();
        std::vector<HandOverText> said;
        std::string lines;
        bool old_version = false; ///< Does not say that it can move again, as a player on 0.3.3.
    };
    NetworkScope network;
    LocalDht dht;
    std::vector<Endpoint> ends{{0x0A4F0001u, 43001}, {0x0A4F0002u, 43002}, {0x0A4F0003u, 43003}, {0x0A4F0004u, 43004}};
    StandbyRig standby{ends};
    PairWire wire{ends};
    std::array<Player, N> players;
    std::mutex said_mutex;
    std::shared_ptr<std::map<std::uint16_t, Endpoint>> by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    std::shared_ptr<std::mutex> by_port_mutex = std::make_shared<std::mutex>();
    /// Only this player reaches every other one directly: the one who can take the room next. None: all do.
    std::shared_ptr<std::atomic<int>> centre = std::make_shared<std::atomic<int>>(-1);
    std::shared_ptr<std::atomic<std::uint32_t>> dice = std::make_shared<std::atomic<std::uint32_t>>(0x2545F491u);
    std::atomic<bool> playing{false};
    std::thread game;
    std::array<std::array<std::atomic<std::uint32_t>, N>, N> sent{}; ///< The match's packets, by sender and receiver.
    std::vector<std::shared_ptr<CodeRoomHub>> retired;

    /// `loss`: per cent of the pair datagrams and of the replacement carrier's that are lost.
    explicit FourPlayers(std::uint32_t loss, std::uint32_t throw_ = 0x2545F491u) {
        dice->store(throw_);
        const auto lost = [dice = dice, loss] {
            auto seen = dice->load();
            std::uint32_t next = 0;
            do {
                next = seen;
                next ^= next << 13;
                next ^= next >> 17;
                next ^= next << 5;
            } while (!dice->compare_exchange_weak(seen, next));
            return next % 100 < loss;
        };
        wire.SetPolicy([lost, centre = centre](std::size_t from, std::size_t to, std::span<const std::uint8_t>) {
            const int only = centre->load();
            const bool cut = only >= 0 && from != static_cast<std::size_t>(only) && to != static_cast<std::size_t>(only);
            return PairWire::Verdict{cut || lost() ? PairWire::Fate::Drop : PairWire::Fate::Deliver};
        });
        standby.SetPolicy([lost](std::size_t, std::size_t) { return lost() ? 0 : 1; });
    }
    ~FourPlayers() {
        Play(false);
        for (auto& p : players) {
            if (p.member) {
                p.member->Leave();
            }
        }
        for (auto& p : players) {
            if (p.follower.joinable()) {
                p.follower.join();
            }
            p.room->Destroy();
        }
    }

    SessionOptions Options(std::size_t i) {
        auto options = Offline(dht);
        options.trace = [log = players[i].log](const std::string& line) {
            std::lock_guard lock{log->mutex};
            log->traces.emplace_back(line, std::chrono::steady_clock::now());
        };
        options.test_without_moves_again = players[i].old_version;
        options.test_pair_candidate = [by_port = by_port, by_port_mutex = by_port_mutex](const Endpoint& seen) {
            std::lock_guard lock{*by_port_mutex};
            const auto it = by_port->find(seen.port);
            return it == by_port->end() ? Endpoint{} : it->second;
        };
        options.test_room_tuple = [by_port = by_port, by_port_mutex = by_port_mutex](const Endpoint& proved) {
            std::lock_guard lock{*by_port_mutex};
            for (const auto& [port, end] : *by_port) {
                if (end == proved) {
                    return Endpoint{0x7F000001u, port};
                }
            }
            return proved;
        };
        return options;
    }
    std::string Dump() {
        std::string all;
        for (std::size_t i = 0; i < N; ++i) {
            std::lock_guard lock{said_mutex};
            all += "--- player " + std::to_string(i) + "\n" + players[i].lines + players[i].log->Dump();
        }
        return all;
    }
    void New(std::size_t i) {
        auto& p = players[i];
        p.member = std::make_shared<WireMember>();
        p.member->wire = &wire;
        p.member->rig = &standby;
        p.member->end = i;
        p.received = CountReceived(*p.member);
        p.member->late = p.late;
        p.heard = std::make_shared<Heard>();
        (void)p.member->BindOnProxyPacketReceived([heard = p.heard](const Network::ProxyPacket& packet) {
            if (packet.data.size() != MatchBytes) {
                return;
            }
            std::uint32_t number = 0;
            for (std::size_t i = 0; i < 4; ++i) {
                number = number << 8 | packet.data[i];
            }
            std::lock_guard lock{heard->mutex};
            heard->numbers[packet.local_endpoint.ip].push_back(number);
        });
        p.engine.reset();
        p.hub.reset();
    }

    void Host(std::size_t i) {
        auto& p = players[i];
        New(i);
        Outcome done;
        p.session = Session::Host(Options(i), nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
        auto [opened, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(opened.has_value());
        p.hub = opened->hub;
        SetActiveHub(p.hub);
        REQUIRE(p.room->SetCodeRoomGate(p.hub));
        REQUIRE(p.room->SetAllowedPeers({{"127.0.0.1", 0}}));
        p.room->SetRawIntercept(p.hub->MakeIntercept());
        REQUIRE(p.room->Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                               "Player", {}, {}, std::move(opened->socket)));
        p.member->Join("Player", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password, "",
                       {}, [hub = p.hub](std::uint16_t port) { return hub->BindCreator(port); });
        REQUIRE(WaitFor([&] { return Admitted(*p.member); }, std::chrono::seconds(5)));
    }

    /// Joins by the code that the host shows now; `fresh`: the host asks for a new one first.
    void Join(std::size_t i, const std::shared_ptr<CodeRoomHub>& hub, bool fresh = false) {
        auto& p = players[i];
        if (p.follower.joinable()) {
            p.follower.join();
        }
        New(i);
        if (fresh || !WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(10))) {
            const auto old = hub->Display().code;
            REQUIRE(WaitFor([&] { return hub->CanRequestCode(); }, std::chrono::seconds(30)));
            hub->RequestReopen();
            REQUIRE(WaitFor([&] { const auto now = hub->Display(); return now.HasCode() && now.code != old; },
                            std::chrono::seconds(40)));
        }
        Outcome done;
        p.session = Session::Join(hub->Display().code, Options(i), nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        INFO(Dump());
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        {
            std::lock_guard lock{*by_port_mutex};
            std::erase_if(*by_port, [&](const auto& entry) { return entry.second == ends[i]; });
            (*by_port)[joined->local_port] = ends[i];
        }
        p.engine = joined->pairs;
        p.member->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(p.member, p.engine, joined->peer);
        p.member->SetNextCodeRoomHooks(
            LateWord::Wrap(p.late, [engine = p.engine](std::uint8_t type, std::span<const std::uint8_t> body) {
                engine->OnFrame(type, body);
            }),
            [engine = p.engine](std::span<const std::uint8_t> message) { return engine->Route(message); },
            p.engine.get());
        p.member->SetNextCodeRoomDeparture({[engine = p.engine] { return engine->BeginDeparture(); },
                                            [engine = p.engine] { return engine->DepartureVoted(); }});
        wire.Install(i, p.engine->MakeIntercept(joined->peer));
        p.member->Join("Player", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                       Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*p.member); }, std::chrono::seconds(10)));
        p.follower = std::thread([this, i, engine = p.engine, timeline = joined->timeline, options = Options(i)] {
            FollowHandOvers(*players[i].room, players[i].member, engine, options, timeline, "Player",
                            [this, i](const std::string& line) {
                                std::lock_guard lock{said_mutex};
                                players[i].lines += line + "\n";
                            },
                            [this, i](HandOverText text) {
                                std::lock_guard lock{said_mutex};
                                players[i].said.push_back(text);
                            });
        });
    }

    std::vector<std::size_t> Others(std::size_t host) const {
        std::vector<std::size_t> out;
        for (std::size_t i = 0; i < N; ++i) {
            if (i != host) {
                out.push_back(i);
            }
        }
        return out;
    }
    bool Direct(const std::vector<std::size_t>& who, int only) {
        return std::all_of(who.begin(), who.end(), [&](std::size_t i) {
            const auto wanted = only < 0 || static_cast<int>(i) == only ? who.size() - 1 : std::size_t{1};
            const auto now = players[i].engine->PairsNow();
            return static_cast<std::size_t>(std::count_if(now.begin(), now.end(),
                                                          [](const auto& pair) { return pair.direct; })) >= wanted;
        });
    }
    /// Messages between everybody in the room, as a match sends them, until Play(false).
    void Play(bool on) {
        if (on == playing.exchange(on)) {
            return;
        }
        if (!on) {
            game.join();
            return;
        }
        game = std::thread([this] {
            Network::ProxyPacket packet{};
            packet.protocol = Network::Protocol::UDP;
            packet.data.assign(MatchBytes, 0xA5);
            while (playing.load()) {
                for (std::size_t f = 0; f < N; ++f) {
                    for (std::size_t t = 0; t < N; ++t) {
                        auto& from = players[f];
                        auto& to = players[t];
                        if (f != t && from.member && to.member && Admitted(*from.member)) {
                            const auto number = ++sent[f][t];
                            for (std::size_t i = 0; i < 4; ++i) {
                                packet.data[i] = static_cast<std::uint8_t>(number >> (24 - 8 * i));
                            }
                            packet.local_endpoint = {Network::Domain::INET, from.member->GetFakeIpAddress(), 7000};
                            packet.remote_endpoint = {Network::Domain::INET, to.member->GetFakeIpAddress(), 7001};
                            from.member->SendProxyPacket(packet);
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        });
    }
    /// The match is over: each of `who` heard each other one's packets once, in order and to the last one, with no
    /// more than `breaks` places where some are missing (what was on its way when the host went).
    void Unbroken(const std::vector<std::size_t>& who, std::size_t breaks) {
        REQUIRE_FALSE(playing.load());
        for (const auto from : who) {
            for (const auto to : who) {
                if (from == to) {
                    continue;
                }
                const auto ip = players[from].member->GetFakeIpAddress();
                const auto last = sent[from][to].load();
                const auto heard = [&] {
                    std::lock_guard lock{players[to].heard->mutex};
                    return players[to].heard->numbers[ip];
                };
                (void)WaitFor([&] { const auto now = heard(); return !now.empty() && now.back() == last; },
                              std::chrono::seconds(3));
                const auto now = heard();
                std::size_t missing = 0;
                bool ordered = true;
                for (std::size_t i = 1; i < now.size(); ++i) {
                    ordered = ordered && now[i] > now[i - 1];
                    missing += now[i] > now[i - 1] + 1;
                }
                if (now.empty() || now.back() != last || !ordered || missing > breaks) {
                    FAIL("player " << to << " heard " << now.size() << " packets of player " << from << ", the last "
                                   << (now.empty() ? 0 : now.back()) << " of " << last << ", in order " << ordered
                                   << ", broken " << missing << " times\n" << Dump());
                }
            }
        }
    }
    /// Every one of `who` hears every other one in the room as it is now (again and again: datagrams get lost).
    void Together(const std::vector<std::size_t>& who) {
        for (const auto i : who) {
            REQUIRE(Admitted(*players[i].member));
            if (!WaitFor([&] { return players[i].member->GetMemberCount() == who.size(); }, std::chrono::seconds(10))) {
                FAIL("player " << i << " sees " << players[i].member->GetMemberCount() << " players\n" << Dump());
            }
        }
        for (const auto from : who) {
            for (const auto to : who) {
                if (from == to) {
                    continue;
                }
                const auto before = players[to].received->load();
                Network::ProxyPacket packet{};
                packet.protocol = Network::Protocol::UDP;
                packet.data = {1, 2, 3, 4};
                packet.local_endpoint = {Network::Domain::INET, players[from].member->GetFakeIpAddress(), 7000};
                packet.remote_endpoint = {Network::Domain::INET, players[to].member->GetFakeIpAddress(), 7001};
                if (!WaitFor([&] {
                        players[from].member->SendProxyPacket(packet);
                        return players[to].received->load() > before;
                    }, std::chrono::seconds(5))) {
                    FAIL("nothing from player " << from << " reaches player " << to << "\n" << Dump());
                }
            }
        }
    }
    /// The host leaves as the frontends do (HandOverOnClose, LeaveStatus). What its hand-over came to.
    CreatorHandOver Leave(std::size_t host) {
        auto& p = players[host];
        const auto hub = p.hub;
        REQUIRE(hub != nullptr);
        CreatorHandOver result = CreatorHandOver::NotStarted;
        if (hub->CanHandOver()) {
            result = HandOverRoom(hub, p.member,
                                  [&](const std::string& line) {
                                      std::lock_guard lock{said_mutex};
                                      p.lines += line + "\n";
                                  },
                                  LeaveStatus([](HandOverText) {}));
        }
        p.member->Leave();
        p.room->Destroy();
        retired.push_back(hub);
        p.hub.reset();
        return result;
    }
    /// Who of `stay` took the room: exactly one, and nobody else hosts.
    std::size_t Taker(const std::vector<std::size_t>& stay) {
        std::vector<std::size_t> took;
        for (const auto i : stay) {
            if (players[i].room->GetState() == Network::Room::State::Open) {
                took.push_back(i);
            }
        }
        if (took.size() != 1) {
            FAIL(took.size() << " of the players host a room\n" << Dump());
        }
        players[took[0]].hub = ActiveHub();
        REQUIRE(players[took[0]].hub != nullptr);
        for (const auto& old : retired) {
            CHECK(old != players[took[0]].hub);
            CHECK_FALSE(old->CanHandOver());
            CHECK_FALSE(old->BeginHandOver(true));
            CHECK(old->Admission() != HubAdmission::Open);
        }
        return took[0];
    }
};

/// Where the players are when the host leaves.
enum class Moment { RoomsList, AfterMatch, InMatch };

} // namespace

TEST_CASE("Hub: the same four players change the host of a room by code four times, and the first one hosts again (0.3.4)",
          "[network][p2p][hub][rehost]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    const auto loss = GENERATE(0u, 1u);
    const auto moment = GENERATE(Moment::RoomsList, Moment::AfterMatch, Moment::InMatch);
    // A match that goes on while packets get lost: three throws of the dice, as the chain of SSC's tests.
    const auto thrown = GENERATE(0x2545F491u, 0x1B873593u, 0x85EBCA6Bu);
    if (thrown != 0x2545F491u && (loss == 0 || moment != Moment::InMatch)) {
        return;
    }
    INFO("loss " << loss << " moment " << static_cast<int>(moment) << " dice " << thrown);
    FourPlayers r{loss, thrown};
    REQUIRE(r.network.ok);
    r.Host(0);
    for (const std::size_t i : {1, 2, 3}) {
        r.Join(i, r.players[0].hub);
    }
    std::size_t host = 0;
    std::vector<std::size_t> everybody{0, 1, 2, 3};
    r.Together(everybody);
    // 1, then 2, then the first host takes the room; the fourth time it is whoever the room chooses.
    for (const int wanted : {1, 2, 0, -1}) {
        INFO("host " << host << " leaves, next " << wanted);
        const auto stay = r.Others(host);
        r.Play(true);
        if (!WaitFor([&] { return r.Direct(stay, -1); }, std::chrono::seconds(20))) {
            FAIL("no direct pairs before the change\n" << r.Dump());
        }
        r.centre->store(wanted);
        if (wanted >= 0) {
            std::this_thread::sleep_for(std::chrono::seconds(7)); // the cut pairs lose their evidence
        }
        if (moment != Moment::InMatch) {
            r.Play(false);
            std::this_thread::sleep_for(moment == Moment::RoomsList ? std::chrono::seconds(6) : std::chrono::seconds(1));
        }
        REQUIRE(r.players[host].hub->CanHandOver());
        const auto began = std::chrono::steady_clock::now();
        const auto result = r.Leave(host);
        const auto took = std::chrono::steady_clock::now() - began;
        if (result != CreatorHandOver::Done) {
            FAIL("the change ended " << static_cast<int>(result) << "\n" << r.Dump());
        }
        CHECK(took < std::chrono::seconds(10));
        r.centre->store(-1);
        for (const auto i : stay) {
            REQUIRE(WaitFor([&] {
                std::lock_guard lock{r.said_mutex};
                return !r.players[i].said.empty();
            }, std::chrono::seconds(10)));
        }
        r.Play(false);
        const auto next = r.Taker(stay);
        if (wanted >= 0) {
            CHECK(next == static_cast<std::size_t>(wanted));
        }
        for (const auto i : stay) {
            std::lock_guard lock{r.said_mutex};
            CHECK(r.players[i].said ==
                  std::vector<HandOverText>{i == next ? HandOverText::YouHost : HandOverText::NewHost});
            r.players[i].said.clear();
        }
        r.Together(stay);
        // The one that left is back as a guest: by the code the room kept, or by a new one.
        r.Join(host, r.players[next].hub, wanted == 2);
        host = next;
        r.Together(everybody);
        if (!WaitFor([&] { return r.players[host].hub->CanHandOver(); }, std::chrono::seconds(5))) {
            FAIL("the new host cannot hand the room on\n" << r.Dump());
        }
    }
}

TEST_CASE("Early frames: one pair a member, in order, once, within the bounds (0.3.4)", "[network][p2p][early]") {
    using Network::P2P::EarlyFrames;
    const auto id = [](std::uint8_t n) { EarlyFrames::Id out{}; out.fill(n); return out; };
    const auto frame = [](std::uint8_t pair, std::uint64_t sequence, std::size_t payload) {
        std::vector<std::uint8_t> out{'E', 'D', 'M', 'T', 2, 1, 0, 0};
        out.insert(out.end(), 16, pair);
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>(sequence >> shift));
        }
        out.insert(out.end(), {0, 0, 0, 0, 0, 0, 0, 1});
        out.resize(out.size() + payload, pair);
        return out;
    };
    const auto any = [](const EarlyFrames::Id&, const EarlyFrames::Id&) { return true; };
    const auto none = [](const EarlyFrames::Id&, const EarlyFrames::Id&) { return false; };

    EarlyFrames early;
    CHECK_FALSE(early.Keep(id(1), frame(7, 2, 100), 0)); // not from the middle
    for (std::uint64_t n = 1; n <= 3; ++n) {
        CHECK(early.Keep(id(1), frame(7, n, 100 + n), 0));
    }
    CHECK_FALSE(early.Keep(id(1), frame(7, 3, 103), 0)); // neither twice
    CHECK_FALSE(early.Keep(id(1), frame(7, 5, 100), 0)); // nor after a gap
    auto offer = frame(7, 4, 16);
    offer[5] = 2;
    CHECK_FALSE(early.Keep(id(1), offer, 0)); // only game packets
    CHECK_FALSE(early.Next(none).has_value());
    for (std::uint64_t n = 1; n <= 3; ++n) {
        const auto next = early.Next(any);
        REQUIRE(next.has_value());
        const auto wanted = frame(7, n, 100 + n);
        CHECK(next->member == id(1));
        CHECK(std::equal(next->bytes.begin(), next->bytes.end(), wanted.begin(), wanted.end()));
    }
    CHECK_FALSE(early.Next(any).has_value());
    CHECK(early.Empty());

    // A newer introduction takes the place of the one before, from its first packet on.
    CHECK(early.Keep(id(1), frame(7, 1, 100), 0));
    CHECK_FALSE(early.Keep(id(1), frame(8, 2, 100), 0));
    CHECK(early.Holds(id(1), id(7)));
    CHECK(early.Keep(id(1), frame(8, 1, 100), 0));
    CHECK_FALSE(early.Holds(id(1), id(7)));

    // A flood stays within the bounds and takes no other member's place.
    for (std::uint8_t member = 2; member != 0; ++member) {
        for (std::uint64_t n = 1; n < 1000; ++n) {
            (void)early.Keep(id(member), frame(member, n, member % 2 == 0 ? 100 : 1024), 0);
        }
    }
    CHECK(early.Holds(id(1), id(8)));
    CHECK(early.Waiting()[0] <= EarlyFrames::Frames * EarlyFrames::Members);
    CHECK(early.Waiting()[1] <= EarlyFrames::RoomBytes);

    // What a member that left sent goes, and what waits too long.
    early.Left(id(1));
    CHECK_FALSE(early.Holds(id(1), id(8)));
    early.Clear();
    CHECK(early.Keep(id(1), frame(7, 1, 100), 1000));
    early.Expire(1000 + EarlyFrames::KeepMs);
    CHECK_FALSE(early.Empty());
    early.Expire(1001 + EarlyFrames::KeepMs);
    CHECK(early.Empty());
}

TEST_CASE("Hub: what comes before the introduction of a new player is not lost (0.3.4)",
          "[network][p2p][hub][rehost][early]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the room's pairs");
        return;
    }
    // The newcomer, or somebody who was there, hears late of it: one, two and four losses in a row.
    const auto ms = GENERATE(50, 300, 900);
    const auto late = GENERATE(std::size_t{3}, std::size_t{1});
    INFO("player " << late << " hears it " << ms << " ms late");
    FourPlayers r{0};
    REQUIRE(r.network.ok);
    r.Host(0);
    r.Join(1, r.players[0].hub);
    r.Join(2, r.players[0].hub);
    r.Play(true);
    r.players[late].late->ms.store(ms);
    r.Join(3, r.players[0].hub);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    CHECK(r.players[late].late->ms.load() == 0);
    CHECK(r.players[late].log->Count("packets came before the introduction") != 0);
    r.Play(false);
    r.Unbroken({1, 2, 3}, 0);
}

TEST_CASE("Hub: what comes before the new host's introductions is not lost, and the next change goes (0.3.4)",
          "[network][p2p][hub][rehost][early]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    const auto ms = GENERATE(50, 300, 900);
    const auto late = GENERATE(std::size_t{2}, std::size_t{3});
    INFO("player " << late << " hears it " << ms << " ms late");
    FourPlayers r{0};
    REQUIRE(r.network.ok);
    r.Host(0);
    for (const std::size_t i : {1, 2, 3}) {
        r.Join(i, r.players[0].hub);
    }
    const auto stay = r.Others(0);
    r.Play(true);
    REQUIRE(WaitFor([&] { return r.Direct(stay, -1); }, std::chrono::seconds(20)));
    r.centre->store(1);
    std::this_thread::sleep_for(std::chrono::seconds(7));
    REQUIRE(r.players[0].hub->CanHandOver());
    // The pair that the two followers have from the old host is still there when the new one's packets come.
    r.players[late].late->ms.store(ms);
    REQUIRE(r.Leave(0) == CreatorHandOver::Done);
    r.centre->store(-1);
    for (const auto i : stay) {
        REQUIRE(WaitFor([&] {
            std::lock_guard lock{r.said_mutex};
            return !r.players[i].said.empty();
        }, std::chrono::seconds(10)));
    }
    REQUIRE(r.Taker(stay) == 1);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    CHECK(r.players[late].late->ms.load() == 0);
    CHECK(r.players[late].log->Count("packets came before the introduction") != 0);
    r.Play(false);
    r.Unbroken({2, 3}, 2);
    r.Play(true);
    REQUIRE(WaitFor([&] { return r.Direct({2, 3}, -1) && r.players[1].hub->CanHandOver(); }, std::chrono::seconds(20)));
    if (r.Leave(1) != CreatorHandOver::Done) {
        FAIL("the next change did not go\n" << r.Dump());
    }
}

TEST_CASE("Hub: frames with an invented pair number deliver nothing and disturb nobody (0.3.4)",
          "[network][p2p][hub][rehost][early]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the room's pairs");
        return;
    }
    FourPlayers r{0};
    REQUIRE(r.network.ok);
    r.Host(0);
    for (const std::size_t i : {1, 2, 3}) {
        r.Join(i, r.players[0].hub);
    }
    r.Play(true);
    REQUIRE(WaitFor([&] { return r.Direct({1, 2, 3}, -1); }, std::chrono::seconds(20)));
    std::set<std::array<std::uint8_t, 16>> senders;
    {
        std::lock_guard lock{r.players[1].late->mutex};
        senders = r.players[1].late->senders;
    }
    REQUIRE(senders.size() >= 2); // the other guests at least, by the switch to their direct paths
    for (const auto& from : senders) {
        for (const std::uint8_t pair : {1, 2, 3}) {
            for (std::uint64_t sequence = 1; sequence < 3000; ++sequence) {
                std::vector<std::uint8_t> body(from.begin(), from.end());
                body.insert(body.end(), {'E', 'D', 'M', 'T', 2, 1, 0, 0});
                body.insert(body.end(), 16, pair);
                for (int shift = 56; shift >= 0; shift -= 8) {
                    body.push_back(static_cast<std::uint8_t>(sequence >> shift));
                }
                body.insert(body.end(), {0, 0, 0, 0, 0, 0, 0, 1});
                body.resize(body.size() + 400, 0x5A);
                r.players[1].engine->OnFrame(0x1b, body);
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    r.Play(false);
    r.Unbroken({1, 2, 3}, 0);
    r.Together({0, 1, 2, 3});
}

TEST_CASE("Hub: a room that was taken over closes at once while somebody in it has an older version (0.3.4)",
          "[network][p2p][hub][rehost]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    // From the start: it takes part in the first change as today. Later: it joins the second host's room.
    const bool from_the_start = GENERATE(true, false);
    FourPlayers r{0};
    REQUIRE(r.network.ok);
    r.players[3].old_version = true;
    r.Host(0);
    r.Join(1, r.players[0].hub);
    r.Join(2, r.players[0].hub);
    if (from_the_start) {
        r.Join(3, r.players[0].hub);
    }
    std::vector<std::size_t> stay = from_the_start ? std::vector<std::size_t>{1, 2, 3} : std::vector<std::size_t>{1, 2};
    r.Play(true);
    REQUIRE(WaitFor([&] { return r.Direct(stay, -1); }, std::chrono::seconds(20)));
    INFO("first change");
    const auto first = r.Leave(0);
    if (first != CreatorHandOver::Done) {
        FAIL("the first change ended " << static_cast<int>(first) << "\n" << r.Dump());
    }
    r.Play(false);
    for (const auto i : stay) {
        REQUIRE(WaitFor([&] {
            std::lock_guard lock{r.said_mutex};
            return !r.players[i].said.empty();
        }, std::chrono::seconds(10)));
    }
    const auto host = r.Taker(stay);
    r.Together(stay);
    if (!from_the_start) {
        REQUIRE(WaitFor([&] { return r.players[host].hub->CanHandOver(); }, std::chrono::seconds(5)));
        r.Join(3, r.players[host].hub);
        stay.push_back(3);
        r.Together(stay);
    }
    REQUIRE(WaitFor([&] { return !r.players[host].hub->CanHandOver(); }, std::chrono::seconds(5)));
    const auto began = std::chrono::steady_clock::now();
    CHECK(r.Leave(host) == CreatorHandOver::NotStarted);
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(2));
    for (const auto i : stay) {
        if (i != host) {
            CHECK(WaitFor([&] { return !Admitted(*r.players[i].member); }, std::chrono::seconds(5)));
            CHECK(r.players[i].room->GetState() != Network::Room::State::Open);
        }
    }
}

namespace {

/// One guest on a CarrierRig whose control sink counts the relay intents (EDMI 12) that it hands to the member.
struct RelayGuest {
    std::shared_ptr<std::atomic<bool>> block = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> blocked = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> consent = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<std::uint32_t>> intents = std::make_shared<std::atomic<std::uint32_t>>(0);
    std::shared_ptr<CodeRoomPairs> pairs;

    void Join(CarrierRig& rig) {
        Outcome done;
        rig.session = Session::Join(rig.code, Offline(rig.dht), nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        auto [joined, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(joined.has_value());
        REQUIRE(joined->pairs != nullptr);
        pairs = joined->pairs;
        rig.guest = std::make_shared<Network::RoomMember>();
        rig.guest->SetCodeRoomProver(joined->prover);
        AttachCodeRoomPairs(rig.guest, pairs, joined->peer);
        auto sink = MemberSink(rig.guest);
        sink.control = [weak = std::weak_ptr<Network::RoomMember>{rig.guest},
                        count = intents, stop = block, hit = blocked](std::span<const std::uint8_t> frame) {
            if (stop->load() && frame.size() == 49 && IsKind(frame, "EDMI\x01") && frame[5] == 12) {
                hit->store(true);
                return false;
            }
            auto member = weak.lock();
            const bool sent = member && member->SendCodeRoomControl(frame);
            if (sent && frame.size() == 49 && IsKind(frame, "EDMI\x01") && frame[5] == 12) {
                count->fetch_add(1);
            }
            return sent;
        };
        pairs->Bind(std::move(sink));
        pairs->SetRelayConsentSource([on = consent] { return on->load(); });
        rig.guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                        Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*rig.guest); }, std::chrono::seconds(10)));
        REQUIRE(WaitFor([&] { return rig.hub->VoterKeys() == 1; }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return rig.hub->Seats().members == 2; }, std::chrono::seconds(5)));
    }
};

bool RelayBuild() {
    return HubAvailable() && PairsAvailable() && HandOverAvailable() && RelayIntentAvailable();
}

/// The room as the hub holds it: the member admitted, its key kept, nothing opened, refused or ignored.
struct RoomView {
    std::size_t members;
    std::size_t voter_keys;
    HubAdmission admission;
    HubHandOver hand_over;
    std::size_t refused;
    std::size_t ignored;
    bool operator==(const RoomView&) const = default;
};

RoomView ViewOf(CarrierRig& rig) {
    return {rig.hub->Seats().members, rig.hub->VoterKeys(), rig.hub->Admission(), rig.hub->HandOver(),
            rig.hub_log->Count("authority frame refused") + rig.hub_log->Count("voting key refused"),
            rig.hub_log->Count("authority message ignored")};
}

} // namespace

TEST_CASE("Hub: relay consent is off by default and sends no intent", "[network][p2p][hub][relay]") {
    if (!RelayBuild()) {
        SUCCEED("built without the relay intent call");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    RelayGuest guest;
    guest.Join(rig);
    // Many service passes with a roster and no consent: nothing is sealed or sent.
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(guest.intents->load() == 0);
    CHECK(guest.pairs->RelayingFor() == 0);
    CHECK(Admitted(*rig.guest));
    CHECK(rig.guest_log->Count("relay intent") == 0);
}

TEST_CASE("Hub: turning relay consent on sends one intent that the hub records", "[network][p2p][hub][relay]") {
    if (!RelayBuild()) {
        SUCCEED("built without the relay intent call");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    RelayGuest guest;
    guest.Join(rig);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(guest.intents->load() == 0);
    const auto before = ViewOf(rig);
    CHECK(before.members == 2);
    CHECK(before.voter_keys == 1);
    CHECK(before.admission == HubAdmission::Open);
    CHECK(before.hand_over == HubHandOver::None);
    CHECK(before.refused == 0);
    CHECK(before.ignored == 0);

    guest.consent->store(true);
    REQUIRE(WaitFor([&] { return guest.intents->load() >= 1; }, std::chrono::seconds(5)));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK(guest.intents->load() == 1); // exactly one, however many passes ran
    CHECK(guest.pairs->RelayingFor() == 0);

    // The pool took it, and nothing else changed: the room is as it was, the member in it.
    CHECK(rig.hub->Relay().intents == 1);
    CHECK(rig.hub->Relay().intents_refused == 0);
    CHECK(ViewOf(rig) == before);
    CHECK(Admitted(*rig.guest));
    CHECK(rig.room.GetRoomMemberList().size() == 2);
    CHECK(rig.creator.GetMemberCount() == 2);

    // Withdrawing after an On is an explicit Off: one more frame, recorded too. Off again changes nothing.
    guest.consent->store(false);
    REQUIRE(WaitFor([&] { return guest.intents->load() >= 2; }, std::chrono::seconds(5)));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK(guest.intents->load() == 2);
    CHECK(rig.hub->Relay().intents == 2);
    CHECK(ViewOf(rig) == before);
    CHECK(Admitted(*rig.guest));
    CHECK(rig.guest_log->Count("not sealed") == 0);
}

// 0.3.1 (R1241): the relay consent setting is gone; product callers always report yes for in-room forwarding and a
// saved p2p_relay_consent value is never read (frontend_common/config.cpp reads registered keys only).

TEST_CASE("Hub: revoked relay On never escapes a blocked sink", "[network][p2p][hub][relay]") {
    if (!RelayBuild()) {
        SUCCEED("built without the relay intent call");
        return;
    }
    CarrierRig rig;
    if (!rig.Open()) {
        SUCCEED("built without the certification calls");
        return;
    }
    RelayGuest guest;
    guest.Join(rig);
    guest.block->store(true);
    guest.consent->store(true);
    REQUIRE(WaitFor([&] { return guest.blocked->load(); }, std::chrono::seconds(5)));
    // Serialize revocation with any in-flight service pass before reopening the sink.
    guest.consent->store(false);
    const auto reads = std::make_shared<std::atomic<unsigned>>(0);
    guest.pairs->SetRelayConsentSource([on = guest.consent, reads] {
        reads->fetch_add(1);
        return on->load();
    });
    guest.block->store(false);
    const auto baseline = reads->load();
    REQUIRE(WaitFor([&] { return reads->load() >= baseline + 2; }, std::chrono::seconds(5)));
    CHECK(guest.intents->load() == 0);
    guest.consent->store(true);
    REQUIRE(WaitFor([&] { return guest.intents->load() >= 1; }, std::chrono::seconds(5)));
    CHECK(guest.intents->load() == 1);
    CHECK(Admitted(*rig.guest));
}

namespace {

/// R1002 C6: the engine-wide stream counters, zero on a build without them (so this source builds on the base).
struct StreamCounts {
    std::uint64_t sent = 0, received = 0, missing = 0, late = 0, hub_copies = 0, single = 0, stalls = 0;
};
template <typename Counters>
StreamCounts StreamOf(const Counters& c) {
    StreamCounts s;
    if constexpr (requires { c.stream_sent; }) {
        s = {c.stream_sent, c.stream_received, c.stream_missing, c.stream_late, c.hub_copies, c.single_broadcasts,
             c.stream_stalls};
    }
    return s;
}

/// The numbered messages (Numbered, any padding after it) in one log, in arrival order.
std::vector<std::uint16_t> NumbersIn(GuestLog& log) {
    std::lock_guard lock{log.mutex};
    std::vector<std::uint16_t> numbers;
    for (const auto& payload : log.payloads) {
        if (payload.size() >= 3 && payload[2] == 0xD1) {
            numbers.push_back(static_cast<std::uint16_t>(payload[0] << 8 | payload[1]));
        }
    }
    return numbers;
}

/// How many numbers of [first, first + count) are in `numbers`; `twice` counts those that are there more than once.
std::size_t Arrived(const std::vector<std::uint16_t>& numbers, std::uint16_t first, std::uint16_t count,
                    std::size_t* twice = nullptr) {
    std::size_t arrived = 0;
    for (std::uint16_t n = first; n < first + count; ++n) {
        const auto seen = std::count(numbers.begin(), numbers.end(), n);
        arrived += seen != 0 ? 1 : 0;
        if (twice && seen > 1) {
            ++*twice;
        }
    }
    return arrived;
}

} // namespace

// R1002 C1/C2/C5: a guest's game broadcast reaches every other member exactly once, as an addressed copy on each
// direct pair's stream lane and through the hub to the creator and to a member without a direct pair; the creator's
// own broadcast stays one room broadcast. On the base (ab56a204) the whole stream goes to the creator, which fans it
// out: no stream frame ever crosses the wire, so every case is red there.
TEST_CASE("Hub: a guest's game broadcast goes direct to each direct member and through the hub to the others (R1002)",
          "[network][p2p][hub][stream]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    // Rulings 1003 B / 1004 (loss and delay must not end a healthy path): LostOne, LostOneStream, Rtt300, Burst20,
    // BurstCut, Cut3s.
    enum class Case { Mixed, QueueReserve, Fallback, Oversize, LostOne, LostOneStream, Rtt300, Burst20, BurstCut, Cut3s };
    const Case which = GENERATE(Case::Mixed, Case::QueueReserve, Case::Fallback, Case::Oversize, Case::LostOne, Case::LostOneStream,
                                Case::Rtt300, Case::Burst20, Case::BurstCut, Case::Cut3s);
    INFO("case " << static_cast<int>(which));

    NetworkScope network;
    REQUIRE(network.ok);
    LocalDht dht;
    REQUIRE(!dht.address.empty());

    const bool mixed = which == Case::Mixed || which == Case::QueueReserve;
    const std::size_t count = mixed ? 3 : 2;
    auto stall0 = std::make_shared<std::atomic<bool>>(false); // R1005: guest 0's loop held while set
    std::array<GuestLog, 3> logs;
    GuestLog creator_log;
    const std::vector<Endpoint> ends{{0x0A4D0001u, 41001}, {0x0A4D0002u, 41002}, {0x0A4D0003u, 41003}};
    PairWire wire{ends};
    // Stream data frames (longer than the 64-byte bare feedback) the wire saw per (from, to), delivered or not.
    // Mixed blocks 0-2 entirely (that pair never proves); `cut` then drops everything between 0 and 1 (no recovery).
    auto stream_seen = std::make_shared<std::map<std::pair<std::size_t, std::size_t>, int>>();
    auto cut = std::make_shared<std::atomic<bool>>(false);
    auto wire_mutex = std::make_shared<std::mutex>();
    // R1003: `lose` drops that many of guest 0's next one-to-one data frames (EDMT kind 1); `delay_ms` holds every
    // datagram between 0 and 1 that long each way.
    auto lose = std::make_shared<std::atomic<int>>(0);
    auto delay_ms = std::make_shared<std::atomic<int>>(0);
    const bool block_02 = mixed;
    wire.SetPolicy([stream_seen, cut, wire_mutex, block_02, lose, delay_ms](std::size_t from, std::size_t to,
                                                                            std::span<const std::uint8_t> bytes) {
        if (IsStreamFrame(bytes) && bytes.size() > 64) {
            std::lock_guard lock{*wire_mutex};
            ++(*stream_seen)[{from, to}];
        }
        if (block_02 && std::min(from, to) == 0 && std::max(from, to) == 2) {
            return PairWire::Verdict{PairWire::Fate::Drop};
        }
        const bool pair_01 = std::min(from, to) == 0 && std::max(from, to) == 1;
        if (cut->load() && pair_01) {
            return PairWire::Verdict{PairWire::Fate::Drop};
        }
        if (from == 0 && IsKind(bytes, "EDMT\x02") && bytes.size() > 5 && bytes[5] == 1 && lose->load() > 0) {
            --*lose;
            return PairWire::Verdict{PairWire::Fate::Drop};
        }
        if (pair_01 && delay_ms->load() > 0) {
            return PairWire::Verdict{PairWire::Fate::Deliver, std::chrono::milliseconds(delay_ms->load())};
        }
        return PairWire::Verdict{};
    });
    const auto streamed = [&](std::size_t from, std::size_t to) {
        std::lock_guard lock{*wire_mutex};
        const auto it = stream_seen->find({from, to});
        return it == stream_seen->end() ? 0 : it->second;
    };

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
    const auto creator_handle = creator.BindOnProxyPacketReceived([&creator_log](const Network::ProxyPacket& p) {
        std::lock_guard lock{creator_log.mutex};
        creator_log.payloads.push_back(p.data);
    });

    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<decltype(creator.BindOnProxyPacketReceived({}))> handles;
    // Runs on every exit, a failed REQUIRE included, before the members and the room are destroyed.
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            run();
        }
    } teardown{[&] {
        for (std::size_t i = 0; i < handles.size(); ++i) {
            guests[i]->Unbind(handles[i]);
        }
        creator.Unbind(creator_handle);
        for (auto& guest : guests) {
            guest->Leave();
        }
        creator.Leave();
        room.Destroy();
    }};
    for (std::size_t i = 0; i < count; ++i) {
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
        AttachOverWire(guest, joined->pairs, joined->peer, wire, i, i == 0 ? stall0 : nullptr);
        handles.push_back(guest->BindOnProxyPacketReceived([&log = logs[i]](const Network::ProxyPacket& packet) {
            std::lock_guard lock{log.mutex};
            log.payloads.push_back(packet.data);
        }));
        guests.push_back(guest);
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        REQUIRE(WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10)));
        engines.push_back(joined->pairs);
    }
    // Every open pair proved and switched both ways (Mixed: 0-1 and 1-2, never 0-2).
    REQUIRE(WaitFor(
        [&] {
            if (!mixed) {
                return engines[0]->Count().direct == 1 && engines[1]->Count().direct == 1;
            }
            return engines[0]->Count().direct == 1 && engines[1]->Count().direct == 2 &&
                   engines[2]->Count().direct == 1;
        },
        std::chrono::seconds(10)));
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the last roster and its address map

    // Game broadcasts from `from` to its /24's .255, as the game sends them, one every 16 ms; `pad` grows the data.
    const auto broadcast = [&](Network::RoomMember& from, std::uint16_t first, std::uint16_t n, std::size_t pad = 0) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, from.GetFakeIpAddress(), 7000};
        auto to = from.GetFakeIpAddress();
        to[3] = 255;
        packet.remote_endpoint = {Network::Domain::INET, to, 7000};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        for (std::uint16_t k = first; k < first + n; ++k) {
            packet.data = Numbered(k);
            packet.data.resize(packet.data.size() + pad, 0x5A);
            from.SendProxyPacket(packet);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    };
    // Every one of [first, first + n) arrived at `log`, none of them twice (a late duplicate gets 100 ms to show).
    const auto exactly_once = [&](GuestLog& log, std::uint16_t first, std::uint16_t n) {
        const bool all = WaitFor([&] { return Arrived(NumbersIn(log), first, n) == n; }, std::chrono::seconds(5));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::size_t twice = 0;
        CHECK(all);
        CHECK(Arrived(NumbersIn(log), first, n, &twice) == n);
        CHECK(twice == 0);
    };

    // R1003: one-to-one game packets 0 -> 1, numbered from `first`, `spacing` apart.
    const auto unicast = [&](std::uint16_t first, std::uint16_t n, std::chrono::milliseconds spacing) {
        Network::ProxyPacket packet{};
        packet.local_endpoint = {Network::Domain::INET, guests[0]->GetFakeIpAddress(), 7000};
        packet.remote_endpoint = {Network::Domain::INET, guests[1]->GetFakeIpAddress(), 7000};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = false;
        for (std::uint16_t k = first; k < first + n; ++k) {
            packet.data = Numbered(k);
            guests[0]->SendProxyPacket(packet);
            if (spacing.count() != 0) {
                std::this_thread::sleep_for(spacing);
            }
        }
    };
    // R1003: the match stream both ways at the game's rate (60/s) while `streaming`, numbered from 20000 / 40000.
    std::atomic<bool> streaming{false};
    std::thread match;
    const auto start_match = [&] {
        streaming = true;
        match = std::thread([&] {
            std::uint16_t k = 0;
            while (streaming.load()) {
                broadcast(*guests[0], static_cast<std::uint16_t>(20000 + k), 1);
                broadcast(*guests[1], static_cast<std::uint16_t>(40000 + k), 1);
                ++k;
            }
        });
    };
    struct StopMatch {
        std::atomic<bool>& streaming;
        std::thread& match;
        ~StopMatch() {
            streaming = false;
            if (match.joinable()) {
                match.join();
            }
        }
    } stop_match{streaming, match};
    const auto fallbacks = [&] { return engines[0]->Count().fallbacks + engines[1]->Count().fallbacks; };

    switch (which) {
    case Case::QueueReserve: {
        // R1005 A: guest 0's loop is held while its game sends 85 frames (two hub copies each: guest 2 and the
        // creator). Frames are split while the send list with their copies stays at the half mark (64 entries); from
        // there each frame goes whole, one entry, as today's broadcast does, so the visit lives as it would today.
        // Nothing missing, nothing twice, once the loop runs again.
        constexpr std::uint16_t N = 85;
        stall0->store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the loop is in its idle hook now
        broadcast(*guests[0], 0, N);
        stall0->store(false);
        exactly_once(logs[1], 0, N);
        exactly_once(logs[2], 0, N);
        exactly_once(creator_log, 0, N);
        CHECK(Admitted(*guests[0]));
        const auto c = engines[0]->Count();
        const auto s0 = StreamOf(c);
        INFO("split " << s0.sent << " whole " << SingleForReserveOf(c));
        CHECK(SingleForReserveOf(c) >= 1);
        CHECK(s0.sent >= 25);
        CHECK(s0.sent + SingleForReserveOf(c) == N);
        CHECK(s0.hub_copies == 2 * s0.sent);
        // Normal load again: every frame split.
        broadcast(*guests[0], 100, 10);
        exactly_once(logs[1], 100, 10);
        CHECK(StreamOf(engines[0]->Count()).sent == s0.sent + 10);
        break;
    }
    case Case::LostOne:
    case Case::LostOneStream: {
        // One lost one-to-one packet at 2/s: the hold copies it through the hub at 250 ms; the next packet goes
        // straight and its ACK clears the strike (B2), or stream progress clears it first (B3). Never a fallback.
        if (which == Case::LostOneStream) {
            start_match();
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        lose->store(1);
        unicast(0, 6, std::chrono::milliseconds(500));
        exactly_once(logs[1], 0, 6);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(engines[0]->Count().holds >= 1);
        CHECK(fallbacks() == 0);
        CHECK_FALSE(logs[0].Traced("pairs fallback ").has_value());
        break;
    }
    case Case::Rtt300: {
        // A 300 ms round trip: every packet's ACK comes after the 250 ms wait. The holds copy, the duplicate's
        // repeated ACK or the next straight packet clears the strike; the path never falls back.
        delay_ms->store(150);
        std::this_thread::sleep_for(std::chrono::milliseconds(400)); // traffic in flight settles first
        unicast(0, 6, std::chrono::milliseconds(500));
        exactly_once(logs[1], 0, 6);
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(fallbacks() == 0);
        CHECK_FALSE(logs[0].Traced("pairs fallback ").has_value());
        break;
    }
    case Case::Burst20: {
        // Twenty one-to-one packets at once: eight fill the direct window, the rest go sealed on the stream lane
        // (R1004 B), the path stays direct, and each arrives once; nothing is dropped.
        unicast(0, 20, std::chrono::milliseconds(0));
        exactly_once(logs[1], 0, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(WindowStreamedOf(engines[0]->Count()) >= 1);
        CHECK(WindowDroppedOf(engines[0]->Count()) == 0);
        CHECK(fallbacks() == 0);
        CHECK_FALSE(logs[0].Traced("pairs fallback ").has_value());
        break;
    }
    case Case::BurstCut: {
        // R1004 A1 (review a): twenty at once into a dead path, no stream. The window stays full after the hold, so
        // that is the second strike: the path falls back at about 500 ms. The first eight arrive once (the hold and
        // the fallback carry them through the hub); the streamed rest are lost, never duplicated.
        cut->store(true);
        const auto cut_at = std::chrono::steady_clock::now();
        unicast(0, 20, std::chrono::milliseconds(0));
        REQUIRE(WaitFor([&] { return logs[0].Traced("pairs fallback ").has_value(); }, std::chrono::seconds(3)));
        const auto ended = *logs[0].Traced("pairs fallback ");
        INFO("direct path ended after " << std::chrono::duration_cast<std::chrono::milliseconds>(ended - cut_at).count()
                                        << " ms");
        CHECK(ended - cut_at >= std::chrono::milliseconds(450));
        CHECK(ended - cut_at <= std::chrono::milliseconds(900));
        exactly_once(logs[1], 0, 8);
        std::size_t twice = 0;
        Arrived(NumbersIn(logs[1]), 0, 20, &twice);
        CHECK(twice == 0);
        CHECK(engines[0]->Count().fallbacks == 1);
        break;
    }
    case Case::Cut3s: {
        // A real 3 s cut during the match: the stream moves to the hub and the direct path ends at about 520 ms
        // (R1003 B5). Nobody gets a frame twice; one-to-one packets arrive once each; the creator gets the stream.
        start_match();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto cut_at = std::chrono::steady_clock::now();
        cut->store(true);
        unicast(0, 6, std::chrono::milliseconds(500)); // 3 s
        cut->store(false);
        exactly_once(logs[1], 0, 6);
        streaming = false;
        match.join();
        // Either end may see the stall first (the other then follows its FALLBACK without a line of its own).
        auto ended = logs[0].Traced("pairs fallback ");
        if (const auto other = logs[1].Traced("pairs fallback "); other && (!ended || *other < *ended)) {
            ended = other;
        }
        REQUIRE(ended.has_value());
        INFO("direct path ended after " << std::chrono::duration_cast<std::chrono::milliseconds>(*ended - cut_at).count()
                                        << " ms");
        CHECK(*ended - cut_at >= std::chrono::milliseconds(250));
        CHECK(*ended - cut_at <= std::chrono::milliseconds(900));
        std::size_t twice = 0;
        CHECK(Arrived(NumbersIn(logs[1]), 20000, 400, &twice) > 0);
        CHECK(twice == 0);
        twice = 0;
        CHECK(Arrived(NumbersIn(logs[0]), 40000, 400, &twice) > 0);
        CHECK(twice == 0);
        break;
    }
    case Case::Mixed: {
        constexpr std::uint16_t N = 12;
        broadcast(*guests[0], 0, N);
        exactly_once(logs[1], 0, N);     // its direct pair
        exactly_once(logs[2], 0, N);     // no direct pair: through the hub
        exactly_once(creator_log, 0, N); // the creator: through the hub
        CHECK(NumbersIn(logs[0]).empty()); // never back to the sender
        CHECK(streamed(0, 1) == N);
        CHECK(streamed(0, 2) == 0);
        const auto s0 = StreamOf(engines[0]->Count());
        CHECK(s0.sent == N);
        CHECK(s0.hub_copies == 2 * N);
        CHECK(s0.single == 0);
        const auto s1 = StreamOf(engines[1]->Count());
        CHECK(s1.received == N);
        CHECK(s1.missing == 0);
        CHECK(StreamOf(engines[2]->Count()).received == 0);
        for (const auto& engine : engines) {
            CHECK(engine->Count().refused == 0);
        }
        // The other end of the blocked pair: direct to 1, through the hub to 0 and the creator.
        broadcast(*guests[2], 100, N);
        exactly_once(logs[1], 100, N);
        exactly_once(logs[0], 100, N);
        exactly_once(creator_log, 100, N);
        CHECK(streamed(2, 1) == N);
        CHECK(streamed(2, 0) == 0);
        // The creator as sender is unchanged (C3): one room broadcast, once at every guest, no stream frame.
        const auto before = streamed(0, 1) + streamed(1, 0) + streamed(1, 2) + streamed(2, 1);
        broadcast(creator, 200, 4);
        for (std::size_t i = 0; i < 3; ++i) {
            exactly_once(logs[i], 200, 4);
        }
        CHECK(streamed(0, 1) + streamed(1, 0) + streamed(1, 2) + streamed(2, 1) == before);
        break;
    }
    case Case::Fallback: {
        // The pair 0-1 dies in the middle of the stream: copies sent into the cut are lost (never resent), the stall
        // takes the pair's existing fallback once, and every later copy goes through the hub. Nobody gets a frame
        // twice; the creator gets every one.
        broadcast(*guests[0], 0, 10);
        exactly_once(logs[1], 0, 10);
        CHECK(streamed(0, 1) == 10);
        cut->store(true);
        broadcast(*guests[0], 10, 40); // 640 ms: past the stall and its fallback
        REQUIRE(WaitFor([&] { return engines[0]->Count().fallbacks == 1; }, std::chrono::seconds(3)));
        broadcast(*guests[0], 50, 10);
        exactly_once(logs[1], 50, 10); // after the fallback, all of them, through the hub
        exactly_once(creator_log, 0, 60);
        std::size_t twice = 0;
        CHECK(Arrived(NumbersIn(logs[1]), 0, 60, &twice) >= 20);
        CHECK(twice == 0);
        const auto s0 = StreamOf(engines[0]->Count());
        CHECK(s0.stalls == 1);
        // Split while the pair was direct (one copy each to 1 and the creator); once no pair is direct the frame is
        // the one room broadcast again (C2).
        CHECK(s0.single >= 10);
        CHECK(s0.sent + s0.hub_copies == 2 * (60 - s0.single));
        CHECK(logs[0].Traced("fallback stream stall").has_value());
        break;
    }
    case Case::Oversize: {
        // The lane carries the addressed packet up to 1,016 bytes (21 of them header): 995 data bytes go direct,
        // 996 stay one room broadcast. Each arrives once everywhere.
        broadcast(*guests[0], 0, 1, 995 - 3);
        broadcast(*guests[0], 1, 1, 996 - 3);
        exactly_once(logs[1], 0, 2);
        exactly_once(creator_log, 0, 2);
        CHECK(streamed(0, 1) == 1);
        const auto s0 = StreamOf(engines[0]->Count());
        CHECK(s0.sent == 1);
        CHECK(s0.hub_copies == 1);
        CHECK(s0.single == 1);
        break;
    }
    }
}

#ifdef EDEN_P2P_MEMBER_ADMISSION
namespace {

/// A UDP port free on loopback just now (bound and closed again).
std::uint16_t FreeLoopbackPort(std::uint16_t first) {
    for (std::uint16_t port = first; port < first + 100; ++port) {
        ENetAddress address{};
        enet_address_set_host_ip(&address, "127.0.0.1");
        address.port = port;
        const ENetSocket socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
        if (socket == ENET_SOCKET_NULL) {
            continue;
        }
        const bool bound = enet_socket_bind(socket, &address) == 0;
        enet_socket_destroy(socket);
        if (bound) {
            return port;
        }
    }
    return 0;
}

void TraceInto(const std::shared_ptr<GuestLog>& log, const std::string& line) {
    std::lock_guard lock{log->mutex};
    log->traces.emplace_back(line, std::chrono::steady_clock::now());
}

/// 0.3.2 (CONTRACT-admission-through-member): a room by code whose members agreed member admission (bit 4), with the
/// creator's own pair engine attached. Guest 0 joins directly and becomes the carrier once nominated; a newcomer
/// joins with the room dropping everything from its tuple (test_drop_peer), so only the member can carry its join.
struct AdmissionRoom {
    NetworkScope network;
    LocalDht dht;
    std::shared_ptr<std::atomic<bool>> drop = std::make_shared<std::atomic<bool>>(false);
    /// Datagrams the room dropped to or from the newcomer's tuple (its direct attempts).
    std::shared_ptr<std::atomic<std::uint64_t>> dropped = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::uint16_t newcomer_port = 0;
    std::shared_ptr<GuestLog> hub_log = std::make_shared<GuestLog>();
    std::vector<std::shared_ptr<GuestLog>> logs;
    std::unique_ptr<Session> host;
    std::shared_ptr<CodeRoomHub> hub;
    Network::Room room;
    bool created = false;
    std::shared_ptr<Network::RoomMember> creator = std::make_shared<Network::RoomMember>();
    std::string code;
    /// The guests' standby legs, for a case that hands the room over (set before the joins; outlives the engines).
    std::unique_ptr<StandbyRig> standby;
    std::vector<std::unique_ptr<Session>> sessions;
    std::vector<std::shared_ptr<CodeRoomPairs>> engines;
    std::vector<std::shared_ptr<Network::RoomMember>> guests;
    std::vector<std::shared_ptr<AdmissionGuest>> tunnels;
    std::vector<std::shared_ptr<StepTimeline>> timelines;
    /// 0.3.2 volunteering: rooms and joins also offer outside admission (set before Open).
    bool outside = false;
    /// The room's own port (the creator's socket), for diagnostics.
    std::uint16_t room_port = 0;
    /// Set by Join when the session gave no answer within its 30 s (it may still hold the newcomer's port).
    bool join_timed_out = false;
    /// The pair wire (as the other hub cases with a proved guest pair): the carrier is end 0, the newcomer end 1, an
    /// optional third guest end 2, the creator end 3 at the room's own tuple. Only pair traffic travels on it; every
    /// EDRA datagram (the carried join's handshake and tunnel) stays on the real sockets, where the room drops the
    /// newcomer's tuple.
    static constexpr std::size_t CreatorEnd = 3;
    struct WireSlot {
        std::mutex mutex;
        std::shared_ptr<PairWire> wire;
        std::shared_ptr<PairWire> Get() {
            std::lock_guard lock{mutex};
            return wire;
        }
    };
    std::shared_ptr<WireSlot> slot = std::make_shared<WireSlot>();
    std::shared_ptr<std::map<std::uint16_t, Endpoint>> by_port = std::make_shared<std::map<std::uint16_t, Endpoint>>();
    std::shared_ptr<std::mutex> by_port_mutex = std::make_shared<std::mutex>();
    /// A case may set an end before Open (F3: the carrier's real loopback tuple, so a member lane reaches its socket).
    std::array<Endpoint, 3> guest_ends{Endpoint{0x0A4E0001u, 42001}, Endpoint{0x0A4E0002u, 42002},
                                             Endpoint{0x0A4E0003u, 42003}};
    /// Each joined guest's real room-socket port, by wire end (a carried newcomer's room peer is its carrier's).
    std::vector<std::uint16_t> real_ports;
    /// Pair datagrams on the wire between the creator's end and the newcomer's (either way).
    std::shared_ptr<std::atomic<std::uint64_t>> creator_newcomer = std::make_shared<std::atomic<std::uint64_t>>(0);
    /// R25: the newcomer and the third guest cannot reach each other on the wire (the newcomer reaches only its
    /// carrier, as in the rig's st-m4-green).
    std::shared_ptr<std::atomic<bool>> isolate_third = std::make_shared<std::atomic<bool>>(false);
    /// R25 (Ruling 1333): the newcomer reaches nobody on the wire, so all its game copies stay on the room
    /// connection in the tunnel (as in st-v4-trial).
    std::shared_ptr<std::atomic<bool>> isolate_newcomer = std::make_shared<std::atomic<bool>>(false);
    /// Every guest's in-room forwarding answers yes, as the product's callers always do (R1241). Set before joins.
    bool consenting = false;
    /// 0.3.4: the guests, for a case with more than one change of the host: after one, their pairs still use the wire.
    std::vector<std::shared_ptr<WireMember>> wired;

    SessionOptions Admitting() const {
        auto options = Offline(dht);
        options.member_admission = true;
        options.outside_admission = outside;
        options.test_without_creator_links = false; // a carrier needs a proved creator leg
        options.test_route_trace = true;            // the hub traces each route step whose inputs or result changed
        return options;
    }

    /// AttachCodeRoomPairs (hooks, departure, tunnel), except that the engine's pair datagrams go on the wire as end
    /// `end`; EDRA datagrams (a carrier's forwarding, the carried join) keep the member's real socket.
    static void AttachSplit(const std::shared_ptr<Network::RoomMember>& member,
                            const std::shared_ptr<CodeRoomPairs>& pairs, const Endpoint& room,
                            const std::shared_ptr<PairWire>& wire, std::size_t end, StandbyRig* standby = nullptr) {
        auto sink = MemberSink(member);
        if (standby != nullptr) {
            sink.standby = standby->Factory(end); // a planned hand-over's legs, on the rig's own sockets
        }
        sink.datagram = [real = sink.datagram, weak = std::weak_ptr<PairWire>{wire},
                         end](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed,
                              std::function<bool()> allow) {
            if (IsKind(bytes, "EDRA\x01")) {
                real(to, std::move(bytes), std::move(failed), std::move(allow));
                return;
            }
            if (allow && !allow()) {
                return;
            }
            if (auto w = weak.lock()) {
                w->Send(end, to, std::move(bytes), std::move(failed));
            }
        };
        // Kept, as RoutingRoom's wire does: the engine samples its routes (report v2) only with datagram_sent
        // (pair_engine.cpp RouteSampling); the timing note starts where the wire accepts the datagram.
        sink.datagram_sent = [real = sink.datagram_sent, weak = std::weak_ptr<PairWire>{wire},
                              end](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()> failed,
                                   std::function<bool()> allow, std::function<void()> sent) {
            if (IsKind(bytes, "EDRA\x01")) {
                real(to, std::move(bytes), std::move(failed), std::move(allow), std::move(sent));
                return;
            }
            if (allow && !allow()) {
                return;
            }
            if (auto w = weak.lock()) {
                w->Send(end, to, std::move(bytes), std::move(failed));
            }
            if (sent) {
                sent();
            }
        };
        pairs->Bind(std::move(sink));
        member->SetNextCodeRoomHooks(
            [pairs](std::uint8_t type, std::span<const std::uint8_t> body) { pairs->OnFrame(type, body); },
            [pairs](std::span<const std::uint8_t> message) { return pairs->Route(message); }, pairs.get());
        member->SetNextCodeRoomDeparture({[pairs] { return pairs->BeginDeparture(); },
                                          [pairs] { return pairs->DepartureVoted(); }});
        auto hook = pairs->MakeIntercept(room);
        wire->Install(end, hook);              // pair traffic from the wire
        member->SetRawIntercept(std::move(hook)); // EDRA and anything else on the real socket
        if (auto tunnel = pairs->Tunnel()) {
            member->SetNextAdmissionTunnel(std::move(tunnel));
        }
    }

    void Open() {
        REQUIRE(network.ok);
        REQUIRE(!dht.address.empty());
        // R15: every case process ran this probe from 48300 and released the port before its newcomer bound it, so two
        // cases running side by side could pick the same port and the later Join failed with "Could not open a UDP
        // socket" (Windows hub pass of 7cad200b93: the two cases that failed only beside others). A random start per
        // process makes that collision unlikely; the case's own logic is unchanged.
        newcomer_port = FreeLoopbackPort(static_cast<std::uint16_t>(20000 + std::random_device{}() % 40000));
        REQUIRE(newcomer_port != 0);
        auto options = Admitting();
        options.trace = [log = hub_log](const std::string& line) { TraceInto(log, line); };
        options.test_drop_peer = [drop = drop, dropped = dropped, port = newcomer_port,
                                  log = hub_log](const Endpoint& peer) {
            const bool hit = drop->load() && peer.port == port;
            if (hit) {
                // Traced with its time, so the case's dump shows what was sending to or from the newcomer then.
                TraceInto(log, "test: dropped at the room's tuple, peer " + DottedIp(peer.ip) + ":" +
                                   std::to_string(peer.port) + " count=" + std::to_string(dropped->fetch_add(1) + 1));
            }
            return hit;
        };
        // The guests' tuples as the hub sees them become their wire ends (the creator's pair and the guests' own).
        options.test_pair_candidate = [by_port = by_port, by_port_mutex = by_port_mutex](const Endpoint& seen) {
            std::lock_guard lock{*by_port_mutex};
            const auto it = by_port->find(seen.port);
            return it == by_port->end() ? Endpoint{} : it->second;
        };
        // The creator's own pair datagrams travel on the wire as its end (test builds only).
        options.test_creator_datagram = [slot = slot](const Endpoint& to, std::vector<std::uint8_t> bytes) {
            if (auto wire = slot->Get()) {
                wire->Send(CreatorEnd, to, std::move(bytes), nullptr);
            }
        };
        Outcome done;
        host = Session::Host(options, nullptr, done.Fn());
        REQUIRE(done.future.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
        auto [opened, failure] = done.future.get();
        REQUIRE(failure == Failure::None);
        REQUIRE(opened.has_value());
        hub = opened->hub;
        REQUIRE(hub != nullptr);
        room_port = opened->local_port;
        {
            auto wire = std::make_shared<PairWire>(
                std::vector<Endpoint>{guest_ends[0], guest_ends[1], guest_ends[2],
                                      Endpoint{0x7F000001u, opened->local_port}});
            Network::RawIntercept to_creator;
            to_creator.context = hub;
            to_creator.on_datagram = [](void* ctx, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                                        std::size_t size, const std::uint8_t**, std::size_t*) noexcept {
                static_cast<CodeRoomHub*>(ctx)->CreatorDatagram(Endpoint{ip, port},
                                                                std::span<const std::uint8_t>{data, size});
                return true;
            };
            to_creator.on_idle = [](void*) noexcept {};
            wire->Install(CreatorEnd, std::move(to_creator));
            // R1284 1 on the wire too: pair traffic between the creator's end and the newcomer's is counted.
            wire->SetPolicy([count = creator_newcomer, isolate = isolate_third, alone = isolate_newcomer](
                                std::size_t from, std::size_t to, std::span<const std::uint8_t>) {
                if ((from == CreatorEnd && to == 1) || (from == 1 && to == CreatorEnd)) {
                    count->fetch_add(1);
                }
                if (isolate->load() && ((from == 1 && to == 2) || (from == 2 && to == 1))) {
                    return PairWire::Verdict{PairWire::Fate::Drop};
                }
                if (alone->load() && (from == 1 || to == 1)) {
                    return PairWire::Verdict{PairWire::Fate::Drop};
                }
                return PairWire::Verdict{};
            });
            std::lock_guard lock{slot->mutex};
            slot->wire = std::move(wire);
        }
        REQUIRE(room.SetCodeRoomGate(hub));
        REQUIRE(room.SetAllowedPeers({{"127.0.0.1", 0}}));
        room.SetRawIntercept(hub->MakeIntercept());
        REQUIRE(room.Create("Room by code", "", "", opened->local_port, opened->room_password, opened->capacity,
                            "Host", {}, {}, std::move(opened->socket)));
        created = true;
        AttachCreatorPairs(creator, hub);
        const auto shared_hub = hub;
        creator->Join("Host", "127.0.0.1", opened->local_port, 0, Network::NoPreferredIP, opened->room_password, "",
                      {}, [shared_hub](std::uint16_t port) { return shared_hub->BindCreator(port); });
        REQUIRE(WaitFor([&] { return Admitted(*creator); }, std::chrono::seconds(5)));
        REQUIRE(WaitFor([&] { return hub->Display().HasCode(); }, std::chrono::seconds(20)));
        code = hub->Display().code;
    }

    /// Datagrams the room dropped at the newcomer's tuple that are not the room core's join handshake (EDP3): R1284 1
    /// forbids the creator pair's probes there, not the rendezvous itself. From the hub's fixture trace lines.
    std::size_t NonHandshakeDrops() {
        std::lock_guard lock{hub_log->mutex};
        return static_cast<std::size_t>(std::count_if(hub_log->traces.begin(), hub_log->traces.end(), [](const auto& t) {
            return t.first.find("test drop: ") != std::string::npos && t.first.find(" EDP3") == std::string::npos;
        }));
    }

    /// Every log on one timeline: "+<ms> <who> <line>", ms from the first line traced anywhere.
    std::string Dump() {
        std::vector<std::tuple<std::chrono::steady_clock::time_point, std::string, std::string>> all;
        const auto take = [&](const std::shared_ptr<GuestLog>& log, const std::string& who) {
            std::lock_guard lock{log->mutex};
            for (const auto& [text, at] : log->traces) {
                all.emplace_back(at, who, text);
            }
        };
        take(hub_log, "hub");
        for (std::size_t i = 0; i < logs.size(); ++i) {
            take(logs[i], "guest" + std::to_string(i));
        }
        std::stable_sort(all.begin(), all.end(),
                         [](const auto& a, const auto& b) { return std::get<0>(a) < std::get<0>(b); });
        std::string text;
        const auto start = all.empty() ? std::chrono::steady_clock::time_point{} : std::get<0>(all.front());
        for (const auto& [at, who, line] : all) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(at - start).count();
            text += "+" + std::to_string(ms) + " " + who + " " + line + "\n";
        }
        return text;
    }

    /// Joins one guest; `rebind` may replace its engine's sink after AttachCodeRoomPairs (a test's own control).
    /// Returns false (with the reason in `failure`) when the join itself fails.
    bool Join(SessionOptions options, Failure& failure,
              const std::function<void(const std::shared_ptr<Network::RoomMember>&,
                                       const std::shared_ptr<CodeRoomPairs>&)>& rebind = {}) {
        auto log = std::make_shared<GuestLog>();
        logs.push_back(log);
        options.trace = [log](const std::string& line) { TraceInto(log, line); };
        Outcome done;
        join_timed_out = false;
        sessions.push_back(Session::Join(code, std::move(options), nullptr, done.Fn()));
        if (done.future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
            join_timed_out = true;
            failure = Failure::SocketError;
            return false;
        }
        auto [joined, result] = done.future.get();
        failure = result;
        if (result != Failure::None || !joined.has_value()) {
            return false;
        }
        const auto end = guests.size(); // the carrier is end 0, the newcomer end 1
        REQUIRE(end < guest_ends.size());
        {
            std::lock_guard lock{*by_port_mutex};
            (*by_port)[joined->local_port] = guest_ends[end];
        }
        auto guest = std::make_shared<WireMember>();
        if (standby) {
            guest->wire = slot->Get().get(); // the slot keeps it for the whole case
            guest->rig = standby.get();
            guest->end = end;
        }
        wired.push_back(guest);
        guest->SetCodeRoomProver(joined->prover);
        // R25: in the product a carrier's tunnel and its pair traffic share one socket, so a carried guest's room
        // peer (its carrier's tuple) is also where that member's probes and pair frames come from. Here the pair
        // traffic travels on the wire: the engine gets the carrier's wire end as its room peer, so the two coincide
        // as they do in the product (the tunnel itself keeps the real tuple).
        Endpoint pair_room = joined->peer;
        for (std::size_t i = 0; i < real_ports.size(); ++i) {
            if (joined->admission != nullptr && joined->peer.port == real_ports[i]) {
                pair_room = guest_ends[i];
            }
        }
        real_ports.push_back(joined->local_port);
        AttachSplit(guest, joined->pairs, pair_room, slot->Get(), end, standby.get());
        if (rebind) {
            rebind(guest, joined->pairs);
        }
        if (consenting) {
            joined->pairs->SetRelayConsentSource([] { return true; }); // as yuzu/multiplayer/p2p_room.cpp
        }
        guest->Join("Guest", DottedIp(joined->peer.ip).c_str(), joined->peer.port, joined->local_port,
                    Network::NoPreferredIP, "", "", std::move(joined->socket));
        engines.push_back(joined->pairs);
        guests.push_back(guest);
        tunnels.push_back(joined->admission);
        timelines.push_back(joined->timeline);
        return WaitFor([&] { return Admitted(*guest); }, std::chrono::seconds(10));
    }

    /// Guest 0 joins directly and is nominated (its carrier role applied).
    void JoinCarrier(const std::function<void(const std::shared_ptr<Network::RoomMember>&,
                                              const std::shared_ptr<CodeRoomPairs>&)>& rebind = {}) {
        Failure failure = Failure::None;
        INFO(Dump());
        REQUIRE(Join(Admitting(), failure, rebind));
        CHECK((tunnels[0] == nullptr || !tunnels[0]->Carried())); // a direct guest: no tunnel (F3: a plain path)
        REQUIRE(WaitFor([&] { return hub->MemberAdmission().nominations >= 1; }, std::chrono::seconds(20)));
        REQUIRE(WaitFor([&] { return engines[0]->Count().carrier_controls >= 1; }, std::chrono::seconds(10)));
    }

    /// The newcomer, which only the carrier can reach. True when its join went through.
    bool JoinNewcomer(Failure& failure) {
        drop->store(true);
        auto options = Admitting();
        options.local_port = newcomer_port;
        return Join(options, failure);
    }

    /// One newcomer Join, in ms after the case's `since`.
    struct Attempt {
        long long start_ms = 0;
        long long end_ms = 0;
        Failure failure = Failure::None;
        bool joined = false;
    };

    /// Ruling 1308 D: the newcomer as a player: a Join that fails is tried again (the same tuple, a new product Join
    /// with its own unchanged 12 s window) until one goes through or `last_start` after `since` has passed. Only a
    /// Join the session itself failed is repeated; a Join that timed out (its session may still hold the port) or one
    /// whose room attach failed after the Join ends the attempts. True when one went through.
    bool JoinNewcomerRetrying(Failure& failure, std::chrono::steady_clock::time_point since,
                              std::chrono::seconds last_start, std::vector<Attempt>& attempts) {
        const auto ms = [since] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since)
                .count();
        };
        while (true) {
            Attempt attempt;
            attempt.start_ms = ms();
            const auto seated = guests.size();
            attempt.joined = JoinNewcomer(failure);
            attempt.end_ms = ms();
            attempt.failure = failure;
            attempts.push_back(attempt);
            if (attempt.joined || join_timed_out || guests.size() != seated || failure == Failure::None) {
                return attempt.joined;
            }
            std::this_thread::sleep_for(std::chrono::seconds(1)); // the player reads the message, then joins again
            if (std::chrono::steady_clock::now() - since >= last_start) {
                return false;
            }
        }
    }

    /// The first hub trace line containing `text`, in ms after `since`; -1 when there is none.
    long long FirstHubTraceMs(const std::string& text, std::chrono::steady_clock::time_point since) {
        std::lock_guard lock{hub_log->mutex};
        for (const auto& [line, at] : hub_log->traces) {
            if (line.find(text) != std::string::npos) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(at - since).count();
            }
        }
        return -1;
    }

    /// Room messages from the creator to guest `i` and back: true when all arrived, once each and in order.
    bool Exchange(std::size_t i, std::uint8_t count, std::size_t pad = 0) {
        std::mutex mutex;
        std::vector<std::vector<std::uint8_t>> at_guest;
        std::vector<std::vector<std::uint8_t>> at_creator;
        const auto guest_handle = guests[i]->BindOnProxyPacketReceived([&](const Network::ProxyPacket& packet) {
            std::lock_guard lock{mutex};
            at_guest.push_back(packet.data);
        });
        const auto creator_handle = creator->BindOnProxyPacketReceived([&](const Network::ProxyPacket& packet) {
            std::lock_guard lock{mutex};
            at_creator.push_back(packet.data);
        });
        Network::ProxyPacket down{};
        down.local_endpoint = {Network::Domain::INET, creator->GetFakeIpAddress(), 7000};
        down.remote_endpoint = {Network::Domain::INET, guests[i]->GetFakeIpAddress(), 7001};
        down.protocol = Network::Protocol::UDP;
        Network::ProxyPacket up = down;
        up.local_endpoint = down.remote_endpoint;
        up.remote_endpoint = down.local_endpoint;
        std::vector<std::vector<std::uint8_t>> sent_down;
        std::vector<std::vector<std::uint8_t>> sent_up;
        for (std::uint8_t k = 0; k < count; ++k) {
            down.data.assign(2 + pad, 0x5A);
            down.data[0] = k;
            down.data[1] = 0xC0;
            sent_down.push_back(down.data);
            creator->SendProxyPacket(down);
            up.data.assign(2 + pad, 0xA5);
            up.data[0] = k;
            up.data[1] = 0x0C;
            sent_up.push_back(up.data);
            guests[i]->SendProxyPacket(up);
        }
        const bool arrived = WaitFor(
            [&] {
                std::lock_guard lock{mutex};
                return at_guest.size() >= count && at_creator.size() >= count;
            },
            std::chrono::seconds(10));
        guests[i]->Unbind(guest_handle);
        creator->Unbind(creator_handle);
        std::lock_guard lock{mutex};
        return arrived && at_guest == sent_down && at_creator == sent_up;
    }

    ~AdmissionRoom() {
        for (auto& guest : guests) {
            guest->Leave();
        }
        creator->Leave();
        if (created) {
            room.Destroy();
        }
        std::shared_ptr<PairWire> wire;
        {
            std::lock_guard lock{slot->mutex};
            wire = std::move(slot->wire); // nothing new goes on it; its pump ends with the last holder
        }
    }
};

} // namespace

// The carried join itself: one carried seat, the room connection in the member's tunnel, room messages both ways,
// and the member keeps its own seat. Red until the guest, creator, carrier and routing parts are all in.
TEST_CASE("Admission: a joiner that reaches only one member joins through it (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    const bool joined = r.JoinNewcomer(failure);
    // Every place a creator reply can be lost on its way down, in path order: the creator's core and submit, the
    // carrier's control switch (an unknown kind), the carrier's core, and its socket queue toward the joiner.
    const auto carrier = r.engines[0]->Count();
    const auto hub = r.hub->MemberAdmission();
    INFO("failure " << Describe(failure) << "\ncarrier datagrams=" << carrier.carrier_datagrams
                    << " refused=" << carrier.carrier_datagrams_refused << " flights=" << carrier.carrier_flights
                    << " refused=" << carrier.carrier_flights_refused << "\nhub flights=" << hub.flights
                    << " refused=" << hub.flights_refused << " submitted=" << hub.submitted
                    << " submit_refused=" << hub.submit_refused << "\ncarrier controls=" << carrier.carrier_controls
                    << " refused=" << carrier.carrier_controls_refused << " replies=" << carrier.carrier_replies
                    << " unknown=" << carrier.control_unknown << " last_unknown_kind=" << carrier.control_unknown_kind
                    << " udp_sent=" << carrier.carrier_udp_sent
                    << " udp_refused=" << carrier.carrier_udp_refused << "\n"
                    << r.Dump());
    REQUIRE(joined);
    REQUIRE(r.tunnels[1] != nullptr); // its room connection runs in the member's tunnel
    CHECK(r.hub->MemberAdmission().carried_committed == 1);
    CHECK(carrier.carrier_flights >= 1);
    CHECK(carrier.carrier_flights_refused == 0);
    CHECK(carrier.carrier_replies >= 1); // the creator's replies went down (EDMI 23 at the carrier)
    CHECK(carrier.control_unknown == 0);
    REQUIRE(WaitFor([&] { return r.creator->GetMemberCount() == 3; }, std::chrono::seconds(5)));
    CHECK(r.Exchange(1, 10));
    const auto tunnel = r.tunnels[1]->Count();
    CHECK(tunnel.attached == 1);
    CHECK(tunnel.sealed > 0);
    CHECK(tunnel.opened > 0);
    CHECK(r.hub->MemberAdmission().sealed > 0);
    CHECK(r.hub->MemberAdmission().opened > 0);
    CHECK(Admitted(*r.guests[0])); // the member kept its own seat
}

// R1311 A (rig self test st-m4-green): the joiner comes well after the member was nominated, as in a room that has
// been open a while; it must still find the member's record and join through it.
TEST_CASE("Admission: a joiner that comes seconds after the member's nomination still joins through it (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    std::this_thread::sleep_for(std::chrono::seconds(8)); // the rig's newcomer started about 5 s after all joined
    Failure failure = Failure::None;
    const bool joined = r.JoinNewcomer(failure);
    const auto carrier = r.engines[0]->Count();
    INFO("failure " << Describe(failure) << "\ncarrier datagrams=" << carrier.carrier_datagrams
                    << " refused=" << carrier.carrier_datagrams_refused << " flights=" << carrier.carrier_flights
                    << " controls=" << carrier.carrier_controls << " ticks=" << carrier.carrier_ticks << "\n"
                    << r.Dump());
    REQUIRE(joined);
    CHECK(r.hub->MemberAdmission().carried_committed == 1);
    CHECK(carrier.carrier_flights >= 1);
}

// R1311 A: the rig's options (r971_mesh_032: OfferCodeRoomAdmission on every member), so outside admission is on as
// in every product room by code, and no volunteer exists. The newcomer must still join through the member.
TEST_CASE("Admission: with outside admission on and no volunteer, a joiner still joins through the member (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    const int late_s = GENERATE(0, 8);
    CAPTURE(late_s);
    AdmissionRoom r;
    r.outside = true;
    r.Open();
    r.JoinCarrier();
    std::this_thread::sleep_for(std::chrono::seconds(late_s));
    Failure failure = Failure::None;
    const bool joined = r.JoinNewcomer(failure);
    const auto carrier = r.engines[0]->Count();
    INFO("failure " << Describe(failure) << "\ncarrier datagrams=" << carrier.carrier_datagrams
                    << " refused=" << carrier.carrier_datagrams_refused << " flights=" << carrier.carrier_flights
                    << " controls=" << carrier.carrier_controls << " ticks=" << carrier.carrier_ticks << "\n"
                    << r.Dump());
    REQUIRE(joined);
    CHECK(r.hub->MemberAdmission().carried_committed == 1);
    CHECK(carrier.carrier_flights >= 1);
}

// The tunnel's sizes: a room message of 4,000 B crosses it in ENet fragments both ways (every ENet datagram at
// most 1,024 B); the endpoint seals exactly 1,024 B and refuses 1,025 B before copying anything.
TEST_CASE("Admission: the tunnel carries 1,024 B datagrams, fragments larger messages and refuses 1,025 B (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    INFO(r.Dump());
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    CHECK(r.Exchange(1, 4, 4000)); // fragmented by ENet inside the tunnel, reassembled whole
    const ENetSocket socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    REQUIRE(socket != ENET_SOCKET_NULL);
    std::vector<std::uint8_t> datagram(1024, 0x11);
    const auto before = r.tunnels[1]->Count();
    CHECK(r.tunnels[1]->Send(static_cast<std::uintptr_t>(socket), datagram.data(), datagram.size()) ==
          static_cast<int>(datagram.size()));
    datagram.push_back(0x11); // 1,025 B
    CHECK(r.tunnels[1]->Send(static_cast<std::uintptr_t>(socket), datagram.data(), datagram.size()) == 0);
    const auto after = r.tunnels[1]->Count();
    CHECK(after.sealed == before.sealed + 1);
    CHECK(after.seal_refused == before.seal_refused + 1);
    enet_socket_destroy(socket);
    // An ordinary member keeps ENet's own 1,392 B: its room connection never went through a tunnel.
    CHECK((r.tunnels[0] == nullptr || !r.tunnels[0]->Carried())); // a direct guest: not carried (F3: a plain path)
}

// A carrier whose control queue refuses the joiner's handshake flight (EDMI 23): that carried join fails with no
// seat committed, while the carrier stays seated and its control carries fresh ordered frames afterwards.
TEST_CASE("Admission: a refused flight on the carrier's control fails that join and keeps the carrier seated (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    auto refuse = std::make_shared<std::atomic<bool>>(false);
    auto refused = std::make_shared<std::atomic<std::uint32_t>>(0);
    r.JoinCarrier([refuse, refused](const std::shared_ptr<Network::RoomMember>& member,
                                    const std::shared_ptr<CodeRoomPairs>& pairs) {
        auto sink = MemberSink(member);
        sink.control = [weak = std::weak_ptr<Network::RoomMember>{member}, refuse,
                        refused](std::span<const std::uint8_t> frame) {
            if (refuse->load() && frame.size() > 5 && frame[5] == 23 /* EDMI kind 23, a carried handshake flight */) {
                refused->fetch_add(1);
                return false; // the control queue takes no carried flight
            }
            auto m = weak.lock();
            return m && m->SendCodeRoomControl(frame);
        };
        pairs->Bind(std::move(sink));
    });
    refuse->store(true);
    Failure failure = Failure::None;
    CHECK_FALSE(r.JoinNewcomer(failure));
    INFO("failure " << Describe(failure) << "\n" << r.Dump());
    CHECK(refused->load() >= 1);
    CHECK(r.engines[0]->Count().carrier_flights_refused >= 1);
    CHECK(r.hub->MemberAdmission().carried_committed == 0);
    CHECK(Admitted(*r.guests[0]));                                             // still seated
    CHECK(r.hub->Seats().members == 2);                                        // the creator and the carrier
    const auto voter_keys = r.hub->VoterKeys();
    refuse->store(false);
    CHECK(r.Exchange(0, 5)); // fresh ordered traffic between the carrier and the creator
    CHECK(r.hub->VoterKeys() == voter_keys);
}

// R1258 C5: the carrier leaves; the carried guest's route ends at once on both hops, its room connection ends as a
// lost connection does, and its seat is freed by the existing disconnect rule.
TEST_CASE("Admission: the carrier leaving ends the carried guest's room connection and frees its seat (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    INFO(r.Dump());
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(WaitFor([&] { return r.hub->Seats().members == 3; }, std::chrono::seconds(5)));
    r.guests[0]->Leave();
    CHECK(WaitFor([&] { return !r.guests[1]->IsConnected(); }, std::chrono::seconds(40)));
    CHECK(WaitFor([&] { return r.hub->Seats().members == 1; }, std::chrono::seconds(40)));
    CHECK(Admitted(*r.creator));
}

// R1271 C: when the carried guest leaves, the creator seals the roster without its seat before the next
// admission_service, so the route Close reaches the carrier (EDMI 24 applied there) and its place is free again.
TEST_CASE("Admission: a carried guest's departure is on the roster before its route Close reaches the carrier (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    INFO(r.Dump());
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(WaitFor([&] { return r.hub->Seats().members == 3; }, std::chrono::seconds(5)));
    const auto controls = r.engines[0]->Count().carrier_controls;
    // Counted from here: a creator reply to a repeated joiner flight can arrive after the carrier's visit moved on
    // during the join; the core refuses that one, and it is no part of the Close.
    const auto refused = r.engines[0]->Count().carrier_controls_refused;
    r.guests[1]->Leave();
    REQUIRE(WaitFor([&] { return r.hub->Seats().members == 2; }, std::chrono::seconds(10)));
    // The route Close (EDMI 24) comes after the roster that dropped the seat, and the carrier applies it.
    CHECK(WaitFor([&] { return r.engines[0]->Count().carrier_controls > controls; }, std::chrono::seconds(10)));
    CHECK(r.engines[0]->Count().carrier_controls_refused == refused);
    CHECK(Admitted(*r.guests[0]));
}

// Ruling 1260 A: the carried guest's creator pair has no direct leg; it starts on the room tunnel and the routing
// selector gives it a member route on connectivity (here through the carrier, whose legs to both are proved).
TEST_CASE("Admission: the carried guest's blocked creator pair takes a member route (0.3.2)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    // Ruling 1303: while the pair waits for its member route, the creator and the carried guest play through the
    // tunnel: room messages both ways arrive whole and in order, and the tunnel and the hub seal and open more.
    {
        const auto tunnel_before = r.tunnels[1]->Count();
        const auto hub_before = r.hub->MemberAdmission();
        CHECK(r.hub->Relay().allocations == 0); // no member route yet
        CHECK(r.Exchange(1, 10));
        CHECK(r.tunnels[1]->Count().sealed > tunnel_before.sealed);
        CHECK(r.tunnels[1]->Count().opened > tunnel_before.opened);
        CHECK(r.hub->MemberAdmission().sealed > hub_before.sealed);
        CHECK(r.hub->MemberAdmission().opened > hub_before.opened);
    }
    // Gameplay both ways so the members report their legs.
    std::atomic<bool> stop{false};
    std::thread game([&] {
        Network::ProxyPacket packet{};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        std::uint16_t n = 0;
        while (!stop) {
            for (auto* member : {r.creator.get(), r.guests[0].get(), r.guests[1].get()}) {
                packet.local_endpoint = {Network::Domain::INET, member->GetFakeIpAddress(), 7000};
                auto all = member->GetFakeIpAddress();
                all[3] = 255;
                packet.remote_endpoint = {Network::Domain::INET, all, 7000};
                packet.data = {static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n)};
                member->SendProxyPacket(packet);
            }
            ++n;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    });
    // Ruling 1342 3 (was Ruling 1303's 80 s): the first collection opens one pass after the commit, usually before the
    // guests' pair is proved. The collection opens again as soon as that pair goes direct (its accept on the hub),
    // not a steady window (60 s) later, so the grant follows within seconds. Meanwhile the pair plays through the
    // tunnel (checked above).
    const auto committed = std::chrono::steady_clock::now();
    const bool routed = WaitFor([&] { return r.hub->Relay().allocations >= 1; }, std::chrono::seconds(20));
    INFO("grant after " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                committed).count() << " ms");
    const bool proved = routed && WaitFor([&] { return r.engines[1]->Count().relay_proved >= 1; },
                                          std::chrono::seconds(15));
    stop = true;
    game.join();
    // Taken at the end: the whole join and the 45 s of routing, with the hub's route-step trace.
    const auto relay = r.hub->Relay();
    const auto carrier = r.engines[0]->Count();
    const auto carried = r.engines[1]->Count();
    INFO("hub reports=" << relay.reports << " refused=" << relay.reports_refused << " asked=" << relay.asked
                        << " consents_sent=" << relay.consents_sent << " allocations=" << relay.allocations
                        << "\ncarrier route_reports=" << carrier.route_reports << " consents=" << carrier.relay_consents
                        << "\ncarried route_reports=" << carried.route_reports << " consents=" << carried.relay_consents
                        << "\n" << r.Dump());
    CHECK(routed);
    CHECK(proved);
    CHECK(r.engines[0]->Count().forward_grants >= 1); // the carrier carries it
}
// R25 (rig st-m4-green, proof-af13b46): a carried guest plays with everybody. It reaches only its carrier, which is
// also its direct peer on the same tuple as the tunnel; a third guest it cannot reach. Its pair with the carrier goes
// direct on that tuple, its pairs with the third guest and with the creator take member routes through the carrier,
// and then 30 s of gameplay both ways at about 60 broadcasts per second per player arrive on all three of its pairs.
TEST_CASE("Admission: a carried guest plays 30 s with its carrier, a third guest and the creator (0.3.2, R25)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    r.isolate_third->store(true);
    {
        Failure third = Failure::None;
        INFO(r.Dump());
        REQUIRE(r.Join(r.Admitting(), third)); // directly: the room drops only the newcomer's tuple
    }
    REQUIRE((r.tunnels[2] == nullptr || !r.tunnels[2]->Carried())); // a direct guest: not carried (F3: a plain path)
    REQUIRE(WaitFor([&] { return r.creator->GetMemberCount() == 4; }, std::chrono::seconds(5)));

    // Players: 0 carrier, 1 carried newcomer, 2 third guest, 3 creator. Each broadcasts {sender, seq} every 16 ms.
    const std::array<Network::RoomMember*, 4> players{r.guests[0].get(), r.guests[1].get(), r.guests[2].get(),
                                                      r.creator.get()};
    std::mutex mutex;
    std::array<std::array<std::uint64_t, 4>, 4> received{}; // [receiver][sender], while `measuring`
    std::array<std::uint64_t, 4> sent{};                    // per sender, while `measuring`
    std::atomic<bool> measuring{false};
    std::vector<Network::RoomMember::CallbackHandle<Network::ProxyPacket>> handles;
    for (std::size_t to = 0; to < players.size(); ++to) {
        handles.push_back(players[to]->BindOnProxyPacketReceived([&, to](const Network::ProxyPacket& packet) {
            if (packet.data.size() == 3 && packet.data[0] < 4 && measuring.load()) {
                std::lock_guard lock{mutex};
                ++received[to][packet.data[0]];
            }
        }));
    }
    std::atomic<bool> stop{false};
    std::thread game([&] {
        Network::ProxyPacket packet{};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        std::uint16_t n = 0;
        while (!stop) {
            const bool counted = measuring.load();
            for (std::size_t from = 0; from < players.size(); ++from) {
                auto* member = players[from];
                packet.local_endpoint = {Network::Domain::INET, member->GetFakeIpAddress(), 7000};
                auto all = member->GetFakeIpAddress();
                all[3] = 255;
                packet.remote_endpoint = {Network::Domain::INET, all, 7000};
                packet.data = {static_cast<std::uint8_t>(from), static_cast<std::uint8_t>(n >> 8),
                               static_cast<std::uint8_t>(n)};
                member->SendProxyPacket(packet);
                if (counted) {
                    std::lock_guard lock{mutex};
                    ++sent[from];
                }
                // R1334 B3: as the rig's profile, one-to-one messages too (4/s per pair): only a pair's own data
                // frames on the hub let the hub see a pair without a path (hub.cpp RelayObserved). Not counted.
                if (n % 15 == 0) {
                    Network::ProxyPacket one = packet;
                    one.broadcast = false;
                    one.data = {0xEE, static_cast<std::uint8_t>(from)};
                    for (std::size_t to = 0; to < players.size(); ++to) {
                        if (to != from) {
                            one.remote_endpoint = {Network::Domain::INET, players[to]->GetFakeIpAddress(), 7000};
                            member->SendProxyPacket(one);
                        }
                    }
                }
            }
            ++n;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    });
    // The carrier is the newcomer's direct peer: their pair proves on the carrier's tuple (R25 G1: it never did).
    const bool direct = WaitFor([&] { return r.engines[1]->Count().direct >= 1; }, std::chrono::seconds(20));
    // Member routes through the carrier for the newcomer's two pathless pairs (third guest, creator). The bound is
    // the R1303 one (a too-early first collection, then the steady window, a collection and a grant).
    const bool routed = WaitFor([&] { return r.hub->Relay().allocations >= 2; }, std::chrono::seconds(90));
    const bool proved = routed && WaitFor([&] { return r.engines[1]->Count().relay_proved >= 2; },
                                          std::chrono::seconds(15));
    std::this_thread::sleep_for(std::chrono::seconds(2)); // routes in use before the window opens
    const auto before = r.engines[1]->Count();
    measuring = true;
    std::this_thread::sleep_for(std::chrono::seconds(30));
    measuring = false;
    std::this_thread::sleep_for(std::chrono::seconds(1)); // the last copies of the window land
    const auto after = r.engines[1]->Count();
    stop = true;
    game.join();
    for (std::size_t to = 0; to < players.size(); ++to) {
        players[to]->Unbind(handles[to]);
    }
    const auto relay = r.hub->Relay();
    const auto carrier = r.engines[0]->Count();
    const auto creator_pairs = r.hub->CreatorEngine();
    const auto up = r.tunnels[1]->Count();
    const auto down = r.hub->MemberAdmission();
    std::lock_guard lock{mutex};
    std::string matrix;
    for (std::size_t to = 0; to < 4; ++to) {
        for (std::size_t from = 0; from < 4; ++from) {
            if (to != from) {
                matrix += std::to_string(from) + ">" + std::to_string(to) + "=" + std::to_string(received[to][from]) +
                          "/" + std::to_string(sent[from]) + " ";
            }
        }
    }
    INFO("delivered (sender>receiver=got/sent) " << matrix << "\nnewcomer direct=" << after.direct
                                                 << " relay_routes=" << after.relay_routes
                                                 << " relay_proved=" << after.relay_proved
                                                 << " route_reports=" << after.route_reports
                                                 << " sent_hub(window)=" << (after.sent_hub - before.sent_hub)
                                                 << " fallbacks(window)=" << (after.fallbacks - before.fallbacks)
                                                 << "\nhub reports=" << relay.reports << " asked=" << relay.asked
                                                 << " allocations=" << relay.allocations << "\ncarrier forwarded="
                                                 << carrier.forwarded << " forward_stream=" << carrier.forward_stream
                                                 << " stream_budget_dropped=" << carrier.forward_stream_budget_dropped
                                                 << " stream_send_dropped=" << carrier.forward_stream_send_dropped
                                                 << " forward_refused=" << carrier.forward_refused
                                                 << " forward_window_full=" << carrier.forward_window_full
                                                 << "\ncarrier room stream (dir0/dir1): in=" << carrier.room_stream_in[0]
                                                 << "/" << carrier.room_stream_in[1]
                                                 << " forwarded=" << carrier.room_stream_forwarded[0] << "/"
                                                 << carrier.room_stream_forwarded[1]
                                                 << " share_refused=" << carrier.room_stream_share_refused[0] << "/"
                                                 << carrier.room_stream_share_refused[1]
                                                 << " queue_refused=" << carrier.room_stream_queue_refused[0] << "/"
                                                 << carrier.room_stream_queue_refused[1]
                                                 << " core_none=" << carrier.room_stream_core_none[0] << "/"
                                                 << carrier.room_stream_core_none[1]
                                                 << " core_refused=" << carrier.room_stream_core_refused[0] << "/"
                                                 << carrier.room_stream_core_refused[1]
                                                 << " no_consent=" << carrier.room_stream_no_consent
                                                 << "\nnewcomer stream sent/received relay="
                                                 << after.stream_sent_relay << "/" << after.stream_received_relay
                                                 << " creator engine relay sent/received="
                                                 << (creator_pairs ? creator_pairs->Count().stream_sent_relay : 0) << "/"
                                                 << (creator_pairs ? creator_pairs->Count().stream_received_relay : 0)
                                                 << "\ntunnel up: sent=" << up.sent << " sent_bytes=" << up.sent_bytes
                                                 << " opened=" << up.opened << " received_bytes=" << up.received_bytes
                                                 << " game admitted/dropped=" << up.game_admitted << "/"
                                                 << up.game_dropped << " window_peak=" << up.window_peak
                                                 << "\ntunnel down (room): sealed=" << down.sealed
                                                 << " sent_bytes=" << down.sent_bytes << " game admitted/dropped="
                                                 << down.game_admitted << "/" << down.game_dropped << "\n"
                                                 << r.Dump());
    CHECK(direct);
    CHECK(after.route_reports >= 1); // the newcomer reports its live leg (no report without one)
    CHECK(routed);
    CHECK(proved);
    CHECK(r.engines[0]->Count().forward_grants >= 1); // the carrier carries the newcomer's pairs
    CHECK(after.fallbacks == before.fallbacks);       // no pair of the newcomer fell back during the window
    // Every direction of the newcomer's three pairs, at the loss of the others (the 0.3.0 bar: under 1 % missing).
    for (const std::size_t other : {std::size_t{0}, std::size_t{2}, std::size_t{3}}) {
        CAPTURE(other);
        CHECK(received[1][other] * 100 >= sent[other] * 99);
        CHECK(received[other][1] * 100 >= sent[1] * 99);
    }
}

// Ruling 1342, rig st-m4-green on bf6ebd4165: every member's in-room forwarding answers yes, as in the product. The
// carried newcomer's pair with the third guest then went the consent path, its carrier could not install that grant
// beside the tunnel, and the pair's slot stayed taken. Point 1: pairs of the room get room routes, so the carrier
// installs both. (Point 2, the refusal, is proved in the core: seal_refusal and accept_release.)
TEST_CASE("Admission: with every member forwarding, the carried guest's pairs take room routes (0.3.2, Ruling 1342)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.consenting = true;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    r.isolate_third->store(true);
    {
        Failure third = Failure::None;
        INFO(r.Dump());
        REQUIRE(r.Join(r.Admitting(), third));
    }
    REQUIRE(WaitFor([&] { return r.creator->GetMemberCount() == 4; }, std::chrono::seconds(5)));
    // Players: 0 carrier, 1 carried newcomer, 2 third guest, 3 creator; broadcasts and one-to-one messages (R1334 B3).
    const std::array<Network::RoomMember*, 4> players{r.guests[0].get(), r.guests[1].get(), r.guests[2].get(),
                                                      r.creator.get()};
    std::atomic<bool> stop{false};
    std::thread game([&] {
        Network::ProxyPacket packet{};
        packet.protocol = Network::Protocol::UDP;
        std::uint16_t n = 0;
        while (!stop) {
            for (std::size_t from = 0; from < players.size(); ++from) {
                auto* member = players[from];
                packet.broadcast = true;
                packet.local_endpoint = {Network::Domain::INET, member->GetFakeIpAddress(), 7000};
                auto all = member->GetFakeIpAddress();
                all[3] = 255;
                packet.remote_endpoint = {Network::Domain::INET, all, 7000};
                packet.data = {static_cast<std::uint8_t>(from), static_cast<std::uint8_t>(n >> 8),
                               static_cast<std::uint8_t>(n)};
                member->SendProxyPacket(packet);
                if (n % 15 == 0) {
                    packet.broadcast = false;
                    packet.data = {0xEE, static_cast<std::uint8_t>(from)};
                    for (std::size_t to = 0; to < players.size(); ++to) {
                        if (to != from) {
                            packet.remote_endpoint = {Network::Domain::INET, players[to]->GetFakeIpAddress(), 7000};
                            member->SendProxyPacket(packet);
                        }
                    }
                }
            }
            ++n;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    });
    // Both of the newcomer's pathless pairs on room routes through the carrier, proved at the newcomer.
    const bool done = WaitFor([&] { return r.engines[0]->Count().forward_grants >= 2 &&
                                           r.engines[1]->Count().relay_proved >= 2; },
                              std::chrono::seconds(60));
    stop = true;
    game.join();
    const auto relay = r.hub->Relay();
    INFO("hub allocations=" << relay.allocations << " releases_taken=" << relay.releases_taken
                            << " releases_refused=" << relay.releases_refused << "\ncarrier forward_grants="
                            << r.engines[0]->Count().forward_grants << " relay_grants="
                            << r.engines[0]->Count().relay_grants << "\nnewcomer relay_proved="
                            << r.engines[1]->Count().relay_proved << "\n" << r.Dump());
    CHECK(done);
    CHECK_FALSE(r.hub_log->Traced("relay allocated candidates")); // no consent grant for a pair of the room
    CHECK_FALSE(r.logs[0]->Traced("relay grant not installed"));
}

// R1334 B2: a carried guest's room connection is its tunnel only (EDRA, taken before on_datagram). No raw datagram
// from its carrier's tuple reaches ENet, whatever it looks like (ENet header, late rendezvous, KRPC): the guest's
// intercept consumes it. A direct guest is unchanged: an ENet datagram from its room tuple still goes to ENet. The
// rule depends only on the engine holding a tunnel for its current connection, so a volunteer's tuple is the same
// case (the Volunteering fixture cannot run with everyone on one address, Ruling 1334).
TEST_CASE("Admission: no raw datagram from a carried guest's carrier reaches its ENet (0.3.2, R1334)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    const auto carrier = r.guest_ends[0]; // the carried guest's room peer, as the fixture gives it (one tuple)
    const std::vector<std::vector<std::uint8_t>> raw{
        {0x80, 0x00, 0x12, 0x34, 0x06, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00}, // ENet-shaped header
        {'E', 'D', 'P', '3', 0x01, 0x02, 0x03, 0x04},                              // late rendezvous
        {'d', '1', ':', 'a', 'd', 'e', 'e'},                                        // KRPC
    };
    auto carried = r.engines[1]->MakeIntercept(carrier); // the same room peer again: nothing changes
    for (const auto& bytes : raw) {
        const std::uint8_t* reply = nullptr;
        std::size_t reply_size = 0;
        INFO("first byte " << static_cast<int>(bytes[0]));
        CHECK(carried.on_datagram(carried.context.get(), carrier.ip, carrier.port, bytes.data(), bytes.size(), &reply,
                                  &reply_size)); // consumed: never ENet's
    }
    // A direct guest (the carrier) from its own room tuple: ENet's datagram is still ENet's.
    const Endpoint room{0x7F000001u, r.room_port};
    auto direct = r.engines[0]->MakeIntercept(room);
    const std::uint8_t* reply = nullptr;
    std::size_t reply_size = 0;
    CHECK_FALSE(direct.on_datagram(direct.context.get(), room.ip, room.port, raw[0].data(), raw[0].size(), &reply,
                                   &reply_size));
    CHECK(Admitted(*r.guests[1]));
}

// R25 (Ruling 1333, rig st-v4-trial): a carried guest that reaches nobody but through its tunnel, in a room whose game
// is over the tunnel's share (Ruling 1346: 900 B copies, 60 frames/s from each of the three others down and three copies
// a frame from the newcomer up: about 207 KB per 1.071 s each way, over the 179,233 B game share). Overload costs game
// copies, never the seat: the two ENet ends drop game copies before ENet takes them and count them, so the room's
// control keeps getting through; the guest stays seated for the whole 30 s and the room connection works right after.
// The other guests, who are not carried, lose nothing.
constexpr std::size_t OverloadCopy = 900;

// Ruling 1346, the measured peak (69 copies/s per pair direction, 153 B): the 8-player room's five pairs that stay in
// the tunnel, one direction, a whole 1.071 s window's worth at once: the share admits every copy. Twice that is over it.
TEST_CASE("Tunnel budget: one direction at the 8-player measured peak loses nothing (0.3.2, Ruling 1346)",
          "[network][p2p][admission]") {
    const std::size_t copies = 5 * 69 * 1071 / 1000; // 369
    Network::TunnelBudget budget;
    std::size_t admitted = 0;
    for (std::size_t i = 0; i < copies; ++i) {
        admitted += budget.AdmitGame(153) ? 1 : 0;
    }
    CHECK(admitted == copies);
    CHECK(budget.Count().game_dropped == 0);
    Network::TunnelBudget over;
    std::size_t taken = 0;
    for (std::size_t i = 0; i < 4 * copies; ++i) {
        taken += over.AdmitGame(153) ? 1 : 0;
    }
    CHECK(taken < 4 * copies); // the share holds; the rest is dropped and counted
    CHECK(over.Count().game_dropped == 4 * copies - taken);
}
TEST_CASE("Admission: a carried guest stays seated through 30 s of game overload on its tunnel (0.3.2, R25)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    r.isolate_newcomer->store(true);
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    {
        Failure third = Failure::None;
        INFO(r.Dump());
        REQUIRE(r.Join(r.Admitting(), third));
    }
    REQUIRE(WaitFor([&] { return r.creator->GetMemberCount() == 4; }, std::chrono::seconds(5)));

    const std::array<Network::RoomMember*, 4> players{r.guests[0].get(), r.guests[1].get(), r.guests[2].get(),
                                                      r.creator.get()};
    std::mutex mutex;
    std::array<std::array<std::uint64_t, 4>, 4> received{};
    std::array<std::uint64_t, 4> sent{};
    std::atomic<bool> measuring{false};
    std::vector<Network::RoomMember::CallbackHandle<Network::ProxyPacket>> handles;
    for (std::size_t to = 0; to < players.size(); ++to) {
        handles.push_back(players[to]->BindOnProxyPacketReceived([&, to](const Network::ProxyPacket& packet) {
            if (packet.data.size() == OverloadCopy && packet.data[0] < 4 && measuring.load()) {
                std::lock_guard lock{mutex};
                ++received[to][packet.data[0]];
            }
        }));
    }
    std::atomic<bool> stop{false};
    std::thread game([&] {
        Network::ProxyPacket packet{};
        packet.protocol = Network::Protocol::UDP;
        packet.broadcast = true;
        std::uint16_t n = 0;
        while (!stop) {
            const bool counted = measuring.load();
            for (std::size_t from = 0; from < players.size(); ++from) {
                auto* member = players[from];
                packet.local_endpoint = {Network::Domain::INET, member->GetFakeIpAddress(), 7000};
                auto all = member->GetFakeIpAddress();
                all[3] = 255;
                packet.remote_endpoint = {Network::Domain::INET, all, 7000};
                packet.data.assign(OverloadCopy, 0x3C);
                packet.data[0] = static_cast<std::uint8_t>(from);
                packet.data[1] = static_cast<std::uint8_t>(n >> 8);
                packet.data[2] = static_cast<std::uint8_t>(n);
                // Ruling 1346: the newcomer sends three copies a frame, so its own direction is over its share too.
                for (int copy = 0; copy < (from == 1 ? 3 : 1); ++copy) {
                    member->SendProxyPacket(packet);
                    if (counted) {
                        std::lock_guard lock{mutex};
                        ++sent[from];
                    }
                }
            }
            ++n;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    });
    // 30 s of overload, the seat sampled every 500 ms.
    measuring = true;
    bool seated = true;
    long long lost_at_ms = -1;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(30)) {
        if (seated && (r.creator->GetMemberCount() != 4 || !Admitted(*r.guests[1]))) {
            seated = false;
            lost_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                               start)
                             .count();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    measuring = false;
    stop = true;
    game.join();
    for (std::size_t to = 0; to < players.size(); ++to) {
        players[to]->Unbind(handles[to]);
    }
    std::this_thread::sleep_for(std::chrono::seconds(2)); // the window drains
    const bool after = seated && r.Exchange(1, 10);      // the room connection still carries, whole and in order
    const auto up = r.tunnels[1]->Count();
    const auto down = r.hub->MemberAdmission();
    INFO("up sent_bytes=" << up.sent_bytes << " down sent_bytes=" << down.sent_bytes);
    std::lock_guard lock{mutex};
    std::string matrix;
    for (std::size_t to = 0; to < 4; ++to) {
        for (std::size_t from = 0; from < 4; ++from) {
            if (to != from) {
                matrix += std::to_string(from) + ">" + std::to_string(to) + "=" + std::to_string(received[to][from]) +
                          "/" + std::to_string(sent[from]) + " ";
            }
        }
    }
    INFO("seat lost at ms=" << lost_at_ms << "\ndelivered (sender>receiver=got/sent) " << matrix
                            << "\nup (carried guest): game admitted=" << up.game_admitted << " dropped="
                            << up.game_dropped << " dropped_bytes=" << up.game_dropped_bytes
                            << " window_peak=" << up.window_peak << "\ndown (room): game admitted="
                            << down.game_admitted << " dropped=" << down.game_dropped
                            << " dropped_bytes=" << down.game_dropped_bytes << "\n"
                            << r.Dump());
    CHECK(seated);
    CHECK(after);
    CHECK(up.game_dropped > 0); // the overload cost game copies, counted on both ends
    CHECK(down.game_dropped > 0);
    // Not carried: nothing of theirs is asked or dropped.
    const std::array<std::pair<std::size_t, std::size_t>, 3> others{{{0, 2}, {0, 3}, {2, 3}}};
    for (const auto& [a, b] : others) {
        INFO("pair " << a << "-" << b);
        CHECK(received[b][a] * 100 >= sent[a] * 99);
        CHECK(received[a][b] * 100 >= sent[b] * 99);
    }
}

// FFI-CHANGES-paths R6 (was R1284 1): the carried guest's creator pair gets direct candidates on both engines (the
// creator's room endpoints from the join's record; the tuple the carrier observed), so it probes for a direct leg on the
// pair wire. Nothing of it reaches the room's own tuple outside the handshake, and nothing is ever addressed to a
// synthetic 198.18.0.0/15 address (the room swallows and counts that).
TEST_CASE("Admission: the carried guest's creator pair probes its direct candidates, never a synthetic address (0.3.2, R6)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(WaitFor([&] { return r.hub->CreatorEngine() != nullptr; }, std::chrono::seconds(5)));
    const auto direct = r.NonHandshakeDrops();
    const auto all_before = r.dropped->load();
    std::this_thread::sleep_for(std::chrono::seconds(4)); // several probe intervals
    INFO("dropped before the window=" << all_before << " after=" << r.dropped->load() << "\n"
                                      << r.Dump()); // each drop is on the timeline with its direction and magic
    // R1284 1: no creator-pair probe to or from the room's own tuple. The room core's own join handshake (EDP3, its
    // Ready retries toward the newcomer's tuple) is the rendezvous, not the pair, and is not counted here.
    CHECK(r.NonHandshakeDrops() == direct);
    CHECK(r.creator_newcomer->load() > 0);                    // R6: the creator pair tries its direct candidates
    CHECK(r.hub->MemberAdmission().synthetic_swallowed == 0); // nobody even tried a synthetic address
    CHECK(Admitted(*r.guests[1]));
}

// Host change, creator side (Rulings 1285 4 B, 1289 C6): once a transfer started, no more nominations; a refused or
// cancelled attempt leaves the room as before.
TEST_CASE("Admission: a started transfer stops nominations (0.3.2 host change, creator)",
          "[network][p2p][hub][admission]") {
    CHECK(NominatesDuring(HubHandOver::None));
    CHECK(NominatesDuring(HubHandOver::Refused));
    CHECK(NominatesDuring(HubHandOver::Cancelled));
    for (const auto stage : {HubHandOver::Checking, HubHandOver::Leasing, HubHandOver::Retired, HubHandOver::Removing,
                             HubHandOver::Removed, HubHandOver::Attached, HubHandOver::Failed,
                             HubHandOver::Collecting, HubHandOver::Prepared, HubHandOver::PlannedRetired}) {
        INFO("stage " << static_cast<int>(stage));
        CHECK_FALSE(NominatesDuring(stage));
    }
}

// Host change, successor side: a restored room offers neither member nor outside admission; everything else of the
// options is kept.
TEST_CASE("Admission: a restored successor offers no member admission (0.3.2 host change, successor)",
          "[network][p2p][hub][admission]") {
    SessionOptions options;
    options.member_admission = true;
    options.outside_admission = true;
    options.allow_loopback = true;
    options.local_port = 41234;
    const auto successor = SuccessorOptions(options);
    CHECK_FALSE(successor.member_admission);
    CHECK_FALSE(successor.outside_admission);
    CHECK(successor.allow_loopback);
    CHECK(successor.local_port == 41234);
    CHECK_FALSE(successor.bootstrap_nodes.empty()); // its DHT node finds the others although the frontend named none
    options.bootstrap_nodes = {"127.0.0.1:1"};
    CHECK(SuccessorOptions(options).bootstrap_nodes == options.bootstrap_nodes);
}

// 0.3.4: a player carried by a member follows a planned hand-over. Only its carrier reaches everybody who stays, so the
// carrier takes the room; the carried guest's new room connection goes to the very tuple its old tunnel ran to, now on
// the raw socket. The production entry points alone drive it (HandOverRoom, FollowHandOver).
TEST_CASE("Admission: a carried guest follows a hand-over to its carrier (0.3.4)", "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.standby = std::make_unique<StandbyRig>(std::vector<Endpoint>(r.guest_ends.begin(), r.guest_ends.end()));
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    REQUIRE(r.tunnels[1]->Carried());
    r.isolate_third->store(true); // the carried guest and the third one never reach each other
    REQUIRE(r.Join(r.Admitting(), failure));
    std::array<std::unique_ptr<Network::Room>, 3> successor_rooms;
    for (auto& next : successor_rooms) {
        next = std::make_unique<Network::Room>();
    }
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            run();
        }
    } teardown{[&] {
        for (auto& guest : r.guests) {
            guest->Leave();
        }
        r.creator->Leave();
        for (auto& next : successor_rooms) {
            next->Destroy();
        }
    }};
    REQUIRE(WaitFor([&] { return r.creator->GetMemberCount() == 4 && r.hub->VoterKeys() == 3; },
                    std::chrono::seconds(10)));
    // The carrier's two pairs are proved, so it alone reaches every other guest.
    if (!WaitFor(
            [&] {
                return r.engines[0]->Count().proved >= 2 && r.engines[1]->Count().proved >= 1 &&
                       r.engines[2]->Count().proved >= 1;
            },
            std::chrono::seconds(20))) {
        FAIL("pairs not proved\n" << r.Dump());
    }
    std::vector<std::shared_ptr<std::atomic<std::size_t>>> received;
    for (const auto& guest : r.guests) {
        received.push_back(CountReceived(*guest));
    }
    Exchange(r.guests, received);

    auto options = r.Admitting();
    options.trace = [log = r.hub_log](const std::string& line) { TraceInto(log, "next " + line); };
    options.test_room_tuple = [&r](const Endpoint& proved) {
        std::lock_guard lock{*r.by_port_mutex};
        for (const auto& [port, end] : *r.by_port) {
            if (end == proved) {
                return Endpoint{0x7F000001u, port};
            }
        }
        return proved;
    };
    std::mutex said_mutex;
    std::array<std::vector<HandOverText>, 4> said; // each guest, then the creator
    std::string lines;
    const auto logger = [&](std::size_t who) {
        return [&, who](const std::string& line) {
            std::lock_guard lock{said_mutex};
            lines += std::to_string(who) + " " + line + "\n";
        };
    };
    const auto shower = [&](std::size_t who) {
        return [&, who](HandOverText text) {
            std::lock_guard lock{said_mutex};
            said[who].push_back(text);
        };
    };
    std::vector<std::thread> followers;
    for (std::size_t i = 0; i < r.guests.size(); ++i) {
        followers.emplace_back([&, i] {
            FollowHandOver(*successor_rooms[i], r.guests[i], r.engines[i], options, r.timelines[i], "Guest", logger(i),
                           shower(i));
        });
    }
    const auto result = HandOverRoom(r.hub, r.creator, logger(3), shower(3));
    if (result != CreatorHandOver::Done) {
        for (auto& guest : r.guests) {
            guest->Leave(); // the followers end with their visits
        }
    }
    for (auto& thread : followers) {
        thread.join();
    }
    INFO(lines << r.Dump());
    REQUIRE(result == CreatorHandOver::Done);
    CHECK(said[0] == std::vector<HandOverText>{HandOverText::YouHost});
    CHECK(said[1] == std::vector<HandOverText>{HandOverText::NewHost});
    CHECK(said[2] == std::vector<HandOverText>{HandOverText::NewHost});
    for (const auto& guest : r.guests) {
        REQUIRE(Admitted(*guest));
    }
    REQUIRE(WaitFor([&] { return r.guests[0]->GetMemberCount() == 3; }, std::chrono::seconds(5)));
    Exchange(r.guests, received); // every message both ways under the new host
}

TEST_CASE("Admission: a guest carried by a member moves to a new host twice, to its carrier and on (0.3.4)",
          "[network][p2p][hub][admission][rehost]") {
    if (!HubAvailable() || !PairsAvailable() || !HandOverAvailable() || !PlannedAvailable() ||
        !PlannedVerifyAvailable()) {
        SUCCEED("built without the planned verify calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    r.standby = std::make_unique<StandbyRig>(std::vector<Endpoint>(r.guest_ends.begin(), r.guest_ends.end()));
    r.JoinCarrier();
    Failure failure = Failure::None;
    REQUIRE(r.JoinNewcomer(failure));
    REQUIRE(r.tunnels[1] != nullptr);
    REQUIRE(r.tunnels[1]->Carried());
    r.isolate_third->store(true); // the carried guest and the third one never reach each other
    REQUIRE(r.Join(r.Admitting(), failure));
    std::array<std::unique_ptr<Network::Room>, 3> successor_rooms;
    for (auto& next : successor_rooms) {
        next = std::make_unique<Network::Room>();
    }
    struct Teardown {
        std::function<void()> run;
        ~Teardown() {
            run();
        }
    } teardown{[&] {
        for (auto& guest : r.guests) {
            guest->Leave();
        }
        r.creator->Leave();
        for (auto& next : successor_rooms) {
            next->Destroy();
        }
    }};
    REQUIRE(WaitFor([&] { return r.creator->GetMemberCount() == 4 && r.hub->VoterKeys() == 3; },
                    std::chrono::seconds(10)));
    // The carrier's two pairs are proved, so it alone reaches every other guest.
    if (!WaitFor(
            [&] {
                return r.engines[0]->Count().proved >= 2 && r.engines[1]->Count().proved >= 1 &&
                       r.engines[2]->Count().proved >= 1;
            },
            std::chrono::seconds(20))) {
        FAIL("pairs not proved\n" << r.Dump());
    }
    std::vector<std::shared_ptr<std::atomic<std::size_t>>> received;
    for (const auto& guest : r.guests) {
        received.push_back(CountReceived(*guest));
    }
    Exchange(r.guests, received);

    auto options = r.Admitting();
    options.trace = [log = r.hub_log](const std::string& line) { TraceInto(log, "next " + line); };
    options.test_pair_candidate = [by_port = r.by_port, by_port_mutex = r.by_port_mutex](const Endpoint& seen) {
        std::lock_guard lock{*by_port_mutex};
        const auto it = by_port->find(seen.port);
        return it == by_port->end() ? Endpoint{} : it->second;
    };
    options.test_room_tuple = [&r](const Endpoint& proved) {
        std::lock_guard lock{*r.by_port_mutex};
        for (const auto& [port, end] : *r.by_port) {
            if (end == proved) {
                return Endpoint{0x7F000001u, port};
            }
        }
        return proved;
    };
    std::mutex said_mutex;
    std::array<std::vector<HandOverText>, 4> said; // each guest, then the creator
    std::string lines;
    const auto logger = [&](std::size_t who) {
        return [&, who](const std::string& line) {
            std::lock_guard lock{said_mutex};
            lines += std::to_string(who) + " " + line + "\n";
        };
    };
    const auto shower = [&](std::size_t who) {
        return [&, who](HandOverText text) {
            std::lock_guard lock{said_mutex};
            said[who].push_back(text);
        };
    };
    std::vector<std::thread> followers;
    for (std::size_t i = 0; i < r.guests.size(); ++i) {
        followers.emplace_back([&, i] {
            FollowHandOvers(*successor_rooms[i], r.wired[i], r.engines[i], options, r.timelines[i], "Guest", logger(i),
                            shower(i));
        });
    }
    const auto result = HandOverRoom(r.hub, r.creator, logger(3), shower(3));
    struct Joiner {
        std::vector<std::thread>& threads;
        std::function<void()> leave;
        ~Joiner() {
            leave();
            for (auto& thread : threads) {
                thread.join();
            }
        }
    } joiner{followers, [&] {
        for (auto& guest : r.guests) {
            guest->Leave(); // the followers end with their visits
        }
    }};
    const auto dump = [&] {
        std::lock_guard lock{said_mutex};
        return lines + r.Dump();
    };
    if (result != CreatorHandOver::Done) {
        FAIL("the first change ended " << static_cast<int>(result) << "\n" << dump());
    }
    // The next one of them must be able to take the room: from here the carried guest and the third one reach each
    // other. The new host introduces them once both are back, and that proof has ten seconds.
    r.isolate_third->store(false);
    const auto told = [&](std::size_t who, std::vector<HandOverText> texts) {
        return WaitFor([&] {
            std::lock_guard lock{said_mutex};
            return said[who] == texts;
        }, std::chrono::seconds(10));
    };
    CHECK(told(0, {HandOverText::YouHost}));
    CHECK(told(1, {HandOverText::NewHost}));
    CHECK(told(2, {HandOverText::NewHost}));
    for (const auto& guest : r.guests) {
        REQUIRE(Admitted(*guest));
    }
    REQUIRE(WaitFor([&] { return r.guests[0]->GetMemberCount() == 3; }, std::chrono::seconds(5)));
    Exchange(r.guests, received);
    // The first host is gone. The carrier hosts now and leaves too: the carried guest or the third one takes the
    // room.
    r.creator->Leave();
    r.room.Destroy();
    TraceInto(r.hub_log, "test: the first host is gone");
    const auto second = ActiveHub();
    REQUIRE(second != nullptr);
    REQUIRE(second != r.hub);
    const std::vector<std::shared_ptr<Network::RoomMember>> stay{r.guests[1], r.guests[2]};
    const std::vector<std::shared_ptr<std::atomic<std::size_t>>> heard{received[1], received[2]};
    const auto direct = [&] {
        for (const std::size_t i : {1, 2}) {
            const auto now = r.engines[i]->PairsNow();
            if (std::none_of(now.begin(), now.end(), [](const auto& pair) { return pair.direct; })) {
                Exchange(stay, heard);
                return false;
            }
        }
        return true;
    };
    if (!WaitFor(direct, std::chrono::seconds(60))) {
        FAIL("the two never reach each other under the new host\n" << dump());
    }
    if (!WaitFor([&] { return second->CanHandOver(); }, std::chrono::seconds(5))) {
        FAIL("the carrier cannot hand the room on\n" << dump());
    }
    const auto again = HandOverRoom(second, r.wired[0], logger(0), shower(0));
    r.guests[0]->Leave();
    successor_rooms[0]->Destroy();
    if (again != CreatorHandOver::Done) {
        FAIL("the second change ended " << static_cast<int>(again) << "\n" << dump());
    }
    const bool carried_hosts = WaitFor([&] {
        std::lock_guard lock{said_mutex};
        return said[1].size() == 2 && said[2].size() == 2;
    }, std::chrono::seconds(10)) && successor_rooms[1]->GetState() == Network::Room::State::Open;
    CHECK(told(1, {HandOverText::NewHost, carried_hosts ? HandOverText::YouHost : HandOverText::NewHost}));
    CHECK(told(2, {HandOverText::NewHost, carried_hosts ? HandOverText::NewHost : HandOverText::YouHost}));
    CHECK((successor_rooms[2]->GetState() == Network::Room::State::Open) != carried_hosts); // one host, not two
    CHECK_FALSE(second->CanHandOver());
    REQUIRE(Admitted(*r.guests[1]));
    REQUIRE(Admitted(*r.guests[2]));
    REQUIRE(WaitFor([&] { return r.guests[1]->GetMemberCount() == 2 && r.guests[2]->GetMemberCount() == 2; },
                    std::chrono::seconds(5)));
    Exchange(stay, heard);
}

#ifdef EDEN_P2P_VOLUNTEER
// --- 0.3.2 volunteering (CONTRACT-volunteer.md a6c5a2c2, Rulings 1269-1288) -----------------------------------------
namespace {

/// This process volunteers on loopback (the code-free worker, the fixture's DHT) while it lives; the setting is
/// switched off (the same-pass stop) when it ends. Own match is held off: the fixture's own room runs in this process.
struct VolunteerRun {
    std::shared_ptr<GuestLog> log = std::make_shared<GuestLog>();

    explicit VolunteerRun(const LocalDht& dht) {
        ResetVolunteeringForTests();
        VolunteerOptions options;
        options.bootstrap_nodes = {dht.address};
        options.allow_loopback = true;
        options.trace = [log = log](const std::string& line) { TraceInto(log, line); };
        options.test_own_match = [] { return false; };
        SetVolunteerOptions(std::move(options));
        SetVolunteering(true);
    }
    ~VolunteerRun() {
        SetVolunteering(false);
    }
};

/// The volunteer works the DHT: it took datagrams in, and the room's first publications have had time to go out. Not
/// a ticket signal (DHT replies alone satisfy it, and Eden reads no live ticket count): the creator samples the
/// volunteer directory no faster than its room re-announce (contract, "Public discovery"), so row A and opt-out
/// also join again after a failed Join (Ruling 1308 D).
void AwaitTicket() {
    (void)WaitFor([] { return VolunteerCount().ingested >= 4; }, std::chrono::seconds(30));
    std::this_thread::sleep_for(std::chrono::seconds(3));
}

/// Ruling 1308 D, the case's own bound: the newcomer starts no new Join later than this after the room's opening.
/// Three of the creator's directory samples (the first when its code is out, then one per 28 s publication refresh,
/// room.rs PUBLICATION_REFRESH) and one whole 12 s Join after the third fit inside it. No product bound changes.
constexpr auto NewcomerLastStart = std::chrono::seconds(75);

/// Ruling 1308 D: how long the creator took from opening the room to its first ticket, as closely as the counts allow.
/// Eden reads no ticket (volunteer_counts gives busy answers and unused tickets only; the creator's outside state has
/// no getter), so this is a bracket in ms after the Open call:
/// - "at most": the hub's first outside seat. The creator takes it only on the volunteer's kind 23 flight, which it
///   opens with its live ticket, and the guest found that volunteer through the ticket's readiness record: the ticket
///   existed before this point. It also contains the readiness publication and that Join's own wait up to its
///   outside start (at most 6 s), so it overstates the ticket time by up to that much.
/// - "after the attempt that started at": the last Join that failed before it. A hint, not a proof: a Join can fail
///   for another reason, and the ticket can arrive after that Join's outside lookup.
std::string TicketTiming(AdmissionRoom& r, std::chrono::steady_clock::time_point opening, long long code_ms,
                         const std::vector<AdmissionRoom::Attempt>& attempts) {
    const auto seat_ms = r.FirstHubTraceMs("an outside seat on its way in", opening);
    long long failed_start = -1;
    std::string list;
    for (std::size_t i = 0; i < attempts.size(); ++i) {
        const auto& a = attempts[i];
        list += "\n  attempt " + std::to_string(i + 1) + ": +" + std::to_string(a.start_ms) + " .. +" +
                std::to_string(a.end_ms) + " ms " + (a.joined ? "joined" : Describe(a.failure));
        if (!a.joined && (seat_ms < 0 || a.start_ms < seat_ms)) {
            failed_start = a.start_ms;
        }
    }
    std::string text = "ticket timing (ms after the Open call): Open returned with the code +" +
                       std::to_string(code_ms) + "; ";
    if (seat_ms < 0) {
        text += "no outside seat, so no ticket seen within the case's bound";
    } else {
        text += "first ticket at most +" + std::to_string(seat_ms) + " (the hub's first outside seat)";
        if (failed_start >= 0) {
            text += ", after the failed attempt that started at +" + std::to_string(failed_start);
        }
        text += seat_ms > 30'000 ? "; this bound is over 30 s" : "; this bound is within 30 s";
    }
    return text + list;
}

} // namespace

// Row A (Ruling 1269): every direct and member path silent (the room drops the newcomer's tuple, no member is
// nominated), one volunteer with the room's ticket: the newcomer joins through it inside the 12 s Join with exactly
// one committed seat, and room messages cross the volunteer's tunnel both ways.
// Ruling 1318 2: out of the suite (hidden, run by name). In this one-address loopback fixture the outside DHT work never completes: the creator's directory lookups never reach the DHT node (outside requests yield to the ordinary ones on the one shared IP, vendor rpc/socket.rs:316-325), and the volunteer takes tokens for its directory name every 2 s but never announces ([volunteer-diag] trace, XPS 14:08Z). The rig rows (topology-matrix st-v4-trial) are the proof.
TEST_CASE("Volunteering: a newcomer no room path reaches joins through a volunteer (0.3.2, row A)",
          "[.][network][p2p][hub][admission][volunteer]") {
    if (!HubAvailable() || !PairsAvailable() || !VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    AdmissionRoom r;
    r.outside = true;
    VolunteerRun volunteer{r.dht};
    const auto opening = std::chrono::steady_clock::now();
    r.Open();
    const auto code_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - opening).count();
    AwaitTicket();
    Failure failure = Failure::None;
    std::vector<AdmissionRoom::Attempt> attempts;
    const bool joined = r.JoinNewcomerRetrying(failure, opening, NewcomerLastStart, attempts);
    const auto took = std::chrono::milliseconds{attempts.back().end_ms - attempts.back().start_ms}; // the last Join
    const auto timing = TicketTiming(r, opening, code_ms, attempts);
    WARN(timing);
    const auto v = VolunteerCount();
    INFO(timing);
    INFO("failure " << Describe(failure) << "\nvolunteer opened=" << v.opened << " open_failed=" << v.open_failed
                    << " open_seeds=" << v.open_seeds << " seed_refused=" << v.seed_refused << " passes=" << v.passes
                    << " ticks=" << v.ticks << " tick_refused=" << v.tick_refused << " received=" << v.received
                    << " ingested=" << v.ingested << " not_mine=" << v.ingest_not_mine
                    << " ingest_refused=" << v.ingest_refused << " sent=" << v.sent
                    << " would_block=" << v.send_would_block << " published=" << v.tick_published
                    << " acks=" << v.tick_acks << " send_failed=" << v.send_failed
                    << " service_refused=" << v.service_refused << " forwarded=" << v.forwarded
                    << " busy=" << v.busy << " unused_tickets=" << v.unused_tickets << "\nhub outside attachments="
                    << r.hub->MemberAdmission().outside_attachments << "\n" << r.Dump() << "-- volunteer\n"
                    << volunteer.log->Dump());
    REQUIRE(joined);
    CHECK(took < std::chrono::seconds(12) + std::chrono::seconds(10)); // the Join itself; ENet attach after it
    REQUIRE(r.tunnels[0] != nullptr); // its room connection runs in the volunteer's tunnel
    CHECK(r.hub->MemberAdmission().outside_committed == 1);
    CHECK(r.hub->MemberAdmission().carried_committed == 0);
    CHECK(r.Exchange(0, 10));
    CHECK(r.hub->MemberAdmission().outside_sealed > 0);
    CHECK(r.hub->MemberAdmission().outside_opened > 0);
    CHECK(VolunteerCount().forwarded > 0);
    CHECK(r.tunnels[0]->Count().attached == 1);
}

// Row B (Ruling 1269): a healthy direct join with outside admission offered sends nothing outside: no outside seat,
// no tunnel, nothing carried by the volunteer.
TEST_CASE("Volunteering: a healthy direct join uses no volunteer (0.3.2, row B)",
          "[network][p2p][hub][admission][volunteer]") {
    if (!HubAvailable() || !PairsAvailable() || !VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    AdmissionRoom r;
    r.outside = true;
    VolunteerRun volunteer{r.dht};
    r.Open();
    AwaitTicket();
    const auto before = VolunteerCount();
    Failure failure = Failure::None;
    INFO(r.Dump());
    REQUIRE(r.Join(r.Admitting(), failure));
    CHECK((r.tunnels[0] == nullptr || !r.tunnels[0]->Carried())); // a direct guest: not carried (F3: a plain path)
    std::this_thread::sleep_for(std::chrono::seconds(8)); // past the 6 s trigger
    CHECK(r.hub->MemberAdmission().outside_attachments == 0);
    CHECK(VolunteerCount().forwarded == before.forwarded);
}

// Setting off and outside admission off: no worker, no outside call, no refused enable: exactly member admission.
TEST_CASE("Volunteering: with the setting off and no outside admission nothing of it runs (0.3.2)",
          "[network][p2p][hub][admission][volunteer]") {
    if (!HubAvailable() || !PairsAvailable() || !VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    ResetVolunteeringForTests();
    SetVolunteering(false);
    const auto counts = VolunteerCount();
    const auto refused = RefusedEnables();
    AdmissionRoom r;
    r.Open();
    r.JoinCarrier();
    Failure failure = Failure::None;
    INFO(r.Dump());
    REQUIRE(r.JoinNewcomer(failure)); // through the member, as before
    CHECK(VolunteerCount().running == 0);
    CHECK(VolunteerCount().opened == counts.opened);
    CHECK(VolunteerCount().passes == counts.passes);
    const auto adm = r.hub->MemberAdmission();
    CHECK(adm.outside_attachments == 0);
    CHECK(adm.outside_service_refused == 0);
    CHECK(adm.outside_renewals_sent == 0);
    CHECK(RefusedEnables().outside_admission == refused.outside_admission);
    CHECK(RefusedEnables().member_admission == refused.member_admission);
}

// Opt-out while carrying: the worker stops in the same call (the pass after it), nothing more is carried, and the
// room's own members are unaffected (the outside guest loses its connection as an ordinary disconnect).
// Ruling 1318 2: out of the suite (hidden, run by name). In this one-address loopback fixture the outside DHT work never completes: the creator's directory lookups never reach the DHT node (outside requests yield to the ordinary ones on the one shared IP, vendor rpc/socket.rs:316-325), and the volunteer takes tokens for its directory name every 2 s but never announces ([volunteer-diag] trace, XPS 14:08Z). The rig rows (topology-matrix st-v4-trial) are the proof.
TEST_CASE("Volunteering: opt-out while carrying stops at once and carries nothing more (0.3.2)",
          "[.][network][p2p][hub][admission][volunteer]") {
    if (!HubAvailable() || !PairsAvailable() || !VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    AdmissionRoom r;
    r.outside = true;
    auto volunteer = std::make_unique<VolunteerRun>(r.dht);
    const auto opening = std::chrono::steady_clock::now();
    r.Open();
    const auto code_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - opening).count();
    AwaitTicket();
    Failure failure = Failure::None;
    std::vector<AdmissionRoom::Attempt> attempts;
    const bool joined = r.JoinNewcomerRetrying(failure, opening, NewcomerLastStart, attempts);
    const auto timing = TicketTiming(r, opening, code_ms, attempts);
    WARN(timing);
    INFO(timing << "\n" << r.Dump() << "-- volunteer\n" << volunteer->log->Dump());
    REQUIRE(joined);
    CHECK(r.hub->MemberAdmission().outside_committed == 1); // the join went through the volunteer
    REQUIRE(r.Exchange(0, 4));
    SetVolunteering(false); // returns after the stop pass
    CHECK(VolunteerCount().running == 0);
    CHECK(VolunteerCount().stopped >= 1);
    const auto carried = VolunteerCount().forwarded;
    CHECK_FALSE(r.Exchange(0, 4));
    CHECK(VolunteerCount().forwarded == carried);
    CHECK(Admitted(*r.creator)); // the room itself goes on
    volunteer.reset();
}

// Ruling 1311 B (rig self test V4: the volunteer forwarded 37 datagrams up to the attach, then nothing while it took in
// 74 more; refused, failed and busy 0): the outside route keeps carrying the room's traffic both ways after the join,
// past the creator's visit (5 s confirm) and the guest's 12 s Join window, as gameplay does. Room messages go every
// second for 20 s; each must arrive whole and in order both ways. Like the rig, the room has a third member that joined
// directly (and is not nominated, so the newcomer still has only the volunteer): with three routing-capable members
// the hub runs its route step every pass, which asks the handle for the live carried seats (row A has two members, so
// its route step returns before that question).
// Ruling 1318 2: out of the suite (hidden, run by name). In this one-address loopback fixture the outside DHT work never completes: the creator's directory lookups never reach the DHT node (outside requests yield to the ordinary ones on the one shared IP, vendor rpc/socket.rs:316-325), and the volunteer takes tokens for its directory name every 2 s but never announces ([volunteer-diag] trace, XPS 14:08Z). The rig rows (topology-matrix st-v4-trial) are the proof.
TEST_CASE("Volunteering: the outside route keeps carrying room traffic after the join (0.3.2, R1311 B)",
          "[.][network][p2p][hub][admission][volunteer]") {
    if (!HubAvailable() || !PairsAvailable() || !VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    AdmissionRoom r;
    r.outside = true;
    VolunteerRun volunteer{r.dht};
    const auto opening = std::chrono::steady_clock::now();
    r.Open();
    const auto code_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - opening).count();
    Failure failure = Failure::None;
    {
        auto direct = r.Admitting();
        direct.member_admission = false; // never nominated: the newcomer still reaches the room only by the volunteer
        direct.outside_admission = false;
        INFO(r.Dump());
        REQUIRE(r.Join(direct, failure));
        REQUIRE(r.tunnels[0] == nullptr);
    }
    AwaitTicket();
    std::vector<AdmissionRoom::Attempt> attempts;
    const bool joined = r.JoinNewcomerRetrying(failure, opening, NewcomerLastStart, attempts);
    const auto timing = TicketTiming(r, opening, code_ms, attempts);
    INFO(timing);
    REQUIRE(joined);
    constexpr std::size_t N = 1; // the newcomer, after the direct member
    REQUIRE(r.tunnels[N] != nullptr);
    REQUIRE(r.hub->MemberAdmission().outside_committed == 1);
    const auto joined_at = std::chrono::steady_clock::now();
    const auto unrouted_at_join = VolunteerCount().tunnel_unrouted; // R1311 B: no frame of the live route is unrouted
    // Every second: one exchange, and every count on the path (creator seal/open, guest seal/open, volunteer).
    std::string rounds;
    int first_failed = -1;
    for (int second = 0; second <= 20; ++second) {
        const bool ok = r.Exchange(N, 4);
        const auto hub = r.hub->MemberAdmission();
        const auto guest = r.tunnels[N]->Count();
        const auto v = VolunteerCount();
        rounds += "+" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - joined_at)
                                            .count()) +
                  " ms " + (ok ? "ok" : "LOST") + " | creator sealed=" + std::to_string(hub.outside_sealed) +
                  " seal_refused=" + std::to_string(hub.outside_seal_refused) +
                  " opened=" + std::to_string(hub.outside_opened) +
                  " open_refused=" + std::to_string(hub.outside_open_refused) +
                  " renewals=" + std::to_string(hub.outside_renewals_sent) + "/" +
                  std::to_string(hub.outside_renewal_acks) + " | guest sealed=" + std::to_string(guest.sealed) +
                  " seal_refused=" + std::to_string(guest.seal_refused) + " sent=" + std::to_string(guest.sent) +
                  " opened=" + std::to_string(guest.opened) + " open_dropped=" + std::to_string(guest.open_dropped) +
                  " | volunteer received=" + std::to_string(v.received) + " ingested=" + std::to_string(v.ingested) +
                  " ingest_dropped=" + std::to_string(v.ingest_dropped) +
                  " unrouted=" + std::to_string(v.tunnel_unrouted) +
                  " forwarded=" + std::to_string(v.forwarded) + " consumed=" + std::to_string(v.forward_consumed) +
                  " refused=" + std::to_string(v.forward_refused) + " send_failed=" + std::to_string(v.send_failed) +
                  "\n";
        if (!ok && first_failed < 0) {
            first_failed = second;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    WARN("outside route after the join:\n" << rounds);
    INFO(rounds << r.Dump() << "-- volunteer\n" << volunteer.log->Dump());
    CHECK(first_failed == -1);
    CHECK(Admitted(*r.guests[N]));
    CHECK(r.hub->MemberAdmission().outside_seal_refused == 0);
    CHECK(r.tunnels[N]->Count().seal_refused == 0);
    CHECK(VolunteerCount().tunnel_unrouted == unrouted_at_join);
}

// Ruling 1318 2, hidden diagnostic (run by name): in row A's fixture the creator never got a ticket. This shows, for the
// four volunteer directory names (SHA-256 of "multi/v1/DHT volunteer directory" and an ordinal byte, truncated to
// 20 B), what the fixture's DHT node was told (announce_peer), asked (get_peers) and answered (values), by whom (tags:
// the creator's room socket is named; the announcer of a directory name can only be the volunteer).
TEST_CASE("Volunteering diagnostic: the four directory names on the fixture's DHT (R1318)", "[.][volunteer-diag]") {
    if (!HubAvailable() || !PairsAvailable() || !VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    static constexpr std::array<Id20, 4> Directory{{
        {0xae, 0x4d, 0x22, 0xb6, 0x32, 0xff, 0x85, 0x32, 0xa0, 0x70, 0x51, 0xf4, 0x2a, 0xb4, 0x3a, 0x91, 0xd0, 0x7e,
         0x19, 0x75},
        {0x54, 0x63, 0x21, 0x71, 0x8b, 0x9b, 0x44, 0x3c, 0x53, 0x95, 0xf5, 0x4e, 0x15, 0xc5, 0x09, 0xd1, 0x1e, 0x81,
         0xe5, 0x1e},
        {0x49, 0x6f, 0xa2, 0x6c, 0x3b, 0x2c, 0x01, 0xbf, 0x5c, 0x81, 0xfe, 0x23, 0x96, 0xe9, 0x17, 0x6b, 0x1e, 0x09,
         0x39, 0x80},
        {0x68, 0x35, 0x6f, 0x10, 0xd2, 0xcf, 0x95, 0xb6, 0xf3, 0x89, 0xf5, 0xe0, 0xac, 0x5a, 0x19, 0x71, 0xf1, 0x57,
         0x16, 0x49},
    }};
    auto dht_log = std::make_shared<GuestLog>();
    DhtNode::TraceConfig trace;
    trace.sink = [dht_log](const std::string& line) { TraceInto(dht_log, line); };
    for (std::size_t i = 0; i < Directory.size(); ++i) {
        trace.labels.emplace_back(Directory[i], "dir" + std::to_string(i));
    }
    NextLocalDhtTrace() = std::move(trace);
    AdmissionRoom r;
    r.outside = true;
    VolunteerRun volunteer{r.dht};
    const auto opening = std::chrono::steady_clock::now();
    r.Open();
    std::this_thread::sleep_for(std::chrono::seconds(40)); // past one 28 s re-sample
    const auto v = VolunteerCount();
    std::string text = "legend: creator room=" + r.dht.node.Tag(Endpoint{0x7F000001u, r.room_port}) +
                       "\nvolunteer received=" + std::to_string(v.received) + " ingested=" + std::to_string(v.ingested) +
                       " sent=" + std::to_string(v.sent) + " published(last tick)=" + std::to_string(v.tick_published) +
                       " acks(last tick)=" + std::to_string(v.tick_acks) + " busy=" + std::to_string(v.busy) +
                       " unused_tickets=" + std::to_string(v.unused_tickets) + "\n";
    {
        std::lock_guard lock{dht_log->mutex};
        for (const auto& [line, at] : dht_log->traces) {
            if (line.find("dir") != std::string::npos) {
                text += "+" +
                        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(at - opening).count()) +
                        " " + line + "\n";
            }
        }
    }
    WARN("directory names on the fixture's DHT (ms after the Open call):\n"
         << text << "-- volunteer\n"
         << volunteer.log->Dump());
    SUCCEED("diagnostic");
}

// Exit: StopVolunteering ends the worker whatever the setting, and turning the setting on afterwards starts nothing
// until the program counts as open again.
TEST_CASE("Volunteering: program exit stops the worker and nothing starts after it (0.3.2)",
          "[network][p2p][volunteer]") {
    if (!VolunteeringAvailable()) {
        SUCCEED("built without the volunteer calls");
        return;
    }
    LocalDht dht;
    REQUIRE(!dht.address.empty());
    {
        VolunteerRun volunteer{dht};
        REQUIRE(WaitFor([] { return VolunteerCount().running == 1; }, std::chrono::seconds(5)));
        StopVolunteering();
        CHECK(VolunteerCount().running == 0);
        SetVolunteering(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(VolunteerCount().running == 0);
    }
    ResetVolunteeringForTests();
}
#endif
#endif

// F3 (§12 any path to any path, as SSC): a direct by-code seat whose direct path to the room dies resumes through a
// member's lane in the same session. The creator seals its room traffic for that lane instead of the dead tuple, and the
// seat's datagrams through it reach the room as its own: both directions, the same seat. Red before F3: a direct seat
// had no session (InstallSeat stopped it) and nothing moved it.
// Enabled again: the carrier did answer the seat's member lane and carried its proof; the creator turned the proof
// away because it still heard the seat. The fixture dropped the dead tuple only in the room's datagram step, not in
// the tunnel step before it, so the seat's own direct-proof frames kept reaching the core (hub.cpp OnTunnel now has
// the same test-only drop). The rig rows co15 and co9 prove the feature on a network.
TEST_CASE("Admission: a direct seat that loses its path resumes through a member, both ways (0.3.2, F3)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    // The seat's member lane goes to the member's proved pair tuple, as in the product. Here that tuple is the
    // carrier's end on the fixture's pair wire, while the lane goes out on the real socket: the seat's engine maps
    // that wire end to the carrier's real loopback tuple (test builds only).
    const auto carrier_port = FreeLoopbackPort(static_cast<std::uint16_t>(20000 + std::random_device{}() % 40000));
    REQUIRE(carrier_port != 0);
    r.Open();
    REQUIRE(r.newcomer_port != carrier_port);
    Failure failure = Failure::None;
    auto carrier = r.Admitting();
    carrier.local_port = carrier_port;
    REQUIRE(r.Join(carrier, failure));
    REQUIRE(WaitFor([&] { return r.hub->MemberAdmission().nominations >= 1; }, std::chrono::seconds(20)));
    REQUIRE(WaitFor([&] { return r.engines[0]->Count().carrier_controls >= 1; }, std::chrono::seconds(10)));
    auto options = r.Admitting();
    options.local_port = r.newcomer_port; // the tuple the room drops once the direct path dies
    INFO(r.Dump());
    REQUIRE(r.Join(options, failure)); // directly: nothing is dropped yet
    REQUIRE(r.tunnels[1] != nullptr);
    CHECK(!r.tunnels[1]->Carried());
    REQUIRE(r.engines.size() >= 2);
    r.engines[1]->SetMemberTupleForTest(r.guest_ends[0], Endpoint{0x7F000001u, carrier_port});
    REQUIRE(WaitFor([&] { return r.hub->Seats().members == 3; }, std::chrono::seconds(5)));
    CHECK(r.Exchange(1, 5)); // on its own direct path
    r.drop->store(true);     // the direct path dies
    const bool moved = WaitFor(
        [&] {
            const auto path = r.tunnels[1]->Count();
            return path.sealed > 0 && path.opened > 0;
        },
        std::chrono::seconds(15));
    if (!moved) {
        const auto path = r.tunnels[1]->Count();
        const auto hub = r.hub->MemberAdmission();
        FAIL("the direct seat did not resume: sealed=" << path.sealed << " seal_refused=" << path.seal_refused
                                                       << " opened=" << path.opened << " open_dropped="
                                                       << path.open_dropped << " hub sealed=" << hub.sealed
                                                       << " opened=" << hub.opened << "\n"
                                                       << r.Dump());
    }
    CHECK(r.Exchange(1, 10)); // both ways through the member's lane
    CHECK(r.hub->Seats().members == 3); // the same seat, no second one
    CHECK(r.hub->MemberAdmission().sealed > 0);
    CHECK(r.hub->MemberAdmission().opened > 0);
    CHECK(Admitted(*r.guests[1]));
}

// co9 (Wi-Fi gone for three seconds): the direct seat's own link is silent for 3 s while its old tuple stays dead at
// the room. The proof and lanes of the first second went nowhere; after the silence the seat must ask again on its own
// (a new round after each give-up, as long as the resume is due). The fixture cannot give the seat a new port (the
// room's dead tuple also swallows the creator's answers), so the move itself is the rig's row co9; this case checks
// that the seat keeps asking.
TEST_CASE("Admission: a direct seat whose own link was silent for 3 s asks again (0.3.2, co9)",
          "[network][p2p][hub][admission]") {
    if (!HubAvailable() || !PairsAvailable()) {
        SUCCEED("built without the pair calls");
        return;
    }
    AdmissionRoom r;
    r.Open();
    Failure failure = Failure::None;
    auto carrier = r.Admitting();
    REQUIRE(r.Join(carrier, failure));
    auto options = r.Admitting();
    options.local_port = r.newcomer_port;
    INFO(r.Dump());
    REQUIRE(r.Join(options, failure));
    REQUIRE(r.tunnels[1] != nullptr);
    CHECK(!r.tunnels[1]->Carried());
    REQUIRE(WaitFor([&] { return r.hub->Seats().members == 3; }, std::chrono::seconds(5)));
    CHECK(r.Exchange(1, 5)); // on its own direct path
    const auto proofs = [&] {
        const auto dump = r.Dump();
        std::size_t count = 0;
        for (auto at = dump.find("proving the creator pair's direct tuple"); at != std::string::npos;
             at = dump.find("proving the creator pair's direct tuple", at + 1)) {
            ++count;
        }
        return count;
    };
    r.tunnels[1]->SetSilentForTest(true); // the seat's own link is gone
    r.drop->store(true);                  // and its old tuple stays dead at the room
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const auto during = proofs();
    r.tunnels[1]->SetSilentForTest(false); // the link is back
    const bool asked = WaitFor([&] { return proofs() > during; }, std::chrono::seconds(3));
    INFO(r.Dump());
    CHECK(asked); // a fresh proof after the silence, not only the one at the loss
    CHECK(r.hub->Seats().members == 3); // the seat is still held
}
