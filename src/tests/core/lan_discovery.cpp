// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/ldn/lan_discovery.h"

using namespace Service::LDN;

namespace {

// LANDiscovery keeps its state protected: a probe reaches it with no room, network interface or game. With no room
// member the replies it would send go nowhere.
struct Probe : LANDiscovery {
    using LANDiscovery::connected_clients;
    using LANDiscovery::GetStationCount;
    using LANDiscovery::network_info;
    using LANDiscovery::scan_results;
};

constexpr Ipv4Address Host{10, 13, 0, 1};
constexpr Ipv4Address Station{10, 13, 0, 2};

template <typename T>
std::vector<u8> Bytes(const T& value) {
    std::vector<u8> out(sizeof(value));
    std::memcpy(out.data(), &value, sizeof(value));
    return out;
}

std::vector<u8> Short(std::vector<u8> body) {
    body.resize(16);
    return body;
}

// A room envelope carries the sender's address as is; NodeInfo carries it reversed.
NodeInfo Node(Ipv4Address ip) {
    NodeInfo node{};
    node.mac_address.raw = {0x02, 0x00, ip[0], ip[1], ip[2], ip[3]};
    std::reverse(ip.begin(), ip.end());
    node.ipv4_address = ip;
    node.is_connected = 1;
    return node;
}

NetworkInfo Advertised(Ipv4Address host) {
    NetworkInfo info{};
    info.common.bssid = Node(host).mac_address;
    info.common.ssid = Ssid{"probe"};
    info.ldn.node_count_max = NodeCountMax;
    info.ldn.node_count = 1;
    info.ldn.nodes[0] = Node(host);
    return info;
}

::Network::LDNPacket Ldn(::Network::LDNPacketType type, Ipv4Address from, std::vector<u8> data) {
    ::Network::LDNPacket packet{};
    packet.type = type;
    packet.local_ip = from;
    packet.broadcast = false;
    packet.data = std::move(data);
    return packet;
}

} // namespace

TEST_CASE("LDN over a room: typed bodies are read only at full length", "[ldn][lan]") {
    using Type = ::Network::LDNPacketType;
    Probe lan;
    REQUIRE(lan.Initialize().IsSuccess());

    SECTION("short Connect and Disconnect bodies are refused, complete ones are taken") {
        lan.network_info.ldn.node_count_max = NodeCountMax;
        lan.SetState(State::AccessPointCreated);
        lan.ReceivePacket(Ldn(Type::Connect, Station, Short(Bytes(Node(Station)))));
        CHECK(lan.GetStationCount() == 0);
        CHECK(lan.connected_clients.empty());
        lan.ReceivePacket(Ldn(Type::Connect, Station, Bytes(Node(Station))));
        REQUIRE(lan.GetStationCount() == 1);
        REQUIRE(lan.connected_clients.size() == 1u);

        lan.ReceivePacket(Ldn(Type::Disconnect, Station, Short(Bytes(Node(Station)))));
        CHECK(lan.GetStationCount() == 1);
        CHECK(lan.connected_clients.size() == 1u);
        lan.ReceivePacket(Ldn(Type::Disconnect, Station, Bytes(Node(Station))));
        CHECK(lan.GetStationCount() == 0);
        CHECK(lan.connected_clients.empty());
    }

    SECTION("a short Sync body is refused, a complete one is taken") {
        lan.SetState(State::StationOpened);
        lan.ReceivePacket(Ldn(Type::SyncNetwork, Host, Short(Bytes(Advertised(Host)))));
        CHECK(lan.GetState() == State::StationOpened);
        lan.ReceivePacket(Ldn(Type::SyncNetwork, Host, Bytes(Advertised(Host))));
        CHECK(lan.GetState() == State::StationConnected);
    }

    SECTION("a short ScanResp body is refused, a complete one is taken") {
        lan.ReceivePacket(Ldn(Type::ScanResp, Host, Short(Bytes(Advertised(Host)))));
        CHECK(lan.scan_results.empty());
        lan.ReceivePacket(Ldn(Type::ScanResp, Host, Bytes(Advertised(Host))));
        CHECK(lan.scan_results.size() == 1u);
    }
}
