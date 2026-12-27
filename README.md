<div align="center">
  <a href="https://github.com/MafiaHub/Framework">
    <img src="https://github.com/MafiaHub/Framework/assets/9026786/43e839f2-f207-47bf-aa59-72371e8403ba" alt="MafiaHub" />
  </a>

  <h1>MafiaNet</h1>

  <p><strong>Encrypted UDP transport and ECS replication for multiplayer games, in C++17</strong></p>

  <p>
    <a href="https://github.com/MafiaHub/MafiaNet/releases/latest"><img src="https://img.shields.io/github/v/release/MafiaHub/MafiaNet.svg" alt="Latest release" /></a>
    <a href="https://github.com/MafiaHub/MafiaNet/actions/workflows/build.yml"><img src="https://github.com/MafiaHub/MafiaNet/actions/workflows/build.yml/badge.svg" alt="Build & Test" /></a>
    <a href="https://mafianet.mafiahub.dev"><img src="https://img.shields.io/badge/docs-mafianet.mafiahub.dev-blue.svg" alt="Documentation" /></a>
    <a href="https://discord.gg/eBQ4QHX"><img src="https://img.shields.io/discord/402098213114347520.svg?label=Discord&logo=discord&logoColor=white" alt="Discord" /></a>
    <a href="LICENSE.md"><img src="https://img.shields.io/badge/License-MIT-green.svg" alt="License" /></a>
    <img src="https://img.shields.io/badge/C%2B%2B-17-blue.svg?logo=cplusplus" alt="C++17" />
  </p>
</div>

## What is MafiaNet?

MafiaNet is a networking library for server-authoritative multiplayer games. It has two layers:

- **The transport.** Reliable and unreliable UDP with ordering channels, fragmentation, congestion control,
  path-MTU recovery and per-datagram encryption, behind a player-oriented server and client API.
- **Replication.** Your game's [Flecs](https://github.com/SanderMertens/flecs) world is the replicated state.
  Mark components as replicated and the server streams them to each client: bit-packed, delta-compressed,
  scoped by interest. Ownership, inputs, client-side prediction with rollback, and interpolation are included.
  The design follows [bevy_replicon](https://github.com/simgine/bevy_replicon) and
  [lightyear](https://github.com/cBournhonesque/lightyear).

MafiaNet started as a fork of RakNet and SLikeNet. Most of it has since been rewritten. It targets
**Linux, macOS and Windows**.

> [!NOTE]
> MafiaNet has been stable since 1.0, but a 1.x release can still change the wire protocol or the ABI, as
> 1.2.0 did with both. The [changelog](docs/changelog.rst) says so for each release. Rebuild your
> application when you upgrade, and update servers and clients together when the protocol changes. 1.3.x and 1.2.x
> can talk to each other (protocol 13). Upgrading from 0.x: see the
> [1.0.0 release notes](https://github.com/MafiaHub/MafiaNet/releases/tag/v1.0.0).

## Features

**Transport**
- Reliable, unreliable and sequenced delivery on ordered channels, with large messages split and reassembled
- Encryption on by default: X25519 key exchange and ChaCha20-Poly1305 on every datagram (libsodium), with an optional pinned server identity
- First-class IPv6: one dual-stack socket by default, Happy Eyeballs when connecting
- Congestion control, in-session path-MTU black-hole detection, acknowledgements carried on data datagrams, and batched `recvmmsg`/`sendmmsg` on Linux
- A limit on the undelivered data a connection can make a peer hold (64 MiB by default, `SetReceiveBacklogLimit`)

**Sessions**
- `Server` and `Client`: typed events, player IDs and a roster, connect outcomes with reason codes
- Admission control: every connection waits for the application's decision. A separate pending-session pool supports whitelists, queues and reserved slots
- Per-connection inbound rate limits and flood handling. `Server::poll()` can take a packet budget
- Built-in RPC (`peer->GetRPC()`) and typed messages

**ECS replication** (`mafianet/ecs.h`)
- The protocol is a Flecs module that both peers import. Replication rules are traits on components (`Replicate`, `Predict`, `Interpolate`, `Input`, `Message`, `Validate`, ...)
- Values are encoded through Flecs reflection: quantization, smallest-three quaternions, per-member deltas against acknowledged baselines, and string tokens
- Connections are entities. Ownership and visibility are relationships (`OwnedBy`, `VisibleTo`, `HiddenFrom`, `RelevantWith`)
- Interest management on a spatial grid, with dimensions, categories and dependencies. Distance rate bands, proximity tiers, per-client byte budgets and an optional adaptive rate for congested clients control bandwidth
- Owner-written components with server validation, tick-stamped inputs, prediction with rollback and smoothed corrections, predicted spawns and despawns, and interpolation with extrapolation and blending
- Lag compensation: the server rewinds components to the tick a client saw them at (`ecs::Rewind`)
- Hierarchies: `ChildOf` parents replicate, and children are visible with their parent
- Component audiences: a component can go to a team only (`ecs::VisibleAmong`), not to everyone who sees the entity
- Rollback of local simulation state (`ecs::PredictLocal`) and input delay (`ClientConfig::inputDelayTicks`)
- Frame interpolation for games that render faster than they tick (`ecs::PresentFrame`)
- Simulation authority can be delegated to nearby clients, with capacity limits, pins and vetoes

**Plugins and extras**
- NAT punchthrough and NAT type detection, a UDP proxy, `Router2`. The `NATCompleteClient` sample adds UPnP with miniupnpc
- `FullyConnectedMesh2` for peer-to-peer meshes with host migration
- `RakVoice`: voice chat on Opus with RNNoise noise suppression
- `FileListTransfer` and `DirectoryDeltaTransfer`, `ReadyEvent`, `MessageFilter`, `PacketLogger`, a network simulator, statistics

## Getting started

### Requirements

- CMake 3.21+ and a C++17 compiler (GCC, Clang, AppleClang or Visual Studio 2019+)
- [libsodium](https://libsodium.org) 1.0.18+ (`apt install libsodium-dev`, `brew install libsodium`, `vcpkg install libsodium`)
- An internet connection on the first configure. Flecs (unless your project provides it), Opus and RNNoise are fetched with FetchContent, as are miniupnpc and jansson for the samples and GoogleTest for the tests

### Add it to your project

As a subdirectory or with FetchContent:

```cmake
include(FetchContent)
FetchContent_Declare(MafiaNet GIT_REPOSITORY https://github.com/MafiaHub/MafiaNet.git GIT_TAG v1.3.0)
FetchContent_MakeAvailable(MafiaNet)

target_link_libraries(game PRIVATE MafiaNet::MafiaNetStatic)   # or MafiaNet::MafiaNet (shared)
```

Or from an installed package: build and `cmake --install` it, or unpack a prebuilt archive for Linux, macOS or
Windows from the [releases page](https://github.com/MafiaHub/MafiaNet/releases), and add its directory to
`CMAKE_PREFIX_PATH` (libsodium is still found on your machine):

```cmake
find_package(MafiaNet 1.3 REQUIRED)            # 1.3 or newer 1.x
target_link_libraries(game PRIVATE MafiaNet::MafiaNet)
```

Flecs is a public dependency, and a process must contain only one Flecs runtime. If your project defines
`flecs::flecs` or `flecs::flecs_static` before it adds MafiaNet (vcpkg's flecs package does), MafiaNet links
that copy. Otherwise it fetches Flecs 4.2. See [Installation](https://mafianet.mafiahub.dev/getting-started/installation.html)
and [Building](https://mafianet.mafiahub.dev/getting-started/building.html) for libsodium providers, vcpkg and
the shared library.

### Build from source

```bash
git clone https://github.com/MafiaHub/MafiaNet.git
cd MafiaNet
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

On Windows, `cmake -G "Visual Studio 17 2022" -A x64 -B build` generates a solution.

| Option | Default | Description |
|--------|---------|-------------|
| `MAFIANET_BUILD_SHARED` / `MAFIANET_BUILD_STATIC` | ON | Shared and static libraries |
| `MAFIANET_BUILD_SAMPLES` | OFF | Sample applications |
| `MAFIANET_BUILD_TESTS` | OFF | GoogleTest unit and integration suites |
| `MAFIANET_BUILD_EXTRAS` | OFF | `MafiaNetExtras`: HTTP, email, telnet, console server, command parsers. Always on with the samples |
| `MAFIANET_DISABLED_FEATURES` | (empty) | Plugins to compile out, for example `FullyConnectedMesh2;Router2` |
| `MAFIANET_MINIMAL` | OFF | Compile out every optional plugin, keeping transport, RPC and ECS replication |

All options and presets are listed in [Building](https://mafianet.mafiahub.dev/getting-started/building.html).

## A first look

### A game server

```cpp
#include "mafianet/server.h"
#include <iostream>

int main()
{
    using namespace MafiaNet;
    auto server = Server::listen(60000, {32});
    if (!server)
        return 1;

    server->on<ConnectionRequested>([](const ConnectionRequest &request) {
        if (request.accept() == SessionAcceptResult::Full)
            request.reject("Server full");
    });
    server->on<ClientConnected>([](ClientConnection client) { client.accept_player(); });
    server->on<PlayerJoined>([](Player player) {
        std::cout << "Player " << static_cast<uint32_t>(player.id()) << " joined\n";
    });

    for (;;)
    {
        server->transport().WaitForPackets(16);
        server->poll();
    }
}
```

The application answers every connection request. A server can hold a request while it checks a login,
places the client in a queue or loads data, and then call `accept_player()`. `Client::connect()` is the matching
client. See the [player server guide](docs/guide/player-server.rst) and the
[admission and queues guide](docs/guide/admission-queue.rst).

### A replicated world

```cpp
#include "mafianet/ecs.h"
namespace ecs = MafiaNet::ecs;

namespace game
{
struct Position { float x, y; };
struct Health { int32_t value; std::string label; };

// The protocol: a Flecs module that both peers import.
struct Protocol
{
    Protocol(flecs::world &world)
    {
        world.module<Protocol>();
        world.import<ecs::Replication>();
        world.component<Position>()
            .member<float>("x").range(-4096, 4096)
            .member<float>("y").range(-4096, 4096)
            .set(ecs::Quantize{0.01})                       // centimetres, 20 bits an axis
            .add<ecs::Replicate>();
        world.component<Health>().member<int32_t>("value").member<std::string>("label").add<ecs::Replicate>();
    }
};
}

// Server
flecs::world world;
world.import<game::Protocol>();
world.set(ecs::Server{serverPeer});                     // a started, listening peer
world.entity().add<ecs::Replicated>().set(game::Position{1, 2}).set(game::Health{100, "hero"});
while (running)
    world.progress();

// Client
flecs::world world;
world.import<game::Protocol>();
world.set(ecs::Client{clientPeer});
clientPeer->Connect(host, port, nullptr, 0);
while (running)
    world.progress();                                   // replicated entities carry ecs::Remote
```

The [replication guide](docs/guide/replication.rst) covers visibility, messages, interest management,
authority, inputs, prediction, predicted spawns, interpolation, lag compensation and bandwidth.

## Examples

Build them with `-DMAFIANET_BUILD_SAMPLES=ON`. Each binary is written to `build/Samples/<name>/`.

| Sample | Shows |
|--------|-------|
| [`EcsReplication`](Samples/EcsReplication/main.cpp) | A small arena written as Flecs modules: owned avatars driven by inputs, prediction and interpolation, crates streamed by distance, a validated owner-written nickname, a server message |
| [`PlayerWelcome`](Samples/PlayerWelcome/main.cpp) | The smallest `Server`: admission, player IDs and a typed welcome message |
| [`PlayerLogin`](Samples/PlayerLogin) | A client and a server with a login step before the player joins |
| [`Encryption`](Samples/Encryption) / [`IdentityKeyGen`](Samples/IdentityKeyGen) | Encrypted connections and a pinned server identity |
| [`NATCompleteServer`](Samples/NATCompleteServer) / [`NATCompleteClient`](Samples/NATCompleteClient) | NAT traversal |
| [`FullyConnectedMesh`](Samples/FullyConnectedMesh) | A peer-to-peer mesh |
| [`FCMHost`](Samples/FCMHost) | Host election and migration in a mesh |
| [`RakVoice`](Samples/RakVoice) | Voice chat |
| [`ChatExample`](Samples/ChatExample) / [`Ping`](Samples/Ping) | The raw peer API |

## Documentation

The documentation is published at **[mafianet.mafiahub.dev](https://mafianet.mafiahub.dev)**:

- [Quick start](https://mafianet.mafiahub.dev/getting-started/quickstart.html) and [tutorial](https://mafianet.mafiahub.dev/getting-started/tutorial.html)
- Guides: [concepts](https://mafianet.mafiahub.dev/guide/concepts.html), [player server](https://mafianet.mafiahub.dev/guide/player-server.html), [ECS replication](https://mafianet.mafiahub.dev/guide/replication.html), [RPC](https://mafianet.mafiahub.dev/guide/rpc.html), [peer-to-peer](https://mafianet.mafiahub.dev/guide/peer-to-peer.html)
- [Plugins](https://mafianet.mafiahub.dev/plugins/overview.html) and the [API reference](https://mafianet.mafiahub.dev/api/core.html)
- Advanced topics: [encryption wire format](https://mafianet.mafiahub.dev/advanced/encryption-wire-format.html), [IPv6](https://mafianet.mafiahub.dev/advanced/ipv6-support.html), [congestion control](https://mafianet.mafiahub.dev/advanced/congestion-control.html), [debugging disconnects](https://mafianet.mafiahub.dev/advanced/debugging-disconnects.html)
- [Changelog](https://mafianet.mafiahub.dev/changelog.html), with each release's breaking changes and migration notes

To build the documentation locally, install Doxygen, run `pip install -r docs/requirements.txt`, and then run `cd docs && ./build.sh`. The pages are written to `docs/_build/html/`. `./build.sh serve` rebuilds them as you edit, and also needs `pip install sphinx-autobuild`.

## Repository layout

```
Source/include/mafianet/   Public headers (include as "mafianet/<name>.h")
Source/src/                Implementation
Samples/                   Sample applications
Tests/                     GoogleTest suites: Unit/ (includes a simulated network), Integration/ (loopback UDP),
                           Fuzz/ (libFuzzer harnesses and corpora), Soak/
Benchmarks/                google/benchmark microbenchmarks
docs/                      Sphinx and Doxygen documentation
cmake/                     Dependency fetching and build helpers
ci/                        Format and lint checks, sanitizer suppressions, package consumer tests
```

## Contributing

Pull requests are welcome. With CMake 3.25+, one command configures the project, builds it and runs the tests:

```bash
cmake --workflow --preset debug          # also: asan, tsan
ctest --preset unit                      # hermetic tests, including the simulated network
ctest --preset integration               # real sockets on loopback
```

Every change to `Source/` needs tests. CI builds with zero warnings and runs clang-format 18.1.8
(`ci/format.sh`), the repository rules (`ci/lint.sh`), sanitizers and fuzz-corpus replays. [AGENTS.md](AGENTS.md) and the
[contributing guide](docs/contributing.rst) describe the conventions.

## Background

MafiaNet started from [RakNet](https://github.com/facebookarchive/RakNet) (2001–2014, Jenkins Software, later
open-sourced by Oculus VR) and its community continuation [SLikeNet](https://github.com/SLikeSoft/SLikeNet)
(2016–2019). It is developed by [MafiaHub](https://github.com/MafiaHub) for its multiplayer mods. The
replication model is based on [bevy_replicon](https://github.com/simgine/bevy_replicon) and
[lightyear](https://github.com/cBournhonesque/lightyear), and it runs on [Flecs](https://github.com/SanderMertens/flecs).

## Community

- [Discord](https://discord.gg/eBQ4QHX) for questions and discussion
- [Issues](https://github.com/MafiaHub/MafiaNet/issues) for bug reports and feature requests

## License

MafiaNet is released under the [MIT License](LICENSE.md).
