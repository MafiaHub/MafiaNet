# MafiaNet Flecs dependency
#
# MafiaNet's replication is ECS-first: the game's flecs::world is the replicated
# state (mafianet/ecs.h). Flecs is therefore a public dependency of the core
# libraries. The game and MafiaNet must share ONE Flecs runtime (Flecs keeps
# process state such as its OS API table), so:
#  - MafiaNetStatic links MAFIANET_FLECS_STATIC_TARGET (flecs::flecs_static);
#  - the shared MafiaNet links MAFIANET_FLECS_SHARED_TARGET (flecs::flecs, the
#    shared libflecs), never a static copy of its own.
# Both come from a target the parent project already defines (for example
# vcpkg's flecs package, before add_subdirectory of MafiaNet), or otherwise from
# a pinned release fetched with FetchContent.
#
# Copyright (c) 2026, MafiaHub
# Licensed under MIT-style license

set(MAFIANET_FLECS_VERSION "4.2.0")
set(MAFIANET_FLECS_SHA256 "4107b0a36aa25f80ddcd6f939451ccfe1bacafcccdd2695840a4a8c413d05b40")

if(TARGET flecs::flecs_static OR TARGET flecs::flecs)
    message(STATUS "MafiaNet: using the Flecs targets defined by the parent project")
    # A parent with only one flavour gets it for both libraries.
    if(TARGET flecs::flecs_static)
        set(MAFIANET_FLECS_STATIC_TARGET flecs::flecs_static)
    else()
        set(MAFIANET_FLECS_STATIC_TARGET flecs::flecs)
    endif()
    if(TARGET flecs::flecs)
        set(MAFIANET_FLECS_SHARED_TARGET flecs::flecs)
    else()
        set(MAFIANET_FLECS_SHARED_TARGET flecs::flecs_static)
    endif()
    set(MAFIANET_FLECS_FETCHED OFF)
else()
    include(FetchContent)
    message(STATUS "Fetching Flecs ${MAFIANET_FLECS_VERSION}...")
    FetchContent_Declare(
        flecs
        URL      https://github.com/SanderMertens/flecs/archive/refs/tags/v${MAFIANET_FLECS_VERSION}.tar.gz
        URL_HASH SHA256=${MAFIANET_FLECS_SHA256}
    )
    set(FLECS_STATIC ${MAFIANET_BUILD_STATIC} CACHE BOOL "" FORCE)
    set(FLECS_SHARED ${MAFIANET_BUILD_SHARED} CACHE BOOL "" FORCE)
    set(FLECS_PIC ON CACHE BOOL "" FORCE)
    set(FLECS_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(flecs)
    set(MAFIANET_FLECS_FETCHED_TARGETS)
    # Flecs counts allocations in plain process-wide integers (ecs_os_api_*_count,
    # ecs_block_allocator_*_count, ecs_stack_allocator_*_count) that every world increments: two
    # worlds on two threads (a server and a client in one process) race on them, which
    # ThreadSanitizer reports. Nothing in MafiaNet reads them (they only feed Flecs' statistics
    # addon), and FLECS_ACCURATE_COUNTERS, which makes them atomic, does not build with GCC on
    # Flecs 4.2.0, so they are compiled out. Only Flecs' own sources use the macros: PRIVATE.
    foreach(_mafianet_flecs_target flecs_static flecs)
        if(TARGET ${_mafianet_flecs_target})
            target_compile_definitions(${_mafianet_flecs_target} PRIVATE FLECS_DISABLE_COUNTERS)
        endif()
    endforeach()
    unset(_mafianet_flecs_target)
    if(TARGET flecs_static)
        set_target_properties(flecs_static PROPERTIES FOLDER "Dependencies" POSITION_INDEPENDENT_CODE ON)
        if(NOT TARGET flecs::flecs_static)
            add_library(flecs::flecs_static ALIAS flecs_static)
        endif()
        set(MAFIANET_FLECS_STATIC_TARGET flecs::flecs_static)
        list(APPEND MAFIANET_FLECS_FETCHED_TARGETS flecs_static)
    endif()
    if(TARGET flecs)
        set_target_properties(flecs PROPERTIES FOLDER "Dependencies")
        if(NOT TARGET flecs::flecs)
            add_library(flecs::flecs ALIAS flecs)
        endif()
        set(MAFIANET_FLECS_SHARED_TARGET flecs::flecs)
        list(APPEND MAFIANET_FLECS_FETCHED_TARGETS flecs)
    endif()
    set(MAFIANET_FLECS_FETCHED ON)
endif()
