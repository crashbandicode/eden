# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2022 yuzu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_library(network STATIC
    announce_multiplayer_session.cpp
    network.cpp
    packet.cpp
    room.cpp
    room_member.cpp
    standby_leg.cpp)

# module sources
target_sources(network PUBLIC FILE_SET network_modules
    TYPE CXX_MODULES FILES
    module.ixx

    announce_multiplayer_room.ixx
    announce_multiplayer_session.ixx
    network.ixx
    packet.ixx
    room.ixx
    room_member.ixx
    web_result.ixx
    socket_types.ixx)

ModulePCH(network)

create_target_directory_groups(network)

target_link_libraries(network PRIVATE common enet::enet Boost::headers)

# The owner of the P2P adapter's socket on its way into the room's ENet host, and the code-room admission
# interface (plain C++, no module), shared by the room module and the p2p library.
add_library(network_socket STATIC
    admission_tunnel.h
    adopted_socket.cpp
    adopted_socket.h
    code_room_channels.h
    code_room_gate.h
    standby_leg.h
    standby_leg_enet.h)
create_target_directory_groups(network_socket)
if (WIN32)
    target_link_libraries(network_socket PRIVATE ws2_32)
endif()
target_link_libraries(network PUBLIC network_socket)

add_subdirectory(p2p)

# Solaris uses /lib/amd64/libsocket.so and /lib/amd64/libnsl.so
if (SOLARIS)
    target_link_libraries(network PRIVATE socket nsl)
endif()
