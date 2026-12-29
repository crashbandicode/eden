# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Qt-free control protocol shared by the frontends (Android now; the desktop moves onto it later).
add_library(frontend_control STATIC
    control_jobs.cpp
    control_jobs.h
    control_protocol.cpp
    control_protocol.h
    control_recording.cpp
    control_recording.h
    control_room.cpp
    control_room.h)

if (UNIX)
    target_sources(frontend_control PRIVATE
        control_dispatcher.cpp
        control_dispatcher.h
        control_posix_server.cpp
        control_posix_server.h)
endif()

create_target_directory_groups(frontend_control)
target_link_libraries(frontend_control PUBLIC nlohmann_json::nlohmann_json)
if (UNIX AND NOT ANDROID)
    find_package(Threads REQUIRED)
    target_link_libraries(frontend_control PRIVATE Threads::Threads)
endif()

# input.* (the desktop's ControlInput without Qt, plus the chord): needs the emulator's HID and input stacks.
if (TARGET hid_core AND TARGET input_common)
    add_library(frontend_control_input STATIC
        control_input.cpp
        control_input.h)
    create_target_directory_groups(frontend_control_input)
    target_link_libraries(frontend_control_input PUBLIC frontend_control PRIVATE common hid_core input_common)
endif()