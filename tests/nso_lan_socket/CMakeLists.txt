# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.31)

if (CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(eden_nso_lan_socket_probe LANGUAGES NONE)
    enable_testing()
    include("${CMAKE_CURRENT_LIST_DIR}/../nso_lan_probe_build.cmake")
    if(WIN32)
        configure_probe_build(nso_lan_socket_probe_win)
    else()
        configure_probe_build(nso_lan_socket_probe nso_lan_socket_interop)
    endif()
    return()
endif()

set(eden_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
add_library(nso_lan_socket_probe_support STATIC
    stubs.cpp
    "${eden_src}/core/internal_network/network.cpp"
    "${eden_src}/core/internal_network/nso_lan.cpp"
    "${eden_src}/core/internal_network/nso_lan_socket.cpp")
target_compile_options(nso_lan_socket_probe_support PRIVATE
    "$<IF:$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>,/FI,-include>${CMAKE_CURRENT_SOURCE_DIR}/test_support.h")
target_compile_definitions(nso_lan_socket_probe_support PRIVATE
    AssertFailSoftImpl=ProbeAssertFailSoftImpl AssertFatalImpl=ProbeAssertFatalImpl)
target_link_libraries(nso_lan_socket_probe_support PUBLIC
    common network Threads::Threads nlohmann_json::nlohmann_json ${PLATFORM_LIBRARIES})
if (WIN32)
    target_sources(nso_lan_socket_probe_support PRIVATE
        "${eden_src}/core/internal_network/nso_lan_socket_win.cpp"
        "${eden_src}/core/internal_network/nso_lan_platform_win.cpp")
    target_link_libraries(nso_lan_socket_probe_support PUBLIC ws2_32 advapi32)
    add_executable(nso_lan_socket_probe_win socket_probe_win.cpp)
    target_link_libraries(nso_lan_socket_probe_win PRIVATE nso_lan_socket_probe_support)
    add_test(NAME nso_lan_socket_regressions_win COMMAND nso_lan_socket_probe_win)
else()
    add_executable(nso_lan_socket_probe socket_probe.cpp)
    target_link_libraries(nso_lan_socket_probe PRIVATE nso_lan_socket_probe_support)
    add_executable(nso_lan_socket_interop interop_probe.cpp)
    target_link_libraries(nso_lan_socket_interop PRIVATE nso_lan_socket_probe_support)

    add_test(NAME nso_lan_socket_regressions COMMAND nso_lan_socket_probe)
    if(NSO_LAN_RUNTIME_BINARY)
        add_test(NAME nso_lan_socket_go_interop
            COMMAND nso_lan_socket_interop --runtime-binary "${NSO_LAN_RUNTIME_BINARY}")
    endif()
endif()
