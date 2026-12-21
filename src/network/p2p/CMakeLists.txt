# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Decentralized two-peer rooms (DHT rendezvous + UDP hole punching). Independent of the room server code:
# it only produces a punched local port, a peer endpoint and a room password for Eden's room transport.

set(P2P_EXTERNALS ${PROJECT_SOURCE_DIR}/externals)

add_library(network_p2p STATIC
    auth.cpp
    auth.h
    bootstrap_dns.cpp
    bootstrap_dns.h
    dht_backend.cpp
    dht_backend.h
    dht_node.cpp
    dht_node.h
    direct_path.cpp
    direct_path.h
    lan.cpp
    lan.h
    nat_probe.cpp
    nat_probe.h
    os_random.cpp
    os_random.h
    punch.cpp
    punch.h
    room_code.cpp
    room_code.h
    session.cpp
    session.h
    sha1.cpp
    sha1.h
    types.h
    ${P2P_EXTERNALS}/jech-dht/dht.c
    ${P2P_EXTERNALS}/monocypher/monocypher.c)

create_target_directory_groups(network_p2p)

target_include_directories(network_p2p PRIVATE
    ${P2P_EXTERNALS}/jech-dht
    ${P2P_EXTERNALS}/monocypher)

# Vendored C sources keep their upstream form; don't hold them to Eden's warning set.
set_source_files_properties(
    ${P2P_EXTERNALS}/jech-dht/dht.c
    ${P2P_EXTERNALS}/monocypher/monocypher.c
    PROPERTIES COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/W0,-w>")

# Bounded memory (PROTOCOL.md, "Resource limits"). Upstream defaults let other DHT nodes make us store up to
# 16384 hashes x 2048 peers. A short-lived two-peer room needs none of that: at most 9 searches of ours run at
# once (searches are reused per id), and storing other people's announces is only courtesy.
set_source_files_properties(
    ${P2P_EXTERNALS}/jech-dht/dht.c
    PROPERTIES COMPILE_DEFINITIONS "DHT_MAX_SEARCHES=16;DHT_MAX_HASHES=64;DHT_MAX_PEERS=64")

if (WIN32)
    target_link_libraries(network_p2p PRIVATE ws2_32 bcrypt iphlpapi)
endif()

# Optional mainline DHT backend (Ruling 572): the Rust adapter, prebuilt offline from the pinned bundle as a
# static library, plus its C header. Selected at run time with EDEN_P2P_DHT=mainline.
set(EDEN_P2P_MAINLINE_LIB "" CACHE FILEPATH "Prebuilt eden-mainline-adapter static library")
set(EDEN_P2P_MAINLINE_INCLUDE "" CACHE PATH "Directory holding eden_dht.h")
if (EDEN_P2P_MAINLINE_LIB AND EDEN_P2P_MAINLINE_INCLUDE)
    target_sources(network_p2p PRIVATE dht_mainline.cpp dht_mainline.h)
    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_MAINLINE)
    target_include_directories(network_p2p PRIVATE ${EDEN_P2P_MAINLINE_INCLUDE})
    target_link_libraries(network_p2p PRIVATE ${EDEN_P2P_MAINLINE_LIB})
    if (WIN32)
        target_link_libraries(network_p2p PRIVATE userenv ntdll)
    elseif (NOT APPLE)
        target_link_libraries(network_p2p PRIVATE ${CMAKE_DL_LIBS} m)
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(network_p2p PRIVATE Threads::Threads)
    message(STATUS "P2P: mainline DHT backend from ${EDEN_P2P_MAINLINE_LIB}")
endif()
if (SOLARIS)
    target_link_libraries(network_p2p PRIVATE socket nsl)
endif()

if (EDEN_P2P_TOOL OR YUZU_TESTS)
    add_executable(eden-p2p-tool tool.cpp)
    target_link_libraries(eden-p2p-tool PRIVATE network_p2p network common enet::enet)
endif()
