# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Qt-free control protocol shared by the frontends (Android now; the desktop moves onto it later).
add_library(frontend_control STATIC
    control_applet.cpp
    control_applet.h
    control_jobs.cpp
    control_jobs.h
    control_protocol.cpp
    control_protocol.h
    control_recording.cpp
    control_recording.h
    control_room.cpp
    control_room.h
    macro_file.cpp
    macro_file.h)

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

# The methods that reach into the emulator (input.* with the chord, settings.*, log.filter): the desktop's
# adapter code without Qt. Needs the settings, HID and input stacks.
if (TARGET core AND TARGET hid_core AND TARGET input_common)
    add_library(frontend_control_emu STATIC
        control_input.cpp
        control_input.h
        control_settings.cpp
        control_settings.h
        control_trace.cpp
        control_trace.h
        macro_engine.cpp
        macro_engine.h)
    create_target_directory_groups(frontend_control_emu)
    target_link_libraries(frontend_control_emu PUBLIC frontend_control PRIVATE common core hid_core input_common)
endif()