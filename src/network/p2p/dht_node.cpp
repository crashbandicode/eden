// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/dht_node.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
using SocketLen = int;
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SocketLen = socklen_t;
#endif

#include "dht.h"
#include "monocypher.h"
#include "network/p2p/auth.h"
#include "network/p2p/os_random.h"

namespace Network::P2P {

namespace {

std::atomic<DhtNode*> g_active{nullptr};

// Desktop only: getaddrinfo cannot be cancelled, so it runs on a detached helper and the caller waits at most
// `timeout_ms`. A late answer is discarded with the shared state; nothing else outlives the call.
struct Resolution {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::vector<sockaddr_in> addresses;
};
std::optional<std::vector<sockaddr_in>> ResolveIpv4Bounded(const std::string& host, const std::string& service,
                                                           int timeout_ms) {
    auto state = std::make_shared<Resolution>();
    try {
        std::thread([state, host, service] {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo* result = nullptr;
            std::vector<sockaddr_in> found;
            const bool ok = getaddrinfo(host.c_str(), service.c_str(), &hints, &result) == 0;
            if (ok) {
                for (addrinfo* ai = result; ai && found.size() < 16; ai = ai->ai_next) {
                    if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
                        found.push_back(*reinterpret_cast<const sockaddr_in*>(ai->ai_addr));
                    }
                }
                freeaddrinfo(result);
            }
            std::lock_guard lock{state->mutex};
            state->ok = ok;
            state->addresses = std::move(found);
            state->done = true;
            state->cv.notify_all();
        }).detach();
    } catch (const std::system_error&) {
        return std::nullopt; // no thread available: treat as a failed lookup
    }
    std::unique_lock lock{state->mutex};
    if (!state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return state->done; }) ||
        !state->ok) {
        return std::nullopt;
    }
    return state->addresses;
}

#ifdef _WIN32
using Native = SOCKET;
constexpr Native InvalidNative = INVALID_SOCKET;
void CloseNative(Native s) {
    closesocket(s);
}
#else
using Native = int;
constexpr Native InvalidNative = -1;
void CloseNative(Native s) {
    close(s);
}
#endif

Native ToNative(std::intptr_t h) {
    return static_cast<Native>(h);
}

std::int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

Endpoint FromSockaddr(const sockaddr_in& sin) {
    return {ntohl(sin.sin_addr.s_addr), ntohs(sin.sin_port)};
}

sockaddr_in ToSockaddr(const Endpoint& ep) {
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(ep.ip);
    sin.sin_port = htons(ep.port);
    return sin;
}

void DhtCallback(void* closure, int event, const unsigned char* info_hash, const void* data,
                 size_t data_len) {
    if (!closure) {
        return;
    }
    if (event == DHT_EVENT_VALUES) {
        static_cast<DhtNode*>(closure)->OnValues(info_hash, data, data_len);
    } else if (event == DHT_EVENT_SEARCH_DONE) {
        static_cast<DhtNode*>(closure)->OnSearchDone(info_hash);
    }
}

} // namespace

std::vector<std::string> DefaultBootstrapNodes() {
    return {"router.bittorrent.com:6881", "dht.transmissionbt.com:6881", "router.utorrent.com:6881",
            "dht.libtorrent.org:25401"};
}

std::string ToString(const Endpoint& endpoint) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u", (endpoint.ip >> 24) & 255,
                  (endpoint.ip >> 16) & 255, (endpoint.ip >> 8) & 255, endpoint.ip & 255,
                  endpoint.port);
    return buf;
}

const char* ToString(NatClass nat_class) {
    switch (nat_class) {
    case NatClass::EndpointIndependent:
        return "endpoint-independent";
    case NatClass::EndpointDependent:
        return "symmetric";
    case NatClass::Inconsistent:
        return "inconsistent";
    case NatClass::Unknown:
    default:
        // Fewer than three DHT nodes reported an address within the time limit. Shown as is; never
        // treated as endpoint-independent.
        return "could not determine";
    }
}

DhtNode::DhtNode() {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
}

DhtNode::~DhtNode() {
    Close();
#ifdef _WIN32
    WSACleanup();
#endif
}

bool DhtNode::IsOpen() const {
    return socket_handle != -1;
}

bool DhtNode::Open(std::uint16_t port, bool allow_loopback, std::string& error) {
    DhtNode* expected = nullptr;
    if (!g_active.compare_exchange_strong(expected, this)) {
        error = "another decentralized room is already active";
        return false;
    }
    const Native s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == InvalidNative) {
        error = "could not create a UDP socket";
        g_active = nullptr;
        return false;
    }
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&sin), sizeof(sin)) != 0) {
        error = "could not bind the UDP port";
        CloseNative(s);
        g_active = nullptr;
        return false;
    }
    // Local discovery sends PROBEs to one directed broadcast address (SendBroadcast); without this option
    // the OS refuses such a send.
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
    SocketLen len = sizeof(sin);
    getsockname(s, reinterpret_cast<sockaddr*>(&sin), &len);
    local_port = ntohs(sin.sin_port);
    socket_handle = static_cast<std::intptr_t>(s);

    std::uint8_t id[20];
    if (!OsRandomBytes(id, sizeof(id))) {
        error = "no system randomness";
        Close();
        return false;
    }
    static const unsigned char version[4] = {'E', 'D', 0, 1};
    dht_allow_loopback = allow_loopback ? 1 : 0;
    // jech's trace contains addresses, so it exists only in developer builds configured with
    // EDEN_P2P_DHT_TRACE; shipped builds can never write it, whatever the environment says.
#ifdef EDEN_P2P_DHT_TRACE
    dht_debug = std::getenv("EDEN_P2P_DHT_DEBUG") != nullptr ? stderr : nullptr;
#else
    dht_debug = nullptr;
#endif
    if (dht_init(static_cast<int>(s), -1, id, version) < 0) {
        error = "could not start the DHT";
        Close();
        return false;
    }
    dht_started = true;
    sleep_until_ms = 0;
    Trace("bind port=" + std::string{port != 0 && local_port == port ? "requested" : "os"});
    return true;
}

void DhtNode::Close() {
    if (tracing && socket_handle != -1) {
        std::string counts;
        for (const auto& [what, n] : trace_counts) {
            counts += " [" + what + "]=" + std::to_string(n);
        }
        Trace("close" + counts);
        trace_counts.clear();
    }
    if (dht_started) {
        dht_uninit();
        dht_started = false;
    }
    if (socket_handle != -1) {
        CloseNative(ToNative(socket_handle));
        socket_handle = -1;
    }
    found.clear();
    running.clear();
    outstanding.clear();
    reports.clear();
    delivered.clear();
    DhtNode* self = this;
    g_active.compare_exchange_strong(self, nullptr);
}

int DhtNode::BootstrapOne(const std::string& entry) {
    const auto colon = entry.rfind(':');
    if (colon == std::string::npos || !dht_started) {
        return 0;
    }
    const std::string host = entry.substr(0, colon);
    const std::string service = entry.substr(colon + 1);
    const auto dns_start = NowMs();
    // Bounded: a hung resolver must not hold the session loop (and so a cancel) for long.
    const auto resolved = ResolveIpv4Bounded(host, service, DnsTimeoutMs);
    if (!resolved) {
        Trace("dns name=" + host + " ms=" + std::to_string(NowMs() - dns_start) + " failed-or-timeout");
        return 0;
    }
    int pinged = 0;
    for (const auto& sin : *resolved) {
        if (dht_ping_node(reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) >= 0) {
            ++pinged;
        }
    }
    Trace("dns name=" + host + " ms=" + std::to_string(NowMs() - dns_start) + " addrs=" +
          std::to_string(resolved->size()) + " pinged=" + std::to_string(pinged));
    return pinged;
}

int DhtNode::Bootstrap(const std::vector<std::string>& nodes) {
    int pinged = 0;
    for (const auto& entry : nodes) {
        pinged += BootstrapOne(entry);
    }
    return pinged;
}

int DhtNode::GoodNodes() const {
    if (!dht_started) {
        return 0;
    }
    int good = 0, dubious = 0;
    dht_nodes(AF_INET, &good, &dubious, nullptr, nullptr);
    return good;
}

int DhtNode::PingNodes(std::span<const Endpoint> nodes) {
    if (!dht_started) {
        return 0;
    }
    int pinged = 0;
    for (const auto& node : nodes) {
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(node.ip);
        sin.sin_port = htons(node.port);
        if (dht_ping_node(reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) >= 0) {
            ++pinged;
        }
    }
    return pinged;
}

std::uint32_t LocalAddressTowards(const Endpoint& remote) {
#ifdef _WIN32
    // Callable before any other Winsock user in the process (the game-less tool reaches the secure room's
    // LAN qualification before the adapter's or ENet's start-up). Without its own reference, socket() fails with
    // WSANOTINITIALISED whenever the DNS helper threads have not started yet, and the LAN path is silently off.
    struct WinsockRef {
        bool ok = false;
        WinsockRef() {
            WSADATA data{};
            ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }
        ~WinsockRef() {
            if (ok) {
                WSACleanup();
            }
        }
    } const winsock;
    if (!winsock.ok) {
        return 0;
    }
#endif
    const Native s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == InvalidNative) {
        return 0;
    }
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(remote.ip);
    to.sin_port = htons(remote.port);
    std::uint32_t result = 0;
    // A subnet's broadcast address is a route lookup too (R1152, PickLanSource): without SO_BROADCAST the OS
    // refuses to connect to it. The socket never sends; for any other address the option changes nothing.
    const int on = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
    // connect() on UDP only picks the route and source address.
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) {
        sockaddr_in local{};
        SocketLen len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            result = ntohl(local.sin_addr.s_addr);
        }
    }
    CloseNative(s);
    return result;
}

bool DhtNode::Search(const Id20& id, bool announce, bool implied_port, std::uint16_t port) {
    if (!dht_started) {
        return false;
    }
    // dht_search on a running search resets every node's state, so restarting a lookup before it ends
    // keeps it from ever reaching the closest nodes. Start again only after SEARCH_DONE (or a stall).
    const auto now = NowMs();
    const int label = tracing ? LabelOf(id) : -1;
    const auto it = running.find(id);
    if (it != running.end() && now < it->second + SearchStallMs) {
        if (label >= 0) {
            ++trace_counts["search skip-running " + trace.labels[label].second];
        }
        return true;
    }
    const bool stall = it != running.end();
    dht_announce_implied_port = implied_port ? 1 : 0;
    const std::uint16_t announce_port = port != 0 ? port : local_port;
    if (label >= 0) {
        // Before dht_search, which may already send queries: the time the lookup was requested.
        Trace("request id=" + trace.labels[label].second + " announce=" + (announce ? "1" : "0") +
              (stall ? " stall-restart" : ""));
    }
    in_dht_search = true;
    const int rc = dht_search(id.data(), announce ? announce_port : 0, AF_INET, DhtCallback, this);
    in_dht_search = false;
    dht_announce_implied_port = 1;
    if (label >= 0) {
        Trace("search id=" + trace.labels[label].second + " announce=" + (announce ? "1" : "0") +
              (stall ? " stall-restart" : "") + " rc=" + std::to_string(rc));
    }
    if (rc >= 0) {
        running[id] = now;
    }
    return rc >= 0;
}

void DhtNode::OnSearchDone(const std::uint8_t* info_hash) {
    Id20 id;
    std::memcpy(id.data(), info_hash, id.size());
    if (tracing) {
        if (const int label = LabelOf(id); label >= 0) {
            // "sync": SEARCH_DONE inside dht_search, before Search() records the id as running.
            Trace("done id=" + trace.labels[label].second + (in_dht_search ? " sync" : "") +
                  (running.contains(id) ? "" : " not-running"));
        }
    }
    running.erase(id);
}

void DhtNode::OnValues(const std::uint8_t* info_hash, const void* data, std::size_t size) {
    Id20 id;
    std::memcpy(id.data(), info_hash, id.size());
    const auto key = [](const Endpoint& e) { return (std::uint64_t{e.ip} << 16) | e.port; };
    auto& by_value = reports[id];
    auto& done = delivered[id];
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t off = 0; off + 6 <= size; off += 6) {
        Endpoint ep;
        ep.ip = (std::uint32_t{bytes[off]} << 24) | (std::uint32_t{bytes[off + 1]} << 16) |
                (std::uint32_t{bytes[off + 2]} << 8) | std::uint32_t{bytes[off + 3]};
        ep.port = static_cast<std::uint16_t>((bytes[off + 4] << 8) | bytes[off + 5]);
        if (!ep.IsValid() || done.contains(key(ep))) {
            continue;
        }
        // Some DHT nodes answer any get_peers with made-up values. A real announce sits on several of the
        // nodes closest to the id, so wait until nodes at enough distinct IPs report the same value. No
        // exceptions: a peer behind our own NAT is found by local discovery (lan.h), not by relaxing this.
        // Bounded memory: spam nodes can send any number of made-up values.
        if (!by_value.contains(key(ep)) && by_value.size() >= MaxValuesPerId) {
            continue;
        }
        auto& reporters = by_value[key(ep)];
        // Distinct reporter IPs, not ports: one host running many nodes counts once.
        if (reporters.size() < MaxReportersPerValue) {
            reporters.insert(current_from.ip);
        }
        if (reporters.size() >= min_reporters) {
            done.insert(key(ep));
            found[id].push_back(ep);
            if (tracing) {
                const int label = LabelOf(id);
                Trace("admit id=" + (label >= 0 ? trace.labels[label].second : std::string{"?"}) +
                      " value=" + Tag(ep) + " reporters=" + std::to_string(reporters.size()));
            }
        }
    }
}

void DhtNode::OnDhtSend(const Endpoint& to, std::span<const std::uint8_t> data, int send_rc) {
    std::optional<KrpcMeta> meta;
    std::uint8_t kind = 0;
    int label = -1;
    if (tracing) {
        const auto detail = ParseKrpcDetail(data);
        if (detail) {
            meta = detail->meta;
            kind = detail->query == "get_peers" ? 1 : detail->query == "announce_peer" ? 2 : 0;
            label = detail->info_hash ? LabelOf(*detail->info_hash) : -1;
            if (label >= 0 && kind != 0) {
                Trace("q " + detail->query + " id=" + trace.labels[label].second + " node=" + Tag(to) +
                      " tid=" + TidHex(detail->meta) + " sent=" + (send_rc == static_cast<int>(data.size()) ? "ok" : "err") +
                      (kind == 2 ? " toklen=" + std::to_string(detail->token_size) : std::string{}));
            } else if (meta->type == 'q') {
                ++trace_counts["tx " + (detail->query.empty() ? std::string{"?"} : detail->query)];
            } else if (meta->type == 'r' || meta->type == 'e') {
                // The answer to a labelled query traced as "in" (Poll): what this node gave back.
                const std::uint64_t key = (std::uint64_t{to.ip} << 16) | to.port;
                const auto it = std::find_if(served.begin(), served.end(), [&](const Query& q) {
                    return q.to == key && q.tid_size == meta->tid_size && q.tid == meta->tid;
                });
                if (it != served.end()) {
                    std::string tags;
                    for (std::size_t i = 0; i < detail->values.size(); ++i) {
                        tags += (i ? "," : "") + Tag(detail->values[i]);
                    }
                    Trace(std::string{"out "} + meta->type + " " + (it->kind == 1 ? "get_peers" : "announce_peer") +
                          " id=" + trace.labels[it->label].second + " to=" + Tag(to) +
                          " values=" + std::to_string(detail->values.size()) +
                          (tags.empty() ? "" : " vtags=" + tags) + " token=" + TokenClass(detail->token_size));
                    served.erase(it);
                }
            }
        } else {
            meta = ParseKrpcMeta(data); // tracing must never change what is recorded
        }
    } else {
        meta = ParseKrpcMeta(data);
    }
    if (!meta || meta->type != 'q' || meta->tid_size == 0) {
        return;
    }
    const auto now = NowMs();
    std::erase_if(outstanding, [now](const Query& q) { return now >= q.sent_ms + QueryLifetimeMs; });
    if (outstanding.size() >= MaxOutstanding) {
        outstanding.erase(outstanding.begin());
    }
    outstanding.push_back({(std::uint64_t{to.ip} << 16) | to.port, meta->tid, meta->tid_size, now, kind,
                           static_cast<std::int16_t>(label)});
}

std::optional<DhtNode::Query> DhtNode::MatchQuery(const Endpoint& from, const KrpcMeta& meta) {
    const std::uint64_t key = (std::uint64_t{from.ip} << 16) | from.port;
    const auto now = NowMs();
    const auto it = std::find_if(outstanding.begin(), outstanding.end(), [&](const Query& q) {
        return q.to == key && q.tid_size == meta.tid_size && q.tid == meta.tid && now < q.sent_ms + QueryLifetimeMs;
    });
    if (it == outstanding.end()) {
        return std::nullopt;
    }
    const Query q = *it;
    outstanding.erase(it);
    return q;
}

const char* DhtNode::TokenClass(int size) {
    // jech/dht keeps tokens shorter than 40 bytes (dht.c insert_search_node); 40 or more are dropped and that
    // node is never announced to.
    return size < 0 ? "none" : size == 0 ? "empty" : size < 40 ? "ok" : "long";
}

void DhtNode::TraceInventory(std::int64_t now) {
    // One line per labelled running search: jech's shortlist in rank order. Per node: tag, pings since its
    // last reply (p), replied (r), acked (a), token length kept (t; jech keeps only < 40), seconds since the
    // last unanswered request (q) and since the last reply (y), -1 for never. A search announces only once
    // the first 8 live nodes (p < 3) have replied, so the first unreplied live node is what it waits on.
    // sleep_due: ms until the timer pass jech asked for (negative: overdue).
    for (const auto& [id, started] : running) {
        const int label = LabelOf(id);
        if (label < 0) {
            continue;
        }
        dht_search_info info{};
        if (dht_search_inventory(id.data(), AF_INET, &info) != 0) {
            Trace("inv id=" + trace.labels[label].second + " missing");
            continue;
        }
        std::string nodes;
        int live = 0, live_replied = 0, tokens = 0;
        const char* waiting = "none";
        std::string waiting_on = "-";
        for (int i = 0; i < info.numnodes && i < DHT_INVENTORY_NODES; ++i) {
            const auto& n = info.nodes[i];
            Endpoint ep{};
            if (n.ss.ss_family == AF_INET) {
                sockaddr_in sin{};
                std::memcpy(&sin, &n.ss, sizeof(sin));
                ep = FromSockaddr(sin);
            }
            const bool is_live = n.pinged < 3;
            if (is_live && live < 8) {
                ++live;
                if (n.replied) {
                    ++live_replied;
                } else if (waiting_on == "-") {
                    waiting = "reply";
                    waiting_on = Tag(ep) + "#" + std::to_string(i);
                }
            }
            tokens += n.token_len > 0 ? 1 : 0;
            nodes += (i ? "," : "") + Tag(ep) + ":p" + std::to_string(n.pinged) + "r" + std::to_string(n.replied) +
                     "a" + std::to_string(n.acked) + "t" + std::to_string(n.token_len) + "q" +
                     std::to_string(n.request_age) + "y" + std::to_string(n.reply_age);
        }
        if (waiting_on == "-" && !info.done) {
            // The first 8 live nodes have replied: an announcing search now waits on acks, else on its next step.
            waiting = info.port_set && info.announcing ? "acks" : info.port_set ? "announce-step" : "step";
        }
        // Checked every second; logged when the blocker state changes (a transition) or every 10 s.
        const std::string key = std::string{waiting} + "|" + waiting_on + "|" + std::to_string(live_replied) + "|" +
                                std::to_string(live) + "|" + std::to_string(tokens) + "|" +
                                std::to_string(info.done) + "|" + std::to_string(info.announcing);
        auto& last = inventory_last[id];
        const bool changed = last.first != key;
        if (!changed && now < last.second + InventoryFullMs) {
            continue;
        }
        last = {key, now};
        Trace(std::string{"inv id="} + trace.labels[label].second + (changed ? " change=1" : " change=0") +
              " age_ms=" + std::to_string(now - started) +
              " step_age=" + std::to_string(info.step_age) + " done=" + std::to_string(info.done) +
              " announcing=" + std::to_string(info.announcing) + " port=" + std::to_string(info.port_set) +
              " n=" + std::to_string(info.numnodes) + " live8_replied=" + std::to_string(live_replied) + "/" +
              std::to_string(live) + " tokens=" + std::to_string(tokens) + " waiting=" + waiting +
              " on=" + waiting_on + " sleep_due=" + std::to_string(sleep_until_ms - now) + " nodes=" + nodes);
    }
}

std::string DhtNode::TidHex(const KrpcMeta& meta) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < meta.tid_size && i < meta.tid.size(); ++i) {
        out += hex[meta.tid[i] >> 4];
        out += hex[meta.tid[i] & 15];
    }
    return out.empty() ? "-" : out;
}

void DhtNode::SetTrace(TraceConfig config) {
    trace = std::move(config);
    tracing = static_cast<bool>(trace.sink);
}

std::string DhtNode::Tag(const Endpoint& endpoint) const {
    const std::uint8_t in[6] = {static_cast<std::uint8_t>(endpoint.ip >> 24),
                                static_cast<std::uint8_t>(endpoint.ip >> 16),
                                static_cast<std::uint8_t>(endpoint.ip >> 8),
                                static_cast<std::uint8_t>(endpoint.ip),
                                static_cast<std::uint8_t>(endpoint.port >> 8),
                                static_cast<std::uint8_t>(endpoint.port)};
    std::uint8_t out[4];
    crypto_blake2b_keyed(out, sizeof(out), trace.tag_key.data(), trace.tag_key.size(), in, sizeof(in));
    static constexpr char Hex[] = "0123456789abcdef";
    std::string s;
    for (const std::uint8_t b : out) {
        s.push_back(Hex[b >> 4]);
        s.push_back(Hex[b & 15]);
    }
    return s;
}

void DhtNode::Trace(const std::string& line) const {
    if (tracing) {
        trace.sink(line);
    }
}

int DhtNode::LabelOf(const Id20& id) const {
    for (std::size_t i = 0; i < trace.labels.size(); ++i) {
        if (trace.labels[i].first == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::vector<Endpoint> DhtNode::TakePeers(const Id20& id) {
    const auto it = found.find(id);
    if (it == found.end()) {
        return {};
    }
    auto out = std::move(it->second);
    found.erase(it);
    return out;
}

bool DhtNode::SendTo(const Endpoint& to, std::span<const std::uint8_t> data) {
    // Probes never go to special addresses (0/8, link-local, documentation, multicast, broadcast, ...).
    if (socket_handle == -1 || ScopeOf(to.ip) == AddressScope::Special) {
        return false;
    }
    if (tracing && IsP2PDatagram(data) && data.size() > 5) {
        const char* type = data[5] == 1 ? "probe" : "ack";
        ++trace_counts[std::string{"edp2 tx "} + type];
        const std::uint64_t key = (std::uint64_t{to.ip} << 16) | to.port | (data[5] == 1 ? 0 : (std::uint64_t{1} << 49));
        if (edp2_seen.insert(key).second) {
            static constexpr const char* Scopes[] = {"public", "private", "loopback", "special"};
            Trace(std::string{"edp2 tx first type="} + type + " to=" + Tag(to) +
                  " class=" + Scopes[static_cast<int>(ScopeOf(to.ip))]);
        }
    }
    const sockaddr_in sin = ToSockaddr(to);
    return sendto(ToNative(socket_handle), reinterpret_cast<const char*>(data.data()),
                  static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr*>(&sin),
                  sizeof(sin)) >= 0;
}

bool DhtNode::SendBroadcast(std::uint32_t broadcast_ip, std::uint16_t port, std::span<const std::uint8_t> data) {
    // Only our own handshake datagrams, only to the address PickBroadcast chose (checked by the caller), only
    // to a private directed broadcast (never 255.255.255.255).
    if (socket_handle == -1 || !IsP2PDatagram(data) || port == 0 ||
        ScopeOf(broadcast_ip) != AddressScope::Private) {
        return false;
    }
    const sockaddr_in sin = ToSockaddr(Endpoint{broadcast_ip, port});
    return sendto(ToNative(socket_handle), reinterpret_cast<const char*>(data.data()),
                  static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr*>(&sin),
                  sizeof(sin)) >= 0;
}

void DhtNode::Poll(int timeout_ms, const DatagramHandler& handler) {
    if (socket_handle == -1) {
        return;
    }
    const Native s = ToNative(socket_handle);
    std::int64_t now = NowMs();
    if (tracing && now >= next_table_trace_ms && dht_started) {
        int good = 0, dubious = 0;
        dht_nodes(AF_INET, &good, &dubious, nullptr, nullptr);
        Trace("table good=" + std::to_string(good) + " dubious=" + std::to_string(dubious) +
              " samples=" + std::to_string(nat.DistinctNodes()) + " searches=" + std::to_string(running.size()));
        next_table_trace_ms = now + 1000;
    }
    if (tracing && now >= next_inventory_trace_ms && dht_started) {
        TraceInventory(now);
        next_inventory_trace_ms = now + InventoryTraceMs;
    }
    std::int64_t wait = timeout_ms;
    if (sleep_until_ms > now && sleep_until_ms - now < wait) {
        wait = sleep_until_ms - now;
    } else if (sleep_until_ms != 0 && sleep_until_ms <= now) {
        wait = 0;
    }

    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(s, &readfds);
    timeval tv{};
    tv.tv_sec = static_cast<long>(wait / 1000);
    tv.tv_usec = static_cast<long>((wait % 1000) * 1000);
    const int ready = select(static_cast<int>(s) + 1, &readfds, nullptr, nullptr, &tv);

    // jech/dht parses with string functions, so the buffer must be NUL-terminated.
    std::uint8_t buf[4097];
    int got = 0;
    sockaddr_in from{};
    if (ready > 0) {
        SocketLen from_len = sizeof(from);
        got = static_cast<int>(recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf) - 1, 0,
                                        reinterpret_cast<sockaddr*>(&from), &from_len));
        if (got < 0 || from.sin_family != AF_INET) {
            got = 0;
        }
    }

    time_t tosleep = 0;
    if (got > 0) {
        buf[got] = 0;
        const std::span<const std::uint8_t> data{buf, static_cast<std::size_t>(got)};
        if (IsP2PDatagram(data)) {
            if (tracing) {
                const Endpoint src = FromSockaddr(from);
                const std::uint64_t key = (std::uint64_t{1} << 48) | (std::uint64_t{src.ip} << 16) | src.port;
                const char* type = data.size() > 5 && data[5] == 1 ? "probe" : "ack";
                ++trace_counts[std::string{"edp2 rx "} + type];
                if (edp2_seen.insert(key ^ (data[5] == 1 ? 0 : (std::uint64_t{1} << 49))).second) {
                    Trace(std::string{"edp2 rx first type="} + type + " from=" + Tag(src));
                }
            }
            handler(FromSockaddr(from), data);
        } else if (buf[0] == 'd') {
            const Endpoint src = FromSockaddr(from);
            std::optional<KrpcDetail> detail;
            std::optional<KrpcMeta> meta;
            if (tracing) {
                detail = ParseKrpcDetail(data);
                meta = detail ? std::optional<KrpcMeta>{detail->meta} : ParseKrpcMeta(data);
            } else {
                meta = ParseKrpcMeta(data);
            }
            // A BEP 42 sample counts only from a response to a query we sent to that very node (same
            // transaction id, within QueryLifetimeMs). Unsolicited messages and queries from others do not count.
            std::optional<Query> query;
            if (meta && (meta->type == 'r' || meta->type == 'e')) {
                query = MatchQuery(src, *meta);
            }
            if (meta && meta->type == 'r' && meta->ip && query) {
                nat.AddSample(src, *meta->ip);
                if (tracing && !self_traced && nat.PublicEndpoint()) {
                    self_traced = true;
                    // `local` is what a node that ignores implied_port would store for our announce: our public
                    // address with the announced (local) port. Lets a trace tell such entries from spam.
                    Trace("self value=" + Tag(*nat.PublicEndpoint()) +
                          " local=" + Tag(Endpoint{nat.PublicEndpoint()->ip, local_port}) +
                          " port_preserved=" + (nat.PublicEndpoint()->port == local_port ? "1" : "0") +
                          " nat=" + ToString(nat.Classify()));
                }
            }
            if (tracing && meta) {
                if (query && query->label >= 0 && query->kind != 0) {
                    const std::string& label = trace.labels[query->label].second;
                    const char* name = query->kind == 1 ? "get_peers" : "announce_peer";
                    // tid: the transaction id this reply matched; rip: a tag of the reporter's IP alone (port 0),
                    // so distinct reporter IPs can be counted; sent_ms: the matched query's send time (local t).
                    const std::string who = " node=" + Tag(src) + " rip=" + Tag(Endpoint{src.ip, 0}) +
                                            " tid=" + TidHex(*meta) +
                                            " rtt=" + std::to_string(NowMs() - query->sent_ms);
                    if (meta->type == 'e') {
                        Trace(std::string{"e "} + name + " id=" + label + who);
                    } else if (query->kind == 1 && detail) {
                        // Every value (the parser keeps at most 256 per reply).
                        std::string tags;
                        for (std::size_t i = 0; i < detail->values.size(); ++i) {
                            tags += (i ? "," : "") + Tag(detail->values[i]);
                        }
                        Trace(std::string{"r get_peers id="} + label + who +
                              " values=" + std::to_string(detail->values.size()) +
                              (tags.empty() ? "" : " vtags=" + tags) + " nodes=" + (detail->has_nodes ? "1" : "0") +
                              " token=" + TokenClass(detail->token_size) +
                              " toklen=" + std::to_string(detail->token_size));
                    } else {
                        Trace(std::string{"r "} + name + " id=" + label + who);
                    }
                } else if (meta->type == 'q' && detail && detail->info_hash &&
                           (detail->query == "get_peers" || detail->query == "announce_peer") &&
                           LabelOf(*detail->info_hash) >= 0) {
                    // Serving side (a node others query, e.g. a test's local DHT): a labelled query received; its
                    // answer is traced in OnDhtSend.
                    const int label = LabelOf(*detail->info_hash);
                    const std::uint8_t kind = detail->query == "get_peers" ? 1 : 2;
                    Trace("in " + detail->query + " id=" + trace.labels[label].second + " from=" + Tag(src) +
                          " tid=" + TidHex(*meta) +
                          (kind == 2 ? " toklen=" + std::to_string(detail->token_size) : std::string{}));
                    if (served.size() >= MaxOutstanding) {
                        served.erase(served.begin());
                    }
                    served.push_back({(std::uint64_t{src.ip} << 16) | src.port, meta->tid, meta->tid_size, NowMs(),
                                      kind, static_cast<std::int16_t>(label)});
                } else {
                    ++trace_counts[std::string{"rx "} + meta->type + (query ? " matched" : " unmatched")];
                }
            }
            current_from = FromSockaddr(from); // values callbacks run inside, for this packet
            dht_periodic(buf, static_cast<size_t>(got), reinterpret_cast<sockaddr*>(&from),
                         sizeof(from), &tosleep, DhtCallback, this);
            current_from = {};
            sleep_until_ms = NowMs() + static_cast<std::int64_t>(tosleep) * 1000;
        }
        // Anything else (stray ENet, scans) is dropped.
    } else if (sleep_until_ms == 0 || NowMs() >= sleep_until_ms) {
        dht_periodic(nullptr, 0, nullptr, 0, &tosleep, DhtCallback, this);
        sleep_until_ms = NowMs() + static_cast<std::int64_t>(tosleep) * 1000;
    }
}

} // namespace Network::P2P

// ---- Functions jech/dht requires from its user ----

extern "C" {

int dht_sendto(int sockfd, const void* buf, int len, int flags, const struct sockaddr* to,
               int tolen) {
    using namespace Network::P2P;
#ifdef _WIN32
    const int rc = sendto(static_cast<SOCKET>(sockfd), static_cast<const char*>(buf), len, flags, to, tolen);
#else
    const int rc = static_cast<int>(sendto(sockfd, buf, static_cast<size_t>(len), flags, to,
                                           static_cast<socklen_t>(tolen)));
#endif
    // Recorded after the send so the trace carries its result (the loop is single-threaded, so no reply can
    // be processed in between).
    if (DhtNode* node = g_active.load(); node && to && to->sa_family == AF_INET && len > 0 &&
                                         tolen >= static_cast<int>(sizeof(sockaddr_in))) {
        node->OnDhtSend(FromSockaddr(*reinterpret_cast<const sockaddr_in*>(to)),
                        {static_cast<const std::uint8_t*>(buf), static_cast<std::size_t>(len)}, rc);
    }
    return rc;
}

int dht_blacklisted(const struct sockaddr*, int) {
    return 0;
}

void dht_hash(void* hash_return, int hash_size, const void* v1, int len1, const void* v2, int len2,
              const void* v3, int len3) {
    crypto_blake2b_ctx ctx;
    std::uint8_t digest[64];
    crypto_blake2b_init(&ctx, sizeof(digest));
    crypto_blake2b_update(&ctx, static_cast<const std::uint8_t*>(v1), static_cast<size_t>(len1));
    crypto_blake2b_update(&ctx, static_cast<const std::uint8_t*>(v2), static_cast<size_t>(len2));
    crypto_blake2b_update(&ctx, static_cast<const std::uint8_t*>(v3), static_cast<size_t>(len3));
    crypto_blake2b_final(&ctx, digest);
    const int n = hash_size < 64 ? hash_size : 64;
    std::memcpy(hash_return, digest, static_cast<size_t>(n));
    if (hash_size > 64) {
        std::memset(static_cast<std::uint8_t*>(hash_return) + 64, 0, static_cast<size_t>(hash_size - 64));
    }
}

int dht_random_bytes(void* buf, size_t size) {
    return Network::P2P::OsRandomBytes(buf, size) ? static_cast<int>(size) : -1;
}

#if defined(_WIN32) && !defined(__MINGW32__)
int dht_gettimeofday(struct timeval* tv, struct timezone*) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    std::uint64_t t = (std::uint64_t{ft.dwHighDateTime} << 32) | ft.dwLowDateTime;
    t = (t - 116444736000000000ULL) / 10; // 100 ns since 1601 -> us since 1970
    tv->tv_sec = static_cast<long>(t / 1000000);
    tv->tv_usec = static_cast<long>(t % 1000000);
    return 0;
}
#endif

} // extern "C"
