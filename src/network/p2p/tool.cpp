// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Test driver for decentralized rooms.
//   eden-p2p-tool bootstrap --port P                       a DHT node for offline tests (loopback allowed)
//   eden-p2p-tool host [options] --code-out FILE           create a room; the code goes to FILE only
//   eden-p2p-tool join [options] --code-in FILE            join with the code read from FILE
//   eden-p2p-tool roomcheck [--port P]                     ordinary room join (two members, client port 0) and a
//                                                          join to an unreachable endpoint, timed (127.0.0.1 only)
// Options: --release-file FILE (pre-staged: start the session only once FILE exists; the code is read then),
//          --bootstrap HOST:PORT (repeatable; default: the public BitTorrent routers), --loopback,
//          --test-kdf, --port P, --min-nodes N, --nat-wait MS, --find-timeout MS, --room (hand off to an
//          Eden room and wait until both members are in it), --hold MS (keep the room up after that),
//          --trace (timing lines; endpoints only as tags keyed by the room secret, never addresses).
// Output never contains the code, addresses or ports: only phases, NAT classes, counts and timings.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "network/p2p/dht_node.h"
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
};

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
        // 5 ms: the timing rows measure the hand-off, so polling must not add tens of ms (R576 sweep).
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

bool Admitted(const Network::RoomMember& member) {
    const auto state = member.GetState();
    return state == Network::RoomMember::State::Joined ||
           state == Network::RoomMember::State::Moderator;
}

int HandOff(const P2P::Connection& c, const Args& args) {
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
                !room->Create("Direct connection", "", "", c.local_port, c.room_password, 2)) {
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
            // The host's room needs a moment to bind the punched port; ENet retries the connect itself.
            const auto ip = DottedIp(c.peer.ip);
            for (attempts = 0; attempts < 3 && !member.IsConnected();) {
                ++attempts;
                TraceLine("handoff join_call attempt=" + std::to_string(attempts));
                if (c.responder) {
                    member.SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c.responder));
                }
                member.Join("p2p-guest", ip.c_str(), c.peer.port, c.local_port,
                            Network::NoPreferredIP, c.room_password);
                TraceLine("handoff join_return attempt=" + std::to_string(attempts) +
                          " connected=" + std::to_string(member.IsConnected() ? 1 : 0));
                WaitFor([&] { return member.IsConnected(); }, 3000);
            }
        }
        const bool joined = WaitFor([&] { return Admitted(member); }, 15000);
        const auto joined_ms = NowMs() - t0;
        TraceLine("handoff joined=" + std::to_string(joined ? 1 : 0));
        const bool both = joined && WaitFor(
            [&] { return Admitted(member) && member.GetMemberCount() == 2; }, 60000);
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
    std::fflush(stdout);
    Network::Shutdown();
    return rc;
}

int RunSession(const Args& args) {
    P2P::SessionOptions options;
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
    std::unique_ptr<P2P::Session> session;
    if (args.mode == "host") {
        session = P2P::Session::Host(options, on_progress, on_done);
        if (!args.code_out.empty() && !session->Code().empty()) {
            const auto tmp = args.code_out + ".tmp";
            std::ofstream{tmp} << session->Code() << '\n';
            std::rename(tmp.c_str(), args.code_out.c_str());
        }
    } else {
        std::string code;
        std::ifstream{args.code_in} >> code;
        session = P2P::Session::Join(code, options, on_progress, on_done);
    }

    {
        std::unique_lock lock{mutex};
        cv.wait(lock, [&] { return done; });
    }
    session.reset();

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
