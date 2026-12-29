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
    using LANDiscovery::host_ip;
    using LANDiscovery::network_info;
    using LANDiscovery::node_info;
    using LANDiscovery::scan_results;
};

constexpr Ipv4Address Host{10, 13, 0, 1};
constexpr Ipv4Address Station{10, 13, 0, 2};
constexpr Ipv4Address Third{10, 13, 0, 3};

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

TEST_CASE("LDN over a room: native controls come from their sender, at full length", "[ldn][lan]") {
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
        lan.host_ip = Host;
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

    SECTION("a repeated Connect keeps one station and one Sync recipient") {
        lan.network_info.ldn.node_count_max = NodeCountMax;
        lan.SetState(State::AccessPointCreated);
        const auto connect = Ldn(Type::Connect, Station, Bytes(Node(Station)));
        lan.ReceivePacket(connect);
        REQUIRE(lan.GetStationCount() == 1);
        lan.ReceivePacket(connect);
        lan.ReceivePacket(connect);
        CHECK(lan.GetStationCount() == 1);
        CHECK(lan.connected_clients.size() == 1u);
    }

    SECTION("Sync and Destroy are taken from the selected host only") {
        lan.SetState(State::StationOpened);
        lan.host_ip = Host;
        lan.ReceivePacket(Ldn(Type::SyncNetwork, Third, Bytes(Advertised(Third))));
        CHECK(lan.GetState() == State::StationOpened);
        lan.ReceivePacket(Ldn(Type::SyncNetwork, Host, Bytes(Advertised(Host))));
        REQUIRE(lan.GetState() == State::StationConnected);

        lan.ReceivePacket(Ldn(Type::DestroyNetwork, Third, {}));
        CHECK(lan.GetState() == State::StationConnected);
        CHECK(lan.host_ip == Host);
        lan.ReceivePacket(Ldn(Type::DestroyNetwork, Host, {}));
        CHECK(lan.GetState() == State::StationOpened);
        CHECK_FALSE(lan.host_ip.has_value());
    }
}

TEST_CASE("LDN over a room: a leaving emulator sends its own native goodbye (R902)", "[ldn][lan]") {
    using Type = ::Network::LDNPacketType;
    Probe lan;
    REQUIRE(lan.Initialize().IsSuccess());
    std::vector<::Network::LDNPacket> sent;
    // The room carries a member's packet from its own seat: the far end sees the sender's room address.
    const auto carry = [](::Network::LDNPacket out, Ipv4Address seat, Probe& to) {
        out.local_ip = seat;
        to.ReceivePacket(out);
    };

    SECTION("a connected station's goodbye drops its station on the native host") {
        Probe host;
        REQUIRE(host.Initialize().IsSuccess());
        host.network_info.ldn.node_count_max = NodeCountMax;
        host.SetState(State::AccessPointCreated);
        host.ReceivePacket(Ldn(Type::Connect, Station, Bytes(Node(Station))));
        REQUIRE(host.GetStationCount() == 1);

        lan.node_info = Node(Station);
        lan.host_ip = Host;
        lan.SetState(State::StationConnected);
        lan.SendGoodbye([&](const ::Network::LDNPacket& out) {
            sent.push_back(out);
            carry(out, Station, host);
        });
        REQUIRE(sent.size() == 1u);
        CHECK(sent[0].type == Type::Disconnect);
        CHECK(sent[0].remote_ip == Host);
        CHECK(lan.GetState() == State::StationOpened); // as after the game's own Disconnect
        CHECK(host.GetStationCount() == 0);
        CHECK(host.connected_clients.empty());
    }

    SECTION("a created access point's goodbye: its stations see Destroy") {
        lan.network_info.ldn.node_count_max = NodeCountMax;
        lan.SetState(State::AccessPointCreated);
        lan.ReceivePacket(Ldn(Type::Connect, Station, Bytes(Node(Station))));
        REQUIRE(lan.GetStationCount() == 1);

        Probe station;
        REQUIRE(station.Initialize().IsSuccess());
        station.host_ip = Host;
        station.SetState(State::StationConnected);
        lan.SendGoodbye([&](const ::Network::LDNPacket& out) {
            sent.push_back(out);
            if (out.remote_ip == Station) {
                carry(out, Host, station);
            }
        });
        REQUIRE(sent.size() == 1u);
        CHECK(sent[0].type == Type::DestroyNetwork);
        CHECK(lan.GetState() == State::AccessPointOpened); // as after the game's own DestroyNetwork
        CHECK(lan.GetStationCount() == 0);
        CHECK(station.GetState() == State::StationOpened);
    }

    SECTION("in any other state there is no goodbye") {
        lan.host_ip = Host;
        lan.SetState(State::StationOpened);
        lan.SendGoodbye([&](const ::Network::LDNPacket& out) { sent.push_back(out); });
        CHECK(sent.empty());
        CHECK(lan.GetState() == State::StationOpened);
    }
}
TEST_CASE("LDN over a room: a host closes the station of a member that left the room (ghost slot)", "[ldn][lan]") {
    using Type = ::Network::LDNPacketType;
    constexpr Ipv4Address Fourth{10, 13, 0, 4};
    constexpr Ipv4Address Fifth{10, 13, 0, 5};
    int events = 0;
    Probe lan;
    REQUIRE(lan.Initialize([&events] { ++events; }).IsSuccess());
    lan.network_info.ldn.node_count_max = NodeCountMax;
    lan.SetState(State::AccessPointCreated);
    for (const auto& ip : {Station, Third, Fourth}) {
        lan.ReceivePacket(Ldn(Type::Connect, ip, Bytes(Node(ip))));
    }
    REQUIRE(lan.GetStationCount() == 3);
    REQUIRE(lan.network_info.ldn.node_count == 4);
    const auto has = [&lan](const Ipv4Address& ip) {
        return std::find(lan.connected_clients.begin(), lan.connected_clients.end(), ip) !=
               lan.connected_clients.end();
    };

    SECTION("a member that left: its station closes as if its Disconnect had arrived, once") {
        const auto before = events;
        lan.OnRoomMemberLeft();
        lan.OnRoomMembers({Host, Station, Fourth});
        CHECK(lan.GetStationCount() == 2);
        CHECK(lan.network_info.ldn.node_count == 3);
        CHECK_FALSE(has(Third));
        CHECK(has(Station));
        CHECK(has(Fourth));
        CHECK(events == before + 1); // the node change the game waits for
        // Checked once per leave: a later member list without a new leave closes nothing.
        lan.OnRoomMembers({Host});
        CHECK(lan.GetStationCount() == 2);
    }

    SECTION("a member list with no leave (a hand-over's restore) closes nothing") {
        lan.OnRoomMembers({Host});
        CHECK(lan.GetStationCount() == 3);
        CHECK(lan.network_info.ldn.node_count == 4);
    }

    SECTION("a member that only changed its path keeps its seat, address and station") {
        lan.OnRoomMemberLeft();
        lan.OnRoomMembers({Host, Station, Third, Fourth});
        CHECK(lan.GetStationCount() == 3);
        CHECK(has(Third));
    }

    SECTION("a member that left and came back with a new address holds one station, not two") {
        lan.OnRoomMemberLeft();
        lan.OnRoomMembers({Host, Station, Fourth});
        lan.ReceivePacket(Ldn(Type::Connect, Fifth, Bytes(Node(Fifth))));
        CHECK(lan.GetStationCount() == 3);
        CHECK(lan.network_info.ldn.node_count == 4);
        CHECK(has(Fifth));
    }

    SECTION("a station of another host's network ignores the room's member list") {
        lan.SetState(State::StationConnected);
        lan.OnRoomMemberLeft();
        lan.OnRoomMembers({});
        CHECK(lan.GetStationCount() == 3); // not this host's call: the guest side stays as it is
    }
}
