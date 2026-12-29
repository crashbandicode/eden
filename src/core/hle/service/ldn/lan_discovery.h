// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <thread>
#include <vector>

#include "common/logging.h"
#include "common/result.h"
#include "core/hle/service/ldn/ldn_results.h"
#include "core/hle/service/ldn/ldn_types.h"
#include "core/hle/service/ldn/ldn_mitm_runtime.h"

import common.container;

import network;

namespace Service::LDN {

class LANDiscovery;

class LanStation {
public:
    LanStation(s8 node_id_, LANDiscovery* discovery_);
    ~LanStation();

    void OnClose();
    NodeStatus GetStatus() const;
    void Reset();
    void OverrideInfo();

protected:
    friend class LANDiscovery;
    NodeInfo* node_info;
    NodeStatus status;
    s8 node_id;
    LANDiscovery* discovery;
};

class LANDiscovery : public std::enable_shared_from_this<LANDiscovery> {
public:
    using LanEventFunc = std::function<void()>;

    explicit LANDiscovery(Mitm::Runtime* runtime_ = nullptr);
    ~LANDiscovery();

    State GetState() const;
    void SetState(State new_state);

    Result GetNetworkInfo(NetworkInfo& out_network) const;
    Result GetNetworkInfo(NetworkInfo& out_network, std::span<NodeLatestUpdate> out_updates);

    DisconnectReason GetDisconnectReason() const;
    Result Scan(std::span<NetworkInfo> out_networks, s16& out_count, const ScanFilter& filter);
    Result SetAdvertiseData(std::span<const u8> data);

    Result OpenAccessPoint();
    Result CloseAccessPoint();

    Result OpenStation();
    Result CloseStation();

    Result CreateNetwork(const SecurityConfig& security_config, const UserConfig& user_config,
                         const NetworkConfig& network_config);
    Result DestroyNetwork();

    Result Connect(const NetworkInfo& network_info_, const UserConfig& user_config,
                   u16 local_communication_version);
    Result Disconnect();

    Result Initialize(LanEventFunc lan_event_ = empty_func, bool listening = true);
    Result Finalize();

    void ReceivePacket(const Network::LDNPacket& packet);
    void ReceiveMitm(const Mitm::Event& event);

    /// A frontend departure from the room (Network::LdnGoodbye): what the game's own Disconnect (a connected
    /// station) or DestroyNetwork (a created access point) would send goes to `send`, and the state ends as after
    /// them. Nothing in any other state or over the LDN mitm transport.
    void SendGoodbye(const std::function<void(const Network::LDNPacket&)>& send);

    /// The room reported that a member left, was kicked or was banned (its status message): the next member list
    /// is checked against this host's stations (OnRoomMembers). Nothing else arms that check.
    void OnRoomMemberLeft();
    /// The room's member list (fake addresses). Armed by OnRoomMemberLeft and only on a host over a room (no mitm):
    /// each station whose sender address is no longer a member is closed as if its Disconnect had arrived, with the
    /// same node update and event. A member that only changed its path keeps its seat and address, so its station
    /// stays; a hand-over's restore sends no leave, so nothing is checked then.
    void OnRoomMembers(const std::vector<Ipv4Address>& members);

protected:
    friend class LanStation;

    Result DestroyNetworkLocked();
    Result DisconnectLocked();
    void InitNetworkInfo();
    void InitNodeStateChange();

    void ResetStations();
    void UpdateNodes();

    void OnSyncNetwork(const NetworkInfo& info);
    void OnDisconnectFromHost();
    void OnNetworkInfoChanged();

    bool IsNodeStateChanged();
    bool IsFlagSet(ScanFilterFlag flag, ScanFilterFlag search_flag) const;
    int GetStationCount() const;
    MacAddress GetFakeMac() const;
    Result GetNodeInfo(NodeInfo& node, const UserConfig& user_config,
                       u16 local_communication_version);

    Network::IPv4Address GetLocalIp() const;
    template <typename Data>
    void SendPacket(Network::LDNPacketType type, const Data& data, Ipv4Address remote_ip);
    void SendPacket(Network::LDNPacketType type, Ipv4Address remote_ip);
    template <typename Data>
    void SendBroadcast(Network::LDNPacketType type, const Data& data);
    void SendBroadcast(Network::LDNPacketType type);
    void SendPacket(const Network::LDNPacket& packet);

    static const LanEventFunc empty_func;
    static constexpr Ssid fake_ssid{"YuzuFakeSsidForLdn"};

    bool inited{};
    mutable std::mutex packet_mutex;
    std::condition_variable state_changed;
    Mitm::Runtime* runtime{};
    bool use_mitm{};
    Network::IPv4Address mitm_address{};
    std::array<LanStation, StationCountMax> stations;
    std::array<NodeLatestUpdate, NodeCountMax> node_changes{};
    std::array<u8, NodeCountMax> node_last_states{};
    ::Common::unordered_map<MacAddress, NetworkInfo, MACAddressHash> scan_results{};
    NodeInfo node_info{};
    NetworkInfo network_info{};
    State state{State::None};
    DisconnectReason disconnect_reason{DisconnectReason::None};

    // TODO (flTobi): Should this be an std::set?
    std::vector<Ipv4Address> connected_clients;
    /// A member left the room since the last member list (OnRoomMemberLeft); under packet_mutex.
    bool member_left = false;
    std::optional<Ipv4Address> host_ip;
    /// While SendGoodbye runs (under packet_mutex): where SendPacket sends instead of the room member.
    const std::function<void(const Network::LDNPacket&)>* goodbye_send{};

    LanEventFunc lan_event;
};
} // namespace Service::LDN
