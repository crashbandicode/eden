# SPDX-License-Identifier: GPL-3.0-or-later
# Probe for guest socket descriptor lifetime in the bsd service. It compiles the production header-only
# src/core/hle/service/sockets/descriptor_table.h that bsd.cpp uses, against probe sockets on real
# AF_UNIX socketpairs.
#
#   nso_lan_lifetime_probe                 the passing regression suite (registered with ctest)
#   nso_lan_lifetime_probe --legacy-repro  replays the pre-fix bsd.cpp pattern; with
#                                          -DNSO_LAN_LIFETIME_ASAN=ON it must abort with an
#                                          AddressSanitizer heap-use-after-free report
cmake_minimum_required(VERSION 3.31)
if (CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(eden_nso_lan_lifetime_probe LANGUAGES NONE)
    enable_testing()
    include("${CMAKE_CURRENT_LIST_DIR}/../nso_lan_probe_build.cmake")
    configure_probe_build(nso_lan_lifetime_probe)
    return()
endif()

option(NSO_LAN_LIFETIME_ASAN "Build the lifetime probe with AddressSanitizer" OFF)
add_executable(nso_lan_lifetime_probe lifetime_probe.cpp)
target_compile_options(nso_lan_lifetime_probe PRIVATE -Wall -Wextra)
target_link_libraries(nso_lan_lifetime_probe PRIVATE common network Threads::Threads ${PLATFORM_LIBRARIES})
if(NSO_LAN_LIFETIME_ASAN)
    target_compile_options(nso_lan_lifetime_probe PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(nso_lan_lifetime_probe PRIVATE -fsanitize=address)
endif()

add_test(NAME nso_lan_lifetime_regressions COMMAND nso_lan_lifetime_probe)
