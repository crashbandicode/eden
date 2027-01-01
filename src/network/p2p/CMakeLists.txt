# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Decentralized two-peer rooms (DHT rendezvous + UDP hole punching). Independent of the room server code:
# it only produces a punched local port, a peer endpoint and a room password for Eden's room transport.

set(P2P_EXTERNALS ${PROJECT_SOURCE_DIR}/externals)

add_library(network_p2p STATIC
    admission_guest.cpp
    admission_guest.h
    auth.cpp
    auth.h
    bootstrap_dns.cpp
    bootstrap_dns.h
    creator_pairs.h
    dht_backend.cpp
    dht_backend.h
    dht_node.cpp
    dht_node.h
    direct_path.cpp
    direct_path.h
    early_frames.h
    hand_over_swap.h
    hub.cpp
    hub.h
    lan.cpp
    lan.h
    nat_probe.cpp
    nat_probe.h
    os_random.cpp
    os_random.h
    pair_engine.cpp
    pair_engine.h
    punch.cpp
    punch.h
    room_code.cpp
    room_code.h
    room_v3.cpp
    room_v3.h
    room_v3_abi.h
    routing_cache.cpp
    routing_cache.h
    session.cpp
    session.h
    sha1.cpp
    sha1.h
    types.h
    volunteer.cpp
    volunteer.h
    relay_peaks.h
    volunteer_policy.h
    ${P2P_EXTERNALS}/jech-dht/dht.c
    ${P2P_EXTERNALS}/monocypher/monocypher.c)

create_target_directory_groups(network_p2p)

# Keep SessionOptions layout identical for every consumer. Only the test build calls
# the planned-flow fault hooks, and only for its loopback fixture.
if (YUZU_TESTS)
    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_PLANNED_FIXTURES)
endif()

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

target_link_libraries(network_p2p PUBLIC network_socket) # Connection::socket (the adopted UDP socket)
if (WIN32)
    target_link_libraries(network_p2p PRIVATE ws2_32 bcrypt iphlpapi)
endif()

# Mainline DHT backend (the default backend): the Rust adapter, prebuilt offline from the
# pinned bundle as one static library per target, plus its C header. Give either
#   EDEN_P2P_MAINLINE_ROOT  a directory laid out as <root>/include/eden_dht.h (+ eden_room_v3.h) and
#                           <root>/<rust target>/<library>
#                           (the Rust target follows from the CMake target, e.g. ANDROID_ABI), or
#   EDEN_P2P_MAINLINE_LIB + EDEN_P2P_MAINLINE_INCLUDE  for one explicit library and header directory.
# EDEN_P2P_MAINLINE_LIB_DEBUG optionally names a separate library for Debug; otherwise every configuration links the
# release library (the adapter is built against the release dynamic CRT, /MD, on MSVC).
# Core c75cbcef008e9c0f754ff713277e161add672593 (0.3.4, p23/core-034-final, adapter tree 7de7cd7a;
# header: eden_room_m3c_moves_again_enable/_mask added): what a player says in its join goes over to every next host,
# one NAT traversal for direct, member and volunteer joins, home players around the full hour, a carried player tries the creator.
# Before it: Core 5ad5103d39c5403f2ff7832f38c1b206f1897647 (0.3.4, p23/core-034-net, adapter tree 6880f12f;
# header: eden_room_v3_host_first, eden_room_v3_lan_now, eden_room_v3_request_new_code added): a port of the system and no broadcast, the
# host speaks first, the room follows the local address, New Code while a code is valid.
# Before it: # Core 75be94ba00ee8b15bfa4fe1e7aae5c1ccf67e3cb (0.3.4, p23/core-034-volunteer, adapter tree 81f31270;
# header: eden_room_m3c_hosts_eight_enable/_mask added): a carried player keeps a second volunteer ready, a player says in
# its join that it can host eight, and a carried seat's tunnel stays up through a planned hand-over's transfer window.
# Before it: # Core 875226c5d280e34a5038e7256b746966b065f330 (0.3.2, the FINAL core, p23/core-0.3.2-player-pick, adapter tree 5e247d76;
# header: EDEN_ROOM_V3_VOLUNTEER_SEARCH added): the player who cannot reach the creator picks its own volunteer (30 s
# search, "Looking for a volunteer...") and the creator keeps no volunteers ready (Ruling 1407); members and volunteers
# send first, so helpers behind ordinary home routers carry a blocked join (Ruling 1405).
# Before it: # Core 78470f400f162ecd3a2b0073931b70344452aa13 (0.3.2, the earlier core, p23/core-0.3.2-helper-punch, helpers send
# first).
# Before it: # Core 2743687d9721710492b9d0ef2858f2f1ac3c88c3 (0.3.2, the earlier final core, p23/core-0.3.2-update, adapter tree 9b057e12; no FFI
# or header change since 96fa4de): 234bd03 + the readiness lookup starts once the room is seen and is done once it named a
# volunteer, the directory follows at once, the readiness lookup keeps the volunteer stage (df60ee8 red, b7fd06c, 2743687; co14n).
# Before it: # Core 234bd032470a19e6e71a16fff2d9b42c7532a3bb (0.3.2, p23/core-0.3.2-update, adapter tree 3b539a73; no FFI or header change
# since 96fa4de): 96fa4de + the newcomer's volunteer directory lookup after the join's own lookups and the readiness
# lookup's volunteers kept (77c6791/a8fe261 red, 1edc623, a1dfed7, 0057258, 7a90f16, 234bd03; rig co14n).
# Before it: # Core 96fa4decaf5297864cfc2efe346ec5ee36d6e90d (0.3.2, the earlier core, p23/core-0.3.2-update, adapter tree b32d47d9; no FFI or
# header change but the co11 entry): 0563820 + the seat-path frames through the carried C entry (8143c65 red, ad1ebbe, co11)
# + a newcomer that reaches no creator-picked volunteer asks its own (c721e6f red, 0eb17a8, f804cc6, 96fa4de; Ruling 1385).
# Before it: # Core 0563820a91f4e808cdd5e2cbdddd71915b621872 (0.3.2, the earlier final core, p23/core-0.3.2-paths, bundle release-0.3.2/core-0.3.2-paths-0563820.bundle sha256
# 58250e55..., adapter tree 26a17b44; header as in f3d2d96): 4e9051b + two idle volunteer lanes on different volunteers
# (af4c686, co14) + a recovered pair's sends back on its direct path (370ca80, R797).
# Before it: # Core 4e9051b8201ca35ce79f26e65171cc7dfe587d96 (0.3.2, the last core build, p23/core-0.3.2-paths, adapter tree
# 99414dd3; product code = 888ffa8): f3d2d96 (44a435c + the header's seat pass result named apart from its call) + a
# direct seat heard by the creator on its plain path (c22521e) and the held rule's rows: the one path system batch 2: session paths, held seats and their resume through volunteer and member lanes, the seat handle and the
# eden_room_m3c C interface (FFI-CHANGES-paths rows 1-8, R1-R8), the lane list in the roster frame (R7) and the
# carried guest's creator candidates (R6).
# Before it: 8a91604852ac0db04d63a6be6424abf02bebe443 (0.3.2, one path system batch 1; p23/core-0.3.2-paths, bundle
# release-0.3.2/core-0.3.2-paths-8a91604.bundle sha256 41b4da7a..., adapter tree e48ea31b): 1f9ad8c + the batch-1 FFI
# (release-0.3.2/FFI-CHANGES-batch1.md rows 1-3c): route reports take the member's forwarder, own room first over an
# outside route, the application's pair and tunnel peaks, the unrouted-copy counter, the start-loss fix (1221f1a), and
# a cutover finished at one end only completing on the peer's direct stream (co8 dropout, e414884).
# Before it: 1f9ad8c811d1e9beef4051904f18e667f5e67749 (bundle release-0.3.2/pin-core-0.3.2-1f9ad8c.bundle sha256
# 9c8d871a..., adapter tree 72fa7e9d; headers, FFI and crates unchanged since c2e2f57): 141caa1 + the last free seat taken
# through a volunteer, a completing visit held past a full room and unreached members handed to one new visit (b9c223f,
# 1f9ad8c).
# Before it: 141caa17951ba946c7b3632ad477d67422f64196 (bundle release-0.3.2/pin-core-0.3.2-141caa1.bundle sha256
# 5020b730..., adapter tree 4aa8977b): 4ff5a48 + each lease ack sealed afresh on its hop (c5e1d88) and the volunteer cases
# (5a56c0a, 8ce0243, d468e41, e09a611); ef7e028's outside-stage place change taken back out (141caa1, Ruling 1362).
# Before it: 4ff5a487cdbeabd59cd73ecc3910e1abd6c78e37 (bundle release-0.3.2/pin-core-0.3.2-4ff5a48.bundle sha256
# ececb9fb..., adapter tree 5f36ec42): c2e2f57 + R37 (Ruling 1358: every named member gets its try inside the join
# window, 84f117b/488514a) + R38 (an outside renewal accepted by the end's own round: 6b3b2fb, b1b1815, b4c45d2, 4ff5a48).
# Before it: c2e2f57a8e87150b8f14e90ba4460ef4e895d07e (Ruling 1354; bundle release-0.3.2/pin-core-0.3.2-c2e2f57.bundle
# sha256 18fda1b2..., adapter tree 65814e9f): a94f31b + the clock fix of the shared helper limit (951593d, c2e2f57).
# Before it: a94f31b3338fc5632cc6adf301bd3d0ad4ae7adf (Rulings 1342-1346; p23/core-0.3.2-slots, bundle
# release-0.3.2/pin-core-0.3.2-a94f31b.bundle sha256 10e406aa..., adapter tree 4f2c9d64): 6c50557 + defaa97/0f06fc5
# (R34: game data over a new route only after hearing the far end) + 8d4cc0a (helper limit 350,000 B/s, one
# allowance for both directions; TunnelBudget mirrors it).
# Before it: 6c5055702e33677ee92f386872a6d39912b4506c, the 0.3.2 core (Rulings 1342/1343/1344 1; p23/core-0.3.2-slots, bundle
# release-0.3.2/core-0.3.2-slots-6c50557.bundle sha256 5c320178..., adapter tree 0f5a27c9; eden_room_v3.h adds
# eden_room_m3b_relay_forwarder_refusal_seal): 001aacf + aaa406f (a relay releases a grant it did not install, the
# existing EDMI 16, once) + 6c50557 (a carried seat's pairs never take the creator as their detour).
# Before it: 001aacf483c1f8ab13d050d1f9a704e8a1347708 (Rulings 1336/1339; p23/core-0.3.2-slots, bundle
# release-0.3.2/core-0.3.2-slots-001aacf.bundle sha256 fa51d656..., adapter tree a26a91e4; headers unchanged): 82f49f8 +
# f86eb8d (a carrier's admission tunnel takes no room-route place) + 001aacf (a tunnel datagram that finds its stream
# window full may spend the queued allowance).
# Before it: 82f49f8ea3d07e8814dbdae3669c6d0740484045 (Ruling 1331; bundle
# release-0.3.2/pin-core-0.3.2-82f49f8.bundle, adapter tree d3dcba92, the same tree as af13b46): af13b46 (newcomer tries
# up to four nominated members) with the published 0.3.1 core eeb75d6d6ab53c731ed62a9b23bb2382734d3561 merged in
# (Ruling 1277 D: direct path and detour judged on one basis; 0c2022a loss figure only from enough frames). That merge
# left the tree unchanged: both 0.3.1 changes were already in the line under other commits.
# Before it: 72e5a413e5357a793947f9724547b5d6a7f7c1a5 (0.3.2 core of Ruling 1306; bundle
# release-0.3.2/core-r1303/core-0.3.2-final-72e5a41.bundle; adapter tree 1bd5d83b; a04230c + eab2609 detour
# qualification + 72e5a41 no speculative Ready after a carried commit; header equal to a04230c's).
# a04230cb8d721c96fe67e5de9d82746d4a047515 (0.3.2 volunteering + the blocked-pair marker on room grants,
# Rulings 1292/1296, a0d9 YES; p23/core-0.3.2-volunteer on 7b9d0c8, adapter tree 0f0cb0c4; header adds
# eden_room_m3b_relay_forwarder_room_reclaims).
# 7b9d0c8ae4cc9b8813ebdea4cb3ec4c4da6a2c08 (0.3.2 volunteering, Ruling 1288; p23/core-0.3.2-volunteer, adapter tree
# 27ea7e83: fb8999b + the code-free volunteer worker, outside seats and the outside lease renewals).
# fb8999b6273ac6151df1909b296528703396c28a (0.3.2 admission, R1281/R1284, a11f YES: the joiner registers its lookup
# of the member's record at enable; adapter tree 9ef14221; header equal to 0d3dc3e's).
# 0d3dc3e976340e341fac70fa3d90f78c8defbb51 (0.3.2 admission, Ruling 1276, a11f YES; adapter tree c53f1ea7: 85a7a76 +
# eden_room_m3b_admission_publishing and separate worker_now / pool_now in the admission route step and allocation).
# 85a7a76148fb8e788523f579e6b36f707684f5bf (0.3.2 admission + the exported carried-join fixture, adapter tree 9624c2d8;
# header equal to dde99c0's). dde99c0ff6e58d5e499ee38ccd2285836bd62756 (0.3.2 admission, R1267, a0d9 YES; p23/core-0.3.2-admission; adapter tree
# 4fd1049f; header = ff3c86f's + admission through a room member, bit 4, EDMI 22-24, EDRA). ff3c86f7caff778bac705999df2b8d256a855d2f (0.3.1, Ruling 1266 A, a0d9 YES: 387e93e + the creator's carried legs
# costed from its own pair rows, the room transport's loss no longer a routing reason; adapter tree a5422eec; header
# equal to 387e93e's). 387e93e = ac9a60b + the lobby repair, timing of quiet direct legs and a0d9's fix. ac9a60b = R1250 A: the creator's own
# links, capability bit 3, eden_room_m2_seal_own_intro / m3b_relay_path_own / _release_own / _return_own /
# _observe_creator_pairs / _pool_consent; the creator never begins a hand-over. e15cc75 = b76ecd1 + a healthy return
# drains its released scope, eden_room_m3b_relay_return_room_route / _return_notice_open, EDMI 21. b76ecd1 = 2e3a803 + immediate probe
# replies stay on the bare ACK path; header unchanged. 2e3a803 = 2dd7906 + a healed pair leaves its detour, RULING 1243. 2dd7906 = 3630dc8 + route samples time the oldest unacknowledged stream send. 3630dc8 = dc4a1e0 + review fixes; on 9c1534a: eden_room_m3b_relay_room_route_failed, a room grant's
# unproved expiry or stream stall; 0.3.1 with in-room routing: report v2, route
# step, room grants, chair stream over the admitted room link; on 8ceb3f5, a lossy detour qualifies only by its own
# loss reports). Its header equals f995703's but for one removed comment.
# Previous pin: ebb6135ef78d160dd6db66c557cc9640fc5e146a (0.3.0).
# Release archive SHA-256s: recorded by the first gate build of this pin (Linux, then Windows and Android).
# Without the adapter the configure step fails: the jech node is the slow path it replaced, and a build that
# silently fell back to it would look normal. EDEN_P2P_ALLOW_JECH_ONLY=ON builds without it on purpose; the
# P2P dialog then says so.
option(EDEN_P2P_ALLOW_JECH_ONLY "Build P2P rooms without the mainline DHT adapter (slow jech node only)" OFF)
option(EDEN_P2P_ALLOW_LEGACY_ROOM "Allow an adapter without eden_room_v3.h (legacy EDP2 rooms, baselines only)" OFF)
set(EDEN_P2P_MAINLINE_ROOT "" CACHE PATH "Adapter staging directory: include/eden_dht.h and <rust target>/<library>")
set(EDEN_P2P_MAINLINE_LIB "" CACHE FILEPATH "Prebuilt eden-mainline-adapter static library (release)")
set(EDEN_P2P_MAINLINE_LIB_DEBUG "" CACHE FILEPATH "Optional Debug build of the adapter library")
set(EDEN_P2P_MAINLINE_INCLUDE "" CACHE PATH "Directory holding eden_dht.h")

set(_p2p_rust_target "")
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _p2p_cpu)
if (ANDROID)
    if (ANDROID_ABI STREQUAL "arm64-v8a")
        set(_p2p_rust_target aarch64-linux-android)
    elseif (ANDROID_ABI STREQUAL "x86_64")
        set(_p2p_rust_target x86_64-linux-android)
    endif()
elseif (WIN32 AND MSVC)
    if (_p2p_cpu MATCHES "^(amd64|x86_64)$")
        set(_p2p_rust_target x86_64-pc-windows-msvc)
    elseif (_p2p_cpu MATCHES "^(arm64|aarch64)$")
        set(_p2p_rust_target aarch64-pc-windows-msvc)
    endif()
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if (_p2p_cpu MATCHES "^(amd64|x86_64)$")
        set(_p2p_rust_target x86_64-unknown-linux-gnu)
    elseif (_p2p_cpu MATCHES "^(arm64|aarch64)$")
        set(_p2p_rust_target aarch64-unknown-linux-gnu)
    endif()
elseif (APPLE)
    if (_p2p_cpu MATCHES "^(arm64|aarch64)$")
        set(_p2p_rust_target aarch64-apple-darwin)
    else()
        set(_p2p_rust_target x86_64-apple-darwin)
    endif()
endif()

set(_p2p_lib "${EDEN_P2P_MAINLINE_LIB}")
set(_p2p_inc "${EDEN_P2P_MAINLINE_INCLUDE}")
if (EDEN_P2P_MAINLINE_ROOT AND NOT _p2p_lib)
    if (NOT _p2p_rust_target)
        message(FATAL_ERROR "P2P: no adapter target is known for ${CMAKE_SYSTEM_NAME}/${CMAKE_SYSTEM_PROCESSOR}; "
                            "set EDEN_P2P_MAINLINE_LIB and EDEN_P2P_MAINLINE_INCLUDE explicitly")
    endif()
    if (MSVC)
        set(_p2p_lib "${EDEN_P2P_MAINLINE_ROOT}/${_p2p_rust_target}/eden_mainline_adapter.lib")
    else()
        set(_p2p_lib "${EDEN_P2P_MAINLINE_ROOT}/${_p2p_rust_target}/libeden_mainline_adapter.a")
    endif()
endif()
if (EDEN_P2P_MAINLINE_ROOT AND NOT _p2p_inc)
    set(_p2p_inc "${EDEN_P2P_MAINLINE_ROOT}/include")
endif()

if (_p2p_lib OR _p2p_inc)
    if (NOT EXISTS "${_p2p_lib}")
        message(FATAL_ERROR "P2P: adapter library not found: '${_p2p_lib}' (target ${_p2p_rust_target})")
    endif()
    if (NOT EXISTS "${_p2p_inc}/eden_dht.h")
        message(FATAL_ERROR "P2P: eden_dht.h not found in '${_p2p_inc}'")
    endif()

    # GLOBAL: network_p2p is static, so the executables in other directories link this target too.
    add_library(eden_mainline_adapter STATIC IMPORTED GLOBAL)
    set_target_properties(eden_mainline_adapter PROPERTIES
        IMPORTED_LOCATION "${_p2p_lib}"
        INTERFACE_INCLUDE_DIRECTORIES "${_p2p_inc}")
    if (EDEN_P2P_MAINLINE_LIB_DEBUG)
        set_target_properties(eden_mainline_adapter PROPERTIES IMPORTED_LOCATION_DEBUG "${EDEN_P2P_MAINLINE_LIB_DEBUG}")
    endif()
    # The platform libraries rustc reports for the staticlib (--print=native-static-libs).
    if (WIN32)
        set(_p2p_native kernel32 ntdll userenv ws2_32 dbghelp)
    elseif (ANDROID)
        set(_p2p_native log ${CMAKE_DL_LIBS} m)
    elseif (APPLE)
        set(_p2p_native "-framework CoreFoundation" "-framework Security" iconv)
    else()
        set(_p2p_native ${CMAKE_DL_LIBS} m)
    endif()
    find_package(Threads REQUIRED)
    set_property(TARGET eden_mainline_adapter PROPERTY INTERFACE_LINK_LIBRARIES ${_p2p_native} Threads::Threads)

    target_sources(network_p2p PRIVATE dht_mainline.cpp dht_mainline.h)
    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_MAINLINE)
    target_link_libraries(network_p2p PRIVATE eden_mainline_adapter)
    message(STATUS "P2P: mainline DHT backend (default) from ${_p2p_lib}")
    # Secure room: an adapter with the secure room protocol ships eden_room_v3.h next to eden_dht.h, and
    # every product build needs it (no fallback to the old protocol at run time). An older adapter builds only with
    # EDEN_P2P_ALLOW_LEGACY_ROOM=ON, for comparison baselines.
    if (EXISTS "${_p2p_inc}/eden_room_v3.h")
        target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_V3)
        message(STATUS "P2P: secure room (eden_room_v3, EDP3, revision set by the adapter)")
        # Adapter pin e00fe520 or later: step marks, the room-password exporter and the connect-timing trace marks
        # (12-22) are required, and so is the socket hand-off (eden_room_v3_take_socket), which gives Eden's
        # room the adapter's bound socket instead of closing it for a rebind.
        file(READ "${_p2p_inc}/eden_room_v3.h" _p2p_v3_header)
        # 0.3.4: no fixed port and no broadcast, the host speaks first, the room follows the local address. No fallback.
        foreach (_p2p_call IN ITEMS eden_room_v3_host_first eden_room_v3_lan_now)
            string(FIND "${_p2p_v3_header}" "${_p2p_call}" _p2p_v3_call)
            if (_p2p_v3_call EQUAL -1)
                message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' has no ${_p2p_call}. "
                                    "Stage a core with p23/core-034-net.")
            endif()
        endforeach()
        string(FIND "${_p2p_v3_header}" "eden_room_v3_room_password" _p2p_v3_password)
        string(FIND "${_p2p_v3_header}" "eden_room_v3_next_mark" _p2p_v3_marks)
        string(FIND "${_p2p_v3_header}" "EDEN_ROOM_V3_MARK_HELLO_RETRY_ADVANCED" _p2p_v3_timing)
        string(FIND "${_p2p_v3_header}" "eden_room_v3_take_socket" _p2p_v3_take_socket)
        if (_p2p_v3_password EQUAL -1 OR _p2p_v3_marks EQUAL -1 OR _p2p_v3_timing EQUAL -1)
            message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' is too old (no next_mark, room-password "
                                "exporter or connect-timing marks). Stage an adapter with the socket hand-off.")
        endif()
        # The room-full observer (pin 95b8933, R860): every room drains its FULL records after each tick and logs
        # their counts with Eden's logger. No fallback.
        string(FIND "${_p2p_v3_header}" "eden_room_v3_next_room_full" _p2p_v3_room_full)
        if (_p2p_v3_room_full EQUAL -1)
            message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' has no eden_room_v3_next_room_full. "
                                "Stage the adapter of pin 95b8933 or later.")
        endif()
        # 0.3.4: the host's New Code while a code is valid. No fallback.
        string(FIND "${_p2p_v3_header}" "eden_room_v3_request_new_code" _p2p_v3_new_code)
        if (_p2p_v3_new_code EQUAL -1)
            message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' has no eden_room_v3_request_new_code. "
                                "Stage a core with p23/core-034-newcode-ffi.")
        endif()
        target_link_libraries(network_p2p PRIVATE common) # LOG_INFO for the room-full counts
        # The sealed local pair report (pin 6e1d93b, SH1, R926/R940). The callers compile only with it, so an older
        # adapter must stop the configure instead of building without them. The product enables the capability
        # (LocalPairReportsEnabled, Ruling 1034).
        foreach (_p2p_local_call EDEN_ROOM_LOCAL_REPORT_BYTES eden_room_enable_local_reports eden_room_local_report_seal
                 eden_room_verify_attach_with_local_report eden_room_local_pair_candidate
                 eden_room_local_pair_candidate_allowed)
            # Check the definition or declaration, not a use or a longer name with the same prefix.
            if (_p2p_local_call STREQUAL "EDEN_ROOM_LOCAL_REPORT_BYTES")
                set(_p2p_local_pattern "#[ \t]*define[ \t]+${_p2p_local_call}[ \t]+")
            else()
                set(_p2p_local_pattern "uint32_t[ \t]+${_p2p_local_call}[ \t]*[(]")
            endif()
            if (NOT _p2p_v3_header MATCHES "(^|\n)[ \t]*${_p2p_local_pattern}")
                message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' has no ${_p2p_local_call}. "
                                    "Stage the adapter of pin 6e1d93b or later.")
            endif()
        endforeach()
        # The room-code grammar (Crockford Base32) is the adapter's only (pin d4d1fc4 or later); Eden has no
        # copy and no digit fallback.
        string(FIND "${_p2p_v3_header}" "eden_room_code_canonicalize" _p2p_v3_code_canon)
        string(FIND "${_p2p_v3_header}" "eden_room_code_display" _p2p_v3_code_display)
        string(FIND "${_p2p_v3_header}" "eden_room_code_generate" _p2p_v3_code_generate)
        if (_p2p_v3_code_canon EQUAL -1 OR _p2p_v3_code_display EQUAL -1 OR _p2p_v3_code_generate EQUAL -1)
            message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' has no room-code grammar (no eden_room_code_canonicalize, "
                                "_display or _generate). Stage the Crockford Base32 adapter (d4d1fc4) or later.")
        endif()
        # The P2P tests register the room-code cases only for a build with the secure room.
        set_property(GLOBAL PROPERTY EDEN_P2P_ROOM_V3 ON)
        # Persistent routing state: eden_room_v3_routing_start/_export and the cache-active progress bit.
        # An adapter without them builds as before (persistence unavailable; the options are ignored).
        string(FIND "${_p2p_v3_header}" "eden_room_v3_routing_start" _p2p_v3_routing_start)
        string(FIND "${_p2p_v3_header}" "eden_room_v3_routing_export" _p2p_v3_routing_export)
        string(FIND "${_p2p_v3_header}" "EDEN_ROOM_V3_CACHE_BOOTSTRAP_ACTIVE" _p2p_v3_routing_bit)
        if (NOT _p2p_v3_routing_start EQUAL -1 AND NOT _p2p_v3_routing_export EQUAL -1 AND
            NOT _p2p_v3_routing_bit EQUAL -1)
            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROUTING)
            message(STATUS "P2P: routing persistence calls available (on by default in the desktop and Android apps)")
        else()
            message(STATUS "P2P: adapter has no routing persistence calls; persistence unavailable")
        endif()
        # Multi-member code rooms (the hub): the adapter's eden_room_m1 calls. Without them hosts keep the two-player
        # secure room.
        string(FIND "${_p2p_v3_header}" "eden_room_m1_open_host" _p2p_m1_open)
        string(FIND "${_p2p_v3_header}" "eden_room_m1_attach_proof" _p2p_m1_proof)
        string(FIND "${_p2p_v3_header}" "eden_room_m1_ingress_drops" _p2p_m1_drops) # the corrected M1 (9956203 on)
        if (NOT _p2p_m1_open EQUAL -1 AND NOT _p2p_m1_proof EQUAL -1 AND NOT _p2p_m1_drops EQUAL -1)
            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_M1)
            message(STATUS "P2P: multi-member code rooms available (eden_room_m1)")
            # Direct pairs between guests (M2): the control channel with its address map. Without them every member
            # stays on the hub.
            string(FIND "${_p2p_v3_header}" "eden_room_m2_seal_addresses" _p2p_m2_addresses)
            string(FIND "${_p2p_v3_header}" "eden_room_m2_roster_generation" _p2p_m2_generation)
            # The pairs' timing comes from the core (eden_room_timing_config, pin e571aa5, Ruling 855); no fallback.
            string(FIND "${_p2p_v3_header}" "eden_room_timing_config" _p2p_timing)
            if (NOT _p2p_m2_addresses EQUAL -1 AND NOT _p2p_m2_generation EQUAL -1 AND NOT _p2p_timing EQUAL -1)
                target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_M2)
                message(STATUS "P2P: direct pairs in code rooms available (eden_room_m2)")
                # A fallen-back pair returns to its direct path with the core's recovery (pin 2358e7c2d, R797).
                string(FIND "${_p2p_v3_header}" "eden_room_m3b_recovery_open" _p2p_m3b_recovery_open)
                string(FIND "${_p2p_v3_header}" "eden_room_m3b_recovery_poll" _p2p_m3b_recovery_poll)
                string(FIND "${_p2p_v3_header}" "eden_room_m3b_recovery_receive" _p2p_m3b_recovery_receive)
                string(FIND "${_p2p_v3_header}" "eden_room_m3b_recovery_frame" _p2p_m3b_recovery_frame)
                string(FIND "${_p2p_v3_header}" "eden_room_m3b_open_pair_packet" _p2p_m3b_open_pair_packet)
                if (NOT _p2p_m3b_open_pair_packet EQUAL -1 AND
                    NOT _p2p_m3b_recovery_open EQUAL -1 AND NOT _p2p_m3b_recovery_poll EQUAL -1 AND
                    NOT _p2p_m3b_recovery_receive EQUAL -1 AND NOT _p2p_m3b_recovery_frame EQUAL -1)
                    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_RECOVERY)
                    message(STATUS "P2P: direct-path recovery available (eden_room_m3b_recovery)")
                    # The game's broadcast stream on the pairs' stream lane (R1002 G1, kind 9; opened by
                    # eden_room_m3b_open_pair_packet as kind 7). Without it a guest's broadcast stays one hub broadcast.
                    string(FIND "${_p2p_v3_header}" "eden_room_m3b_pair_stream_seal" _p2p_stream_seal)
                    string(FIND "${_p2p_v3_header}" "eden_room_m3b_pair_stream_ack" _p2p_stream_ack)
                    string(FIND "${_p2p_v3_header}" "eden_room_m3b_pair_stream_stalled" _p2p_stream_stalled)
                    if (NOT _p2p_stream_seal EQUAL -1 AND NOT _p2p_stream_ack EQUAL -1 AND
                        NOT _p2p_stream_stalled EQUAL -1)
                        target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_STREAM)
                        set_property(GLOBAL PROPERTY EDEN_P2P_ROOM_STREAM ON)
                        message(STATUS "P2P: direct game broadcast stream available (eden_room_m3b_pair_stream)")
                        # FFI-CHANGES-batch1.md row 5: a cutover the core finished on the peer's stream frame is told
                        # once (eden_room_m2_direct_active_take). Waits for the core pin that has it (core a3f7089,
                        # in p23/core-0.3.2-paths from 307cc3f); without it the late ACCEPT alone marks the pair.
                        string(FIND "${_p2p_v3_header}" "eden_room_m2_direct_active_take" _p2p_direct_active_take)
                        if (NOT _p2p_direct_active_take EQUAL -1)
                            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_DIRECT_ACTIVE_TAKE)
                            message(STATUS "P2P: a cutover finished on the stream is told (eden_room_m2_direct_active_take)")
                        endif()
                        # The stream hold (R1003 B1): its last progress (B3 evidence for the pair) and hold count.
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_pair_stream_last_progress" _p2p_stream_progress)
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_pair_stream_holds" _p2p_stream_holds)
                        if (NOT _p2p_stream_progress EQUAL -1 AND NOT _p2p_stream_holds EQUAL -1)
                            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_STREAM_HOLD)
                            message(STATUS "P2P: stream hold available (eden_room_m3b_pair_stream_last_progress)")
                        endif()
                    else()
                        message(STATUS "P2P: adapter has no stream lane; a guest's broadcast stays on the hub")
                    endif()
                else()
                    message(STATUS "P2P: adapter has no recovery calls; a pair that fell back stays on the hub")
                endif()
                # Planned hand-over (M3): voting keys, cohorts, the lease, the snapshot and the successor.
                string(FIND "${_p2p_v3_header}" "eden_room_m3_open_successor" _p2p_m3_successor)
                string(FIND "${_p2p_v3_header}" "eden_room_m3_seal_voter_key" _p2p_m3_voter_key)
                if (NOT _p2p_m3_successor EQUAL -1 AND NOT _p2p_m3_voter_key EQUAL -1)
                    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_M3)
                    message(STATUS "P2P: planned hand-over in code rooms available (eden_room_m3)")
                    # Background certification of the electorate (Ruling 753): genesis, poll, host/member frames.
                    string(FIND "${_p2p_v3_header}" "eden_room_m3b_certify_genesis_room" _p2p_m3b_genesis)
                    string(FIND "${_p2p_v3_header}" "eden_room_m3b_certify_member_receive" _p2p_m3b_member)
                    string(FIND "${_p2p_v3_header}" "eden_room_m3b_voter_register_planned" _p2p_m3b_planned)
                    if (NOT _p2p_m3b_genesis EQUAL -1 AND NOT _p2p_m3b_member EQUAL -1 AND
                        NOT _p2p_m3b_planned EQUAL -1)
                        target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_CERTIFY)
                        message(STATUS "P2P: background electorate certification available (eden_room_m3b_certify)")
                        # The M3b planned flow (R760 b): the frozen collection, its manifest and the Prepare receipt,
                        # and the shared direct Leave qualifier that selects by reachability before sealing (pin
                        # cb478e8, R838/R842). An adapter without the qualifier builds without the planned flow.
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_freeze_collection" _p2p_m3b_freeze)
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_collection_accept" _p2p_m3b_collect)
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_manifest_seal" _p2p_m3b_manifest)
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_seal_planned_voter_roster" _p2p_m3b_roster)
                        string(FIND "${_p2p_v3_header}" "eden_room_m3b_direct_leave_qualifier" _p2p_m3b_qualifier)
                        if (NOT _p2p_m3b_freeze EQUAL -1 AND NOT _p2p_m3b_collect EQUAL -1 AND
                            NOT _p2p_m3b_manifest EQUAL -1 AND NOT _p2p_m3b_roster EQUAL -1 AND
                            NOT _p2p_m3b_qualifier EQUAL -1)
                            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_PLANNED)
                            message(STATUS "P2P: M3b planned hand-over calls available (eden_room_m3b_direct_leave_qualifier)")
                            # A survivor verifies the Prepare (manifest_open) only with the survivors roster
                            # export (pin 2358e7c2d, R786).
                            string(FIND "${_p2p_v3_header}" "eden_room_m3b_planned_survivors_roster" _p2p_m3b_survivors)
                            if (NOT _p2p_m3b_survivors EQUAL -1)
                                target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_PLANNED_VERIFY)
                                message(STATUS "P2P: M3b survivors verify the Prepare (eden_room_m3b_planned_survivors_roster)")
                                # The on-demand check (kind 19, pin 692daa4, Ruling 854): the incumbent asks after
                                # EDMI 10 and each survivor checks its proved legs at once, on the recovery allowance.
                                string(FIND "${_p2p_v3_header}" "eden_room_m3b_handover_ask_seal" _p2p_m3b_ask)
                                string(FIND "${_p2p_v3_header}" "eden_room_m3b_handover_check_pending" _p2p_m3b_check)
                                if (NOT _p2p_m3b_ask EQUAL -1 AND NOT _p2p_m3b_check EQUAL -1 AND
                                    NOT _p2p_m3b_recovery_open EQUAL -1 AND NOT _p2p_m3b_recovery_poll EQUAL -1 AND
                                    NOT _p2p_m3b_recovery_receive EQUAL -1 AND NOT _p2p_m3b_recovery_frame EQUAL -1)
                                    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_HANDOVER_CHECK)
                                    message(STATUS "P2P: M3b on-demand hand-over check (eden_room_m3b_handover_ask)")
                                endif()
                            endif()
                            # Core 4b0f907 adds bounded Ready-source admission to 6e1d93b (SH1), on
                            # e570595 (R926: the first-data install signal of d9c7ce2d21; headers byte-identical to
                            # 95b8933), on 95b8933 (R860: the room-full observer, additive; 414aca9 between), on
                            # e571aa5 (R855/R856: the timing config, additive), on 692daa4 (R854: the
                            # on-demand hand-over check, additive), 87d284a (R850: seat reservation fixes; headers
                            # byte-identical to 22961ce), 22961ce (R844/R845/R847: standby assignment 23ba641,
                            # collection dispatch fix adcab7c, R1 wire view; additive declarations only), cb478e8
                            # (R842: the direct Leave qualifier, additive) and 7fe46da (R831).
                            # df8d372 introduced every call checked below; later pins changed none of them.
                            # Optional participant relay (API of df8d372, R797/R804/R806/R816/R821): intent, consent and
                            # grant (EDMI 12/13/14), the route report (EDMI 15), allocation from reported rows,
                            # the core's leg RTT, the coordinator release and the reachability collection's graph
                            # (proved legs, R812/R820). No backward compatibility (R763):
                            # an adapter without all of them builds without the relay.
                            set(_p2p_relay_ok ON)
                            foreach (_p2p_relay_call eden_room_m3b_relay_intent eden_room_m3b_relay_pool_receive
                                     eden_room_m3b_relay_seal_consent eden_room_m3b_relay_open_consent
                                     eden_room_m3b_relay_allocate_reported eden_room_m3b_relay_grant
                                     eden_room_m3b_relay_report_seal eden_room_m3b_relay_report_accept
                                     eden_room_m3b_relay_forwarder_set_peaks eden_room_m3b_relay_pool_set_peaks
                                     eden_room_m3b_relay_leg_rtt_ms eden_room_m3b_relay_release_with_notice
                                     eden_room_m3b_collection_start eden_room_m3b_collection_accept
                                     eden_room_m3b_collect_report eden_room_m3b_collection_graph)
                                string(FIND "${_p2p_v3_header}" "${_p2p_relay_call}" _p2p_relay_at)
                                if (_p2p_relay_at EQUAL -1)
                                    set(_p2p_relay_ok OFF)
                                endif()
                            endforeach()
                            if (_p2p_relay_ok)
                                target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_RELAY)
                                message(STATUS "P2P: participant relay consent and grants available (API of df8d372; pin 4b0f907)")
                                # R1006 G7: a volunteer also carries the gameplay stream of a pair that cannot go
                                # direct (class 4), and the allocation weighs the hub's round trips.
                                set(_p2p_relay_stream_ok ON)
                                foreach (_p2p_rs_call eden_room_m3b_relay_stream_seal eden_room_m3b_relay_stream_ack
                                         eden_room_m3b_relay_stream_open eden_room_m3b_relay_stream_budget_dropped
                                         eden_room_m3b_relay_forwarder_stream
                                         eden_room_m3b_relay_forwarder_stream_unrouted
                                         eden_room_m3b_relay_allocate_reported_with_hub_rtt)
                                    string(FIND "${_p2p_v3_header}" "${_p2p_rs_call}" _p2p_rs_at)
                                    if (_p2p_rs_at EQUAL -1)
                                        set(_p2p_relay_stream_ok OFF)
                                    endif()
                                endforeach()
                                if (_p2p_relay_stream_ok AND NOT _p2p_stream_seal EQUAL -1)
                                    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_RELAY_STREAM)
                                    set_property(GLOBAL PROPERTY EDEN_P2P_ROOM_RELAY_STREAM ON)
                                    message(STATUS "P2P: volunteers carry the gameplay stream (eden_room_m3b_relay_stream)")
                                    # 0.3.2 (R1224, R1228): in-room latency-aware routing. Live leg timing in route
                                    # report v2, the coordinator's per-pair route step, room grants (automatic, apart
                                    # from the opt-in volunteer setting) and the chair as a choice.
                                    set(_p2p_routing_ok ON)
                                    foreach (_p2p_rt_call eden_room_enable_room_routing eden_room_m3b_relay_control_capable
                                             eden_room_m3b_relay_stream_sample eden_room_m3b_relay_route_step
                                             eden_room_m3b_relay_note_stream_dispatch
                                             eden_room_m3b_relay_allocate_room_route
                                             eden_room_m3b_relay_forwarder_install_room
                                             eden_room_m3b_relay_forwarder_clear_room
                                             eden_room_m3b_relay_forwarder_receive_room
                                             eden_room_m3b_relay_forwarder_stream_room
                                             eden_room_m3b_relay_forwarder_dispatch_room
                                             eden_room_m3b_relay_report_v2_seal eden_room_m3b_relay_report_v2_accept
                                             eden_room_m3b_relay_observe_local
                                             eden_room_m3b_relay_forwarder_has_room
                                             eden_room_m3b_relay_path_is_room_route
                                             eden_room_m3b_relay_room_route_failed)
                                        string(FIND "${_p2p_v3_header}" "${_p2p_rt_call}" _p2p_rt_at)
                                        if (_p2p_rt_at EQUAL -1)
                                            set(_p2p_routing_ok OFF)
                                        endif()
                                    endforeach()
                                    if (_p2p_routing_ok)
                                        target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_ROUTING)
                                        set_property(GLOBAL PROPERTY EDEN_P2P_ROOM_ROUTING ON)
                                        message(STATUS "P2P: in-room latency-aware routing (route report v2, route step)")
                                        # R1234: the creator as intermediary over its admitted room carrier (pair-sealed
                                        # STREAM in the existing carried pair message; no forwarder, no relay path).
                                        set(_p2p_chair_ok ON)
                                        foreach (_p2p_ch_call eden_room_m3b_chair_grant_open eden_room_m3b_chair_stream_seal
                                                 eden_room_m3b_chair_stream_open eden_room_m3b_chair_stream_forward
                                                 eden_room_m3b_chair_stream_release_seal eden_room_m3b_chair_stream_stop
                                                 eden_room_m3b_chair_stream_nonce eden_room_m3b_chair_stream_stalled
                                                 eden_room_m3b_relay_release_notice_open_v2)
                                            string(FIND "${_p2p_v3_header}" "${_p2p_ch_call}" _p2p_ch_at)
                                            if (_p2p_ch_at EQUAL -1)
                                                set(_p2p_chair_ok OFF)
                                            endif()
                                        endforeach()
                                        if (_p2p_chair_ok)
                                            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_CHAIR_STREAM)
                                            set_property(GLOBAL PROPERTY EDEN_P2P_ROOM_CHAIR_STREAM ON)
                                            message(STATUS "P2P: the creator carries a detour's stream (chair stream)")
                                            # R1250 B: a healthy return drains the released scope (EDMI 21) instead of
                                            # dropping copies in flight; a lost route still ends at once (EDMI 16).
                                            string(FIND "${_p2p_v3_header}" "eden_room_m3b_relay_return_room_route" _p2p_rd_a)
                                            string(FIND "${_p2p_v3_header}" "eden_room_m3b_relay_return_notice_open" _p2p_rd_b)
                                            if (NOT _p2p_rd_a EQUAL -1 AND NOT _p2p_rd_b EQUAL -1)
                                                target_compile_definitions(network_p2p PRIVATE EDEN_P2P_ROOM_RETURN_DRAIN)
                                                set_property(GLOBAL PROPERTY EDEN_P2P_ROOM_RETURN_DRAIN ON)
                                                message(STATUS "P2P: a healthy return drains its route (EDMI 21)")
                                                # R1250 A: the creator as an ordinary pair member (capability bit 3).
                                                set(_p2p_creator_ok ON)
                                                foreach (_p2p_cr_call eden_room_enable_creator_links
                                                         eden_room_m3b_creator_links_capable eden_room_m2_seal_own_intro
                                                         eden_room_m3b_relay_path_own eden_room_m3b_relay_release_own
                                                         eden_room_m3b_relay_return_own
                                                         eden_room_m3b_relay_observe_creator_pairs
                                                         eden_room_m3b_relay_pool_consent)
                                                    string(FIND "${_p2p_v3_header}" "${_p2p_cr_call}" _p2p_cr_at)
                                                    if (_p2p_cr_at EQUAL -1)
                                                        set(_p2p_creator_ok OFF)
                                                    endif()
                                                endforeach()
                                                if (_p2p_creator_ok)
                                                    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_CREATOR_LINKS)
                                                    set_property(GLOBAL PROPERTY EDEN_P2P_CREATOR_LINKS ON)
                                                    message(STATUS "P2P: the creator is a pair member (creator links)")
                                                    # 0.3.2: admission through a room member (capability bit 4,
                                                    # CONTRACT-admission-through-member). The build carries it; the
                                                    # product offers it only once all four parts are green.
                                                    set(_p2p_admission_ok ON)
                                                    foreach (_p2p_ad_call eden_room_m3b_member_admission_enable
                                                             eden_room_m3b_take_guest_with_admission
                                                             eden_room_m3b_guest_admission_take
                                                             eden_room_m3b_admission_endpoint_seal
                                                             eden_room_m3b_admission_nominate
                                                             eden_room_m3b_admission_control
                                                             eden_room_m3b_next_carried_attachment
                                                             eden_room_m3b_open_carried
                                                             eden_room_m3b_admission_member_receive
                                                             eden_room_m3b_admission_route_step
                                                             # 0.3.2 one path system (FFI-CHANGES-paths R6-R8)
                                                             eden_room_m3b_take_guest_with_admission_v2
                                                             eden_room_m3c_session_paths_enable
                                                             eden_room_m3c_take_path_restored
                                                             eden_room_m3c_seat_pass
                                                             eden_room_m3c_volunteer_resume
                                                             # 0.3.4: who can take over a room of eight
                                                             eden_room_m3c_hosts_eight_enable
                                                             eden_room_m3c_hosts_eight_mask
                                                             # 0.3.4: who can move to a new host more than once
                                                             eden_room_m3c_moves_again_enable
                                                             eden_room_m3c_moves_again_mask
                                                             eden_room_m3c_member_resume_receive)
                                                        string(FIND "${_p2p_v3_header}" "${_p2p_ad_call}" _p2p_ad_at)
                                                        if (_p2p_ad_at EQUAL -1)
                                                            set(_p2p_admission_ok OFF)
                                                        endif()
                                                    endforeach()
                                                    if (_p2p_admission_ok)
                                                        target_compile_definitions(network_p2p PRIVATE EDEN_P2P_MEMBER_ADMISSION)
                                                        set_property(GLOBAL PROPERTY EDEN_P2P_MEMBER_ADMISSION ON)
                                                        message(STATUS "P2P: admission through a room member (0.3.2)")
                                                        # 0.3.2 volunteering (CONTRACT-volunteer.md): the code-free
                                                        # worker, outside seats and the endpoint's lease renewal.
                                                        # The setting stays off by default; using a volunteer is an
                                                        # option the product offers once all parts are green.
                                                        set(_p2p_volunteer_ok ON)
                                                        foreach (_p2p_vo_call eden_room_m3b_volunteer_open
                                                                 eden_room_m3b_volunteer_admission_enable
                                                                 eden_room_m3b_volunteer_service
                                                                 eden_room_m3b_volunteer_counts
                                                                 eden_room_m3b_volunteer_forward
                                                                 eden_room_m3b_next_outside_attachment
                                                                 eden_room_m3b_verify_outside_attach
                                                                 eden_room_m3b_commit_outside
                                                                 eden_room_m3b_seal_outside
                                                                 eden_room_m3b_open_outside
                                                                 eden_room_m3b_admission_endpoint_seal_volunteer_renewal
                                                                 eden_room_m3b_admission_endpoint_open_volunteer_renewal
                                                                 eden_room_m3b_seal_outside_renewal
                                                                 eden_room_m3b_open_outside_renewal)
                                                            string(FIND "${_p2p_v3_header}" "${_p2p_vo_call}" _p2p_vo_at)
                                                            if (_p2p_vo_at EQUAL -1)
                                                                set(_p2p_volunteer_ok OFF)
                                                            endif()
                                                        endforeach()
                                                        if (_p2p_volunteer_ok)
                                                            target_compile_definitions(network_p2p PRIVATE EDEN_P2P_VOLUNTEER)
                                                            set_property(GLOBAL PROPERTY EDEN_P2P_VOLUNTEER ON)
                                                            message(STATUS "P2P: volunteering for other rooms (0.3.2)")
                                                            # Ruling 1292: the blocked-pair marker on room grants
                                                            # (reclaim of the outside place); core a04230c or later.
                                                            # FFI-CHANGES-batch1.md row 3: and own room first (a join
                                                            # of this room takes the outside place back); core 8a91604.
                                                            string(FIND "${_p2p_v3_header}"
                                                                   "eden_room_m3b_relay_forwarder_room_reclaims"
                                                                   _p2p_reclaim_at)
                                                            string(FIND "${_p2p_v3_header}"
                                                                   "eden_room_m3b_relay_forwarder_join_reclaims_outside"
                                                                   _p2p_join_reclaim_at)
                                                            if (NOT _p2p_reclaim_at EQUAL -1 AND NOT _p2p_join_reclaim_at EQUAL -1)
                                                                target_compile_definitions(network_p2p PRIVATE
                                                                                           EDEN_P2P_VOLUNTEER_RECLAIM)
                                                                set_property(GLOBAL PROPERTY EDEN_P2P_VOLUNTEER_RECLAIM ON)
                                                                message(STATUS "P2P: blocked pairs reclaim the outside place")
                                                            endif()
                                                        endif()
                                                    endif()
                                                endif()
                                            endif()
                                        endif()
                                    endif()
                                endif()
                            else()
                                message(STATUS "P2P: adapter older than pin df8d372; no participant relay")
                            endif()
                        endif()
                    else()
                        message(STATUS "P2P: adapter has no certification calls; the cohort is taken at hand-over")
                    endif()
                else()
                    message(STATUS "P2P: adapter has no hand-over calls; a code room ends with its creator")
                endif()
            else()
                message(STATUS "P2P: adapter has no pair calls; code-room members stay on the hub")
            endif()
        else()
            message(STATUS "P2P: adapter has no multi-member calls; hosts keep two-player rooms")
        endif()
        if (_p2p_v3_take_socket EQUAL -1)
            message(FATAL_ERROR "P2P: '${_p2p_inc}/eden_room_v3.h' has no socket hand-off (no "
                                "eden_room_v3_take_socket): its take closes the socket and Eden would rebind the "
                                "port. Stage an adapter with the socket hand-off (eden_room_v3_take_socket) or later.")
        endif()
    elseif (EDEN_P2P_ALLOW_LEGACY_ROOM)
        message(WARNING "P2P: the adapter has no eden_room_v3.h; built with the legacy EDP2 room protocol "
                        "(EDEN_P2P_ALLOW_LEGACY_ROOM=ON). It cannot connect to a secure room.")
    else()
        message(FATAL_ERROR "P2P: '${_p2p_inc}' has no eden_room_v3.h. Stage an adapter with the secure room protocol "
                            "or later, or configure with -DEDEN_P2P_ALLOW_LEGACY_ROOM=ON for a legacy baseline.")
    endif()
elseif (EDEN_P2P_ALLOW_JECH_ONLY)
    message(WARNING "P2P: built WITHOUT the mainline DHT adapter (EDEN_P2P_ALLOW_JECH_ONLY=ON). Rooms use the slow "
                    "jech node and the P2P dialog says so.")
else()
    message(FATAL_ERROR "P2P: the mainline DHT adapter is required (target ${_p2p_rust_target}). Set "
                        "EDEN_P2P_MAINLINE_ROOT (or EDEN_P2P_MAINLINE_LIB + EDEN_P2P_MAINLINE_INCLUDE), or configure "
                        "with -DEDEN_P2P_ALLOW_JECH_ONLY=ON to build the slow jech-only variant on purpose.")
endif()
if (SOLARIS)
    target_link_libraries(network_p2p PRIVATE socket nsl)
endif()

if (EDEN_P2P_TOOL OR YUZU_TESTS)
    target_compile_definitions(network_p2p PRIVATE EDEN_P2P_TEST_TOOL)
    add_executable(eden-p2p-tool tool.cpp)
    target_link_libraries(eden-p2p-tool PRIVATE network_p2p network common enet::enet)
    if (WIN32)
        target_link_libraries(eden-p2p-tool PRIVATE winmm) # ENet's timer calls
    endif()
endif()
