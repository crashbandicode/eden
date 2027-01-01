// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include "core/core.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/hle/service/sockets/send_flags.h"
#include "core/hle/service/sockets/sockets.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/internal_network/network_interface.h"
#include "core/internal_network/nso_lan.h"
#include "core/internal_network/socket_proxy.h"
#include "core/internal_network/sockets.h"

import common.settings;

namespace {
class SendProbe final : public Network::Socket {
public:
    Network::Errno SetNonBlock(bool enabled) override {
        switches.push_back(enabled);
        return Network::Errno::SUCCESS;
    }

    std::pair<s32, Network::Errno> Send(std::span<const u8> message, int flags) override {
        observed_flags = static_cast<u32>(flags);
        if (during_send) {
            during_send();
        }
        return {-1, Network::Errno::AGAIN};
    }

    std::pair<s32, Network::Errno> SendTo(u32 flags, std::span<const u8> message,
                                          const Network::SockAddrIn* address) override {
        return Send(message, static_cast<int>(flags));
    }

    u32 observed_flags{};
    std::vector<bool> switches;
    std::function<void()> during_send;
};
} // namespace

namespace Service::Sockets {
struct BsdTestAccess {
    static std::pair<s32, Errno> Socket(BSD_USA& bsd, Domain domain, Type type,
                                        Protocol protocol) {
        return bsd.SocketImpl(domain, type, protocol);
    }
    static Errno SetOption(BSD_USA& bsd, s32 fd, u32 level, u32 option, std::span<const u8> value) {
        return bsd.SetSockOptImpl(fd, level, static_cast<OptName>(option), value);
    }
    static Errno GetOption(BSD_USA& bsd, s32 fd, u32 level, u32 option, std::vector<u8>& value) {
        return bsd.GetSockOptImpl(fd, level, static_cast<OptName>(option), value);
    }
    static size_t Published() {
        return BSD_USA::file_descriptors.Sockets().size();
    }
};
} // namespace Service::Sockets

TEST_CASE("BSD airplane mode refuses stream sockets without publishing them",
          "[core][bsd-airplane]") {
    using Service::Sockets::BsdTestAccess;
    using Service::Sockets::Domain;
    using Service::Sockets::Errno;
    using Service::Sockets::Protocol;
    using Service::Sockets::Type;
    Network::NetworkInstance network_instance;
    Core::System system;
    Service::Sockets::BSD_USA bsd{system, "bsd:u", true};
    const bool saved_airplane_mode = Settings::values.airplane_mode.GetValue();
    Settings::values.airplane_mode.SetValue(true);
    const size_t published = BsdTestAccess::Published();

    // The refused sockets must not take descriptors: a published one stays open on the host
    // and receives every room ProxyPacket for the rest of the session.
    for (int attempt = 0; attempt < 5; ++attempt) {
        const auto [fd, error] =
            BsdTestAccess::Socket(bsd, Domain::INET, Type::STREAM, Protocol::TCP);
        CHECK(fd == -1);
        CHECK(error == Errno::NOTCONN);
    }
    CHECK(BsdTestAccess::Published() == published);

    // Datagram sockets are still allowed and take the lowest free descriptor.
    const auto [udp, udp_error] =
        BsdTestAccess::Socket(bsd, Domain::INET, Type::DGRAM, Protocol::UDP);
    CHECK(udp_error == Errno::SUCCESS);
    CHECK(udp == static_cast<s32>(published));
    CHECK(BsdTestAccess::Published() == published + 1);
    if (udp >= 0) {
        CHECK(bsd.CloseImpl(udp) == Errno::SUCCESS);
    }
    CHECK(BsdTestAccess::Published() == published);
    Settings::values.airplane_mode.SetValue(saved_airplane_mode);
}

TEST_CASE("BSD passes a datagram's hop limit to the host and back", "[core][bsd-hop-limit]") {
    using Service::Sockets::BsdTestAccess;
    using Service::Sockets::Errno;
    Network::NetworkInstance network_instance;
    Core::System system;
    Service::Sockets::BSD_USA bsd{system, "bsd:u", true};
    const auto [fd, error] = BsdTestAccess::Socket(bsd, Service::Sockets::Domain::INET, Service::Sockets::Type::DGRAM,
                                                   Service::Sockets::Protocol::UDP);
    REQUIRE(error == Errno::SUCCESS);
    constexpr u32 LevelIp = 0;
    constexpr u32 Ttl = 4;
    std::vector<u8> usual(4);
    REQUIRE(BsdTestAccess::GetOption(bsd, fd, LevelIp, Ttl, usual) == Errno::SUCCESS);
    CHECK(usual[0] > 4); // what the host gives a new socket

    std::vector<u8> read(4);
    CHECK(BsdTestAccess::SetOption(bsd, fd, LevelIp, Ttl, std::array<u8, 4>{4, 0, 0, 0}) == Errno::SUCCESS);
    CHECK(BsdTestAccess::GetOption(bsd, fd, LevelIp, Ttl, read) == Errno::SUCCESS);
    CHECK(read == std::vector<u8>{4, 0, 0, 0});
    CHECK(BsdTestAccess::SetOption(bsd, fd, LevelIp, Ttl, std::array<u8, 4>{}) == Errno::INVAL);
    CHECK(BsdTestAccess::SetOption(bsd, fd, LevelIp, Ttl, usual) == Errno::SUCCESS);
    CHECK(BsdTestAccess::GetOption(bsd, fd, LevelIp, Ttl, read) == Errno::SUCCESS);
    CHECK(read == usual);
    CHECK(bsd.CloseImpl(fd) == Errno::SUCCESS);
}

TEST_CASE("Network::Errors", "[core]") {
    Network::NetworkInstance network_instance; // initialize network

    Network::Socket socks[2];
    for (Network::Socket& sock : socks) {
        REQUIRE(sock.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                Network::Protocol::TCP) == Network::Errno::SUCCESS);
    }

    Network::SockAddrIn addr{
        Network::Domain::INET,
        {127, 0, 0, 1},
        1, // hopefully nobody running this test has something listening on port 1
    };
    REQUIRE(socks[0].Connect(addr) == Network::Errno::CONNREFUSED);

    std::vector<u8> message{1, 2, 3, 4};
    REQUIRE(socks[1].Recv(0, message).second == Network::Errno::NOTCONN);
}

TEST_CASE("Automatic LAN Online guest TCP listen uses host sockets", "[core][bsd-listen]") {
    using Network::Domain;
    using Network::Errno;
    using Network::Protocol;
    using Network::Type;
    Network::NetworkInstance network_instance;
    auto listener = std::make_shared<Network::Socket>();
    REQUIRE(listener->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    Service::Sockets::DescriptorTable::Entry entry{.socket = listener, .is_connection_based = true};

    SECTION("a wildcard bind listens on the host and accepts a local peer") {
        REQUIRE(listener->Bind({Domain::INET, {}, 0}) == Errno::SUCCESS);
        const auto [address, error] = listener->GetSockName();
        REQUIRE(error == Errno::SUCCESS);
        REQUIRE(address.portno != 0);
        REQUIRE(entry.Listen(1, true) == Errno::SUCCESS);
        int listening = 0;
#ifdef _WIN32
        int length = sizeof(listening);
#else
        socklen_t length = sizeof(listening);
#endif
        REQUIRE(getsockopt(listener->GetFD(), SOL_SOCKET, SO_ACCEPTCONN,
                           reinterpret_cast<char*>(&listening), &length) == 0);
        REQUIRE(listening != 0);

        Network::Socket client;
        REQUIRE(client.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
        REQUIRE(client.Connect({Domain::INET, {127, 0, 0, 1}, address.portno}) == Errno::SUCCESS);
        auto [peer, accepted] = listener->Accept();
        REQUIRE(accepted == Errno::SUCCESS);
        REQUIRE(peer.socket);
        REQUIRE(peer.sockaddr_in.ip[0] == 127);
        REQUIRE(Network::NsoLan::AllowsAcceptedPeer(peer.sockaddr_in));
        REQUIRE(listener->Close() == Errno::SUCCESS);
        REQUIRE(entry.Listen(1, true) == Errno::BADF);
    }

    SECTION("automatic datagrams and room-routed streams cannot listen") {
        auto datagram = std::make_shared<Network::Socket>();
        REQUIRE(datagram->Initialize(Domain::INET, Type::DGRAM, Protocol::UDP) == Errno::SUCCESS);
        REQUIRE(datagram->Bind({Domain::INET, {127, 0, 0, 1}, 0}) == Errno::SUCCESS);
        Service::Sockets::DescriptorTable::Entry udp{.socket = datagram};
        REQUIRE(udp.Listen(1, true) == Errno::INVAL);
        Service::Sockets::DescriptorTable::Entry room{
            .socket = std::make_shared<Network::ProxySocket>(), .is_connection_based = true};
        REQUIRE(room.Listen(1, true) == Errno::INVAL);
    }

    SECTION("ordinary listen still delegates to the native socket") {
        REQUIRE(listener->Bind({Domain::INET, {127, 0, 0, 1}, 0}) == Errno::SUCCESS);
        REQUIRE(entry.Listen(1, false) == Errno::SUCCESS);
    }
}

TEST_CASE("LAN Online extra destinations parse hostnames with optional ports", "[core]") {
    namespace Lan = Network::NsoLan;
    std::vector<std::string> rejected;
    const auto parsed = Lan::ParseExtraDestinations(
        "  Example.COM. ,*.foo.org;1.2.3.4:80-90\tapi.example.com:443\n"
        "bad_host host:0 host:90-80 :443 *. a..b x:65536 x:80- -x.org:1:2",
        &rejected);
    REQUIRE(parsed.size() == 4);
    REQUIRE(parsed[0].host == "example.com");
    REQUIRE_FALSE(parsed[0].subdomains);
    REQUIRE(parsed[0].first_port == 0);
    REQUIRE(parsed[1].host == "foo.org");
    REQUIRE(parsed[1].subdomains);
    REQUIRE(parsed[2].host == "1.2.3.4");
    REQUIRE(parsed[2].first_port == 80);
    REQUIRE(parsed[2].last_port == 90);
    REQUIRE(parsed[3].host == "api.example.com");
    REQUIRE(parsed[3].first_port == 443);
    REQUIRE(parsed[3].last_port == 443);
    REQUIRE(rejected == std::vector<std::string>{"bad_host", "host:0", "host:90-80", ":443", "*.",
                                                 "a..b", "x:65536", "x:80-", "-x.org:1:2"});
    REQUIRE(Lan::ParseExtraDestinations("").empty());
    REQUIRE(Lan::ParseExtraDestinations(" ,; ").empty());
}

// The fixture is process-wide and immutable. CTest runs this case in its own process.
TEST_CASE("Automatic LAN Online listeners, service redirects and extra destinations",
          "[.][bsd-automatic-bind]") {
    using Network::Domain;
    using Network::Errno;
    using Network::IPv4Address;
    using Network::Protocol;
    using Network::SockAddrIn;
    using Network::Type;
    namespace Lan = Network::NsoLan;
    Network::NetworkInstance network_instance;
    const IPv4Address loopback{127, 0, 0, 1};
    const SockAddrIn wildcard{Domain::INET, {}, 0};

    const auto directory = std::filesystem::current_path().root_path() / "eden-listen-test";
    nlohmann::json fixture{
        {"account_id", 1}, {"dns", nlohmann::json::object()},
        {"allowed_ips", {"127.0.0.1", "10.253.1.2", "10.254.0.1", "10.254.0.2"}},
        {"auto_transport", {{"instance_ip", "10.253.1.2"},
                            {"control_socket", (directory / "control.sock").generic_string()},
                            {"datagram_socket", (directory / "data.sock").generic_string()}}}};
    const std::array<SockAddrIn, 3> services{{
        {Domain::INET, {10, 254, 0, 1}, 443},
        {Domain::INET, {10, 254, 0, 1}, 60005},
        {Domain::INET, {10, 254, 0, 2}, 443},
    }};
    std::array<Network::Socket, 3> brokers;
    std::array<u16, 3> ports{};
    for (size_t i = 0; i < brokers.size(); ++i) {
        auto& broker = brokers[i];
        REQUIRE(broker.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
        REQUIRE(broker.Bind({Domain::INET, loopback, 0}) == Errno::SUCCESS);
        const auto [address, error] = broker.GetSockName();
        REQUIRE(error == Errno::SUCCESS);
        ports[i] = address.portno;
        REQUIRE(broker.Listen(1) == Errno::SUCCESS);
        fixture["port_redirects"].push_back({
            {"address", i == 2 ? "10.254.0.2" : "10.254.0.1"}, {"from", services[i].portno},
            {"to", address.portno}, {"target_address", "127.0.0.1"}});
    }

    REQUIRE(Lan::GetAutomaticTransport() == nullptr);
    Network::Socket ordinary;
    REQUIRE(ordinary.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(ordinary.Bind(Lan::BindAddress(wildcard, true)) == Errno::SUCCESS);
    const auto [ordinary_address, ordinary_error] = ordinary.GetSockName();
    REQUIRE(ordinary_error == Errno::SUCCESS);
    REQUIRE(ordinary_address.ip == IPv4Address{});

    REQUIRE(Lan::InstallAutomaticConfiguration(fixture.dump(), directory.generic_string()));
    REQUIRE(Lan::BindAddress(wildcard, false).ip == IPv4Address{});
    REQUIRE(Lan::BindAddress(wildcard, true).ip == IPv4Address{});
    const SockAddrIn instance{Domain::INET, {10, 253, 1, 2}, 50123};
    const auto own_address = Lan::BindAddress(instance, true);
    REQUIRE(own_address.portno == 50123);
    REQUIRE(own_address.ip == IPv4Address{});
    REQUIRE(Lan::BindAddress(instance, false).ip == instance.ip);

    auto server = std::make_shared<Network::Socket>();
    REQUIRE(server->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(server->Bind(Lan::BindAddress(wildcard, true)) == Errno::SUCCESS);
    const auto [bound, bound_error] = server->GetSockName();
    REQUIRE(bound_error == Errno::SUCCESS);
    REQUIRE(bound.ip == IPv4Address{});
    REQUIRE(bound.portno != 0);
    Service::Sockets::DescriptorTable::Entry entry{.socket = server, .is_connection_based = true};
    REQUIRE(entry.Listen(1, true) == Errno::SUCCESS);

    Network::Socket client;
    REQUIRE(client.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(client.Connect({Domain::INET, loopback, bound.portno}) == Errno::SUCCESS);
    auto [incoming, accept_error] = server->Accept();
    REQUIRE(accept_error == Errno::SUCCESS);
    REQUIRE(incoming.socket);
    REQUIRE(Lan::AllowsAcceptedPeer(incoming.sockaddr_in));

    // Other devices on the local network (a Switch, a phone) may connect; public peers may not.
    for (const IPv4Address peer : {IPv4Address{192, 168, 1, 50}, IPv4Address{10, 0, 0, 5},
                                   IPv4Address{172, 20, 1, 1}, IPv4Address{169, 254, 3, 4},
                                   IPv4Address{127, 0, 0, 2}}) {
        REQUIRE(Lan::AllowsAcceptedPeer({Domain::INET, peer, 40000}));
    }
    for (const IPv4Address peer : {IPv4Address{8, 8, 8, 8}, IPv4Address{172, 32, 0, 1},
                                   IPv4Address{192, 169, 0, 1}, IPv4Address{100, 64, 0, 1},
                                   IPv4Address{10, 253, 7, 8}, IPv4Address{10, 254, 0, 1}}) {
        REQUIRE_FALSE(Lan::AllowsAcceptedPeer({Domain::INET, peer, 40000}));
    }

    const SockAddrIn lan_address{Domain::INET, {192, 168, 1, 19}, 50123};
    REQUIRE(Lan::BindAddress(lan_address, true).ip == lan_address.ip);
    for (const auto& iface : Network::GetAvailableNetworkInterfaces()) {
        const auto ip = Network::TranslateIPv4(iface.ip_address);
        if (ip[0] == 127 || ip[0] == 0) {
            continue;
        }
        auto physical = std::make_shared<Network::Socket>();
        REQUIRE(physical->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
        REQUIRE(physical->Bind(Lan::BindAddress({Domain::INET, ip, 0}, true)) == Errno::SUCCESS);
        const auto [endpoint, error] = physical->GetSockName();
        REQUIRE(error == Errno::SUCCESS);
        REQUIRE(endpoint.ip == ip);
        Service::Sockets::DescriptorTable::Entry lan{.socket = physical, .is_connection_based = true};
        REQUIRE(lan.Listen(1, true) == Errno::SUCCESS);
        break;
    }

    // Outside destinations: only listed names (after resolution) and listed literals, on the
    // listed ports. Removing an entry revokes it immediately.
    const SockAddrIn api{Domain::INET, {198, 51, 100, 7}, 443};
    const SockAddrIn cdn{Domain::INET, {198, 51, 100, 8}, 8443};
    const SockAddrIn literal{Domain::INET, {203, 0, 113, 9}, 8050};
    Settings::values.lan_online_extra_destinations = std::string{""};
    REQUIRE_FALSE(Lan::RouteDestination(api, false));
    REQUIRE_FALSE(Lan::IsExtraDestinationHost("api.example.com"));
    Settings::values.lan_online_extra_destinations =
        std::string{"api.example.com:443, *.cdn.example.net; 203.0.113.9:8000-8100"};
    REQUIRE(Lan::IsExtraDestinationHost("API.Example.com."));
    REQUIRE(Lan::IsExtraDestinationHost("edge.cdn.example.net"));
    REQUIRE_FALSE(Lan::IsExtraDestinationHost("cdn.example.net"));
    REQUIRE_FALSE(Lan::IsExtraDestinationHost("example.com"));
    REQUIRE_FALSE(Lan::RouteDestination(api, false)); // Not resolved through the allowlist yet.
    const std::array<IPv4Address, 1> api_addresses{api.ip};
    Lan::RememberExtraDestination("api.example.com", api_addresses);
    const std::array<IPv4Address, 1> cdn_addresses{cdn.ip};
    Lan::RememberExtraDestination("Edge.CDN.example.net", cdn_addresses);
    const auto api_route = Lan::RouteDestination(api, false);
    REQUIRE(api_route);
    REQUIRE(api_route->ip == api.ip);
    REQUIRE(api_route->portno == 443);
    REQUIRE_FALSE(Lan::RouteDestination({Domain::INET, api.ip, 80}, false));
    REQUIRE_FALSE(Lan::RouteDestination(api, true)); // Automatic datagrams use the LAN broker.
    REQUIRE(Lan::RouteDestination(cdn, false));
    REQUIRE(Lan::RouteDestination(literal, false));
    REQUIRE_FALSE(Lan::RouteDestination({Domain::INET, literal.ip, 8101}, false));
    REQUIRE_FALSE(Lan::RouteDestination({Domain::INET, {198, 51, 100, 9}, 443}, false));
    REQUIRE_FALSE(Lan::AllowsAcceptedPeer({Domain::INET, api.ip, 40000}));
    Settings::values.lan_online_extra_destinations = std::string{"*.cdn.example.net"};
    REQUIRE_FALSE(Lan::RouteDestination(api, false));
    REQUIRE_FALSE(Lan::RouteDestination(literal, false));
    REQUIRE(Lan::RouteDestination(cdn, false));
    Settings::values.lan_online_extra_destinations = std::string{""};
    for (size_t i = 0; i < services.size(); ++i) {
        Network::Socket outbound;
        REQUIRE(outbound.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
        REQUIRE(outbound.Bind(Lan::BindAddress(wildcard, true)) == Errno::SUCCESS);
        const auto target = Lan::RouteDestination(services[i], false);
        REQUIRE(target);
        REQUIRE(target->ip == loopback);
        REQUIRE(target->portno == ports[i]);
        REQUIRE(outbound.Connect(*target) == Errno::SUCCESS);
        auto [connection, error] = brokers[i].Accept();
        REQUIRE(error == Errno::SUCCESS);
        REQUIRE(connection.socket);
        REQUIRE(connection.sockaddr_in.ip == loopback);
    }
}

TEST_CASE("BSD send preserves other flags and current descriptor state", "[core]") {
    for (const bool send_to : {false, true}) {
        for (const int scenario : {0, 1, 2, 3, 4}) {
            INFO("send_to=" << send_to << ", scenario=" << scenario);
            Service::Sockets::DescriptorTable descriptors;
            auto sender = std::make_shared<SendProbe>();
            const s32 initial_flags = scenario == 2 ? Network::FLAG_O_NONBLOCK : 0;
            const s32 fd = descriptors.Insert({sender, initial_flags, true});
            REQUIRE(fd >= 0);
            const auto descriptor = descriptors.Get(fd);
            REQUIRE(descriptor.has_value());
            if (scenario == 3) {
                sender->during_send = [&] {
                    REQUIRE(descriptors.SetFlags(fd, descriptor->serial, Network::FLAG_O_NONBLOCK));
                };
            } else if (scenario == 4) {
                sender->during_send = [&] {
                    REQUIRE(descriptors.Erase(fd, descriptor->serial));
                    REQUIRE(descriptors.Insert({std::make_shared<SendProbe>(), 0, true}) == fd);
                };
            }
            constexpr u32 other_flag = 0x20;
            const u32 flags = other_flag | (scenario == 0 ? 0 : Network::FLAG_MSG_DONTWAIT);
            const std::vector<u8> payload{1};
            const auto result = Service::Sockets::SendWithFlags(*descriptor, flags,
                                                                 payload, nullptr, send_to);
            REQUIRE(result.first == -1);
            REQUIRE(result.second == Network::Errno::AGAIN);
            REQUIRE(sender->observed_flags == flags);
            REQUIRE(sender->switches.empty());
        }
    }
}

TEST_CASE("BSD send honors MSG_DONTWAIT and preserves descriptor mode", "[core]") {
    using namespace std::chrono_literals;
    Network::NetworkInstance network_instance;

    for (const bool send_to : {false, true}) {
        for (const int mode : {0, 1, 2}) {
            const bool already_nonblocking = mode != 0;
            const bool alias_sets_mode = mode == 2;
            INFO("send_to=" << send_to << ", mode=" << mode);
            Network::Socket listener;
            REQUIRE(listener.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                        Network::Protocol::TCP) == Network::Errno::SUCCESS);
            REQUIRE(listener.SetRcvBuf(4096) == Network::Errno::SUCCESS);
            REQUIRE(listener.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
                    Network::Errno::SUCCESS);
            const auto [address, address_error] = listener.GetSockName();
            REQUIRE(address_error == Network::Errno::SUCCESS);
            REQUIRE(listener.Listen(1) == Network::Errno::SUCCESS);

            auto sender = std::make_shared<Network::Socket>();
            REQUIRE(sender->Initialize(Network::Domain::INET, Network::Type::STREAM,
                                       Network::Protocol::TCP) == Network::Errno::SUCCESS);
            REQUIRE(sender->SetSndBuf(4096) == Network::Errno::SUCCESS);
            REQUIRE(sender->Connect(address) == Network::Errno::SUCCESS);
            auto [peer, accept_error] = listener.Accept();
            REQUIRE(accept_error == Network::Errno::SUCCESS);
            REQUIRE(peer.socket != nullptr);

#ifdef _WIN32
            const DWORD timeout = 800;
#else
            const timeval timeout{0, 800000};
#endif
            REQUIRE(setsockopt(sender->GetFD(), SOL_SOCKET, SO_SNDTIMEO,
                               reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0);
            REQUIRE(sender->SetNonBlock(true) == Network::Errno::SUCCESS);
            const std::vector<u8> payload(16384, 0x5a);
            const auto fill_deadline = std::chrono::steady_clock::now() + 8s;
            int consecutive_full = 0;
            while (consecutive_full < 6 && std::chrono::steady_clock::now() < fill_deadline) {
                const auto [sent, error] = sender->Send(payload, 0);
                if (error == Network::Errno::AGAIN) {
                    REQUIRE(sent == -1);
                    ++consecutive_full;
                    std::this_thread::sleep_for(50ms);
                } else {
                    REQUIRE(error == Network::Errno::SUCCESS);
                    REQUIRE(sent > 0);
                    consecutive_full = 0;
                }
            }
            REQUIRE(consecutive_full == 6);
            REQUIRE(sender->SetNonBlock(already_nonblocking) == Network::Errno::SUCCESS);

            Service::Sockets::DescriptorTable descriptors;
            const s32 descriptor_flags =
                already_nonblocking && !alias_sets_mode ? Network::FLAG_O_NONBLOCK : 0;
            const s32 fd = descriptors.Insert({sender, descriptor_flags, true});
            REQUIRE(fd >= 0);
            const auto descriptor = descriptors.Get(fd);
            REQUIRE(descriptor.has_value());
            if (alias_sets_mode) {
                const s32 alias = descriptors.Insert(*descriptor);
                REQUIRE(alias != fd);
                const auto duplicate = descriptors.Get(alias);
                REQUIRE(duplicate.has_value());
                REQUIRE(duplicate->socket->SetNonBlock(true) == Network::Errno::SUCCESS);
                REQUIRE(descriptors.SetFlags(alias, duplicate->serial, Network::FLAG_O_NONBLOCK));
            }

            const auto start = std::chrono::steady_clock::now();
            const auto [sent, error] = Service::Sockets::SendWithFlags(
                *descriptor, Network::FLAG_MSG_DONTWAIT, payload, nullptr, send_to);
            const auto elapsed = std::chrono::steady_clock::now() - start;
            REQUIRE(sent == -1);
            REQUIRE(error == Network::Errno::AGAIN);
            REQUIRE(Service::Sockets::Translate(error) == Service::Sockets::Errno::AGAIN);
            REQUIRE(elapsed < 250ms);
#ifndef _WIN32
            const int host_flags = fcntl(sender->GetFD(), F_GETFL);
            REQUIRE(host_flags != -1);
            REQUIRE(((host_flags & O_NONBLOCK) != 0) == already_nonblocking);
#endif
            if (already_nonblocking) {
                const auto second_start = std::chrono::steady_clock::now();
                const auto second = Service::Sockets::SendWithFlags(
                    *descriptor, 0, payload, nullptr, send_to);
                REQUIRE(second.first == -1);
                REQUIRE(second.second == Network::Errno::AGAIN);
                REQUIRE(std::chrono::steady_clock::now() - second_start < 250ms);
            }
        }
    }
}

TEST_CASE("Room addressing pairs the virtual address with the room's own subnet",
          "[core][room-addressing]") {
    // Every address the room hands out (192.168.1.1 up to MaxConcurrentConnections) lies in one
    // subnet, gets that subnet's mask and gateway, and its broadcast address ends in 255, which is
    // what ProxySocket flags as a broadcast.
    for (u32 host = 1; host <= Network::MaxConcurrentConnections; ++host) {
        const Network::IPv4Address ip{192, 168, 1, static_cast<u8>(host)};
        const auto room = Network::MakeRoomAddressing(ip);
        REQUIRE(room.ip == ip);
        REQUIRE(room.subnet_mask == Network::IPv4Address{255, 255, 255, 0});
        REQUIRE(room.gateway == Network::IPv4Address{192, 168, 1, 1});

        Network::IPv4Address broadcast{};
        for (std::size_t i = 0; i < broadcast.size(); ++i) {
            broadcast[i] = static_cast<u8>(room.ip[i] | static_cast<u8>(~room.subnet_mask[i]));
            REQUIRE((room.gateway[i] & room.subnet_mask[i]) == (room.ip[i] & room.subnet_mask[i]));
        }
        REQUIRE(broadcast == Network::IPv4Address{192, 168, 1, 255});
    }

    // Outside a room the host interface keeps its own addressing.
    REQUIRE_FALSE(Network::GetRoomAddressing().has_value());
}

TEST_CASE("A room address is available only after the join reply", "[core][room-addressing]") {
    using State = Network::RoomMember::State;
    REQUIRE_FALSE(Network::HasRoomAddress(State::Uninitialized));
    REQUIRE_FALSE(Network::HasRoomAddress(State::Idle));
    REQUIRE_FALSE(Network::HasRoomAddress(State::Joining));
    REQUIRE(Network::HasRoomAddress(State::Joined));
    REQUIRE(Network::HasRoomAddress(State::Moderator));
}
