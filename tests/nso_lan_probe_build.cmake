# SPDX-License-Identifier: GPL-3.0-or-later
# Configure Eden's module graph, build the chosen probe targets, and expose their CTest cases.
function(configure_probe_build)
    get_filename_component(suite "${CMAKE_CURRENT_SOURCE_DIR}" NAME)
    set(inner "${CMAKE_BINARY_DIR}/eden")
    set(generator "${CMAKE_GENERATOR}")
    if(generator MATCHES "Makefiles")
        set(generator Ninja) # Makefile generators cannot scan C++ module dependencies.
    endif()

    set(options -DENABLE_QT=OFF -DYUZU_ROOM_STANDALONE=OFF -DCMAKE_BUILD_TYPE=Release)
    # Carry through explicit -D options, including compilers, dependency caches and the Go runtime.
    get_cmake_property(entries CACHE_VARIABLES)
    foreach(entry IN LISTS entries)
        get_property(help CACHE "${entry}" PROPERTY HELPSTRING)
        if(help MATCHES "^No help, variable specified on the command line")
            string(REPLACE ";" "\\;" value "${${entry}}")
            list(APPEND options "-D${entry}=${value}")
        endif()
    endforeach()
    if(CMAKE_GENERATOR_PLATFORM)
        list(APPEND options -A "${CMAKE_GENERATOR_PLATFORM}")
    endif()
    if(CMAKE_GENERATOR_TOOLSET)
        list(APPEND options -T "${CMAKE_GENERATOR_TOOLSET}")
    endif()

    get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    foreach(config IN ITEMS Debug Release RelWithDebInfo MinSizeRel)
        string(TOUPPER "${config}" upper)
        set(out "${CMAKE_BINARY_DIR}")
        if(multi_config)
            string(APPEND out "/${config}")
        endif()
        list(APPEND options "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_${upper}=${out}")
    endforeach()
    execute_process(COMMAND "${CMAKE_COMMAND}"
        -S "${CMAKE_CURRENT_SOURCE_DIR}/../.." -B "${inner}" -G "${generator}"
        ${options} -DYUZU_TESTS=ON -DBUILD_TESTING=ON COMMAND_ERROR_IS_FATAL ANY)

    set(build "${CMAKE_COMMAND}" --build "${inner}")
    if(multi_config)
        list(APPEND build --config "$<CONFIG>")
    endif()
    # Share a single build of common and network modules across all requested executables.
    add_custom_target(probes ALL COMMAND ${build} --target ${ARGN} USES_TERMINAL VERBATIM)
    foreach(target IN LISTS ARGN)
        add_custom_target(${target} COMMAND ${build} --target ${target} USES_TERMINAL VERBATIM)
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${inner}/src/tests/${suite}/CTestTestfile.cmake")
endfunction()
