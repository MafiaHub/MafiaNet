# MafiaNet - Cross-platform network engine for multiplayer games
#
# Originally based on RakNet 4.082 and MafiaNet
# Copyright (c) 2024, MafiaHub
# Licensed under MIT-style license

cmake_minimum_required(VERSION 3.21)

project(MafiaNet
    VERSION 1.3.0
    DESCRIPTION "Cross-platform network engine for multiplayer games"
    HOMEPAGE_URL "https://github.com/mafiahub/MafiaNet"
    LANGUAGES C CXX
)

if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Darwin|Windows)$")
    message(FATAL_ERROR "MafiaNet supports Linux, macOS, and Windows. Target system: ${CMAKE_SYSTEM_NAME}")
endif()

# Prevent in-source builds
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "In-source builds are not allowed. Create a build directory and run cmake from there.")
endif()

# Dependencies are fetched as release archives checked against a SHA-256 (FetchContent URL /
# URL_HASH). They extract with the time of extraction (CMP0135, CMake 3.24+), so a new archive
# rebuilds everything built from it.
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

# C++17 standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Use folders in IDEs
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# Options
option(MAFIANET_BUILD_SHARED "Build shared library" ON)
option(MAFIANET_BUILD_STATIC "Build static library" ON)
option(MAFIANET_BUILD_SAMPLES "Build sample applications" OFF)
option(MAFIANET_BUILD_TESTS "Build test suite" OFF)
# libFuzzer harnesses (Clang only). Their corpus is replayed by the test suite
# on every compiler regardless; see Tests/Fuzz/.
option(MAFIANET_BUILD_FUZZERS "Build libFuzzer harnesses (Clang)" OFF)
option(MAFIANET_BUILD_BENCHMARKS "Build the google/benchmark microbenchmarks" OFF)
# Long-running soak tests (Tests/Soak, CTest label "soak"): hundreds of simulated
# peers over many minutes of virtual time, and a threaded loopback run of a few
# minutes. Needs MAFIANET_BUILD_TESTS; kept out of the default build and run.
option(MAFIANET_BUILD_SOAK_TESTS "Build the soak tests (label soak)" OFF)
# Line coverage (GCC/Clang --coverage), reported with gcovr; see the coverage preset.
option(MAFIANET_COVERAGE "Instrument the build for line coverage" OFF)
# Non-networking utilities (EmailSender, HTTPConnection/HTTPConnection2,
# TelnetTransport, RakNetTransport2, ConsoleServer, LogCommandParser,
# RakNetCommandParser, PacketConsoleLogger) live in the separate MafiaNetExtras
# target. Off by default; several samples use them, so MAFIANET_BUILD_SAMPLES
# turns it on.
option(MAFIANET_BUILD_EXTRAS "Build the MafiaNetExtras library (SMTP, HTTP, telnet/console transports)" OFF)
if(MAFIANET_BUILD_SAMPLES AND NOT MAFIANET_BUILD_EXTRAS)
    message(STATUS "MafiaNet: MAFIANET_BUILD_SAMPLES requires the extras library; enabling MAFIANET_BUILD_EXTRAS")
    set(MAFIANET_BUILD_EXTRAS ON CACHE BOOL "Build the MafiaNetExtras library (SMTP, HTTP, telnet/console transports)" FORCE)
endif()

# Plugin selection. Every optional plugin in the core library is guarded by a
# _RAKNET_SUPPORT_<Name> flag from native_feature_includes.h. These two settings
# are the supported way to compile plugins out without editing that header:
#   -DMAFIANET_DISABLED_FEATURES="Router2;ReadyEvent"   drop specific plugins
#   -DMAFIANET_MINIMAL=ON                                         drop every optional plugin
# The resulting defines are PUBLIC on the library targets, so consumers see the
# same header configuration the library was built with. See
# docs/getting-started/building.rst ("Minimal builds") and Source/CMakeLists.txt.
set(MAFIANET_DISABLED_FEATURES "" CACHE STRING
    "Semicolon-separated plugin names to compile out (see MAFIANET_OPTIONAL_FEATURES in Source/CMakeLists.txt)")
option(MAFIANET_MINIMAL "Compile out every optional plugin (core transport, RPC and object replication)" OFF)

# Sanitizers (Clang/GCC only): a "+"- or ","-separated list such as
# "address+undefined" or "thread" ("thread" cannot be combined with "address").
# Recoverable UBSan findings are made fatal so they fail the test that hit them.
set(MAFIANET_SANITIZER "" CACHE STRING "Build with sanitizers (e.g. address+undefined, thread)")

# Compiler cache. sccache or ccache is picked up automatically when installed,
# unless the caller already chose a launcher (CI passes one explicitly).
option(MAFIANET_USE_COMPILER_CACHE "Use sccache/ccache when available" ON)

# Compiler warnings on MafiaNet's own targets (see mafianet_enable_warnings).
option(MAFIANET_WARNINGS_AS_ERRORS "Treat compiler warnings in MafiaNet code as errors" OFF)

# Where libsodium comes from (see "Dependencies" below and docs/getting-started/building.rst).
option(MAFIANET_USE_UNOFFICIAL_SODIUM "Find libsodium through vcpkg's unofficial-sodium CMake config package" OFF)

# Ensure at least one library type is built
if(NOT MAFIANET_BUILD_SHARED AND NOT MAFIANET_BUILD_STATIC)
    message(FATAL_ERROR "At least one of MAFIANET_BUILD_SHARED or MAFIANET_BUILD_STATIC must be ON")
endif()

if(MAFIANET_USE_COMPILER_CACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER AND NOT CMAKE_C_COMPILER_LAUNCHER)
    find_program(MAFIANET_COMPILER_CACHE NAMES sccache ccache)
    if(MAFIANET_COMPILER_CACHE)
        message(STATUS "MafiaNet: compiler cache ${MAFIANET_COMPILER_CACHE}")
        set(CMAKE_C_COMPILER_LAUNCHER "${MAFIANET_COMPILER_CACHE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${MAFIANET_COMPILER_CACHE}")
    endif()
endif()

# Precompiled headers for the test binaries (gtest, the standard library, the MafiaNet headers
# most tests include): about 80% less compile time for the unit tests. Off by default under a
# compiler cache, which does not cache compiles that use one reliably (sccache fails on GCC's,
# ccache needs extra sloppiness settings).
if(CMAKE_CXX_COMPILER_LAUNCHER)
    set(_mafianet_pch_default OFF)
else()
    set(_mafianet_pch_default ON)
endif()
option(MAFIANET_PRECOMPILE_HEADERS "Precompile the headers the test binaries share" ${_mafianet_pch_default})
unset(_mafianet_pch_default)

# Applied globally, so FetchContent dependencies are instrumented too: a
# sanitizer runtime with half the program uninstrumented reports false positives
# (notably TSan) and misses overflows that cross into third-party code.
if(MAFIANET_SANITIZER)
    if(MSVC)
        message(FATAL_ERROR "MAFIANET_SANITIZER is not supported with MSVC")
    endif()
    string(REPLACE "+" "," _mafianet_san "${MAFIANET_SANITIZER}")
    message(STATUS "MafiaNet: sanitizers ${_mafianet_san}")
    add_compile_options(-fsanitize=${_mafianet_san} -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${_mafianet_san})
    # GCC on AArch64 (13 and 14 at least) never releases ASan's stack-use-after-return fake frames:
    # the inline epilogue poisons the frame but does not clear its in-use flag, as it does on x86-64.
    # Once a thread has made ~16k calls into frames of a size class, that class is full and every
    # later call scans all of it before falling back to the real stack: ~8 us per call, with no
    # use-after-return detection left. The network thread then cannot keep up with the commands it
    # is sent (Rm3ReceiveThread stalls). Without the fake stack those calls cost nothing extra.
    # Tests/Unit/AsanFakeStackTests.cpp checks that fake frames are either released or not used.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND _mafianet_san MATCHES "address")
        add_compile_options(--param=asan-use-after-return=0)
    endif()
endif()

if(MAFIANET_COVERAGE)
    if(MSVC)
        message(FATAL_ERROR "MAFIANET_COVERAGE is not supported with MSVC")
    endif()
    # Atomic counters: the network threads update them concurrently, and
    # non-atomic ones come out negative, which gcovr rejects.
    add_compile_options(--coverage -O0 -fprofile-update=atomic)
    add_link_options(--coverage)
endif()

# Dependencies
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
# libsodium is linked as the `sodium` target, from one of three places:
#  - a `sodium` target the parent project already defines (add_subdirectory of MafiaNet after providing it);
#  - vcpkg's unofficial-sodium config package, with MAFIANET_USE_UNOFFICIAL_SODIUM;
#  - otherwise cmake/Findsodium.cmake.
# The installed MafiaNetConfig.cmake looks for libsodium the same way the build did (MAFIANET_SODIUM_PACKAGE).
if(TARGET sodium)
    message(STATUS "MafiaNet: using the sodium target defined by the parent project")
    set(MAFIANET_SODIUM_PACKAGE sodium)
elseif(MAFIANET_USE_UNOFFICIAL_SODIUM)
    find_package(unofficial-sodium CONFIG REQUIRED)
    # Not an ALIAS: the exported targets keep linking `sodium`, which the installed config defines again.
    add_library(sodium INTERFACE IMPORTED)
    target_link_libraries(sodium INTERFACE unofficial-sodium::sodium)
    set(MAFIANET_SODIUM_PACKAGE unofficial-sodium)
else()
    find_package(sodium 1.0.18 REQUIRED)
    set(MAFIANET_SODIUM_PACKAGE sodium)
endif()
find_package(Threads REQUIRED)

# Include helpers
include(MafiaNetHelpers)

# RakVoice is built into the core library, so its dependencies (Opus, RNNoise)
# are always fetched, before the Source subdirectory that consumes them.
include(FetchVoiceDependencies)

# Replication is ECS-first (mafianet/ecs.h): Flecs is a public dependency of the core.
include(FetchFlecs)

# Platform-specific settings
if(WIN32)
    add_compile_definitions(
        _CRT_SECURE_NO_DEPRECATE
        _CRT_NONSTDC_NO_DEPRECATE
        # Suppress the legacy Winsock 1.1 header. Several samples include
        # <windows.h> before the MafiaNet headers that pull in <winsock2.h>;
        # without this, windows.h drags in winsock.h first and winsock2.h then
        # redefines sockaddr/fd_set/etc. (C2011/C2375). winsock2.h itself
        # defines _WINSOCKAPI_ for the same reason, so predefining it globally
        # is consistent and harmless for the core library. Define it empty, exactly as
        # winsock2.h does: a plain -D_WINSOCKAPI_ means "1", and newer Windows SDKs
        # (10.0.26100) then warn C4005 on the redefinition, fatal under /WX.
        "_WINSOCKAPI_="
    )
endif()

# Library subdirectory
add_subdirectory(Source)

# Testing: enable_testing() must run at the top level for ctest to find tests
# from the build root. Both suites (unit and integration) are GoogleTest,
# live under Tests/, and build with MAFIANET_BUILD_TESTS.
if(MAFIANET_BUILD_TESTS)
    enable_testing()
endif()

# Samples
if(MAFIANET_BUILD_SAMPLES)
    # Fetch sample dependencies (miniupnpc, jansson)
    include(FetchDependencies)
    add_subdirectory(Samples)
endif()

# Unit test suite (GoogleTest)
if(MAFIANET_BUILD_TESTS)
    if(NOT MAFIANET_BUILD_STATIC)
        message(FATAL_ERROR "MAFIANET_BUILD_TESTS requires MAFIANET_BUILD_STATIC")
    endif()
    add_subdirectory(Tests)
endif()

if(MAFIANET_BUILD_SOAK_TESTS AND NOT MAFIANET_BUILD_TESTS)
    message(FATAL_ERROR "MAFIANET_BUILD_SOAK_TESTS requires MAFIANET_BUILD_TESTS")
endif()

if(MAFIANET_BUILD_BENCHMARKS)
    if(NOT MAFIANET_BUILD_STATIC)
        message(FATAL_ERROR "MAFIANET_BUILD_BENCHMARKS requires MAFIANET_BUILD_STATIC")
    endif()
    add_subdirectory(Benchmarks)
endif()

if(MAFIANET_BUILD_FUZZERS AND NOT MAFIANET_BUILD_TESTS)
    if(NOT MAFIANET_BUILD_STATIC)
        message(FATAL_ERROR "MAFIANET_BUILD_FUZZERS requires MAFIANET_BUILD_STATIC")
    endif()
    add_subdirectory(Tests/Fuzz)
endif()
