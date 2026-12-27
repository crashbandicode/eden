// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Test driver for decentralized rooms.
//   eden-p2p-tool bootstrap --port P                       a DHT node for offline tests (loopback allowed)
//   eden-p2p-tool host [options] --code-out FILE           create a room; the code goes to FILE only (rewritten
//                                                          whenever the secure room shows a new one)
//   eden-p2p-tool join [options] --code-in FILE            join with the code read from FILE
//   eden-p2p-tool roomcheck [--port P]                     ordinary room join (two members, client port 0) and a
//                                                          join to an unreachable endpoint, timed, and the raw
//                                                          hook cleanup checks (127.0.0.1 only)
// Options: --release-file FILE (pre-staged: start the session only once FILE exists; the code is read then),
//          --bootstrap HOST:PORT (repeatable; default: the public BitTorrent routers), --loopback,
//          --test-kdf, --port P, --min-nodes N, --nat-wait MS, --find-timeout MS, --room (hand off to an
//          Eden room and wait until both members are in it), --hold MS (keep the room up after that),
//          --trace (timing lines; endpoints only as tags keyed by the room secret, never addresses),
//          --routing-cache FILE (the persistent routing store over FILE, as the desktop setting enables it;
//          prints the record count before the session and after its single write; EDEN_P2P_COLD=1 still wins).
// Output never contains the code, addresses or ports: only phases, NAT classes, counts, timings and the
// step marks (MARK step=... ms=... src=...).

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "network/p2p/dht_node.h"
#include "network/p2p/routing_cache.h"
#include "network/p2p/session.h"

import network;

namespace P2P = Network::P2P;

namespace {

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

// --trace: timing lines for STATUS evidence. t is ms since the tool started (steady clock), wall is Unix ms
// (to align the two seats' traces; their clocks are NTP-synced, so alignment is inferred, not measured).
bool g_trace = false;
std::uint64_t g_trace_t0 = 0;

void TraceLine(const std::string& line) {
    if (!g_trace) {
        return;
    }
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    std::printf("TRACE t=%llu wall=%lld %s\n", static_cast<unsigned long long>(NowMs() - g_trace_t0),
                static_cast<long long>(wall), line.c_str());
    std::fflush(stdout);
}

const char* AddressClass(const P2P::Endpoint& ep) {
    const auto a = ep.ip >> 24;
    const auto b = (ep.ip >> 16) & 0xff;
    if (a == 127) {
        return "loopback";
    }
    if (a == 10 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168)) {
        return "private";
    }
    if (a == 100 && b >= 64 && b < 128) {
        return "cgnat";
    }
    return "public";
}

std::string DottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

struct Args {
    std::string mode;
    std::vector<std::string> bootstrap;
    bool loopback = false;
    bool test_kdf = false;
    bool room = false;
    int port = 0;
    int min_nodes = -1;
    long nat_wait = -1;
    long find_timeout = -1;
    long hold = 0;
    std::string code_out;
    std::string code_in;
    std::string release_file;
    std::string routing_cache;
};

/// Bounded file size and declared count only. A cold run never opens the path.
struct RoutingFileShape {
    long bytes = -1;
    int records = -1;
};

RoutingFileShape ReadRoutingFileShape(const std::string& path) {
    RoutingFileShape shape;
    std::vector<std::uint8_t> buf;
    auto storage = P2P::MakeFileRoutingStorage(path);
    if (storage->Read(buf, P2P::RoutingCacheMax + 1) != P2P::RoutingStorage::ReadResult::Ok) {
        return shape;
    }
    shape.bytes = static_cast<long>(buf.size());
    if (buf.size() >= 16 && buf.size() <= P2P::RoutingCacheMax && buf[0] == 'E' && buf[1] == 'D' &&
        buf[2] == 'R' && buf[3] == 'C') {
        shape.records = buf[8] | (buf[9] << 8);
    }
    return shape;
}

bool Parse(int argc, char** argv, Args& args) {
    if (argc < 2) {
        return false;
    }
    args.mode = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--loopback") {
            args.loopback = true;
        } else if (a == "--test-kdf") {
            args.test_kdf = true;
        } else if (a == "--room") {
            args.room = true;
        } else if (a == "--trace") {
            g_trace = true;
        } else if (a == "--bootstrap" && (v = next())) {
            args.bootstrap.emplace_back(v);
        } else if (a == "--port" && (v = next())) {
            args.port = std::atoi(v);
        } else if (a == "--min-nodes" && (v = next())) {
            args.min_nodes = std::atoi(v);
        } else if (a == "--nat-wait" && (v = next())) {
            args.nat_wait = std::atol(v);
        } else if (a == "--find-timeout" && (v = next())) {
            args.find_timeout = std::atol(v);
        } else if (a == "--hold" && (v = next())) {
            args.hold = std::atol(v);
        } else if (a == "--code-out" && (v = next())) {
            args.code_out = v;
        } else if (a == "--code-in" && (v = next())) {
            args.code_in = v;
        } else if (a == "--release-file" && (v = next())) {
            args.release_file = v;
        } else if (a == "--routing-cache" && (v = next())) {
            args.routing_cache = v;
        } else {
            std::fprintf(stderr, "bad argument: %s\n", a.c_str());
            return false;
        }
    }
    return true;
}

int RunBootstrap(const Args& args) {
    P2P::DhtNode node;
    std::string error;
    if (!node.Open(static_cast<std::uint16_t>(args.port), true, error)) {
        std::fprintf(stderr, "open failed: %s\n", error.c_str());
        return 2;
    }
    node.Bootstrap(args.bootstrap);
    std::printf("BOOTSTRAP ready\n");
    std::fflush(stdout);
    const auto stop_at = args.hold > 0 ? NowMs() + static_cast<std::uint64_t>(args.hold) : 0;
    while (stop_at == 0 || NowMs() < stop_at) {
        node.Poll(200, [](const P2P::Endpoint&, std::span<const std::uint8_t>) {});
    }
    return 0;
}

bool WaitFor(const std::function<bool()>& done, std::uint64_t timeout_ms) {
    const auto until = NowMs() + timeout_ms;
    while (!done()) {
        if (NowMs() >= until) {
            return false;
        }
        // 5 ms: the timing rows measure the hand-off, so polling must not add tens of ms.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

bool Admitted(const Network::RoomMember& member) {
    const auto state = member.GetState();
    return state == Network::RoomMember::State::Joined ||
           state == Network::RoomMember::State::Moderator;
}

int HandOff(P2P::Connection& c, const Args& args) {
    if (!Network::Init()) {
        std::printf("ROOM init failed\n");
        return 4;
    }
    int rc = 0;
    const auto t0 = NowMs();
    std::uint64_t created_ms = 0;
    int attempts = 0;
    {
        std::optional<Network::Room> room;
        Network::RoomMember member;
        // Membership is Joined/Moderator, not IsConnected() (which includes Joining).
        std::atomic<std::uint64_t> first_joined_ms{0};
        const auto state_handle = member.BindOnStateChanged([&](const Network::RoomMember::State& s) {
            TraceLine(std::string{"handoff state="} + Network::GetStateStr(s));
            if ((s == Network::RoomMember::State::Joined || s == Network::RoomMember::State::Moderator) &&
                first_joined_ms == 0) {
                first_joined_ms = NowMs() - t0;
            }
        });
        const auto error_handle = member.BindOnError([](const Network::RoomMember::Error& e) {
            TraceLine(std::string{"handoff error="} + Network::GetErrorStr(e));
        });
        if (c.role == P2P::Role::Host) {
            room.emplace();
            if (c.responder) {
                room->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c.responder));
            }
            if (!room->SetAllowedPeers({{DottedIp(c.peer.ip), c.peer.port}, {"127.0.0.1", 0}}) ||
                !room->Create("Direct connection", "", "", c.local_port, c.room_password, 2, "", {}, {},
                              std::move(c.socket))) { // adopts the adapter's socket
                std::printf("ROOM create failed\n");
                return 4;
            }
            created_ms = NowMs() - t0;
            TraceLine("handoff room_bound");
            attempts = 1;
            TraceLine("handoff join_call attempt=1");
            member.Join("p2p-host", "127.0.0.1", c.local_port, 0, Network::NoPreferredIP,
                        c.room_password);
            TraceLine("handoff join_return attempt=1 connected=" +
                      std::to_string(member.IsConnected() ? 1 : 0));
        } else {
            // The host's room needs a moment to start; ENet retries the connect itself. The first Join adopts the
            // adapter's socket; a retry reuses that client (same port), so nothing is bound again.
            const auto ip = DottedIp(c.peer.ip);
            for (attempts = 0; attempts < 3 && !member.IsConnected();) {
                ++attempts;
                TraceLine("handoff join_call attempt=" + std::to_string(attempts));
                if (c.responder) {
                    member.SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c.responder));
                }
                member.Join("p2p-guest", ip.c_str(), c.peer.port, c.local_port,
                            Network::NoPreferredIP, c.room_password, "", std::move(c.socket));
                TraceLine("handoff join_return attempt=" + std::to_string(attempts) +
                          " connected=" + std::to_string(member.IsConnected() ? 1 : 0));
                WaitFor([&] { return member.IsConnected(); }, 3000);
            }
        }
        // A refusal from the room ends the wait at once (the state is Idle with a reason).
        const bool joined = WaitFor([&] { return Admitted(member) || member.GetJoinRefusal(); }, 15000) &&
                            Admitted(member);
        const auto joined_ms = NowMs() - t0;
        TraceLine("handoff joined=" + std::to_string(joined ? 1 : 0));
        if (const auto refusal = member.GetJoinRefusal()) {
            std::printf("ROOM refused=%s\n", Network::GetErrorStr(*refusal));
        }
        const bool both = joined && WaitFor(
            [&] { return Admitted(member) && member.GetMemberCount() == 2; }, 60000);
        if (both && c.timeline) {
            c.timeline->MarkOnce("room_admitted", "room"); // timing mark
        }
        const auto members = static_cast<std::size_t>(member.GetMemberCount());
        TraceLine("handoff members=" + std::to_string(members));
        if (c.responder) {
            // Admission (or giving up) ends the responder; the host retires on the real second member only.
            c.responder->Retire();
            if (room) {
                room->ClearRawIntercept();
            } else {
                member.ClearRawIntercept();
            }
            const auto s = c.responder->GetStats();
            TraceLine("handoff responder replies=" + std::to_string(s.replies) +
                      " send_failures=" + std::to_string(s.send_failures) + " consumed=" +
                      std::to_string(s.consumed) + " ignored=" + std::to_string(s.ignored) +
                      " expired=" + std::to_string(s.expired ? 1 : 0) +
                      " peer_ack=" + std::to_string(s.peer_ack) +
                      " other_ack=" + std::to_string(s.other_ack) +
                      " ignored_probe=" + std::to_string(s.ignored_probe) +
                      " other_type=" + std::to_string(s.other_type) +
                      " wrong_tuple=" + std::to_string(s.wrong_tuple) +
                      " inactive=" + std::to_string(s.inactive));
        }
        std::printf("ROOM joined=%d members=%zu handoff_ms=%llu create_ms=%llu joined_ms=%llu "
                    "state_joined_ms=%llu attempts=%d\n",
                    joined ? 1 : 0, members,
                    static_cast<unsigned long long>(NowMs() - t0),
                    static_cast<unsigned long long>(created_ms),
                    static_cast<unsigned long long>(joined_ms),
                    static_cast<unsigned long long>(first_joined_ms.load()), attempts);
        std::fflush(stdout);
        rc = both ? 0 : 5;
        if (both && args.hold > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(args.hold));
        }
        member.Unbind(state_handle);
        member.Unbind(error_handle);
        member.Leave();
        if (room) {
            room->Destroy();
        }
    }
    Network::Shutdown();
    return rc;
}

// Regression evidence for RoomMember::Join (80235c4489): an ordinary join (client port 0, no allowlist) of two
// members, and a join to an endpoint where nothing listens, both on 127.0.0.1. Prints timings and states only.
int RunRoomCheck(const Args& args) {
    if (!Network::Init()) {
        std::printf("ROOMCHECK init failed\n");
        return 4;
    }
    const auto port = static_cast<std::uint16_t>(args.port != 0 ? args.port : 41234);
    int rc = 0;
    {
        Network::Room room;
        if (!room.Create("Room check", "", "", port, "", 4)) {
            std::printf("ROOMCHECK create failed\n");
            Network::Shutdown();
            return 4;
        }
        Network::RoomMember a;
        Network::RoomMember b;
        const auto ta = NowMs();
        a.Join("check-a", "127.0.0.1", port);
        const auto join_a_ms = NowMs() - ta;
        const auto tb = NowMs();
        b.Join("check-b", "127.0.0.1", port);
        const auto join_b_ms = NowMs() - tb;
        const bool joined = WaitFor([&] { return a.GetState() == Network::RoomMember::State::Joined ||
                                                 a.GetState() == Network::RoomMember::State::Moderator; },
                                    5000) &&
                            WaitFor([&] { return b.GetState() == Network::RoomMember::State::Joined ||
                                                 b.GetState() == Network::RoomMember::State::Moderator; },
                                    5000);
        const bool both = joined && WaitFor(
            [&] {
                return Admitted(a) && Admitted(b) && a.GetMemberCount() == 2 &&
                       b.GetMemberCount() == 2;
            }, 5000);
        std::printf("ROOMCHECK ordinary joined=%d members_a=%zu members_b=%zu join_a_ms=%llu join_b_ms=%llu "
                    "state_a=%s state_b=%s\n",
                    joined ? 1 : 0, static_cast<std::size_t>(a.GetMemberCount()),
                    static_cast<std::size_t>(b.GetMemberCount()),
                    static_cast<unsigned long long>(join_a_ms), static_cast<unsigned long long>(join_b_ms),
                    Network::GetStateStr(a.GetState()), Network::GetStateStr(b.GetState()));
        rc = both ? 0 : 5;
        a.Leave();
        b.Leave();
        room.Destroy();
    }
    {
        // Nothing listens on port + 1 (the room above is gone; only its own port was ever bound).
        Network::RoomMember c;
        std::atomic<int> error{-1};
        const auto handle = c.BindOnError([&](const Network::RoomMember::Error& e) { error = static_cast<int>(e); });
        const auto t0 = NowMs();
        c.Join("check-c", "127.0.0.1", static_cast<std::uint16_t>(port + 1));
        const auto elapsed = NowMs() - t0;
        const bool could_not = error == static_cast<int>(Network::RoomMember::Error::CouldNotConnect);
        std::printf("ROOMCHECK unreachable elapsed_ms=%llu state=%s error=%s\n",
                    static_cast<unsigned long long>(elapsed), Network::GetStateStr(c.GetState()),
                    could_not ? "CouldNotConnect" : "other");
        c.Unbind(handle);
        if (!could_not || elapsed > 5200 || c.IsConnected()) {
            rc = rc == 0 ? 6 : rc;
        }
    }
    {
        // Raw-intercept hook cleanup. A hook whose join cannot bind (the port is the room's), and one whose room cannot
        // be created (the port is taken), must be released at once. Ten hooked direct joins in a row (more than
        // the registry's 8 slots) must each install, join and be released again on Leave.
        const auto make_hook = [](std::weak_ptr<void>& watch) {
            Network::RawIntercept hook;
            hook.on_datagram = [](void*, std::uint32_t, std::uint16_t, const std::uint8_t*, std::size_t,
                                  const std::uint8_t**, std::size_t*) noexcept { return false; };
            auto context = std::make_shared<int>(0);
            watch = context;
            hook.context = std::move(context);
            return hook;
        };
        Network::Room room;
        if (!room.Create("Room check", "", "", port, "", 16)) {
            std::printf("ROOMCHECK hooks create failed\n");
            rc = rc == 0 ? 7 : rc;
        } else {
            std::weak_ptr<void> w_bind;
            Network::RoomMember d;
            d.SetRawIntercept(make_hook(w_bind));
            d.Join("check-d", "127.0.0.1", port, port); // the room holds this port: the bind fails
            const bool bind_failed = d.GetState() == Network::RoomMember::State::Idle;
            const bool bind_released = w_bind.expired();

            std::weak_ptr<void> w_room;
            Network::Room taken;
            const bool set = taken.SetRawIntercept(make_hook(w_room));
            const bool create_failed = !taken.Create("Room check 2", "", "", port, "", 4);
            const bool room_released = w_room.expired();

            int cycles_ok = 0;
            for (int i = 0; i < 10; ++i) {
                std::weak_ptr<void> w;
                Network::RoomMember e;
                e.SetRawIntercept(make_hook(w));
                e.Join("check-e" + std::to_string(i), "127.0.0.1", port,
                       static_cast<std::uint16_t>(port + 2 + i));
                const bool installed = !w.expired(); // held by the registry while joined
                const bool in = WaitFor([&] { return e.GetState() == Network::RoomMember::State::Joined ||
                                                     e.GetState() == Network::RoomMember::State::Moderator; },
                                        5000);
                e.Leave();
                if (installed && in && w.expired()) {
                    ++cycles_ok;
                }
            }
            // Afterwards an ordinary member (no hook, client port 0) still joins.
            Network::RoomMember f;
            f.Join("check-f", "127.0.0.1", port);
            const bool ordinary = WaitFor([&] { return f.GetState() == Network::RoomMember::State::Joined ||
                                                       f.GetState() == Network::RoomMember::State::Moderator; },
                                          5000);
            f.Leave();
            std::printf("ROOMCHECK hooks bind_failed=%d bind_released=%d room_set=%d room_create_failed=%d "
                        "room_released=%d cycles_ok=%d/10 ordinary_after=%d\n",
                        bind_failed ? 1 : 0, bind_released ? 1 : 0, set ? 1 : 0, create_failed ? 1 : 0,
                        room_released ? 1 : 0, cycles_ok, ordinary ? 1 : 0);
            if (!bind_failed || !bind_released || !set || !create_failed || !room_released || cycles_ok != 10 ||
                !ordinary) {
                rc = rc == 0 ? 7 : rc;
            }
            room.Destroy();
        }
    }
    std::fflush(stdout);
    Network::Shutdown();
    return rc;
}

int RunSession(const Args& args) {
    P2P::SessionOptions options;
    options.allow_legacy_for_tests = true;
    options.ApplyTestEnvironment();
    options.bootstrap_nodes = args.bootstrap;
    options.allow_loopback = args.loopback;
    if (args.loopback) {
        options.min_value_reporters = 1; // a one-node test DHT
    }
    if (args.port != 0) {
        options.local_port = static_cast<std::uint16_t>(args.port);
    }
    if (args.test_kdf) {
        options.kdf = P2P::TestKdfParams;
    }
    if (!args.routing_cache.empty()) {
        options.routing_store = P2P::ProcessRoutingStore(args.routing_cache);
        const auto before = options.routing_cold ? RoutingFileShape{} : ReadRoutingFileShape(args.routing_cache);
        std::printf("ROUTING before bytes=%ld records=%d cold=%d\n", before.bytes, before.records,
                    options.routing_cold ? 1 : 0);
        std::fflush(stdout);
    }
    // --min-nodes is accepted for old scripts and ignored: the session no longer waits for a node count.
    if (args.nat_wait >= 0) {
        options.nat_wait_ms = static_cast<std::uint64_t>(args.nat_wait);
    }
    if (args.find_timeout >= 0) {
        options.guest_find_timeout_ms = static_cast<std::uint64_t>(args.find_timeout);
        options.host_lifetime_ms = static_cast<std::uint64_t>(args.find_timeout);
    }

    const auto t_start = NowMs();
    if (g_trace) {
        options.trace = TraceLine;
    }
    options.on_candidate = [t_start](const char* source, const P2P::Endpoint& ep) {
        std::printf("CANDIDATE t=%llu source=%s class=%s\n",
                    static_cast<unsigned long long>(NowMs() - t_start), source, AddressClass(ep));
        std::fflush(stdout);
    };

    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    std::optional<P2P::Connection> result;
    P2P::Failure failure = P2P::Failure::None;
    const auto t0 = NowMs();

    const auto on_progress = [t0](const P2P::Progress& p) {
        std::printf("PHASE t=%llu %s nodes=%d samples=%d nat=%s peer_nat=%s candidates=%d values=%d reports=%d searches=%d lan_broadcast=%d\n",
                    static_cast<unsigned long long>(NowMs() - t0), P2P::Describe(p.phase),
                    p.dht_nodes, p.nat_samples, P2P::ToString(p.local_nat),
                    P2P::ToString(p.peer_nat), p.candidates, p.peer_values, p.peer_value_reports,
                    p.searches, p.lan_broadcast ? 1 : 0);
        std::fflush(stdout);
    };
    const auto on_done = [&](std::optional<P2P::Connection> c, P2P::Failure f) {
        std::lock_guard lock{mutex};
        result = std::move(c);
        failure = f;
        done = true;
        cv.notify_all();
    };

    if (!args.release_file.empty()) {
        // Pre-staged: the process is loaded and waiting; the harness releases it at the exact moment it wants
        // the session to start (e.g. the host's first ACK). The session's own start trace follows at once.
        TraceLine("staged");
        while (!std::ifstream{args.release_file}.good()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        TraceLine("released");
    }
    options.on_mark = [](std::string_view step, std::uint64_t ms, std::string_view source) {
        std::printf("MARK step=%.*s ms=%llu src=%.*s\n", static_cast<int>(step.size()), step.data(),
                    static_cast<unsigned long long>(ms), static_cast<int>(source.size()), source.data());
        std::fflush(stdout);
    };
    std::unique_ptr<P2P::Session> session;
    std::string written; // the code last written to --code-out (never printed)
    if (args.mode == "host") {
        session = P2P::Session::Host(options, on_progress, on_done);
    } else {
        std::string code;
        std::ifstream{args.code_in} >> code;
        session = P2P::Session::Join(code, options, on_progress, on_done);
    }
    std::printf("PROTOCOL %s\n", session->SecureRoom() ? "secure-v3" : "legacy-edp2");
    std::fflush(stdout);

    {
        std::unique_lock lock{mutex};
        while (!cv.wait_for(lock, std::chrono::milliseconds(20), [&] { return done; })) {
            if (args.mode != "host") {
                continue;
            }
            // The host's code goes to --code-out only, whenever a new one is shown (it rotates on the adapter's schedule).
            const auto shown = session->CodeDisplaySnapshot();
            if (shown.HasCode() && shown.code != written) {
                written = shown.code;
                const auto tmp = args.code_out + ".tmp";
                std::ofstream{tmp} << written << '\n';
                std::rename(tmp.c_str(), args.code_out.c_str());
                session->Timeline()->Mark("code_shown", "ui");
                std::printf("CODE shown remaining_s=%u\n", shown.remaining_seconds.value_or(0));
                std::fflush(stdout);
            }
        }
    }
    session.reset();
    if (options.routing_store) {
        // The session's worker has committed its one snapshot by now (the attempt's destructor).
        const auto after = options.routing_cold ? RoutingFileShape{} : ReadRoutingFileShape(args.routing_cache);
        const auto stats = options.routing_store->GetStats();
        std::printf("ROUTING after bytes=%ld records=%d reads=%u writes=%u write_failures=%u\n", after.bytes,
                    after.records, stats.reads, stats.writes, stats.write_failures);
        std::fflush(stdout);
    }

    if (!result) {
        std::printf("RESULT failed: %s\n", P2P::Describe(failure));
        return 3;
    }
    std::printf("RESULT connected role=%s local_nat=%s peer_nat=%s peer_class=%s punch_ms=%llu "
                "total_ms=%llu\n",
                result->role == P2P::Role::Host ? "host" : "guest", P2P::ToString(result->local_nat),
                P2P::ToString(result->peer_nat), AddressClass(result->peer),
                static_cast<unsigned long long>(result->punch_ms),
                static_cast<unsigned long long>(NowMs() - t0));
    std::fflush(stdout);
    return args.room ? HandOff(*result, args) : 0;
}

} // namespace

int main(int argc, char** argv) {
    g_trace_t0 = NowMs();
    Args args;
    if (!Parse(argc, argv, args) ||
        (args.mode != "bootstrap" && args.mode != "host" && args.mode != "join" && args.mode != "roomcheck") ||
        (args.mode == "host" && args.code_out.empty()) ||
        (args.mode == "join" && args.code_in.empty())) {
        std::fprintf(stderr, "usage: eden-p2p-tool bootstrap|host|join|roomcheck [options]\n");
        return 1;
    }
    if (args.mode == "roomcheck") {
        return RunRoomCheck(args);
    }
    return args.mode == "bootstrap" ? RunBootstrap(args) : RunSession(args);
}
