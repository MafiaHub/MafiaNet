<div align="center">
  <a href="https://github.com/MafiaHub/Framework">
    <img src="https://github.com/MafiaHub/Framework/assets/9026786/43e839f2-f207-47bf-aa59-72371e8403ba" alt="MafiaHub" />
  </a>

  <h1>MafiaNet</h1>

  <p><strong>A modern, cross-platform networking engine for multiplayer games</strong></p>

  <p>
    <a href="https://github.com/MafiaHub/MafiaNet/actions/workflows/build.yml"><img src="https://github.com/MafiaHub/MafiaNet/actions/workflows/build.yml/badge.svg" alt="Build & Test" /></a>
    <a href="https://discord.gg/eBQ4QHX"><img src="https://img.shields.io/discord/402098213114347520.svg?label=Discord&logo=discord&logoColor=white" alt="Discord" /></a>
    <a href="LICENSE.md"><img src="https://img.shields.io/badge/License-MIT-green.svg" alt="License" /></a>
    <img src="https://img.shields.io/badge/C%2B%2B-17-blue.svg?logo=cplusplus" alt="C++17" />
    <img src="https://img.shields.io/badge/CMake-3.21+-064F8C.svg?logo=cmake" alt="CMake" />
  </p>

  <p>
    <a href="#quick-start">Quick Start</a> •
    <a href="#features">Features</a> •
    <a href="https://mafianet.mafiahub.dev">Documentation</a> •
    <a href="#community">Community</a>
  </p>
</div>

---

## About

MafiaNet is an actively maintained networking library built for game developers who need reliable, high-performance multiplayer networking. Built on the foundation of RakNet and SLikeNet, MafiaNet delivers battle-tested networking capabilities with modern C++ standards and security practices.

**Supported Platforms:** Linux, macOS, and Windows

## Quick Start

### Requirements

- CMake 3.21+
- C++17 compatible compiler
- libsodium 1.0.18+
- Internet connection (first build fetches dependencies automatically)

### Building

**Linux / macOS:**
```bash
git clone https://github.com/MafiaHub/MafiaNet.git
cd MafiaNet
mkdir build && cd build
cmake ..
cmake --build . -j$(nproc)  # Linux
cmake --build . -j$(sysctl -n hw.ncpu)  # macOS
```

**Windows (Visual Studio):**
```powershell
git clone https://github.com/MafiaHub/MafiaNet.git
cd MafiaNet

# Generate Visual Studio 2022 solution
cmake -G "Visual Studio 17 2022" -A x64 -B build

# Build from command line, or open build/MafiaNet.sln in Visual Studio
cmake --build build --config Release
```

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `MAFIANET_BUILD_SHARED` | ON | Build shared library (.dll/.so/.dylib) |
| `MAFIANET_BUILD_STATIC` | ON | Build static library (.lib/.a) |
| `MAFIANET_BUILD_SAMPLES` | OFF | Build 80 sample applications and extensions |
| `MAFIANET_BUILD_TESTS` | OFF | Build test suite |

To build with samples:
```bash
cmake -DMAFIANET_BUILD_SAMPLES=ON ..
```

### Batched Datagram I/O

On Linux, MafiaNet coalesces multiple datagrams into a single `recvmmsg`/`sendmmsg`
system call instead of one `recvfrom`/`sendto` per packet. **This is automatic — there
is nothing to configure.** On macOS and Windows, MafiaNet sends and receives one datagram per
system call. The wire protocol is identical on all three platforms.

Measured on the 2560-message reliable-ordered burst in
`Tests/Integration/MmsgBatchLiveTests.cpp` (Linux, Release, `strace -c`, median of
3 runs):

| syscall | per-datagram | batched |
|---|---:|---:|
| `sendto` | 2907 | 35 |
| `sendmmsg` | 0 | 58 |
| `recvfrom` | 2618 | 0 |
| `recvmmsg` | 0 | 85 |
| **total** | **5525** | **178** |

**~31x fewer system calls.** Up to 64 datagrams (`MMSG_BATCH_MAX`) are coalesced per
call. Counts vary by a percent or two between runs — congestion control decides how
many datagrams are ready per tick — so treat the ratio as the result, not the exact
figures. Reproduce with:

```bash
strace -f -c -e trace=sendmmsg,sendto,recvmmsg,recvfrom \
  ./build/Tests/IntegrationTests \
  --gtest_filter='MmsgBatchLive.LargeReliableOrderedBurstArrivesIntactAndInOrder'
```

The per-datagram column is what every non-Linux platform runs; to reproduce it on
Linux, flip the `#if defined(__linux__)` batching guards in `socket2.cpp`,
`socket2_berkley.cpp`, `reliability_layer.cpp` and `socket2.h` to `#if 0`.

### Start a game server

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

    for (;;) {
        server->transport().WaitForPackets(16);
        server->poll();
    }
}
```

Every incoming connection requires an answer. Calling `accept_player()` assigns its player number. A game can wait for login or loading before making that call. Pending requests use a separate capacity budget. A full server can check a whitelist, keep a queue and admit reserved clients. See the [queue and reserved slots guide](docs/guide/admission-queue.rst). `Client` is the matching client, with typed connect outcomes and reason codes. See the [player server guide](docs/guide/player-server.rst), the [welcome example](Samples/PlayerWelcome/main.cpp), or the [complete client and server walkthrough](docs/guide/player-session-protocol.rst). For clients and peer-to-peer networking, see the [client/server guide](docs/guide/client-server.rst).

## Features

<table>
<tr>
<td width="50%" valign="top">

### Core Networking
- Reliable UDP with automatic retransmission
- Packet ordering and sequencing
- Automatic packet splitting for large messages
- IPv4 and IPv6 dual-stack support
- Encryption by default (libsodium), with optional server identity pinning
- Connection statistics and monitoring

</td>
<td width="50%" valign="top">

### Multiplayer Systems
- Peer-to-peer and client-server architectures
- NAT punchthrough and traversal
- Host migration
- ECS-first replication of a Flecs world (`mafianet/ecs.h`), written as Flecs modules: replication traits on components, values from Flecs reflection, connections as entities, ownership and visibility as relationships, messages as events, interest management, inputs, prediction with rollback and interpolation
- Built-in remote procedure calls through `peer->GetRPC()`

</td>
</tr>
<tr>
<td width="50%" valign="top">

### Development Tools
- Packet logger with multiple outputs
- Network simulator (latency, packet loss)
- Bandwidth monitoring and limiting
- Message filtering
- Comprehensive debug statistics

</td>
<td width="50%" valign="top">

### Extensions
- **RakVoice** - Voice chat with Opus codec and RNNoise
- **FileListTransfer** - Reliable file transfer
- **UPnP** - Automatic port forwarding

</td>
</tr>
</table>

## Plugins

MafiaNet provides a modular plugin system for extending functionality:

| Plugin | Description |
|--------|-------------|
| **FullyConnectedMesh2** | P2P mesh networking with host migration |
| **NatPunchthrough** | NAT traversal for peer-to-peer connections |
| **FileListTransfer** | Reliable file transfer with progress callbacks |
| **DirectoryDeltaTransfer** | Incremental directory synchronization |
| **RakVoice** | Voice chat with Opus codec and noise suppression |
| **ReadyEvent** | Player ready state synchronization |
| **Router2** | Message routing through intermediate peers |
| **MessageFilter** | Security filtering for incoming messages |
| **PacketLogger** | Network traffic logging and debugging |

See the [Plugin Documentation](https://mafianet.mafiahub.dev/plugins/overview.html) for detailed usage.

## Documentation

Full documentation is available at **[mafianet.mafiahub.dev](https://mafianet.mafiahub.dev)**

Documentation includes:
- [Installation Guide](https://mafianet.mafiahub.dev/getting-started/installation.html)
- [Quick Start Tutorial](https://mafianet.mafiahub.dev/getting-started/quickstart.html)
- [Architecture Guide](https://mafianet.mafiahub.dev/guide/concepts.html)
- [Plugin Reference](https://mafianet.mafiahub.dev/plugins/overview.html)
- [API Reference](https://mafianet.mafiahub.dev/api/core.html)
- [FAQ](https://mafianet.mafiahub.dev/support/faq.html)

### Building Documentation Locally

```bash
# Install dependencies
brew install doxygen        # macOS
sudo apt install doxygen    # Ubuntu/Debian
pip install -r docs/requirements.txt

# Build and serve
cd docs
./build.sh serve            # http://localhost:8000
```

## Project Structure

```
MafiaNet/
├── Source/
│   ├── include/mafianet/   # Public API headers (include as "mafianet/...")
│   └── src/                # Implementation files
├── Samples/                # 80 example applications
│   ├── ChatExample/        # Simple chat application
│   ├── Ping/               # Basic UDP communication
│   ├── NATCompleteClient/  # NAT traversal client
│   ├── NATCompleteServer/  # NAT traversal server
│   ├── RakVoice/           # Voice chat examples
│   ├── FileListTransfer/   # File transfer demo
│   └── Tests/              # Comprehensive test suite
├── docs/                   # Sphinx documentation source
└── cmake/                  # CMake modules and helpers
```

## Dependencies

MafiaNet automatically fetches required dependencies via CMake FetchContent:

| Dependency | Version | Used For |
|------------|---------|----------|
| libsodium | 1.0.18+ | Encryption (required, system-installed) |
| Flecs | 4.2.0 | ECS replication |
| miniupnpc | - | UPnP port forwarding |
| Opus | 1.5.2 | Voice codec (RakVoice) |
| RNNoise | - | Noise suppression (RakVoice) |

## Running Tests

From the repository root with CMake 3.25+ and a single-configuration generator, configure, build and run the Debug suite in one command:

```bash
cmake --workflow --preset debug
```

After editing code, rebuild and run the suite you need:

```bash
cmake --build --preset debug --parallel
ctest --preset unit         # Hermetic GoogleTests and fuzz corpus replays
ctest --preset integration  # Loopback GoogleTests with OS-assigned ports
```

CTest runs each GoogleTest case in its own process. Add `--parallel 4` to either test command to run up to four cases at once. To repeat a single integration scenario under GoogleTest:

```bash
./build/debug/Tests/IntegrationTests --gtest_filter='DispatcherLive.*' --gtest_repeat=100 --gtest_break_on_failure
```

For CMake 3.21–3.24 or a multi-configuration generator such as Visual Studio, use the explicit commands:

```bash
cmake -S . -B build -DMAFIANET_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

## Changelog

### Version 1.0.0 (Latest)

- **ECS replication.** The game's Flecs world is the replicated state (`mafianet/ecs.h`). Replication rules are traits on components, values travel through Flecs reflection as quantized, delta-encoded lanes, and ownership and visibility are relationships. Interest management, per-client bandwidth budgets, delegated simulation, inputs, prediction with rollback, and interpolation on the owner's timeline are built in. [Replication guide](docs/guide/replication.rst)
- **Player servers and clients.** `MafiaNet::Server` and `MafiaNet::Client` own the peer, admit sessions, assign player IDs and deliver typed events and messages from one `poll()`. Every incoming session needs an application decision. [Player servers](docs/guide/player-server.rst) · [Session protocol](docs/guide/player-session-protocol.rst)
- **Encrypted, dual-stack UDP.** Connections use libsodium 1.0.18 or later for encryption by default. Pin a server identity key when clients need to authenticate the server. Default sockets serve IPv4 and IPv6 on the same port where available. [Secure connections](docs/basics/secure-connections.rst) · [IPv6 setup](docs/advanced/ipv6-support.rst)
- **Datagram delivery and recovery.** Query `GetMaxUnfragmentedPayload()` and use `SendDatagram()` for unreliable messages that must fit one datagram. The reliable transport handles reordered traffic and rebuilds its send window from fresh acknowledgments after an outage. `SetInboundRateLimit()` bounds what a peer accepts from each connection, and the network thread sends all connections' datagrams in one batch per cycle.
- **Built-in RPC.** Every UDP peer exposes `GetRPC()`, including minimal builds. [RPC migration](docs/guide/rpc.rst)
- **Upgrading from v0.26.0.** Rebuild clients, servers and native extensions and deploy both endpoints together. The transport protocol moves from 7 to 8. Use `ID_USER_PACKET_ENUM` (90) as the base for application packets. Replace RakNet containers, allocators and strings with standard C++ types. Windows DLL consumers must match the library's compiler toolset and CRT. CMake consumers with a 0.x version requirement should request 1.0. [Container migration](docs/advanced/migrating-to-std-containers.rst)
- **Removed.** ReplicaManager3 and NetworkIDManager are replaced by ECS replication, with no compatibility layer. Port named calls to built-in RPC. Applications that used team management, TwoWayAuthentication, Lobby2/Rooms, the Steam lobby adapter, cloud storage, Autopatcher or database extensions need replacements. The changelog lists removed APIs, string wire-format changes and fixes to packet parsing, memory ownership and concurrency. [Full changelog](docs/changelog.rst)

### Version 0.26.0
- **Receive on a thread of its own**: `RakPeerInterface::WaitForPackets()` blocks until a packet is waiting, and ReplicaManager3 can receive on one thread while `Update()` runs on another (per-connection locks, `WorldGuard`, `StateDelivery`)
- **Breaking (ABI)**: `RakPeerInterface` gains a pure virtual; consumers must rebuild. Wire-compatible

### Version 0.25.1
- **Fix: a remote's library message ids are only delivered where a conforming peer sends them**: behind an `ID_TIMESTAMP` prefix, only application ids, ReplicaManager3 ids and `ID_NAT_CONNECT_AT_TIME` reach the plugins and the application; a timestamp with nothing behind it and a bare `ID_SESSION_CONFIG_ABANDONED` from a remote are dropped
- **Wire-compatible**: no message changes

### Version 0.25.0
- **ReplicaManager3 at server scale**: a replica that returns true from `Replica3::BroadcastsIdentically()` is serialized once per pass and handed to a connection only when it changed, and `SetSerializeExecutor()` serves connections their share of the pass across the application's threads
- **Fix: a list-mode connection no longer leaks a record each time a replica streams out of it**
- **Fix: game callbacks can dereference replicas, drop connections or call `Update()` mid-pass** without the pass touching what they freed, skipping updates or nesting a second pass
- **Fix: the TLS client builds with `OPEN_SSL_CLIENT_SUPPORT=1`** against OpenSSL 1.1+
- **Breaking (ABI)**: `Replica3`, `Connection_RM3`, `LastSerializationResult` and `ReplicaManager3` gain members; `Replica3::lsr` is no longer maintained
- **Wire-compatible**: no message changes

### Version 0.24.0
- **Voice off the main thread**: a relay host forwards frames on RakPeer's network thread through the function passed to `SetRelayHost()`, and `SetNetworkThreadCodec(true)` runs a client's encoding and decoding there too, so a stalled tick no longer breaks voice up. Every `RakVoice` method is then callable from any thread; `SetSpeakerFrameHandler()` hands decoded frames straight out
- **`PluginInterface2::OnReceiveNetworkThread()` / `UpdateNetworkThread()`**: opt-in hooks on the update thread
- **Fix: offline loopback `Deinit()` no longer double-frees its channel**, and constructing a peer on Windows no longer sleeps ~125 ms
- **Breaking**: `SetRelayHost(bool)` now takes the relay function
- **Wire-compatible**: no message changes

### Version 0.23.1
- **Fix: resizing a delta-tracked variable keeps the next one's dirty flag** — a resend requested through `FlagDirtyFromBitArray` or a lost-send receipt is no longer dropped, and resizing the last variable no longer writes past the list
- **Wire-compatible**: no message changes

### Version 0.23.0
- **Fix: a `Shutdown()` from inside receive dispatch is safe** � from a plugin callback, a `FileListTransfer` download callback or code handling a returned packet, it no longer frees the packet or transfer receiver still in use
- **Fix: `PacketLogger` names ids 48�132 correctly**
- **Breaking: snake_case file names, an extras library, removed console platforms** � see the changelog; rebuild against 0.23
- **Wire-compatible**: no message changes

### Version 0.22.1
- **Fix: `DirectoryDeltaTransfer::AddFile()` uploads are compared by hash** — they stored whole contents, so every download re-sent every such file and the server held them all in memory
- **Fix: streamed downloads are written as they arrive** — a download no longer holds each file in memory until its last chunk
- **Wire-compatible**: no message changes

### Version 0.22.0
- **New: `FileListTransfer::SetReferencePushWindow()`** — a transfer read through an `IncrementalReadInterface` keeps several chunks in flight instead of one per round trip; the default of 1 keeps the previous behaviour
- **Wire-compatible**: no message changes; `FileListTransfer` gains a member, so rebuild against 0.22

### Version 0.21.1
- **Fix: RakVoice sends nothing while a talker is silent** — with VAD on, Opus still codes a full frame every 400ms of silence to refresh the far end's comfort noise; RakVoice sent those, and the receiver, which runs no comfort-noise generation, played each as an isolated burst of noise. Frames coded while the encoder reports `OPUS_GET_IN_DTX` are now dropped
- **Wire-compatible**: fewer voice frames are sent, their format is unchanged

### Version 0.21.0
- **New API: `SetMaximumPendingSessions(total, perAddress)`** — peers still in the session handshake count against a pool of their own, with a per-IP share, instead of against the incoming limit, so stalled or slow handshakes (an interactive server checking a whitelist, a queue) never take a player's slot or count as connected; a handshake may start on a full server, and an accept past the limit is refused. 0, the default, keeps the previous accounting
- **New API: `SetSessionTimeout()`** — how long a session handshake waits for its answer, on either end, instead of the connection timeout
- **New API: `SendSessionStatus()` / `ID_SESSION_CONFIG_STATUS`** — tell a peer awaiting a decision what is happening; restarts the session timeout on both ends
- **New: `ID_SESSION_CONFIG_ABANDONED`** — the server is told when a request it was holding goes away unanswered
- **New guide: Admission and Queues** — the pool, timeouts, status and a complete queue
- **Wire-compatible**: `RAKNET_PROTOCOL_VERSION` stays at 7 and both new ids take reserved slots, so no other id moves; `RakPeerInterface` gains virtuals, so rebuild against the new headers

### Version 0.20.0
- **Fix: ReplicaManager3 sends no message for a channel group with nothing to send** — a state-only change on a replica with an unreliable pose channel also sent an empty unreliable pose message; channels are now grouped by send parameters and a group goes out only when it carries selected data
- **Fix: ReplicaManager3 world 255** — the world table had 255 slots for a byte-sized id, so a packet naming world 255 read past it; `GetWorldCount()` and `GetWorldIdAtIndex()`, declared but never defined, now link
- **New API: `TwoWayAuthentication::SetTimeout()`** — one timeout for both the outgoing challenge and the nonce it answers (default 5s, now exact); every expired nonce is removed at once instead of one per update
- **New API: `StatisticsHistoryPlugin::SetSampleInterval()`** — a minimum time between samples, so a busy receive loop no longer samples every connection per packet; 0 keeps the old behaviour
- **Non-breaking on the wire**: `RAKNET_PROTOCOL_VERSION` stays at 7, no message ids move, serialize messages keep their layout; rebuild against the new headers

### Version 0.19.0
- **RakVoice: relayed frames are put back in order before decoding** — frames used to be decoded on arrival with any gap concealed right then, so every reordering became a concealed frame plus the real one dropped as late, and a loss after a stall was concealed only after the silence it had already cost: a cut, then the decaying echo of the previous word. Frames behind a gap are now held up to 40ms for the missing one, and gaps are filled in place: from the next frame's in-band FEC, by extrapolation while it still lands in time, by silence after
- **RakVoice: in-band FEC on** — the encoder now carries a low-bitrate copy of each previous frame, planned for 10% loss; packets stay standard Opus
- **Fix: RakVoice seeds a speaker's receive sequence from the first frame heard** — it started at zero, so a sender whose counter had passed 32767 went silent whenever their decoder was re-created
- **Fix: peers no longer share a GUID on Linux/macOS** — the GUID was the time in microseconds alone, so two peers created in the same microsecond collided and `CloseConnection()` on one silently did nothing; it now also mixes in `std::random_device` and a per-process counter
- **Non-breaking**: `RAKNET_PROTOCOL_VERSION` stays at 7, no message ids move, the relay wire format is unchanged

### Version 0.18.0
- **New API: `RakVoice::SetOrderingChannels(frameChannel, controlChannel)`** — RakVoice sent every audio frame and every channel open/close message on ordering channel 0, where a frame overtaking the application's own sequenced message made the receiver discard that message, and a lost control message held back every later sequenced message until it was retransmitted. Both default to 0; values outside `0..NUMBER_OF_ORDERED_STREAMS-1` are rejected. The frame channel applies to the relay-mode `UnreliableSequenced` send; forwarded and direct frames stay plain `Unreliable` and carry no channel
- **Documentation**: the reliability guide now states the two rules that decide what may share an ordering channel, gives the layout that follows, and tables where each plugin's channel is set; corrected examples, and an ordering-channel section on the RakVoice, RPC4, ReplicaManager3, FileListTransfer and DirectoryDeltaTransfer pages
- **Non-breaking**: `RAKNET_PROTOCOL_VERSION` stays at 7, no message ids move, and ordering channels are a sender-side choice any receiver decodes

### Version 0.17.0
- **In-session path-MTU black-hole detection and recovery** — the follow-up 0.16.0 deferred. A tunnel dropping large datagrams on the *return* path only (OpenVPN's defaults do exactly this), or a path shrinking mid-session, passed the one-directional handshake probe and then hung the connection on the first split payload. The reliability layer now recognises the signature — a reliable packet unacked through its resend budget that would actually shrink if the MTU dropped a rung — steps the MTU down the same ladder the handshake probes, and re-splits every queued message that no longer fits
- Packets that already fit the next rung never trigger a step-down, however often they are resent — ordinary packet loss cannot shrink a healthy connection's MTU
- Stuck split messages are rebuilt from the shared data block their fragments reference and re-sent under a fresh split id with ordering indices, exact bit length and ack receipts preserved; ordered channels resume exactly where they blocked
- New API: `ReliabilityLayer::GetCurrentMtuBytes()`; `GetMTUSize()` now reports the stepped-down value after a recovery
- **Non-breaking**: `RAKNET_PROTOCOL_VERSION` stays at 7, no message ids move, and the wire format is unchanged — the new bookkeeping is sender-side only

### Version 0.16.0
- **Fixed: tunnelled clients could not connect** — the handshake probes the path in one direction only (the connecting peer pads `ID_OPEN_CONNECTION_REQUEST_1` down the MTU ladder, the accepting peer echoes back whatever size arrived), and the result is then frozen for the life of the connection and applied to **both** directions with no black-hole detection afterwards. Handshake packets are small enough to survive that, so the failure landed on the first split payload: the peer connected and then hung or dropped, depending entirely on its exit node's encapsulation overhead
- `MAXIMUM_MTU_SIZE` 1492 → **1400**, clearing WireGuard (1420) and typical IPSec/IKEv2 (1400) on a 1500-byte path without the peer having to discover anything. The ladder gains 1280 (the IPv6 minimum, and where WireGuard-derived tunnels sit) and 1024, so stepping down costs far less payload capacity than the old 1492 → 1200 jump
- **Security**: an MTU reported by a remote peer is now clamped to `MAXIMUM_MTU_SIZE`. It arrives unauthenticated and sizes datagrams built into `MAXIMUM_MTU_SIZE`-byte buffers, and the only guard was a `RakAssert` — compiled out of shipping builds, where a single forged datagram set it to 65535
- **Fixed**: a locally-refused MTU burned its rung's whole attempt budget (the check compared `Send()`'s return value against `10040`, which `sendto` never returns); a `sendto` blocking over 100 ms abandoned the connection attempt outright; and `Connect()` divided by zero for any `sendConnectionAttemptCount` below the number of MTU rungs
- **Non-breaking**: `RAKNET_PROTOCOL_VERSION` stays at 7 and no message ids move. Peers converge on the smaller of their two caps, so a server rebuilt on 0.16.0 caps every connection — including clients still built against 0.15.0 — with no client update required

### Version 0.15.0
- **Session handshake**: connection reporting is now gated on a session-config exchange — an opaque application payload sent in both directions after the transport connection is up but before either side reports a connection. `ID_CONNECTION_REQUEST_ACCEPTED` / `ID_NEW_INCOMING_CONNECTION` are withheld until the exchange completes, so an application can no longer act on a connection whose configuration has not arrived yet. New API: `SetSessionConfig` / `GetSessionConfig` / `GetRemoteSessionConfig`, plus `SetSessionConfigInteractive` / `AcceptSession` / `RejectSession` for servers that inspect a client's payload before admitting it — surfaced through the normal `Receive()` loop, no network-thread callbacks
- **Hardened by design**: admission control counts handshaking peers, server-to-client handshake messages are bound to the connection's initiator, remote payload buffers are always NUL-terminated beyond the reported length, payloads are capped at 64 KB, and application traffic cannot cross a connection the application has not been told about — in either direction
- **Breaking**: `RAKNET_PROTOCOL_VERSION` 6 → 7 — older peers are rejected with `ID_INCOMPATIBLE_PROTOCOL_VERSION` instead of stalling. The new message ids come out of the reserved block, so `ID_USER_PACKET_ENUM` does not move
- **Fixed**: `GetNumberOfAddresses()` always returned `MAXIMUM_NUMBER_OF_INTERNAL_IDS` (10) instead of the real local address count (inherited from SLikeNet); the `RPC4GlobalRegistration` constructors never NUL-terminated a maximum-length function name, causing a read past the array

### Version 0.14.0
- **Bounded relay decode (`SetMaxDecodedSpeakers`)**: relay frames are decoded in `OnReceive`, inside `RakPeer::Receive`, so by the time an application sees a frame the codec work is already done — a speaker cap applied above this layer bounds mixing, not CPU, and there was no way to bound decode at all. At the cap a newly-heard speaker takes the decoder of whichever current speaker has been silent longest, provided it has been idle for at least `RAKVOICE_RELAY_EVICT_IDLE_MS`; otherwise its frame is dropped undecoded. Preferring eviction over refusal keeps decoders following whoever is actually talking, and the idle requirement stops a steady stream of talkers past the cap from creating and destroying a decoder every frame
- The count excludes the self-keyed channel, which in relay mode holds outgoing encoder state rather than a remote talker, so a caller asking for n decoders gets n
- **Non-breaking**: additive and off by default (`0` leaves only the existing `RAKVOICE_MAX_RELAY_SPEAKERS` memory backstop), and only the relay path is affected — direct peer-to-peer voice does not go through `GetOrCreateChannel`. No message ids move, so peers built against 0.13.0 remain wire-compatible

### Version 0.13.0
- **RakVoice relay mode**: `SendFrame` has always been peer-to-peer, which a dedicated-server game cannot use — clients connect only to the server. In relay mode clients send frames to a host that forwards them **without decoding**, so the server stays authoritative over who hears whom without running a codec. Relay frames carry the talker's GUID (the sender is now the relay, not the speaker) plus a format-version byte, so a future layout change is rejected rather than misparsed
- **Origin-keyed channels and per-speaker output**: frames are keyed by origin instead of `packet->guid`, so each speaker gets its own decoder rather than collapsing into one; `SetPerSpeakerOutput` / `ReceiveFrameFrom` pull one speaker's PCM instead of the pre-mix, which is what makes 3D positioning possible above this layer. Peer-to-peer behaviour is unchanged when relay mode is off
- **Bounded relay state**: concurrent relay speakers are capped, and idle relay channels are reaped — `OnClosedConnection` never fires for them because relay speakers are peers of the host, not of us. `RelayFrame` validates origin-vs-sender, frame size, packet id and recipient list centrally rather than trusting every host to remember
- **Five pre-existing remote-input bugs fixed**, all reachable by any connected peer with no relay mode involved: an out-of-bounds read in `OnVoiceData` on a 1–2 byte packet (with an unsigned underflow reaching `opus_decode`), a `RakAssert` on a remotely supplied sample rate that aborts a debug server, that sample rate consumed without checking the read succeeded, `OnReceive` dispatching on `data[0]` with no length check, and `OnOpenChannelReply` missing the initialisation guard its sibling has
- **Testing**: 23 unit cases over the wire layout, hostile relay input, the speaker cap and the channel-open paths
- **Breaking**: `ID_RAKVOICE_RELAY_DATA` is inserted after `ID_RAKVOICE_DATA` and shifts every subsequent message id — peers must be rebuilt together

### Version 0.12.0
- **Batched datagram I/O (`recvmmsg` / `sendmmsg`)**: on Linux the reliability layer coalesces a tick's outgoing datagrams into a single `sendmmsg` and drains the socket with a single `recvmmsg` per burst, instead of one `sendto`/`recvfrom` per packet — **~31x fewer system calls** on a 2560-message reliable-ordered burst (5525 → 178, median of 3 runs under `strace -c`). Nothing to configure: it is a platform capability guarded by `#if defined(__linux__)`, always on where the syscalls exist, with the portable per-datagram paths compiled everywhere else. Delivery, ordering and reliability are unchanged
- **Runtime fallback on `ENOSYS`**: if a seccomp profile, sandbox, or old kernel does not implement the syscalls, the process latches once and both paths revert to the portable code — verified under a seccomp profile forcing `errno` 38. Only `ENOSYS` latches; `EPERM` is excluded because a firewall rejecting one destination reports it too
- **`RakNetSocket2::SendBatch`**: new virtual with a portable `Send()`-loop default and a `sendmmsg` override on Linux, returning a datagram count (not a byte total) and mirroring `sendmmsg(2)`'s "error only if nothing was sent" contract
- **Testing**: 58 unit cases over the batching helpers (partial-send resume, `errno` classification, recv-slot carry-over stress) plus live integration tests that actually fill batches; new `linux-native` CI job covering Debug and Release, with the hermetic unit suite no longer retried

### Version 0.11.0
- **Range-based receive `Peer::incoming()`**: drains the receive queue with a range-`for`; each iteration yields a fresh `PacketPtr` freed at end of scope, and `pkt.id()` returns the `ID_TIMESTAMP`-aware identifier
- **Startup builders `Peer::server()` / `Peer::client()`**: fluent chain folding `SocketDescriptor` + `Startup` + result check + `SetMaximumIncomingConnections` / `Connect` into one call; `start()` returns a move-only `Result<Peer>` whose error preserves the underlying `StartupResult` / `ConnectionAttemptResult` (tagged by `PeerStage`) instead of collapsing to a bool. Security stays opt-in (`secure()` / `public_key()`)
- **Serialization archives** (`mafianet/archive.h`): one `serialize(Ar&)` member template describes a type's wire format for both directions; `WriteArchive` / `ReadArchive` adapt a `BitStream`, recursing into nested `serialize()` types and falling through to `operator<<`/`operator>>` (incl. per-type specializations) for everything else
- **Typed message dispatcher** (`mafianet/dispatcher.h`): `on<T>(handler)` auto-assigns ids from `ID_USER_PACKET_ENUM` in registration order (documented wire contract; `on<T>(id, handler)` pins explicit ids), `on(id, handler)` covers system messages, `dispatch()` skips `ID_TIMESTAMP` prefixes and hands handlers a deserialized `T` plus a `Sender` (`guid()`/`peer_guid()`/`address()`/`guid_string()`); `encode()` is the symmetric write path. Opt-in — the raw `switch` stays fully usable
- **Typed `Peer::send` / `Peer::broadcast`**: serialize-and-send a registered message in one call via the dispatcher registry, with overridable defaults (`Priority::High`, `Reliability::ReliableOrdered`, channel 0); destination accepts `SystemAddress` or `RakNetGUID`; raw `Send()` untouched
- **RakVoice built into the core library**: header now `mafianet/voice.h`; Opus and RNNoise are fetched and linked into the core automatically — no separate extension build
- **Full GoogleTest migration**: all 29 legacy tests ported, the `Samples/Tests` `TestInterface` harness deleted; hermetic `UnitTests` + loopback `IntegrationTests` under `Tests/`, one process per test via CTest, `MAFIANET_BUILD_TESTS` builds everything test-related (requires `MAFIANET_BUILD_STATIC`); CI runs ctest with JUnit artifacts on all platforms

### Version 0.10.0
- **Umbrella header `mafianet/mafianet.h`**: aggregates the core public headers (`RakPeerInterface`, types, message IDs, `PacketPriority`, `BitStream`, `GetTime`, `Statistics`) so the common path only needs `#include "mafianet/mafianet.h"`. Additive — granular headers remain; encryption headers are intentionally omitted (security stays opt-in via `InitializeSecurity()`)
- **Canonical type aliases** (`mafianet/aliases.h`): `PeerInterface` (`RakPeerInterface`), `Guid` (`RakNetGUID`), `Statistics` (`RakNetStatistics`), `UnassignedGuid`. `using` aliases denoting the same types, so old and new names interoperate; legacy names left untouched
- **RAII handles `Peer` & `PacketPtr`** (`mafianet/peer_handle.h`): own a `RakPeerInterface` / received `Packet` and clean up on scope exit, removing manual `DestroyInstance` / `DeallocatePacket` bookkeeping. ChatExample client rewritten to use them
- **Thread-safe GUID value accessors** (`mafianet/guid_util.h`): `MafiaNet::to_string(const RakNetGUID&)` owns its buffer; `connected_address(...)` returns `std::optional<SystemAddress>` (sentinel → `nullopt`)
- **`PointGridSectorizer`**: uniform point grid with O(1) `RemoveEntry`/`MoveEntry` via per-entry hash + swap-remove (early-out on same-cell moves), upsert add/move semantics, duplicate-free `GetEntries`, and edge-cell clamping. `GridSectorizer` left untouched
- **Breaking — scoped enum classes**: the global `PacketPriority` / `PacketReliability` C enums are removed in favour of scoped `MafiaNet::Priority` / `MafiaNet::Reliability`. Enumerator order (and the wire field) is preserved, but call sites must update (`HIGH_PRIORITY` → `MafiaNet::Priority::High`, `RELIABLE_ORDERED` → `MafiaNet::Reliability::ReliableOrdered`); `NUMBER_OF_*` sentinels are now `constexpr` counts in `MafiaNet`
- **Breaking — removed non-thread-safe `RakNetGUID::ToString(void)`** (shared static buffer); use `MafiaNet::to_string(g).c_str()`
- **Bug fix**: `PeerHandle` no longer dereferences a moved-from `Peer` in `receive()`

### Version 0.9.0
- **Strong-typed `PeerGuid`**: a new `enum class PeerGuid : uint64_t` names a peer's `RakNetGUID` value distinctly from `NetworkID` (an object id), so the two can no longer be passed interchangeably in a `uint64_t`-typed signature — removing a class of silent "passed the wrong id" bugs in ReplicaManager3 glue and `void(uint64_t)` callbacks. Convert with `ToPeerGuid()` / `ToGuid()` and compare against `UNASSIGNED_PEER_GUID`. As a trivially-copyable 8-byte scoped enum it serializes byte-identically through `BitStream` (and therefore `VariableDeltaSerializer`) to the raw `uint64_t` it replaces — fully wire-compatible, no netcode bump. Purely additive, no behavioural change

### Version 0.8.0
- **Optional disconnect reason**: `CloseConnection` gains a final optional `const BitStream *reasonData` argument whose bytes are appended right after the `ID_DISCONNECTION_NOTIFICATION` message ID, so the remote peer can learn *why* it was dropped (e.g. a kick/ban enum plus a custom string). The receiver reads it like any other body — `packet->data + 1` for `packet->length - 1` bytes. Only graceful disconnects carry a reason; locally-synthesized notifications (`ID_CONNECTION_LOST`, timeout/dead-connection) stay payload-less, so always tolerate a zero-length body. Wire-backward-compatible: peers that only inspect `data[0]` are unaffected
- **Bug fix**: `RakPeer::CloseConnection` no longer coerces an unresolved target index (`-1`) to `0` and reads `remoteSystemList[0]` — which targeted an unrelated peer's slot or crashed on an unallocated list; the close socket is now resolved without assuming a valid slot index

### Version 0.7.0
- **Virtual worlds (dimensions)**: new per-entity / per-observer `VirtualWorldId` scoping on top of ReplicaManager3 — the SA-MP `SetPlayerVirtualWorld` / routing-bucket model for instanced interiors (e.g. apartments). Players only see entities sharing their virtual world (or `VIRTUAL_WORLD_GLOBAL`), switchable at runtime with no reconnect. Derive entities from `VirtualWorldReplica3`; `Connection_RM3` gets `Get/SetVirtualWorld`; `ReplicaManager3` gets `GetConnectionsInVirtualWorld`/`GetGuidsInVirtualWorld` and `SetPlayerVirtualWorld`. The filter is authority-only, so a downloaded copy never despawns the entity at its owner. See `Samples/VirtualWorld`

### Version 0.6.1
- **ReplicaManager3**: `GetReplicaAtIndex` is now `const`, matching the other read accessors (`GetReplicaCount`, `GetConnectionCount`, `GetConnectionAtIndex`) — const methods iterating replicas no longer need a `const_cast`. The returned `Replica3*` stays non-const. Source-compatible (no break for existing non-const call sites)

### Version 0.6.0
- **RPC4 user context**: `RegisterFunction`, `RegisterSlot`, `RegisterBlockingFunction` and the `RPC4GlobalRegistration` handler constructors now take an opaque `void *context` passed back to the handler on every call — no more file-static global pointers to route an RPC to an object instance (each registration carries its own context)
- **Bug fix**: `RakPeer::CloseConnection` no longer dereferences a null `rakNetSocket` during teardown (a pre-existing crash in release builds); falls back to the primary socket
- **Testing**: added `RPC4ContextTest` (slot/nonblocking/blocking context); quarantined the flaky `ManyClientsOneServerDeallocateBlockingTest` in CI pending a teardown-race fix
- _Breaking_: RPC4 handler signatures gained a trailing `void *context` and the registration calls take a context argument; there are no compatibility overloads (pass `nullptr` when unused)

### Version 0.5.1
- **Plugins**: Added `DirectoryDeltaTransfer::AddFile(filePath, fileName)` to queue a single file for upload (complements the recursive `AddUploadsFromSubdirectory`)

### Version 0.5.0
- **Namespace cleanup**: Standardized on the `MafiaNet` namespace; removed the legacy `SLNet` macro in favor of an `MNet` shorthand alias, and dropped stale `RakNet` alias references
- **Single header set**: Collapsed the legacy redirect-stub header layers into the canonical `mafianet/...` includes
- **BitStream safety**: Catch-all serialization now `static_assert`s on trivially-copyable types (preventing `std::string` double-frees), with added length-prefixed `std::string` specializations
- _Breaking_: legacy include spellings and the `SLNet` namespace macro are removed; serializing non-trivially-copyable types via the generic `BitStream::Write`/`Read` is now a compile error

### Version 0.4.0
- **Cross-platform**: Full macOS and Linux support, merged `Socket2` definitions, removed deprecated platform back-ends
- Fixed IPv6 connectivity and initialization issues
- Upgraded dependencies: OpenSSL 3.6.0, miniupnpc 2.3.3, Opus 1.6.1; dependencies now fetched on demand via CMake
- Fixed undefined behaviour in congestion control and a null-socket crash in connection teardown
- CI now runs the full test suite on Linux, macOS and Windows, with numerous test-stability fixes

### Version 0.3.0
- **RakVoice**: Migrated from Speex to Opus codec with RNNoise noise suppression
- Added support for 8000, 16000, 24000, 48000 Hz sample rates
- Voice activity detection using Opus DTX

### Version 0.2.0
- Rebranded from SLikeNet to MafiaNet
- Updated to C++17 standard
- Modernized CMake build system
- Added Sphinx documentation with Breathe integration
- Removed pre-generated Visual Studio solution files

See [CHANGELOG](https://mafianet.mafiahub.dev/changelog.html) for full history.

## Background

MafiaNet continues the legacy of two foundational networking libraries:

- **RakNet** (2001-2014) - Industry-standard game networking library by Jenkins Software, used in countless multiplayer games. Acquired and open-sourced by Oculus VR.
- **SLikeNet** (2016-2019) - Community continuation by SLikeSoft that modernized RakNet with bug fixes, security patches, and C++11 support.

With SLikeNet no longer maintained, MafiaNet carries the torch forward—providing an actively developed, modern networking solution for the game development community.

## Community

- **Discord**: [Join our server](https://discord.gg/eBQ4QHX) for support and discussion
- **Documentation**: [mafianet.mafiahub.dev](https://mafianet.mafiahub.dev)
- **Issues**: [Report bugs](https://github.com/MafiaHub/MafiaNet/issues) or request features
- **Contributions**: Pull requests are welcome!

## License

MafiaNet is released under the [MIT License](LICENSE.md).

---

<div align="center">
  <sub>Built with passion by the <a href="https://github.com/MafiaHub">MafiaHub</a> community</sub>
</div>
