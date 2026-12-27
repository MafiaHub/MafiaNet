# AGENTS.md

This guide applies to coding agents working in this repository.

## Project Overview

MafiaNet is a cross-platform network engine written in C++ for multiplayer games. It's a fork of SLikeNet, which itself continued RakNet. The project provides reliable UDP messaging, NAT traversal, peer-to-peer networking, and various game-specific networking features.

## Build Commands

### Linux / macOS

```bash
# Configure (from repository root)
mkdir build && cd build
cmake ..

# Build
cmake --build .                       # All platforms
cmake --build . --config Release      # Release build

# Build with samples and tests
cmake -DMAFIANET_BUILD_SAMPLES=ON ..

# Quick rebuild after changes (from repository root)
cmake --build build -j$(nproc)      # Linux
cmake --build build -j$(sysctl -n hw.ncpu)  # macOS

# Build options
cmake -DMAFIANET_BUILD_SHARED=ON ..   # Build shared library (default: ON)
cmake -DMAFIANET_BUILD_STATIC=ON ..   # Build static library (default: ON)
cmake -DMAFIANET_BUILD_TESTS=ON ..    # Build test suite
```

### Windows (Visual Studio)

CMake generates Visual Studio solutions automatically. No pre-built `.sln` or `.vcxproj` files are included in the repository.

```powershell
# Generate Visual Studio 2022 solution
cmake -G "Visual Studio 17 2022" -A x64 -B build

# Generate Visual Studio 2019 solution
cmake -G "Visual Studio 16 2019" -A x64 -B build

# Build from command line
cmake --build build --config Release

# Or open build/MafiaNet.sln in Visual Studio
```

Available generators (run `cmake --help` for full list):
- `"Visual Studio 17 2022"` - VS 2022
- `"Visual Studio 16 2019"` - VS 2019
- `"Ninja"` - Fast builds with Ninja

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `MAFIANET_BUILD_SHARED` | ON | Build shared library (.dll/.so/.dylib) |
| `MAFIANET_BUILD_STATIC` | ON | Build static library (.lib/.a) |
| `MAFIANET_BUILD_SAMPLES` | OFF | Build sample applications |
| `MAFIANET_BUILD_TESTS` | OFF | Build test suite |
| `MAFIANET_BUILD_EXTRAS` | OFF | Build `MafiaNetExtras` (EmailSender, HTTPConnection*, Telnet/RakNet transports, ConsoleServer, command parsers, PacketConsoleLogger); forced ON by `MAFIANET_BUILD_SAMPLES` |
| `MAFIANET_DISABLED_FEATURES` | (empty) | Semicolon list of plugins to compile out (`_RAKNET_SUPPORT_<Name>=0`); names validated against `MAFIANET_OPTIONAL_FEATURES` in `Source/CMakeLists.txt` |
| `MAFIANET_MINIMAL` | OFF | Compile out every optional plugin (core transport, RPC and ECS replication); built by the `linux (minimal)` CI job. Libraries only: the tests use the plugins, so with `MAFIANET_BUILD_TESTS=ON` it does not compile |
| `MAFIANET_SANITIZER` | (empty) | `address+undefined` or `thread`; applied to every target. Prefer the `asan` / `tsan` presets |
| `MAFIANET_USE_COMPILER_CACHE` | ON | Use sccache/ccache as compiler launcher when found on `PATH` |
| `MAFIANET_PRECOMPILE_HEADERS` | ON without a compiler launcher | Precompiled headers for `UnitTests` / `IntegrationTests`; off under sccache/ccache (CI), so CI still catches a test file that does not include what it uses. A file defining a macro before its first include gets `SKIP_PRECOMPILE_HEADERS` (`Tests/CMakeLists.txt`) |
| `MAFIANET_WARNINGS_AS_ERRORS` | OFF | `-Werror` / `/WX` on MafiaNet's own targets (on in every CI job except `linux (GCC 11, Ubuntu 22.04)`, the oldest toolchain) |
| `MAFIANET_USE_UNOFFICIAL_SODIUM` | OFF | Find libsodium through vcpkg's `unofficial-sodium` config package instead of `cmake/Findsodium.cmake`; a `sodium` target defined by a parent project before `add_subdirectory` is used as is. Exercised by `ci/sodium-provider` |
| `MAFIANET_BUILD_FUZZERS` | OFF | libFuzzer harnesses in `Tests/Fuzz` (Clang); use the `fuzz` preset |
| `MAFIANET_BUILD_BENCHMARKS` | OFF | google/benchmark microbenchmarks in `Benchmarks/`; use the `bench` preset |
| `MAFIANET_BUILD_SOAK_TESTS` | OFF | Soak tests in `Tests/Soak` (CTest label `soak`, needs `MAFIANET_BUILD_TESTS`); run nightly, never per PR |
| `MAFIANET_COVERAGE` | OFF | `--coverage` instrumentation; use the `coverage` preset, report with gcovr |

Presets (`CMakePresets.json`, CMake 3.25+): `debug`, `release`, `ci`, `minimal`, `asan`, `tsan`,
`fuzz`, `fuzz-debug` (harnesses with RakAssert enabled), `bench`, `coverage`.
`cmake --workflow --preset <debug|asan|tsan>` configures, builds and tests in one go; run
sanitizer tests through `ctest --preset asan|tsan` so the sanitizer options and
`ci/tsan.supp` are applied. Known by-design TSan races live in `ci/tsan.supp`; add an entry only
for a race that is part of RakNet's lock-free getter model, never to silence a new bug.

**Warnings:** MafiaNet's own code builds with zero `-Wall -Wextra` warnings on Clang and GCC and zero `/W4`
warnings on MSVC (C4251 is disabled), and
CI enforces it (`MAFIANET_WARNINGS_AS_ERRORS`). Fix a new warning properly; suppress only with a
narrow, commented `[[maybe_unused]]` or pragma, never by loosening the flags. Warnings are applied
per target by `mafianet_enable_warnings()` (`cmake/MafiaNetHelpers.cmake`), never globally, so
fetched dependencies are not affected; call it for any new target.

**Formatting:** `.clang-format` (tabs, Allman, no line wrapping) applies to every C++ file under
`Source`, `Tests`, `Samples` and `Benchmarks`, except what
`.clang-format-ignore` lists (vendored third-party code). CI runs `ci/format.sh --check`
with clang-format **18.1.8** (`pipx install clang-format==18.1.8`); run `ci/format.sh` before
committing. Use `// clang-format off` / `on` only around hand-aligned tables, never to dodge the style.
Many files under `Source/` have CRLF line ends: an edit made by a script keeps them (Python
`open(..., newline='')`), or the commit becomes a diff of the whole file.

**Repository rules and workflows:** `ci/lint.sh` checks the rules below that a grep can (file names,
include style, removed macros and containers, anonymous namespaces); run it before pushing. CI's `lint`
job runs it with the format check, actionlint and zizmor over `.github/workflows`. Actions are pinned to
a commit SHA with the version as a comment (`uses: actions/checkout@<sha> # v7.0.1`; Dependabot bumps
them), checkouts set `persist-credentials: false`, and `${{ }}` values reach `run:` scripts through
`env:`, never inline. A new Blacksmith runner label goes in `.github/actionlint.yaml`.

**Fuzzing:** `Tests/Fuzz/<name>_fuzz.cpp` harnesses cover code that parses what remote peers send
(`bit_stream`, `reliability_layer`, `peer_datagram` — a whole server on the simulated network).
Each is also built as `<name>_replay`, which replays `Tests/Fuzz/corpus/<name>/` as the unit test
`FuzzCorpus.<name>` on every compiler. When a fuzzer finds a crash, fix it and add the minimized
reproducer to that corpus directory. Code that parses network input must not `RakAssert` on
malformed data: a Debug build would then abort on whatever a peer sends — reject and drop instead.
The `fuzz-debug` preset (run nightly) builds the harnesses with asserts enabled to find such cases.

**Parsing what peers send:** rules for any handler of a message a peer wrote, plugins included, each learned
from a bug:
- Read the whole message into locals, and change state only once every read succeeded: a message that fails
  halfway changes nothing (`FullyConnectedMesh2::OnVerifiedJoinStart`, the replication input message).
- Check every `Read` before its value is used. A count or length the peer announces is bounded by what the
  message holds before anything loops, allocates or looks something up with it.
- What a peer can make this side hold until something else arrives (fragments, messages out of order,
  buffered inputs, a line whose end is awaited) is counted and has a limit
  (`RakPeerInterface::SetReceiveBacklogLimit`), with a test that reaches it.
- A parser of a TCP stream keeps where it is from one segment to the next: a segment ends anywhere, inside
  a header or a length line too. Its test cuts a valid response at every byte and expects the same result
  (`HttpChunkedResponseTests.cpp`).
- Removing a `RakAssert` on such input still takes a test: call the handler with what tripped it (directly,
  on a peer that is not started, when the network cannot produce it: `NatWireTests.cpp`), and watch the
  test stop a Debug build with the assert put back.

**Per-connection settings:** a setting each connection holds a copy of is given to the connections by the
network thread, from one value the public setter stores (when the connection is made and at its updates:
`RakPeer::SetReceiveBacklogLimit`). A setter that writes to the connections from the caller's thread can
leave one made meanwhile with the old value.

**Hooks cost nothing unobserved:** a callback or event for something the library decides (`peer_events.h`,
`session_events.h`, `ecs_events.h`, the `RakVoice` handlers) follows the same pattern:
- Where it happens, one test of a flag that is off until somebody registers or observes it, on a branch that is
  already rare. No lock, clock read, allocation or scan before that test, and nothing per message, entity or
  datagram on the path where nothing goes wrong. Compare the benchmarks with master (see below).
- Record there, call later: from `poll()`, or at the end of `Receive()` / `Send()` (`EmitEvents`), never while
  library containers are iterated or from an executor's thread. The game's code may stop the role or delete the
  client: check again after each call.
- What a remote peer can cause is bounded in what is kept and in how often it is reported, with a counter for the
  rest and a test that reaches the bound. The exception is a callback that reports a change of state (the `RakVoice`
  channel and speaking handlers): it reports every change and keeps nothing, since one left out leaves the game showing
  the wrong state. What bounds it is how often the state itself can change (relay mode: 32 speakers, a slot taken over
  after 200 ms idle, speech over after 300 ms; a relay host opens no channel).
- An ECS event is a type in `EventValue` (`ecs_internal.h`), registered in the module; which are observed is read
  again only when an observer comes or goes (`WatchObservers`).

**Comparing benchmarks with master:** build both in Release, alternate the two binaries (master, branch, branch,
master, ...) with nothing else running, and compare medians. A difference of a few percent needs at least 10 runs of
each: the best of 5 once showed +5.5% on `Ecs_ServerTick` where 12 alternating runs showed 0.0%.

**Send queue tombstones:** a queued packet whose data is freed unsent (`data = 0`: an unreliable timeout,
a path shrink) must leave `outgoingPacketBuffer` and `messageInSendBuffer` / `bytesInSendBuffer` in the same
`Update`, through `RemoveOutgoingTombstones()`. Never leave that to the send loop: it does not run while
congestion control admits nothing, which is exactly when expiry happens. Tests for anything that drops queued
data run a connection that cannot send (a dark link with a full window) and check the queue and the statistics
afterwards, not only what the receiver got.

**Ratios of time steps:** presentation code that divides by the time between two values (speed, extrapolation,
curve fractions) bounds the ratio in both directions. Origin times can be pushed a sixteenth of a tick apart
(`ecs_server.cpp`, a server tick running late), so a step can be any size, however large the value change.

When adding or removing a plugin guarded by a `_RAKNET_SUPPORT_<Name>` flag, update
`MAFIANET_OPTIONAL_FEATURES` in `Source/CMakeLists.txt` as well, or the CMake
plugin selection silently drifts from `native_feature_includes.h`.

File names under `Source/` are lowercase `snake_case` (`bit_stream.h`, `peer_interface.h`,
`reliability_layer.cpp`) with no `Rak`/`RakNet` prefix; this is MafiaNet. Class names keep
their historical spelling. Inside `Source/include/mafianet/`, include sibling headers only
as `"mafianet/<name>.h"`, never as a bare `"<name>.h"`: several library headers share a name
with a C header (`string.h`, `time.h`, `assert.h`) and a bare quoted include would shadow
it. `ci/lint.sh` checks both (run it locally; CI's `lint` job does). Do not add PascalCase or shim headers.

In a public header write `(std::min)(a, b)` and `(std::numeric_limits<T>::max)()`, with the parentheses: a game may
include `windows.h` without `NOMINMAX`, and its `min` / `max` macros break the plain form. MafiaNet's own Windows
build may not show it (`windows_includes.h` defines `NOMINMAX`); `ci/lint.sh` checks it.

**HARD RULE: no anonymous namespaces.** Never write `namespace { ... }`, in any file under
`Source`, `Tests`, `Samples`, `Benchmarks` or `DependentExtensions`. They hide what code belongs
to, make protocol wire names compiler-dependent (the ECS refuses replicated types declared in
one) and are not allowed in this codebase. Use instead:
- a named namespace: `detail` for library internals, or one named after the file
  (`ecs_server_detail`, `ecs_bandwidth_tests_detail`) followed by
  `using namespace <name>;` after its closing brace when the rest of the file uses it;
- `static` for a file-local function or variable.

The only exception is a case where nothing else works, which is almost never. It must say why on
the namespace line itself, `namespace // anonymous namespace required: <reason>`, so it is
visible in review. CI fails on any other anonymous namespace.

Dead platforms (Xbox 360, PS3, PS4, Vita, Native Client) were removed on purpose.
Do not reintroduce `__native_client__`, `_PS3`, `_PS4`, `SN_TARGET_*` or Xbox
preprocessor islands; MafiaNet targets Linux, macOS and Windows.

### Batched Datagram I/O (recvmmsg / sendmmsg)

Always on where the syscalls exist. **There is no build option and no macro** — the
paths are guarded by a plain `#if defined(__linux__)`. Do not reintroduce a flag or a
capability macro for this; a CMake option here was removed deliberately because it
left the shipping path uncompiled on most machines.

The portable helpers in `mmsg_batch.h` (`DriveBatchedSend`, `ClassifySendmmsgErrno`,
`SockaddrToSystemAddress`, `CompactRecvSlots`, `RNS2SendBatch`) compile and are unit
tested on **every** platform; only the syscall glue is gated. Keep it that way — new
logic belongs in a portable helper with a unit test, not inside the `#if`.

When changing `Source/src/mmsg_batch.cpp`, `RakNetSocket2*.cpp`, or the send path in
`reliability_layer.cpp`, a macOS/Windows build proves nothing about the batched paths.
Verify on Linux, in **both** `Debug` and `Release` (`RakAssert` only fires in Debug;
Release is what ships and exercises the backstops the asserts hide). The same run, with warnings as
errors, is the only local check of GCC's warnings, which stop CI's `linux (Debug)` / `linux (Release)` jobs:

```bash
docker run --rm -v "$PWD":/src:ro ubuntu:24.04 bash -o pipefail -c '
  apt-get update -qq && apt-get install -y -qq build-essential cmake libsodium-dev pkg-config git ca-certificates
  cp -r /src /work && cd /work
  for cfg in Debug Release; do
    cmake -B /b-$cfg -S . -DCMAKE_BUILD_TYPE=$cfg -DMAFIANET_BUILD_TESTS=ON -DMAFIANET_WARNINGS_AS_ERRORS=ON
    cmake --build /b-$cfg --parallel "$(nproc)" || exit 1
    ctest --test-dir /b-$cfg --output-on-failure --timeout 600 || exit 1
  done'
```

`Tests/Integration/MmsgBatchLiveTests.cpp` is the suite that actually fills batches
(the rest of the suite sends ~1 datagram per tick and never crosses `MMSG_BATCH_MAX`).
Keep its message counts above `MMSG_BATCH_MAX` or that coverage silently disappears.

**Requirements:**
- CMake 3.21+
- C++17 compiler
- libsodium 1.0.18+
- Platform libs: ws2_32 (Windows), pthread (Unix)
- Internet connection (first configure fetches dependencies via FetchContent)

## Running Tests

All tests are GoogleTest, built with `MAFIANET_BUILD_TESTS=ON` (requires `MAFIANET_BUILD_STATIC=ON`) and driven by CTest. Two binaries under `Tests/`:

- **`UnitTests`** (`Tests/Unit/`, label `unit`): hermetic and deterministic — no loopback networking, no wall-clock timing. A started-but-unconnected peer with synchronous assertions is acceptable. New tests for pure logic go here.
- **`IntegrationTests`** (`Tests/Integration/`, label `integration`): real UDP over loopback, real threads. Every test binds OS-assigned ports, so the suite runs in parallel (`ctest -j`); 600s per-test timeout. Shared polling/connect helpers live in `Tests/Support/`.
- **`FuzzCorpus.*`** (label `unit`): replays the fuzz corpus through each harness (see Fuzzing above).
- **`SoakTests`** (`Tests/Soak/`, label `soak`, opt-in via `-DMAFIANET_BUILD_SOAK_TESTS=ON`): a 200-client simulated soak, a 64-client ECS replication soak (`EcsSoakTests.cpp`: churn, crashes and reconnects, convergence and allocation checks per wave) and a 64-client threaded loopback soak. `ctest --test-dir build -L soak` takes about 3 min in Release (`MAFIANET_SOAK_*` environment variables scale it). Never part of the default run.

Under ctest, every `TEST()` runs in its own process — never write tests that depend on state from a previous `TEST()`. Long sequential networking scenarios belong in a single `TEST_F`.

```bash
cmake -B build -DMAFIANET_BUILD_TESTS=ON
cmake --build build

ctest --test-dir build --output-on-failure          # everything
ctest --test-dir build -L unit                      # hermetic unit suite only
ctest --test-dir build -L integration               # loopback integration suite only
ctest --test-dir build -R "DispatcherLive"          # by name pattern
```

For debugging, run a binary directly with a filter: `./build/Tests/IntegrationTests --gtest_filter='DispatcherLive.*'`; reproduce flakes with `--gtest_repeat=100 --gtest_break_on_failure`.

## Writing Tests

**Every change to library code in `Source/` needs tests, written in the new paradigm**, test first: watch each new
test fail for the reason it names before writing the code. A guard added without its own red test is proven by
disabling it and watching a test fail, then restoring it. A test that fails for another reason (a wrong test type, a
transient the feature does not own) is fixed in the test, and that is said in the commit or PR. Do not create new test harnesses, `main()` functions, standalone test executables, or sample apps that act as tests — add GoogleTest cases to the existing suites. New `.cpp` files under `Tests/Unit/` and `Tests/Integration/` are picked up automatically by the build (glob); no CMake edits are needed unless you add a new directory.

**Default to Unit; escalate to Integration only when the behavior under test genuinely requires real sockets or threads.** Ask: can this be tested by calling the API synchronously? Serialization, containers, builders, dispatch tables, ID assignment, string/GUID utilities, replica-visibility queries — all Unit.

**Peer-level behavior goes in Unit too, on the simulated network.** `Tests/Support/SimulatedNetwork.h` runs whole `RakPeer`s with no sockets, no threads and a virtual clock: connect handshakes, reliability under loss/jitter/reordering, MTU discovery, timeouts, disconnects, plugins. `net.AddPeer(...)`, `net.Connect(client, server)`, `net.SetLinkBothWays(a, b, rule)`, then `net.RunUntilReceived(peer, ID_..., maxSimMs)` — deterministic, milliseconds, no flakes (see `SimulatedPeerTests.cpp`). Integration is for what the simulation cannot show: the OS socket layer (batched recvmmsg/sendmmsg, socket errors, binding), the threaded update loop, and wall-clock behavior.

**Unit tests** (`Tests/Unit/<Feature>Tests.cpp`):
- Hermetic and deterministic: no `Connect()`, no `RakSleep`-with-deadline polling, no dependence on wall-clock time or packet arrival. A started-but-unconnected peer with purely synchronous assertions is acceptable (see `GuidUtilTests.cpp`, `VirtualWorldTests.cpp`).
- Split independent checks into separate `TEST()`/`TEST_F()` cases with descriptive names (`TEST(Dispatcher, AutoAssignedIdsFollowRegistrationOrder)`) — under ctest each case is reported, filtered, and retried individually. See `PointGridSectorizerTests.cpp` for the pattern.
- Deterministic pseudo-randomness is fine and encouraged for stress tests (fixed-seed LCG differential testing against a reference model).

**Integration tests** (`Tests/Integration/<Feature>Tests.cpp`):
- One `TEST_F` per sequential scenario. Never split phases that share connection state into separate `TEST`s — each `TEST` runs in its own process under ctest.
- Ports: only OS-assigned ephemeral ports — `TestHelpers::StartOnLoopback(peer, maxConnections, maxIncoming)` returns the port, `TestHelpers::BoundPort(peer)` reads it — never a fixed port. The suite runs in parallel, so a fixed port (or a fixed temp directory) makes tests collide. Check every `Startup()` result.
- Waiting: always poll for a condition with a deadline (`while (GetTimeMS() - start < N && !condition) { pump; RakSleep(30); }`), never assert immediately after a state change — packets surface asynchronously from each peer's network thread, and both sides of a handshake must be pumped until *each* has observed the event.
- Never use a bare `RakSleep(N)` as a synchronization primitive; sleep only as the polling interval inside a deadline loop.
- Cleanup must survive a failed `ASSERT_`: destroy peers in fixture `TearDown()` (`Shutdown(100)` then `DestroyInstance` for every peer created) or use RAII `Peer`/`PacketPtr` handles from `mafianet/peer_handle.h`. Never rely on code after the assertions to clean up.
- Write correctness assertions so a real regression fails on every attempt: CI retries transient integration failures (`ctest --repeat until-pass:3`), which must only absorb timing misses, never actual bugs. Do not add retry loops inside tests.
- Reusable connect/wait helpers live in `Tests/Support/` (`CommonFunctions.h`, `TestHelpers.h`); extend those rather than duplicating polling loops.

**Before claiming a change is done**, build with `-DMAFIANET_BUILD_TESTS=ON` and run at minimum `ctest --test-dir build -L unit` plus the integration tests touching the changed subsystem (`ctest -R <pattern>`); run the full suite for changes to the reliability layer, peer lifecycle, or message routing. For a new integration test, prove it is not flaky: `./build/Tests/IntegrationTests --gtest_filter='<Suite>.*' --gtest_repeat=10 --gtest_break_on_failure`.

## Architecture

### Namespaces
- Primary namespace: `MafiaNet` (e.g., `MafiaNet::RakPeerInterface`, `MafiaNet::BitStream`) — used exclusively throughout the library
- Short-hand alias: the `MNet` preprocessor macro (defined in `mafianet/defines.h`) expands to `MafiaNet` as a convenience shorthand

IPv6 is always compiled in (there is no `RAKNET_SUPPORT_IPV6` macro; `defines.h` `#error`s on `=0` and CI greps for it). `SocketDescriptor::socketFamily` defaults to `AF_UNSPEC`, which opens one dual-stack `AF_INET6` socket (`IPV6_V6ONLY=0`) whose IPv4 peers are canonicalized to plain `AF_INET` `SystemAddress`es and whose wildcard bound address reports `127.0.0.1|port`; set `AF_INET` in a test only when it genuinely needs an IPv4-only socket. `requireDualStack` fails `Startup` instead of falling back to IPv4. See `docs/advanced/ipv6-support.rst`.

### Key Components

**Networking Core** (`Source/include/mafianet/`):
- `RakPeerInterface` - Main entry point. Use `MafiaNet::RakPeerInterface::GetInstance()` to create
- `BitStream` - Binary serialization for packets
- `Packet` - Received network data container
- `SystemAddress` - Network endpoint identifier
- `message_identifiers.h` - Packet type IDs (extend with `ID_USER_PACKET_ENUM`)

**Plugin System** (`PluginInterface2`):
- Extend functionality by attaching plugins to RakPeerInterface
- Examples: `FileListTransfer`, `FullyConnectedMesh2`, `NatPunchthroughClient`

**Replication is ECS-first** (`mafianet/ecs.h` umbrella over `ecs_components.h`, `ecs_traits.h`, `ecs_codec.h`;
`Source/src/ecs.cpp` module/protocol/lifecycle/dispatch, `ecs_values.cpp` type-erased values and the reflection codec,
`ecs_lanes.cpp` lanes (quantization, absolute and delta encoding, bit codes, entropy coding), `ecs_server.cpp`,
`ecs_client.cpp`, private state in `ecs_internal.h`; guide `docs/guide/replication.rst`; sample
`Samples/EcsReplication`):
- The game's `flecs::world` is the replicated state, modelled on bevy_replicon / lightyear and written the Flecs way:
  the library is the `ecs::Replication` module and a protocol is a module both peers import; rules are traits on
  component entities (`Replicate`, `Predict`, `Interpolate`, `Validate`, `Input`, `Message`, `Codec`, `Quantize`,
  `SmallestThree`, `Extrapolate`); values travel through Flecs reflection (`.member<>()`, `.range()`, `std::string`
  built in, `ecs::ReflectVector<T>`) as bit-packed lanes, delta-encoded against the value the client acknowledged;
  entities travel as dense network ids, an index and a generation (`ecs::NetworkId`, `Remote{networkId}`); wire names are the
  components' Flecs symbols; ownership and visibility are relationships (`OwnedBy`, `RelevantWith`, `VisibleTo`,
  `HiddenFrom`); the role is the `ecs::Server` / `ecs::Client` singleton; received messages are Flecs events; the
  simulation is `ecs::SimulatePhase`, which rollbacks replay with `ecs_run`. Never add free-function registration
  (`Replicate<T>(world, "name")`-style) or replica classes back; `ReplicaManager3`, `ReplicationManager`,
  `SnapshotReplica` and `NetworkIDManager` were removed on purpose.
- The wire is bit-packed: never append one `BitStream` to another with `Write(BitStream&, bits)` in hot paths (it copies
  bit by bit when either side is unaligned); use `AppendBits` / `AppendEncoded` (`WriteBits`, a byte at a time). A
  baseline a client acknowledged must be one it holds: every value it decodes is recorded by tick, even when not
  applied, and the server never uses baselines older than `deltaHistoryTicks` or before a client's base floor
  (spawn, insertion, ownership change). Measure with `Ecs_GameServer` before and after encoding changes.
- Flecs is a public dependency (`cmake/FetchFlecs.cmake`): `MafiaNetStatic` links `flecs::flecs_static`, the shared
  `MafiaNet` links the shared `flecs::flecs`. Never link a second static Flecs into the shared library: a process must
  have one Flecs runtime.
- Change detection is Flecs `OnSet`: writes must go through `set<T>()` or be followed by `modified<T>()`. A
  singleton the library changes during a frame is reported once, with the frame's final values, not at each step
  of the frame or each replayed tick (`Timeline` from `ClientSend`, once more after a rollback); tests count the
  events exactly (`EXPECT_EQ`, not `EXPECT_GE`).
- Flecs rules that bite: never pass a tag as a typed `each`/observer argument (iterate by id or use `.with<T>()`);
  never change a component while iterating its tables (collect first); do not create entities inside a module
  constructor (they land in the module scope); running a pipeline from inside a system crashes, run systems with
  `ecs_run` instead; Flecs 4.2 has no `ecs_is_deferred` (use `ecs_stage_is_readonly`).
- More Flecs rules, each learned from a bug:
  - Never delete an entity or add/remove components on it from an observer the game's own command triggered: an
    observer runs while that command is applied (tables locked), and the game's next `set()` on the entity asserts
    `ecs_is_alive`. Record the entity and act on it after the frame step (`preSpawnRepeats` is the pattern).
  - An `immediate()` system forces a sync point every frame in every world that imports the module. A library system
    that only some configurations need is created `.disable()`d and enabled only while needed (`SyncPresentSystem`).
  - "Not copyable" for Flecs is `ECS_TYPE_HOOK_COPY_ILLEGAL`, set only for types that are not trivially copyable: a
    struct with deleted copies but defaulted moves is memcpy-copyable and gets no flag. Check the flag wherever a
    value is copied (`Scratch::Assign` does), reject at `BuildProtocol` what cannot work, and test with a type that
    has a non-trivial member (`std::unique_ptr`).
  - Flecs 4.2 C++ has no `world.defer_begin()`; a test that needs deferred commands runs them from a system
    (`world.system().kind(0).run(...).run()`). `member()` takes the member pointer first: `.member(&T::x, "x")`.
  - Observers (and queries) skip disabled entities unless built with `.query_flags(EcsQueryMatchDisabled)`, and
    that includes replication's own: a disabled entity that is deleted is not seen going. Enable it first
    (`DeleteDespawned`). A tag that must hide its entity carries `(With, Disabled)` (`PredictedDespawn`); `With`
    only adds, so undoing removes both. `yield_existing` on a one-term observer goes through `ecs_each_id` and
    includes disabled entities; a second term (even a `.filter()` one) makes it a query, which skips them
    (`EcsLifecycle.ADisabledEntityReplicatedBeforeTheServerStartsIsTracked`).
  - A role's observers and cached queries are created under its observer scope entity (`ecs_set_scope`,
    `observerScope`) and deleted with it at stop. Keep the query's entity id only (`MakeQuery`, walked with
    `ForEachMatch`), never a `flecs::query` member: its destructor would touch a query the scope already freed.
    Name query entities `...Query`, so a lookup by a component's name cannot find them.
  - Never keep a map or set of what a component or tag on the entity already holds (`serverOf`, `controlled`,
    `clientByEntity` and `predictedDespawns` were): read the component, put library-only data in a private
    `detail::` component, and walk them with a cached query. A copy outside the world must be updated on every
    deletion path, and one is always missed.
  - Flecs orders a phase's systems by their whole 64-bit id (`flecs_entity_compare`). Code that rebuilds that
    order (the rollback's `SimulateSystems`) sorts on the full id: a recycled id's generation is in the high bits.
  - Flecs deletes children with their parent. Before the client deletes a remote entity, the remote children it
    still keeps are taken from under it (`DetachChildren`); every deletion path of a remote entity needs it.
    Flecs' `Parent` component keeps a `ChildOf` pair, so `(ChildOf, *)` observers see both; read a parent with
    `ecs_get_parent`.
  - Look a Flecs API up in its docs (Context7, `/sandermertens/flecs`, version 4.2) before relying on when it runs,
    what it defers or what it allocates; do not guess.
- A `Lane` field cached when the lanes are built (`info`, `element`, `serialize`, ...) is set in every branch that
  makes a lane of that source, and each reflection kind that reaches it is tested: a primitive `flecs::String` and an
  opaque `std::string` both make `BlobReflect` lanes, and only one was covered.
- Replication hot paths (anything run per entity per tick, per input, per owner update) do not heap-allocate in
  steady state: recycle storage (`KeepRewind` reuses the slot that left the window), keep per-tick data in one
  container entry rather than parallel maps, and prefer `std::unique_ptr` to `std::shared_ptr` when nothing shares.
- MSVC's `std::deque` (and `std::list`, `std::map`) move constructors are not `noexcept`: a `std::vector` of them is
  copied, not moved, when it grows, so a `std::vector<std::deque<T>>` with a move-only `T` (a `unique_ptr` member)
  fails to compile on Windows only. libc++ and libstdc++ accept it, so a macOS or Linux build proves nothing: use a
  `std::vector<std::vector<T>>` (or keep `T` copyable).
- Every per-tick record the client sends describes the tick it is for, not the message: the client repeats or skips
  ticks while steering its simulation tick, and a repeated input keeps what it was made with (its view tick).
  Integration-style unit tests must run long enough to cross a skipped tick (`Timeline::adjustedTicks`).
- Client entity identity: a value can name an entity before its spawn arrives (a placeholder is made for it), and a
  rollback can replay ticks before a predicted entity existed. Code that binds a local entity to a server one
  (adoption) must handle a live placeholder, and replays must not simulate entities before their first confirmed
  tick (they are disabled until it). Never keep a pointer, reference or iterator into client or server bookkeeping across calls that run
  game observers (`set`, `add`, `remove`, `ecs_delete`, including a placeholder's deletion, which removes
  pairs that target it): they may spawn predictions and grow it. Finish with an entry before the call,
  index rather than iterate (`side.unnamed`, which a range-for walked on the server), or take the batch out of the list first (`DeletePreSpawned`). Tests prove
  it with a game observer that spawns 64 predictions, run under ASan.
- Values that cross the public API or the wire as doubles are checked with `std::isfinite`, never `x == x` (removed
  under `/fp:fast`); infinities count as malformed.
- A value decoded only to check it is decoded into its own `Scratch`: `Codec::read` is documented to read into
  a default-constructed value, and one left from the previous decode makes such a codec refuse valid input.
- End-to-end tests compare what a client showed with what the server computed only once presentation settled: the
  first frames after a spawn or an owner change are placed or blended (`Presentation::snapped`, `blending`).
- Test conditions on mirrors must not hold vacuously: `ParentOf(a) == Mirror(b).id()` is true while both are 0,
  and `ecs::FindRemote(client, serverEntity)` is 0 as soon as the server deleted the entity, before the client
  heard. Require `Spawned()` first, or keep the mirror's id and wait on `client.is_alive(id)`. Only one
  `SimulatedNetwork` exists at a time: a test that compares two runs is a plain `TEST` with one fixture object
  after the other (`LossyRun`).
- `ci/format.sh` formats tracked files only (`git ls-files`): `git add` a new file before running it, or CI's
  `lint` job fails on a file the local check never saw. GCC 13 at `-O2` rejects `v.insert(v.end(), other.begin(),
  other.end())` inside a loop that indexes `v` (`-Wstringop-overflow`, Linux Release only): push the elements back
  one by one there.
- A library function that deletes entities or sets components runs game observers, which may stop the role
  (`world.set(ecs::Client{nullptr, {}})`) and free `state.client` / `state.server`: read the role again after
  such a call (`Send`), and finish with the role's state before the deletions (`ClientTakeDespawns` classifies
  first, deletes last).
- A test fixture must not hide a constant fault: a `Predicted` entity that rolled back every frame made several
  rollback tests pass for the wrong reason. Assert the quiet state too (`Timeline::rollbacks` unchanged over a
  run with a correct prediction) before testing what a rollback does. A client simulates several ticks ahead,
  so a rollback restores a tick *before* what a test set up a few frames ago: set it up 40 frames earlier.
- A library system that must run after the game's `OnUpdate` systems and before its `SimulatePhase` ones is a
  `SimulatePhase` system created in the module (lower entity id: it runs first), not a new phase: changing what
  `SimulatePhase` depends on reorders it against `OnValidate` / `PostUpdate`. Exclude it from the replay
  (`SimulateSystems`).
- After `git stash` / `pop` around a build, touch the headers that changed: an object built in between is not
  rebuilt and crashes with a stale struct layout.
- GCC rejects two things in tests that Clang and MSVC accept (CI's `linux (Debug)` / `linux (Release)` jobs build the tests with
  GCC and `-Werror`): a reference bound through a temporary world, `const auto &t = it.world().get<T>()`
  (`-Wdangling-reference`: copy the value), and a gtest macro as the unbraced body of an `if`
  (`-Wdangling-else`: brace it). No GCC on this machine: grep new test files for both before pushing.
- When several guards protect one behaviour, disable each alone and watch a test fail; a guard no test misses
  is either given the test that needs it or removed (per-sample gap tracking in frame interpolation was).
- Tests: `Tests/Unit/Ecs*Tests.cpp` on the simulated network via `Tests/Unit/EcsFixture.h` (each world drains its
  own peer: `SetReceiveEnabled(peer, false)`; peers are declared before worlds so they outlive them),
  `Tests/Integration/EcsLoopbackTests.cpp` over UDP, and the `ecs_wire` fuzz harness (`ecs::detail::HandlePacket`
  is the seam).

**Data Structures**:
- The library uses `std::` containers (`std::vector`, `std::deque`, `std::map`, `std::unordered_map`) and smart pointers; list-returning APIs fill a `std::vector<T>&` out-parameter. There is no `DataStructures` namespace, no `DS_*`/`ds_*` header and no `_FILE_AND_LINE_` macro; do not reintroduce them.
- Remaining helpers in `MafiaNet::`: `vector_util.h` (`SwapRemove`), `instance_ptr.h` (`InstancePtr<T>` for `GetInstance`/`DestroyInstance` types), `locked_queue.h` (`LockedQueue<T>`), `object_pool.h` (`ObjectPool<T>`), `range_list.h` (`RangeList<T>`, ACK/NAK wire codec), `table.h` (`Table`)

### Directory Structure

```
Source/
├── include/mafianet/   # Public API headers (include as "mafianet/...")
└── src/                # Implementation files

Samples/                # 80+ examples demonstrating features
cmake/                  # CMake modules including FetchDependencies.cmake
```

Dependencies (Flecs, jansson, miniupnpc, Opus, RNNoise, and GoogleTest / google-benchmark for the tests and benchmarks) are automatically fetched via CMake FetchContent at configure time (Flecs can come from the parent project instead), as release archives with a `URL_HASH SHA256`, never git clones. Bumping one means a new `URL` and its `URL_HASH` (`shasum -a 256` of the downloaded archive); prefer an archive the project publishes (Opus needs its release archive: it reads its version from `package_version`).

### Basic Usage Pattern

```cpp
#include "mafianet/peer_interface.h"
#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"

// Create peer
MafiaNet::RakPeerInterface* peer = MafiaNet::RakPeerInterface::GetInstance();

// Start (server)
MafiaNet::SocketDescriptor sd(60000, 0);
peer->Startup(maxConnections, &sd, 1);
peer->SetMaximumIncomingConnections(maxConnections);

// Or connect (client)
peer->Connect("127.0.0.1", 60000, nullptr, 0);

// Process packets
MafiaNet::Packet* packet;
while ((packet = peer->Receive()) != nullptr) {
    switch (packet->data[0]) {
        case ID_SESSION_CONFIG_REQUEST:
            peer->AcceptSession(packet->guid, nullptr, 0);
            break;
        case ID_NEW_INCOMING_CONNECTION:
            // Handle new connection
            break;
        // ... handle other message types
    }
    peer->DeallocatePacket(packet);
}

// Cleanup
MafiaNet::RakPeerInterface::DestroyInstance(peer);
```

## Key Samples

- `Samples/Ping/` - Basic UDP ping (beginner)
- `Samples/ChatExample/` - Simple chat application
- `Samples/NATCompleteServer/` - NAT traversal demonstration
- `Tests/` - GoogleTest suites (`Unit/`, `Integration/`, shared helpers in `Support/`)

## Releasing (Version Bump Procedure)

MafiaNet uses [Semantic Versioning](https://semver.org/) (`MAJOR.MINOR.PATCH`).
The version string lives in **several** places that must all be kept in sync. When
cutting a release, bump **every** location below to the new version:

| File | What to change |
|------|----------------|
| `CMakeLists.txt` | `project(MafiaNet VERSION X.Y.Z ...)` — the canonical source of truth |
| `Source/include/mafianet/version.h` | `MAFIANET_VERSION`, `MAFIANET_VERSION_NUMBER_INT`, and the `MAJOR`/`MINOR`/`PATCH` defines (leave the deprecated `RAKNET_*` / `SLIKENET_*` defines untouched) |
| `docs/conf.py` | `version` and `release` |
| `docs/Doxyfile` | `PROJECT_NUMBER` |
| `docs/changelog.rst` | Add a new `Version X.Y.Z` section at the top |
| `README.md` | `GIT_TAG vX.Y.Z` in the FetchContent snippet (the README has no changelog: release notes live only in `docs/changelog.rst`) |

### Steps

1. Determine the previous release boundary (e.g. `git log --reverse <prev-tag>..HEAD`,
   or the last `Version` entry in `docs/changelog.rst` if no tag exists).
2. Summarize the changes since then from the commit history and write changelog
   entries in `docs/changelog.rst`.
3. Bump the version in **all** files in the table above.
4. Commit: `git commit -am "chore(release): vX.Y.Z"`.
5. Tag: `git tag -a vX.Y.Z -m "MafiaNet vX.Y.Z"`.
6. Push: `git push origin <branch> --follow-tags`.
7. Create the GitHub release: `gh release create vX.Y.Z --title "vX.Y.Z" --notes "..."`.

> Note: releases are tagged `vX.Y.Z` (with the `v` prefix); the in-code/CMake
> version strings are `X.Y.Z` (no prefix).
