# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# The Android frontend's control stack built for Linux (no Android, no Qt, no emulator core): the shared
# src/frontend_common/control sources and a stand-in room. Run with tests/control/test_posix_control.py.
cmake_minimum_required(VERSION 3.31)
project(eden_control_posix_tests LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)
set(CONTROL ../../../frontend_common/control)
add_executable(eden-control-posix-fixture
    control_posix_fixture.cpp
    ${CONTROL}/control_applet.cpp
    ${CONTROL}/control_dispatcher.cpp
    ${CONTROL}/control_jobs.cpp
    ${CONTROL}/control_posix_server.cpp
    ${CONTROL}/control_protocol.cpp
    ${CONTROL}/control_recording.cpp
    ${CONTROL}/control_room.cpp
    ${CONTROL}/macro_file.cpp)
target_include_directories(eden-control-posix-fixture PRIVATE ../../..)
target_link_libraries(eden-control-posix-fixture PRIVATE nlohmann_json::nlohmann_json Threads::Threads)
# The flags Eden builds these sources with (src/CMakeLists.txt, ENABLE_WERROR), so the fixture catches the same errors.
target_compile_options(eden-control-posix-fixture PRIVATE -fno-rtti -Werror=all -Werror=extra
    -Werror=missing-declarations -Werror=shadow -Werror=unused -Wno-unused-parameter -Wno-missing-field-initializers)
