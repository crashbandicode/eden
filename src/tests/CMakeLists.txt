# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2018 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

add_executable(tests
    common/bit_field.cpp
    common/cityhash.cpp
    common/container_hash.cpp
    common/fibers.cpp
    common/host_memory.cpp
    common/param_package.cpp
    common/range_map.cpp
    common/ring_buffer.cpp
    common/scratch_buffer.cpp
    common/undefined_fix.cpp
    common/unique_function.cpp
    core/core_timing.cpp
    core/file_sys/nca_metadata.cpp
    core/file_sys/program_metadata.cpp
    core/loader/extracted_nsp.cpp
    core/internal_network/network.cpp
    core/lan_discovery.cpp
    core/nce_thread_pointers.cpp
    core/spl_csrng.cpp
    video_core/memory_tracker.cpp
    video_core/nv01_timer.cpp
    video_core/pipeline_cache_file.cpp
    video_core/pipeline_stored_state.cpp
    video_core/texture_cache_unmap.cpp
    video_core/translated_shader_store.cpp
    input_common/calibration_configuration_job.cpp
    input/virtual_gamepad.cpp
)

create_target_directory_groups(tests)

target_link_libraries(tests PRIVATE common core input_common network video_core)
target_link_libraries(tests PRIVATE ${PLATFORM_LIBRARIES} Catch2::Catch2WithMain
    Threads::Threads OpenSSL::SSL OpenSSL::Crypto nlohmann_json::nlohmann_json)

add_test(NAME tests COMMAND tests)

# Decentralized rooms: fast, offline, no Eden core needed.
add_executable(network-p2p-tests network/p2p.cpp network/p2p_room_v3.cpp network/p2p_routing.cpp
    network/p2p_volunteer.cpp network/p2p_lan_follow.cpp)
target_link_libraries(network-p2p-tests PRIVATE network_p2p Catch2::Catch2WithMain)
# The room-code cases need the adapter's grammar; a build without the secure room tests the refusals instead.
get_property(_p2p_tests_room_v3 GLOBAL PROPERTY EDEN_P2P_ROOM_V3)
if (_p2p_tests_room_v3)
    target_compile_definitions(network-p2p-tests PRIVATE EDEN_P2P_ROOM_V3)
    target_link_libraries(network-p2p-tests PRIVATE eden_mainline_adapter) # exercise the caller's interface filter
endif()
add_test(NAME network-p2p-tests COMMAND network-p2p-tests)
# Room admission (direct-room nicknames, code-room seat proofs) and adoption of a bound socket on 127.0.0.1:
# the room module and ENet only.
add_executable(network-room-tests network/room.cpp network/code_room.cpp network/code_room_channels.cpp
    network/enet_receive_limit.cpp network/enet_inject.cpp network/enet_outgoing_hook.cpp network/socket_adopt.cpp network/standby_leg.cpp)
target_link_libraries(network-room-tests PRIVATE network common enet::enet Catch2::Catch2WithMain)
if (WIN32)
    target_link_libraries(network-room-tests PRIVATE winmm) # ENet's timer calls
    target_compile_definitions(network-room-tests PRIVATE NOMINMAX) # windows.h min/max macros (see network-hub-tests)
endif()
add_test(NAME network-room-tests COMMAND network-room-tests)
# A multi-member room by code end to end on loopback (hub, room, guest sessions); skips without the adapter.
add_executable(network-hub-tests network/p2p_hub.cpp network/p2p_stage.cpp network/p2p_recovery.cpp
    network/p2p_room_routes.cpp)
target_link_libraries(network-hub-tests PRIVATE network_p2p network common enet::enet Catch2::Catch2WithMain)
# 0.3.2 in-room routing: the cases run only where network_p2p was built with the core's routing calls.
get_property(_p2p_tests_room_routing GLOBAL PROPERTY EDEN_P2P_ROOM_ROUTING)
if (_p2p_tests_room_routing)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_ROOM_ROUTING)
endif()
get_property(_p2p_tests_chair_stream GLOBAL PROPERTY EDEN_P2P_ROOM_CHAIR_STREAM)
if (_p2p_tests_chair_stream)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_ROOM_CHAIR_STREAM)
endif()
get_property(_p2p_tests_return_drain GLOBAL PROPERTY EDEN_P2P_ROOM_RETURN_DRAIN)
if (_p2p_tests_return_drain)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_ROOM_RETURN_DRAIN)
endif()
get_property(_p2p_tests_creator_links GLOBAL PROPERTY EDEN_P2P_CREATOR_LINKS)
if (_p2p_tests_creator_links)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_CREATOR_LINKS)
endif()
get_property(_p2p_tests_member_admission GLOBAL PROPERTY EDEN_P2P_MEMBER_ADMISSION)
if (_p2p_tests_member_admission)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_MEMBER_ADMISSION)
endif()
get_property(_p2p_tests_volunteer GLOBAL PROPERTY EDEN_P2P_VOLUNTEER)
if (_p2p_tests_volunteer)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_VOLUNTEER)
endif()
get_property(_p2p_tests_volunteer_reclaim GLOBAL PROPERTY EDEN_P2P_VOLUNTEER_RECLAIM)
if (_p2p_tests_volunteer_reclaim)
    target_compile_definitions(network-hub-tests PRIVATE EDEN_P2P_VOLUNTEER_RECLAIM)
endif()
if (WIN32)
    target_link_libraries(network-hub-tests PRIVATE winmm) # ENet's timer calls
    # windows.h (through ENet and the adapter's headers) defines min/max macros, which break std::min/std::max in
    # the test sources under clang-cl. The product's NOMINMAX covers room_member.cpp only; the test target sets it.
    target_compile_definitions(network-hub-tests PRIVATE NOMINMAX)
endif()
add_test(NAME network-hub-tests COMMAND network-hub-tests)
add_test(NAME bsd_automatic_bind COMMAND tests "[bsd-automatic-bind]")
set_tests_properties(bsd_automatic_bind PROPERTIES ENVIRONMENT_MODIFICATION "EDEN_NSO_LAN_CONFIG=unset:")

if (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../tests/nso_lan_fixture nso_lan_fixture)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../tests/nso_lan_socket nso_lan_socket)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../tests/nso_lan_lifetime nso_lan_lifetime)
    endif()

    add_executable(host-memory-fault-tests common/host_memory_fault.cpp)
    target_link_libraries(host-memory-fault-tests PRIVATE common Catch2::Catch2WithMain ${PLATFORM_LIBRARIES})
    add_test(NAME host-memory-fault-tests COMMAND host-memory-fault-tests)
endif()

# Small standalone diagnostic test: no emulator, renderer or GPU runtime dependency.
add_executable(gpu-write-read-trace-tests
    common/gpu_write_read_trace.cpp
    ../common/gpu_write_read_trace.cpp)
target_include_directories(gpu-write-read-trace-tests PRIVATE ..)
target_link_libraries(gpu-write-read-trace-tests PRIVATE Threads::Threads)
add_test(NAME gpu-write-read-trace-tests COMMAND gpu-write-read-trace-tests)

add_executable(guest-tracepoint-tests
    core/guest_tracepoint.cpp
    ../core/debugger/guest_tracepoint.cpp)
target_include_directories(guest-tracepoint-tests PRIVATE ..)
target_link_libraries(guest-tracepoint-tests PRIVATE common_types Threads::Threads)
add_test(NAME guest-tracepoint-tests COMMAND guest-tracepoint-tests)

add_executable(guest-trace-tests core/guest_trace.cpp
    ../core/debugger/guest_trace.cpp ../core/debugger/trace_expression.cpp)
target_include_directories(guest-trace-tests PRIVATE ..)
target_link_libraries(guest-trace-tests PRIVATE common_types Threads::Threads)
add_test(NAME guest-trace-tests COMMAND guest-trace-tests)

foreach(component IN ITEMS expression modules fault)
    add_executable(trace-${component}-tests core/trace_${component}.cpp
        ../core/debugger/trace_${component}.cpp)
    target_include_directories(trace-${component}-tests PRIVATE ..)
    target_link_libraries(trace-${component}-tests PRIVATE common_types Threads::Threads)
    add_test(NAME trace-${component}-tests COMMAND trace-${component}-tests)
endforeach()
target_link_libraries(trace-modules-tests PRIVATE OpenSSL::Crypto ${PLATFORM_LIBRARIES})
if (WIN32)
    target_link_libraries(trace-modules-tests PRIVATE crypt32)
endif()

# needed for vma
if (NOT MSVC)
    target_compile_options(tests PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-conversion>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-unused-variable>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-unused-parameter>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-missing-field-initializers>)
endif()

# LDN LAN wire and socket probes have no renderer/firmware dependency.
add_executable(ldn-mitm-codec-tests core/ldn_mitm_codec.cpp
    ../core/hle/service/ldn/ldn_mitm_codec.cpp)
target_include_directories(ldn-mitm-codec-tests PRIVATE ..)
add_test(NAME ldn-mitm-codec-tests COMMAND ldn-mitm-codec-tests)

add_executable(ldn-mitm-runtime-tests core/ldn_mitm_runtime.cpp
    ../core/hle/service/ldn/ldn_mitm_codec.cpp ../core/hle/service/ldn/ldn_mitm_runtime.cpp)
target_include_directories(ldn-mitm-runtime-tests PRIVATE ..)
target_link_libraries(ldn-mitm-runtime-tests PRIVATE Threads::Threads)
if(TARGET Boost::asio)
    target_link_libraries(ldn-mitm-runtime-tests PRIVATE Boost::asio)
else()
    target_link_libraries(ldn-mitm-runtime-tests PRIVATE Boost::headers)
endif()
if(WIN32)
    target_link_libraries(ldn-mitm-runtime-tests PRIVATE ws2_32 mswsock)
endif()
add_test(NAME ldn-mitm-runtime-tests COMMAND ldn-mitm-runtime-tests)

# The window flags of the borderless fullscreen window (header only; Qt's flag types).
if (ENABLE_QT)
    add_executable(borderless-window-tests yuzu/borderless_window.cpp)
    target_include_directories(borderless-window-tests PRIVATE ..)
    target_link_libraries(borderless-window-tests PRIVATE Qt6::Core Catch2::Catch2WithMain)
    add_test(NAME borderless-window-tests COMMAND borderless-window-tests)
    add_executable(recording-request-tests yuzu/recording_request.cpp)
    target_include_directories(recording-request-tests PRIVATE ..)
    target_link_libraries(recording-request-tests PRIVATE Qt6::Core Catch2::Catch2WithMain)
    add_test(NAME recording-request-tests COMMAND recording-request-tests)
endif()

add_executable(mp4-recording-tests
    video_core/recording.cpp
    video_core/recording_avcodec.cpp
    video_core/recording_mp4.cpp
    video_core/recording_session.cpp
    ../video_core/recording/nv12.cpp
    ../video_core/recording/annexb.cpp
    ../video_core/recording/encoder_factory.cpp
    ../video_core/recording/h264_encoder_avcodec.cpp
    ../video_core/recording/mp4_writer.cpp
    ../video_core/recording/session.cpp
    ../video_core/recording/frame_overlay.cpp)
target_include_directories(mp4-recording-tests PRIVATE .. ${FFmpeg_INCLUDE_DIR})
target_link_libraries(mp4-recording-tests PRIVATE common_types Catch2::Catch2WithMain Threads::Threads ${FFmpeg_LIBRARIES})
target_link_options(mp4-recording-tests PRIVATE ${FFmpeg_LDFLAGS})
if(LIBVA_FOUND)
    target_link_libraries(mp4-recording-tests PRIVATE ${LIBVA_LIBRARIES})
endif()
if(TARGET ffmpeg-build)
    add_dependencies(mp4-recording-tests ffmpeg-build)
endif()
add_test(NAME mp4-recording-tests COMMAND mp4-recording-tests)

if(WIN32)
    target_sources(mp4-recording-tests PRIVATE video_core/recording_mf.cpp ../video_core/recording/h264_encoder_mf.cpp)
    target_link_libraries(mp4-recording-tests PRIVATE mfplat mfuuid ole32)
    target_compile_definitions(mp4-recording-tests PRIVATE NOMINMAX) # windows.h min/max macros (see network-hub-tests)
endif()
