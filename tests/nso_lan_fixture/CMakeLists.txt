# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.31)

if (CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(eden_nso_lan_fixture_probes LANGUAGES NONE)
    enable_testing()
    include("${CMAKE_CURRENT_LIST_DIR}/../nso_lan_probe_build.cmake")
    configure_probe_build(nso_lan_config_probe nso_lan_token_probe nso_lan_error_probe)
    return()
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(eden_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
add_executable(nso_lan_config_probe config_probe.cpp "${eden_src}/core/internal_network/nso_lan.cpp")
target_link_libraries(nso_lan_config_probe PRIVATE common network nlohmann_json::nlohmann_json ${PLATFORM_LIBRARIES})

add_executable(nso_lan_token_probe
    "${eden_src}/tests/core/hle/service/acc/nso_lan_token.cpp"
    "${eden_src}/core/hle/service/acc/nso_lan_token.cpp")
target_link_libraries(nso_lan_token_probe PRIVATE OpenSSL::Crypto nlohmann_json::nlohmann_json ${PLATFORM_LIBRARIES})

add_executable(nso_lan_error_probe error_probe.cpp
    "${eden_src}/core/hle/service/sockets/sockets_translate.cpp"
    "${eden_src}/core/internal_network/network.cpp"
    "${eden_src}/core/internal_network/nso_lan.cpp")
target_link_libraries(nso_lan_error_probe PRIVATE common network nlohmann_json::nlohmann_json ${PLATFORM_LIBRARIES})
target_compile_definitions(nso_lan_error_probe PRIVATE
    AssertFailSoftImpl=ProbeAssertFailSoftImpl AssertFatalImpl=ProbeAssertFatalImpl)
if(WIN32)
    target_link_libraries(nso_lan_error_probe PRIVATE ws2_32)
endif()

add_test(NAME nso_lan_guest_errors COMMAND nso_lan_error_probe)
add_test(NAME nso_lan_fixture_regressions
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run_probes.py"
        --config-probe "$<TARGET_FILE:nso_lan_config_probe>"
        --token-probe "$<TARGET_FILE:nso_lan_token_probe>")
