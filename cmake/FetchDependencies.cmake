# MafiaNet Dependency Fetching
#
# This module fetches all required dependencies using CMake's FetchContent.
# Dependencies are always fetched (no system package fallback) for reproducible builds.
#
# Copyright (c) 2024, MafiaHub
# Licensed under MIT-style license

include(FetchContent)

message(STATUS "Fetching MafiaNet dependencies...")

# -----------------------------------------------------------------------------
# jansson - JSON library for ComprehensivePCGame master server communication
# -----------------------------------------------------------------------------
FetchContent_Declare(
    jansson
    URL      https://github.com/akheron/jansson/releases/download/v2.15.1/jansson-2.15.1.tar.gz
    URL_HASH SHA256=0c7114dc0b2d22a670724a1f95922029d7077c19dbf79a584cb8084d2f267f2f
)

# jansson configuration
set(JANSSON_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(JANSSON_BUILD_MAN OFF CACHE BOOL "" FORCE)
set(JANSSON_EXAMPLES OFF CACHE BOOL "" FORCE)
set(JANSSON_WITHOUT_TESTS ON CACHE BOOL "" FORCE)
set(JANSSON_INSTALL OFF CACHE BOOL "" FORCE)

# -----------------------------------------------------------------------------
# miniupnpc - UPnP NAT traversal
# -----------------------------------------------------------------------------
FetchContent_Declare(
    miniupnpc
    URL      https://github.com/miniupnp/miniupnp/archive/refs/tags/miniupnpc_2_3_3.tar.gz
    URL_HASH SHA256=8cf2c833b3e76fc4893ff29c2a376e3394962449e5970e373c0a91421724d222
    SOURCE_SUBDIR  miniupnpc
)

# miniupnpc configuration
set(UPNPC_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(UPNPC_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(UPNPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(UPNPC_BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
set(UPNPC_NO_INSTALL ON CACHE BOOL "" FORCE)

# Note: Opus and RNNoise (used by RakVoice, which is built into the core
# library) are fetched separately in FetchVoiceDependencies.cmake so they are
# always available, independent of MAFIANET_BUILD_SAMPLES.

# -----------------------------------------------------------------------------
# Fetch all dependencies
# -----------------------------------------------------------------------------
FetchContent_MakeAvailable(miniupnpc jansson)

# -----------------------------------------------------------------------------
# Set folder for fetched dependencies in IDE
# -----------------------------------------------------------------------------
if(TARGET libminiupnpc-static)
    set_target_properties(libminiupnpc-static PROPERTIES FOLDER "Dependencies")
endif()
if(TARGET jansson)
    set_target_properties(jansson PROPERTIES FOLDER "Dependencies")
endif()

message(STATUS "MafiaNet dependencies fetched successfully")
