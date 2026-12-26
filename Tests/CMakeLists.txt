# MafiaNet Test Suites (GoogleTest)
#
# Two binaries, both discovered by CTest via gtest_discover_tests:
#   UnitTests        (Tests/Unit)        label "unit"        — hermetic and
#     deterministic: no loopback networking, no wall-clock deadlines.
#   IntegrationTests (Tests/Integration) label "integration" — real UDP over
#     loopback on OS-assigned ports, so it runs in parallel; per-test timeout;
#     CI retries transient timing misses (ctest --repeat until-pass:3).
#   FuzzCorpus.*     (Tests/Fuzz)        label "unit"        — replays the
#     checked-in fuzz corpus through each harness.
#   SoakTests        (Tests/Soak)        label "soak"        — opt-in
#     (MAFIANET_BUILD_SOAK_TESTS): minutes-long simulated and loopback runs.
#
# Under ctest every TEST() runs in its own process, so no state (sockets,
# peers, GUIDs) can bleed between tests — the historical source of CI flakes.
#
# Copyright (c) 2026, MafiaHub
# Licensed under MIT-style license

include(FetchContent)

# -----------------------------------------------------------------------------
# GoogleTest - unit testing framework
# -----------------------------------------------------------------------------
FetchContent_Declare(
    googletest
    URL      https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
)

# GoogleTest configuration
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
# For Windows: prevent overriding the parent project's compiler/linker settings
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# Shared helpers inherited from the legacy suite (wait/connect polling,
# packet-drop plugins, timers).
file(GLOB TEST_SUPPORT_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Support/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Support/*.h"
)
add_library(TestSupport STATIC ${TEST_SUPPORT_SOURCES})
# SimulatedNetwork reads Debug-only RakPeer and ReliabilityLayer layouts.
target_compile_definitions(TestSupport PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
target_link_libraries(TestSupport PUBLIC MafiaNet::MafiaNetStatic sodium)
target_include_directories(TestSupport PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/Support
    ${PROJECT_SOURCE_DIR}/Source/include
)
set_target_properties(TestSupport PROPERTIES FOLDER "Tests")
mafianet_enable_warnings(TestSupport)

# -----------------------------------------------------------------------------
# Unit suite
# -----------------------------------------------------------------------------
file(GLOB UNIT_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Unit/*.cpp"
)
add_executable(UnitTests ${UNIT_TEST_SOURCES})
target_link_libraries(UnitTests PRIVATE TestSupport GTest::gtest_main)
# RakVoice tests read encoder settings back through the Opus API. The library already links
# Opus statically, so only its headers are added (linking opus again duplicates libopus.a).
target_include_directories(UnitTests PRIVATE $<TARGET_PROPERTY:opus,INTERFACE_INCLUDE_DIRECTORIES>)
# Mirror the library's Debug definition (Source/CMakeLists.txt) so tests can
# tell whether the library was built with RakAssert live — some tests exercise
# release-only backstops that would trip the assert in Debug.
target_compile_definitions(UnitTests PRIVATE $<$<CONFIG:Debug>:_DEBUG>
    # ServerReplySeedTests replays checked-in fuzz seeds.
    MAFIANET_FUZZ_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/Fuzz/corpus")
# The extras (HTTP, telnet and RakNet transports) are covered when that library is built;
# their tests compile to nothing otherwise.
if(TARGET MafiaNetExtras)
    target_link_libraries(UnitTests PRIVATE MafiaNetExtras)
    target_compile_definitions(UnitTests PRIVATE MAFIANET_TESTS_HAVE_EXTRAS=1)
endif()
set_target_properties(UnitTests PROPERTIES FOLDER "Tests")
mafianet_enable_warnings(UnitTests)
# Each test file still includes what it uses: CI builds under sccache, without them.
if(MAFIANET_PRECOMPILE_HEADERS)
    target_precompile_headers(UnitTests PRIVATE
        <gtest/gtest.h> <algorithm> <map> <memory> <string> <vector>
        <mafianet/bit_stream.h> <mafianet/ecs.h> <mafianet/message_identifiers.h> <mafianet/peer_interface.h>)
endif()

gtest_discover_tests(UnitTests
    PROPERTIES LABELS unit
    DISCOVERY_TIMEOUT 60
)

# -----------------------------------------------------------------------------
# Integration suite
# -----------------------------------------------------------------------------
file(GLOB INTEGRATION_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/Integration/*.cpp"
)
add_executable(IntegrationTests ${INTEGRATION_TEST_SOURCES})
target_link_libraries(IntegrationTests PRIVATE TestSupport GTest::gtest_main)
# Must match the library: RakPeer carries _DEBUG-only members, so a translation unit that
# disagrees about _DEBUG disagrees about sizeof(RakPeer) and about every member offset after
# them. Harmless while tests only ever hold pointers returned by RakPeerInterface::GetInstance(),
# and memory corruption the moment one constructs a RakPeer-derived object itself.
target_compile_definitions(IntegrationTests PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
set_target_properties(IntegrationTests PROPERTIES FOLDER "Tests")
mafianet_enable_warnings(IntegrationTests)
if(MAFIANET_PRECOMPILE_HEADERS)
    target_precompile_headers(IntegrationTests PRIVATE
        <gtest/gtest.h> <atomic> <string> <thread> <vector>
        <mafianet/bit_stream.h> <mafianet/get_time.h> <mafianet/message_identifiers.h> <mafianet/peer_handle.h>
        <mafianet/peer_interface.h> <mafianet/sleep.h>)
    # A file that defines a macro before its first include (a system header switch) cannot have
    # headers included ahead of it.
    set_source_files_properties(Integration/DualStackDefaultLiveTests.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()

# Every integration test binds OS-assigned ports (TestHelpers::StartOnLoopback)
# and its own temp directories, so the suite runs in parallel under ctest -j.
gtest_discover_tests(IntegrationTests
    PROPERTIES LABELS integration TIMEOUT 600
    DISCOVERY_TIMEOUT 60
)

# -----------------------------------------------------------------------------
# Soak suite (opt-in: MAFIANET_BUILD_SOAK_TESTS)
# -----------------------------------------------------------------------------
# Far longer and wider than the two suites above: hundreds of peers on the
# simulated network over many minutes of virtual time, and a threaded loopback
# run lasting minutes of wall-clock time. Label "soak" only, so a plain ctest
# or -L unit / -L integration never runs them. Run with: ctest -L soak
if(MAFIANET_BUILD_SOAK_TESTS)
    file(GLOB SOAK_TEST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/Soak/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/Soak/*.h"
    )
    add_executable(SoakTests ${SOAK_TEST_SOURCES})
    target_link_libraries(SoakTests PRIVATE TestSupport GTest::gtest_main)
    # Must match the library's _DEBUG (see IntegrationTests above).
    target_compile_definitions(SoakTests PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
    set_target_properties(SoakTests PROPERTIES FOLDER "Tests")
    mafianet_enable_warnings(SoakTests)

    gtest_discover_tests(SoakTests
        PROPERTIES LABELS soak TIMEOUT 3600
        DISCOVERY_TIMEOUT 60
    )
endif()

# -----------------------------------------------------------------------------
# Fuzz harnesses: corpus replay (always) and libFuzzer targets (opt-in)
# -----------------------------------------------------------------------------
add_subdirectory(Fuzz)
