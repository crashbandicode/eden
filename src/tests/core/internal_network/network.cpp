// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include "core/hle/service/sockets/send_flags.h"
#include "core/hle/service/sockets/sockets.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/internal_network/network_interface.h"
#include "core/internal_network/socket_proxy.h"
#include "core/internal_network/sockets.h"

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

TEST_CASE("Automatic LAN Online guest TCP listen requires a host loopback bind", "[core][bsd-listen]") {
    using Network::Domain;
    using Network::Errno;
    using Network::Protocol;
    using Network::Type;
    Network::NetworkInstance network_instance;
    auto listener = std::make_shared<Network::Socket>();
    REQUIRE(listener->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    Service::Sockets::DescriptorTable::Entry entry{.socket = listener, .is_connection_based = true};

    SECTION("an unbound socket can bind loopback after a refused listen") {
        REQUIRE(entry.Listen(1, true) == Errno::INVAL);
        REQUIRE(listener->Bind({Domain::INET, {127, 0, 0, 1}, 0}) == Errno::SUCCESS);
        const auto [address, error] = listener->GetSockName();
        REQUIRE(error == Errno::SUCCESS);
        REQUIRE(address.portno != 0);
        REQUIRE(entry.Listen(1, true) == Errno::SUCCESS);

        Network::Socket client;
        REQUIRE(client.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
        REQUIRE(client.Connect(address) == Errno::SUCCESS);
        auto [peer, accepted] = listener->Accept();
        REQUIRE(accepted == Errno::SUCCESS);
        REQUIRE(peer.socket);
        REQUIRE(peer.sockaddr_in.ip[0] == 127);
        REQUIRE(listener->Close() == Errno::SUCCESS);
        REQUIRE(entry.Listen(1, true) == Errno::BADF);
    }

    SECTION("the host kernel never makes a wildcard or a LAN address listen") {
        std::vector<Network::IPv4Address> addresses{{0, 0, 0, 0}};
        for (const auto& iface : Network::GetAvailableNetworkInterfaces()) {
            const auto ip = Network::TranslateIPv4(iface.ip_address);
            if (ip[0] != 127 && ip[0] != 0) {
                addresses.push_back(ip);
                break;
            }
        }
        for (const auto& ip : addresses) {
            auto server = std::make_shared<Network::Socket>();
            REQUIRE(server->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
            REQUIRE(server->Bind({Domain::INET, ip, 0}) == Errno::SUCCESS);
            Service::Sockets::DescriptorTable::Entry bound{
                .socket = server, .is_connection_based = true};
            REQUIRE(bound.Listen(1, true) == Errno::INVAL);
            int listening = -1;
#ifdef _WIN32
            int length = sizeof(listening);
#else
            socklen_t length = sizeof(listening);
#endif
            REQUIRE(getsockopt(server->GetFD(), SOL_SOCKET, SO_ACCEPTCONN,
                               reinterpret_cast<char*>(&listening), &length) == 0);
            REQUIRE(listening == 0);
        }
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
