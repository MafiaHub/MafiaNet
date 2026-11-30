# MafiaNet Flecs dependency
#
# MafiaNet's replication is ECS-first: the game's flecs::world is the replicated
# state (mafianet/ecs.h). Flecs is therefore a public dependency of the core
# library, linked as the `flecs::flecs_static` target, from one of two places:
#  - a `flecs::flecs_static` (or `flecs_static`) target the parent project already
#    defines, for example from vcpkg's flecs package before add_subdirectory of
#    MafiaNet: the game and MafiaNet then share one Flecs;
#  - otherwise a pinned release fetched with FetchContent.
#
# Copyright (c) 2026, MafiaHub
# Licensed under MIT-style license

set(MAFIANET_FLECS_VERSION "v4.2.0")

if(TARGET flecs::flecs_static)
    message(STATUS "MafiaNet: using the flecs::flecs_static target defined by the parent project")
    set(MAFIANET_FLECS_FETCHED OFF)
elseif(TARGET flecs_static)
    message(STATUS "MafiaNet: using the flecs_static target defined by the parent project")
    add_library(flecs::flecs_static ALIAS flecs_static)
    set(MAFIANET_FLECS_FETCHED OFF)
else()
    include(FetchContent)
    message(STATUS "Fetching Flecs ${MAFIANET_FLECS_VERSION}...")
    FetchContent_Declare(
        flecs
        GIT_REPOSITORY https://github.com/SanderMertens/flecs.git
        GIT_TAG        ${MAFIANET_FLECS_VERSION}
        GIT_SHALLOW    TRUE
    )
    set(FLECS_STATIC ON CACHE BOOL "" FORCE)
    set(FLECS_SHARED OFF CACHE BOOL "" FORCE)
    set(FLECS_PIC ON CACHE BOOL "" FORCE)
    set(FLECS_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(flecs)
    # Linked into the shared libmafianet as well, so every object must be PIC.
    set_target_properties(flecs_static PROPERTIES
        FOLDER "Dependencies"
        POSITION_INDEPENDENT_CODE ON
    )
    if(NOT TARGET flecs::flecs_static)
        add_library(flecs::flecs_static ALIAS flecs_static)
    endif()
    set(MAFIANET_FLECS_FETCHED ON)
endif()
