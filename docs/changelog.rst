Changelog
=========

All notable changes to MafiaNet are documented here.

Version 1.3.2
-------------

Less work for the network thread of a busy server. Wire-compatible with 1.3.x and 1.2.x: the protocol (13) and ECS wire
(6) versions are unchanged. **Not ABI-compatible with 1.3.1**: ``RakPeerInterface`` has two new pure virtual functions and
classes changed size, so rebuild every application against these headers. A class of your own that implements
``RakPeerInterface`` must add ``SetMinimumUpdateInterval`` and ``GetMinimumUpdateInterval``.

**Behaviour change**

* The network thread starts an update at most once per millisecond by default, except on Windows. On a busy peer a
  received datagram or a ``Priority::Immediate`` send waits up to that much longer. ``SetMinimumUpdateInterval(0)``
  restores the previous behaviour.

**RakPeer** (:doc:`advanced/threading`)

* ``RakPeerInterface::SetMinimumUpdateInterval(microseconds)`` / ``GetMinimumUpdateInterval()``: the shortest time from the
  start of one update of the network thread to the start of the next, 10000 at most. Every datagram received woke the
  thread, and every update goes over every connection. In a loopback test with 250 busy clients, 1 ms took the server
  from about 6,700 updates a second to 700, its network thread from 47% to 36% of a core, and the median round trip from
  0.13 to 2.1 ms. Defaults to 0 on Windows, where the default timer resolution can turn a wait of 1 ms into one of 15 ms.

**Voice** (:doc:`plugins/rakvoice`)

* With relay batching on, an update of the network thread looks at the batches that are due instead of at every listener:
  that scan was about 10% of the network thread on a server with 600 players. How long a batch waits is unchanged, and is
  now measured with a clock that setting the system time does not move.

Version 1.3.1
-------------

Callbacks and events for what the library decides without telling the game. Wire-compatible with 1.3.0 and 1.2.x: the
protocol (13) and ECS wire (6) versions are unchanged. **Not ABI-compatible with 1.3.0**: ``RakPeerInterface`` has two
new pure virtual functions and classes changed size, so rebuild every application against these headers. A class of
your own that implements ``RakPeerInterface`` must add ``SetPeerEvents`` and ``TakePeerEvents``.

**Behaviour change**

* ``Dispatcher`` no longer calls a typed handler with a message too short for its type: it was given one that was only
  partly read. ``dispatch()`` returns ``false`` for it, and the new ``try_dispatch()`` tells ``Unhandled`` from
  ``Malformed``.

**Session layer** (:doc:`guide/player-server`)

* ``Server`` and ``Client``: ``UnhandledMessage`` (no handler for the message, or too short for its type) and
  ``ConnectionQualityChanged`` (good, fair or poor, and MTU step-downs).
* ``Server``: ``InboundFlood`` for floods that are dropped rather than disconnected, and ``ConnectionRefused`` with the
  reason a remote was turned away before it had a session.
* A raw peer collects the last three with ``SetPeerEvents()`` and ``TakePeerEvents()``.

**ECS replication** (:doc:`guide/replication`)

* New events. On a server: ``EnteredView``, ``LeftView``, ``OwnerWriteRefused`` and ``MessageFlood``. On a client:
  ``Mispredicted``. On both: ``RecordRejected`` and ``ProtocolMismatch``.
* ``ecs::DescribeProtocol()`` writes the registered protocol as text, to compare the two sides after a mismatch.

**Voice** (:doc:`plugins/rakvoice`)

* ``RakVoice::SetChannelHandler()`` and ``SetSpeakingHandler()`` report channels that open or close, and remote
  speakers who start or stop.

Nothing is collected for a callback or event nobody registered: the server tick and poll benchmarks show no measurable
difference with 1.3.0.

**Fixes**

* A truncated ``RakNetGUID``, ``SystemAddress`` or ``uint24_t`` read by ``ReadArchive`` stopped a Debug build with an
  assert, which a peer could cause. It now marks the archive as failed.
* A relay-mode ``RakVoice`` client kept a speaker's decoder for payloads it had refused.
* ``rtt_minimum.h`` compiles after a ``windows.h`` included without ``NOMINMAX``.

Version 1.3.0
-------------

Wire-compatible with 1.2.x: the protocol (13) and ECS wire (6) versions are unchanged. The public headers change only
in formatting. What changes is how replication behaves for game code that observes its singletons (below), and how
MafiaNet builds.

**ECS replication**

* The singletons replication writes are now Flecs changes: a game's ``OnSet`` observers of ``ReplicationTick``,
  ``Timeline``, ``ClientStatus`` and ``ReceivedPackets`` run, which they never did. ``Timeline`` is reported once a
  frame, with the frame's final values, and once more after a rollback.
* A rollback replays the ``SimulatePhase`` systems in the pipeline's order. It sorted them on the low 32 bits of their
  id, so a system on a recycled id could replay in a different order than ``world.progress()`` ran it.
* Entities a game observer of ``NetworkId`` replicated while the server was naming others got no network id.
* An entity on which the game set a copy of a connection's ``ConnectedClient`` was taken for that client.
* Replication uses Flecs where it rebuilt it by hand: one observer per component for all its events, with
  ``Replicated`` as a filter term, scoped and deleted with the role (16 observers instead of about 31 for one
  replicated component); cached queries for the per-frame scans; components instead of the maps that mirrored them.
* Faster: a full visibility scan visits each entity once (36 to 43% less server time in a 1,000-client stress test
  over hierarchies); despawns due in the same frame are removed in one pass (1,000 at once: 17.7 ms to 0.1 ms); the
  interpolation delay is computed when a sample arrives, not every pass (17 to 30% less client time with 500 entities).

**Other fixes**

* ``StatisticsHistory``: ``GetRecentStandardDeviation`` returned the variance, and ``ResizeSampleSet`` dropped the last
  samples when the time did not divide evenly into buckets. **Results change** for code that uses them.
* ``InterestGrid``: ``SetOrdered(true)`` after ``SetOrdered(false)`` left cached views unsorted.
* ``PacketizedTCP``: ``ID_DOWNLOAD_PROGRESS`` packets carried the bit size of the last read, not of the packet.

**Build**

* The library targets require C++17 of their users (``target_compile_features``), installed packages included: a
  consumer compiling in an older mode is raised to C++17 instead of failing in MafiaNet's headers.
* Dependencies are fetched as release archives checked against a SHA-256 instead of git clones of tags. The first
  configure is about twice as fast, and needs ``github.com`` and ``downloads.xiph.org`` (Opus) instead of git.
* Linux and macOS compile the library once for the static and the shared library; the static library is now
  position-independent.
* ``MAFIANET_PRECOMPILE_HEADERS`` (new, on unless a compiler launcher is set) precompiles the test binaries' common
  headers: about 80% less compile time for the unit tests.
* The Dockerfile is removed; the oldest supported toolchain (Ubuntu 22.04, GCC 11, CMake 3.22) is a CI job.

Version 1.2.1
-------------

Security fixes from an audit of the code that parses what remote peers send. Wire-compatible with 1.2.0: the protocol
and ECS wire versions are unchanged. **Not ABI-compatible with 1.2.0**: ``RakPeerInterface`` has two new virtual
functions and internal classes changed size, so rebuild every application against these headers.

**Receive backlog limit (new, on by default)**

* ``RakPeerInterface::SetReceiveBacklogLimit(bytes)`` / ``GetReceiveBacklogLimit()`` limit the received data a
  connection can make the peer hold undelivered: fragments of split messages that are not complete, and ordered
  messages waiting for one before them. Both were held without bound. The default is 64 MiB per connection, 0 is no
  limit, and a connection that goes past it is closed (``ID_CONNECTION_LOST``).
* It is also the largest message a connection can receive: about 53 MiB at the default MTU, since each fragment counts
  with its bookkeeping. An application that sends larger messages in one ``Send`` must raise it.
* Fragments of a reliable message cannot be dropped without breaking delivery, so up to the limit can stay held until
  the connection ends.

**Memory corruption and crashes a connected peer could cause**

* ``FileListTransfer``: a pushed chunk was written at an offset and length taken from the message (heap overflow); a
  whole-file message allocated a length it did not carry; a progress notification with a part length of 0 divided by
  zero. A file that comes before its set's header is now dropped.
* ``FileList``: ``Deserialize`` trusted the counts and lengths it read, and a remote file name was compared past its end.
* ``DirectoryDeltaTransfer``: a downloaded file name containing ``..`` was written outside the target directory. Such
  names are refused.
* ``FullyConnectedMesh2``: the user data of a failed join was freed twice, and two list readers looped on counts the
  message did not hold. A join update that is cut short is dropped whole.
* ``ReliabilityLayer`` and ``RelayPlugin``: a priority equal to ``NUMBER_OF_PRIORITIES`` indexed one past the
  per-priority arrays, and the relay passed send parameters from the message straight to ``Send``. That priority is
  now refused.
* ``RelayPlugin`` and ``Router2``: the sub-identifier of a one-byte message was read past the packet.
* ``RakPeer``: the answers to ``ID_CONNECTION_REQUEST`` and ``ID_CONNECTION_REQUEST_ACCEPTED`` could send back eight
  bytes of uninitialized stack as a timestamp.
* Debug builds: the ``RakAssert`` and ``assert`` calls a peer's message could reach (file transfer, mesh, Router2, UDP
  proxy, NAT plugins) are now drops.

**ECS replication**

* An owner update kept writing components after the game's own observer had deleted or disowned the entity (use after
  free).
* The server kept client inputs undecoded, once per tick they claimed to cover: 64 copies of up to a megabyte per
  message. An input is now decoded when it arrives, into a default-constructed value each, and a message with one that
  does not decode is rejected whole (counted in ``rejected``).

**Peers trusted too far**

* ``Router2``: any connected peer could re-point the address of any other connected system.
  ``ID_ROUTER_2_FORWARDING_ESTABLISHED`` is now taken only from the relay this peer asked, and
  ``ID_ROUTER_2_REROUTED`` only for a system that is not connected yet, from the relay it already goes through, or from
  another relay once that one is gone. A reroute no longer moves a direct connection. Any connected peer can still act
  as a relay for a system that is not connected yet: removing that takes a protocol change.
* ``UDPProxyClient`` pinged as many servers as a message announced (65,535 from one message), and
  ``UDPProxyCoordinator`` inserted as many entries and took "forwarding succeeded" from peers that are not proxy
  servers. Both are bounded by what the message and the server list hold, and the coordinator ignores a reply from a
  peer that did not log in as a server.
* ``MessageFilter``: behind ``ID_TIMESTAMP`` it checked a byte inside the timestamp, so a chosen timestamp let any
  message through. Timestamped messages are now filtered on their identifier; allowed ones, refused before, now pass.

**MafiaNetExtras**

* ``ConsoleServer`` and ``TelnetTransport``: an input line of ``REMOTE_MAX_TEXT_INPUT`` bytes or more was written past
  its buffer. It is now dropped or cut.
* ``HTTPConnection2``: a chunked response was read past the end of its segments. It is now read incrementally, wherever
  TCP cuts it. ``detail::ReadChunkBlock`` and ``ReadFirstChunkBlock`` are replaced by ``detail::ReadChunkedBody``, and
  ``Request::thisChunkSize`` and ``bytesReadForThisChunk`` by ``Request::chunkedBody``.

Version 1.2.0
-------------

**Protocol 13 and ECS wire version 6: not wire-compatible with 1.1.x.** Every peer updates together. Rebuild applications against its headers too:
``RakPeerInterface`` has a new virtual function, and internal classes changed size.

The ECS replication settings below all default to the old behaviour. **Not ABI-compatible with 1.1.x** either: rebuild
every application against these headers, and do not swap the shared library under one built with older ones.

* ``ServerConfig`` (and so the ``ecs::Server`` component), ``ClientBudget`` and ``ReplicationStats``, which applications
  create and read, have new members; those of ``ServerConfig`` are in the middle, so an initializer that lists its
  members by position must be checked too.
* ``ReliabilityLayer::GetStatistics`` is now ``const``, and that class and ``BPSTracker`` store their counters
  differently. ``reliability_layer.h`` is an internal header: no public function takes or returns a
  ``ReliabilityLayer``, and it is not exported from the Windows DLL. A program that links to it on Linux or macOS all
  the same, with or without the ECS replication, no longer finds the old ``GetStatistics`` and must be rebuilt as well.

**Transport**

* Acknowledgements ride on data datagrams. A data datagram that goes out while acknowledgements are pending carries
  them after its header (a new header bit, then the ack delay and up to 19 bytes of ranges), as ENet packs
  acknowledgement commands with the data of a packet and GameNetworkingSockets piggybacks its acks. An ACK datagram
  goes alone at the first update after acknowledgements have waited 20 ms for one (GameNetworkingSockets
  waits up to 50 ms), so a game sending 60 updates a second each way sends hardly any, or at once when they cover
  four full datagrams' bytes, as TCP acknowledges every second full-sized segment, so one-way bulk traffic does not
  stall its sender's window waiting for them. Before, every acknowledgement went in an ACK datagram of
  its own within 10 ms: a game sending 60 updates a second each way sent about as many datagrams of acknowledgements
  as of data. On ArcaneMP's crowd bench (150 players over real connections), packets a second per player fell from
  113 to 66 upstream and from 127 to 73 downstream, ACK-only datagrams from about 50 to 1, with the same position
  delay and voice loss; on a link with 2% loss and 40 ms more latency, from 113 to 68 upstream.
* ACK datagrams and piggybacked acknowledgements carry how long the receiver has held them since the newest
  datagram among them arrived (units of 32 microseconds, as GameNetworkingSockets' ack delay), and that datagram's
  number. The sender takes a round-trip sample only from that datagram, as GameNetworkingSockets does: the other
  datagrams acknowledged with it still count for the window and recovery, but an older one's acknowledgement waited
  longer than the delay says. A delay of 0xFFFF carries no sample, and neither does a datagram acknowledged more than
  2 s after it was sent.
* The reported delay is taken out of the round trip as QUIC does (RFC 9002 5.3): no more of it than the peer may hold an
  acknowledgement (50 ms), and none when that would put the sample below the lowest round trip measured, before any
  delay is taken out, in the last 10 to 20 s. A peer that overstates its delay cannot pull the retransmission timeout
  under the path's round trip. A connection whose every acknowledgement is held keeps those holds in its estimate,
  so its timeout is that much longer, as with QUIC.
* The same holds with the UDT congestion control (``USE_SLIDING_WINDOW_CONGESTION_CONTROL=0``), which builds again;
  the timestamp its datagrams carry no longer gives a sample to every datagram an ACK covers. There, piggybacked
  acknowledgements carry the arrival rate that an ACK datagram does, in a header bit and 4 bytes of their own, while the
  sender asks for it: without it UDT never leaves slow start on loss. The default build's datagrams do not have either.
* An acknowledgement goes at the first update after its 20 ms hold: up to 10 ms later with the network thread
  (``ReliabilityLayer::kMaxUpdateWaitMs``), up to 30 ms with a peer updated through ``RunUpdateCycle()``, which must be
  called at least that often (``kMaxManualUpdateIntervalMs``). The sender counts on the longer bound, as QUIC's
  max_ack_delay (RFC 9002), which includes the receiver's timer granularity: 50 ms are added to the retransmission
  timeout. A reliable message on a quiet one-way link is not resent while its
  acknowledgement waits.
* The first data datagram of an update keeps room for pending acknowledgements only while that costs no datagram:
  a message only the room would keep out takes the room back.

**ECS replication**

* A value that changes less often than every ``ServerConfig::deltaHistoryTicks`` ticks (32, half a second at 60 Hz) is
  sent as a delta too. Before, the acknowledged value was no baseline any more by then and the whole value went out, in
  every pass until it was acknowledged. The server now uses it however old it is when the client is sure to hold it: it
  acknowledged the last mutation of the entity before the change. Components of numbers only are sent as before.
* A changed value of a hand-written codec (``ecs::Codec``) travels as the bytes that differ from the client's copy,
  when that is smaller, instead of whole. A map of 20 keys of 100 bytes on each of 200 entities, one key changed every 2
  seconds per entity, cost a client 9.5 Mbit/s before and 0.18 Mbit/s now.
* ``ServerConfig::rankIntervalTicks`` and ``ServerConfig::rankMoveDistance``: proximity tiers were ranked again only
  when a client's view changed, entities spawned or the observer turned, so an entity walking from 40 m to 1 m of a
  still observer kept its far tier (a 150-player bench measured 22 to 25 Hz at 0 to 5 m instead of the near tier's
  28 to 30 Hz). The view is now ranked again every ``rankIntervalTicks`` passes (staggered across clients) and once the
  observer or its camera moved ``rankMoveDistance``.
* A client's view counts as changed only when what it holds changes, not when the grid lists it in a new order: under
  a visible limit the list is by distance, so anything moving in view ranked the tiers again (and diffed the view)
  on nearly every pass. ArcaneMP's crowd bench ranked each client about 55 times a second, with the knobs or without.
* ``ClientBudget::tierScale`` multiplies a client's tier intervals; ``ServerConfig::adaptiveTierScaleMax`` (with
  ``adaptiveTierQueueBytes``) sets it from the transport's send queue and expired messages for that client (mutations
  expire after two passes queued, so a saturated link drops them before the queue grows): additive increase and
  multiplicative decrease on the client's update rate, by the share of its messages that expired, the nearest tier
  last. A congested client gets its updates in fewer, fuller messages. On ArcaneMP's crowd bench (150 players, links
  of 150 and 120 kbit/s each) it delivers within 1% of the updates that
  sending everything does, with 80% fewer messages expired and players within 5 m at 27 and 23 Hz instead of 25 and 19.
  ``ReplicationStats::tierScale`` reports the factor in use and ``ReplicationStats::tierRanks`` counts the client's
  rankings.

**Statistics**

* ``RakPeerInterface::GetDatagramStatistics(address, DatagramStatistics *)``: datagrams sent to a connection, and of
  them those that carried only acknowledgements or only NAKs (``MAFIANET_HAS_DATAGRAM_COUNTS``), counted when the
  socket accepts them, the network simulator's delayed ones included; one the socket refuses is not. With
  ``USE_THREADED_SEND``, off by default, they count when handed to the send thread. False when the system is not
  connected, or its connection ends or the peer shuts down during the call (``Shutdown`` waits for such a
  reader before it frees the connections). What an anti-DDoS edge counts as packets per second.
  ``RakNetStatistics`` is unchanged, and the new function is declared last in ``RakPeerInterface``, so a binary
  built against 1.1 keeps its layout.
* ``RNS2_SendParameters`` and ``RakNetSocket2::SendBatch`` are unchanged. Which datagrams of a batch the socket accepted
  is reported beside them, to ``RNS2SendBatchResults`` (``mmsg_batch.h``). A ``SendBatch`` override that only returns its
  count, as any built with a 1.1 header, keeps working: the datagrams counted are then the first ones, as many as it
  returned. The number is right; for a batch it accepted partly, their kind and connection are a guess.
* For a connected system, ``RakPeerInterface::GetStatistics(address)`` and ``GetStatisticsList()`` no longer race with
  the network thread, which the adaptive tier scale made frequent: the connection is found in the published list of
  connected systems, and its counters are stored atomically by the one thread that writes them, at the cost of the
  plain variables they were. ``RakNetStatistics`` is unchanged. Each field is a value the network thread stored; two of
  them may be from either side of one update. A call that overlaps ``Shutdown`` finds nothing: ``Shutdown`` waits for it
  before it frees the connections. The ThreadSanitizer suppression that hid the counters' race is gone.
  ``GetStatistics(address)`` for a system still connecting or closing, the sum over ``UNASSIGNED_SYSTEM_ADDRESS`` and
  ``GetStatistics(index)`` find the connection in a published list of every active slot in the same way: a slot freed
  and given to another connection while being read is not reported as the old one's.

**Tests**

* Known answers in ServerIdentityTests recomputed independently for version 13 from the documented transcript
  and key schedule (Python cryptography/hmac, which reproduces the version-8 vectors byte for byte); the
  server_reply seeds' REPLY_2 signatures re-signed with the test identity key after verifying the old ones; the
  peer_datagram handshake seed's REQUEST_1 version byte set to 13, and the ACK datagrams of the peer_datagram and
  reliability_layer seeds rewritten in the new acknowledgement format. 9 to 12 were development versions, so the
  number skips them.

Version 1.1.3
-------------

Wire-compatible with 1.1.2.

**ECS replication**

* A mutation message waits at most two server passes in the send queue, then is dropped unsent: the next pass already
  sends again every value the client has not acknowledged. Before, a congested connection held mutations for up to the
  peer's unreliable timeout (1 s) and delivered values that old ahead of the newer ones, as replicon and lightyear never
  do (they build mutations when they can leave). No setting: the lifetime follows the measured time between passes.

Version 1.1.2
-------------

Wire-compatible with 1.1.1 while batching is off (the default).

**RakVoice**

* ``RakVoice::SetRelayBatching(maxDelayMs)``: a relay host gathers what it forwards to one listener for up to
  ``maxDelayMs`` and sends it as one datagram (relay format version 2: ``[id][2]`` then ``[u16 length][frame]`` per
  frame), instead of one datagram per frame per listener. In a crowd the relay sent tens of thousands of small
  datagrams a second, each with its own header, encryption and ACK; with 10 ms a listener hearing several talkers gets
  one datagram per 10 ms. Off by default (0): nothing changes on the wire until the host turns it on, and listeners
  must run this version to read a batch.
* A batch holds at most ``RAKVOICE_RELAY_BATCH_MAX_BYTES`` (1,100) of frames: a full batch goes at once, a frame too
  large to share one goes alone after what waits for its listeners, so a listener still gets each talker's frames in
  order. A batch of one frame goes as a plain version 1 frame. A batch keeps the frame lifetime and goes at
  ``Priority::Immediate``; a listener whose path cannot carry it whole gets it split (``splitIfTooLarge``).
* ``RelayFrame`` forwards version 1 frames only, so a client cannot pass a batch through the relay. A listener parses
  a batch with bounds on every length and on the number of frames.
* ``GetRelayBatchesSent()`` and ``GetRelayBatchedFrames()`` count what went in batches.

**Transport**

* An unreliable message dropped by ``SetUnreliableTimeout`` now leaves the send queue and ``bytesInSendBuffer`` /
  ``messageInSendBuffer`` as soon as it expires. Before, it stayed queued as an empty entry, with its bytes still
  counted, until the send loop reached it, which never happens while congestion control admits nothing: on a
  congested connection the queue and the statistic grew without bound.

**ECS replication**

* ``Interpolate::Smooth()`` curves only between steps within 3x of each other's length, and ``ExtrapolateFor(n)`` goes
  on for at most ``n`` steps of the last one when values are less than a tick apart. Owner values whose origin times
  the server pushed together (its tick running late) were shown far past where the game put them.

Version 1.1.1
-------------

Wire-compatible with 1.1.0.

**Transport**

* ``DatagramSendOptions::lifetimeMs``: an unreliable message still queued when its lifetime runs out is dropped unsent
  rather than delivered late, so on a congested connection data that is worthless once late (voice, the newest
  position) neither arrives seconds behind nor takes bandwidth from what is queued after it. Takes the
  ``SendDatagram(data, length, options, target)`` overload.
* ``RakPeerInterface::SendDatagramToMany``: one unreliable message to many connections, with the payload copied once and
  shared by every connection's send queue instead of one allocation and one copy per target. Targets are found by
  binary search in the connection snapshot, also when the GUID carries no index hint (one ``SendDatagram`` to such a
  GUID used to scan every connection).
* ``RakNetStatistics::expiredUnreliableMessages`` counts both kinds of drop: a message's own lifetime and the
  connection-wide ``SetUnreliableTimeout()``, whose default is documented correctly now (1000 ms, not 0).
* ``RakPeerInterface::GetSystemList`` returns connections in GUID order. The order was never specified; it used to be
  the order the connections were made, until one closed.
* ``DatagramSendOptions::splitIfTooLarge``: ``SendDatagram`` splits a message the path cannot carry whole instead of
  refusing it. The split message keeps its lifetime until its first part is sent, and is dropped whole or delivered
  whole, never in part.

**RakVoice**

* A relay host queues each frame once for all its recipients (``SendDatagramToMany``) instead of one ``Send`` per
  recipient, at ``Priority::Immediate`` so a frame does not wait behind a listener's replication backlog.
* Voice frames have a lifetime, 120 ms by default (``RakVoice::SetFrameLifetime``): a frame still queued after it, on
  the talker's connection to the relay host or on the host's connection to a listener, is dropped unsent. Until now a
  congested connection delivered frames up to a second late, after the receiver had concealed their gap. A frame a
  listener's path cannot carry whole is split for that listener, with the same lifetime.
* ``RakVoice::SetRelayRateLimit``: a relay host forwards at most 20,000 bytes a second, in bursts of up to 10,000, for any
  one talker. That is twice what a 64 kbps stream needs, so a modified client can no longer push unbounded traffic
  through every listener's connection. Frames over the budget are counted in ``GetRelayFramesOverBudget()``.

Version 1.1.0
-------------

Network ids have a generation. The ECS wire version is 5: 1.0 and 1.1 peers do not work together.

**ECS replication**

* ``ecs::NetworkId`` is an index and a generation (``Index()``, ``Generation()``, ``NetworkId::Of``). A freed index is
  still given to a new entity after its quarantine, now with the next generation, so an id is never given twice and one
  kept past its entity finds nothing: ``FindByNetworkId``, ``FindRemote`` and ``ReadContext::MapEntity`` answer 0 for
  it. Before, such an id named whichever entity had the index by then (a script's handle to a player who left came to
  name the next player). ``NetworkId::value`` and ``Remote::networkId`` are ``uint64_t`` (were ``uint32_t``): the value
  is the index for an index never used before, and fits a double exactly. Code that stored either in 32 bits must
  widen.
* On the wire the generation is sent once with an entity's spawn, and with the index wherever an id travels alone
  (``WriteEntity``, reflected ``flecs::Entity`` members, owner writes, inputs), in both cases only when it is not zero
  (one bit otherwise). Updates and mutations still name entities by index gaps.
* The server refuses an owner write, an input or a message reference that names another generation of an index.
* A client's placeholder for an entity that died before it was replicated no longer becomes the next entity given its
  index.

Version 1.0.2
-------------

A performance release: no API, wire format or configuration change. 1.0.1 and 1.0.2 peers work together (the ECS wire
version stays 4).

**ECS replication**

* A server pass allocates less when many clients see each other. Rebuilding an observer's visible set in the interest
  grid no longer frees and allocates one node per visible object, and a mutation body is added per client only when
  its encoding cannot be shared. With 250 players in one room, a pass made 136,301 heap allocations before and 10,051
  now, and took 30.4 ms before and 21.1 ms now (``Ecs_CrowdedRoom``, Windows/MSVC Release, no executor).

* Presenting remote entities costs less. Each value kept for interpolation is decoded once, when it is first presented,
  instead of every frame (numbers-only values, and values that name entities, are still decoded each time: the first
  are cheap, the second must look up what they name again). An entity at rest on a value is no longer set
  ``Interpolated<T>`` every frame: the value is set once, and again only when it changes, so OnSet observers of
  ``Interpolated<T>`` run once per change; ``ecs::Presentation`` is still set every frame. 300 remote entities with a
  40-string interpolated component cost a client 2.9 ms a frame at rest before, 0.03 ms now (``Ecs_ClientPresentRecords``).
  ``Interpolated<T>`` is replication's to write: a value the game writes into it on an entity at rest stays until the
  presented value changes (removing it has it set again on the next frame).

Version 1.0.1
-------------

**Upgrading from 1.0.0 is a coordinated rollout:** the ECS wire version goes from 3 to 4 (``ecs::SnapshotApplied``), so
1.0.0 and 1.0.1 peers refuse each other. Rebuild and deploy clients and servers together.

**ECS replication**

* Removing ``ecs::Server`` / ``ecs::Client`` stops replication at once instead of at the next ``ReceivePhase``, and
  replication lets go of the peer then: the peer may be destroyed before the world.
* ``ServerConfig::requireAdmission`` and the ``ecs::Admitted`` tag: nothing replicates to an authorized client until
  the game admits it, and removing the tag despawns everything on it. Broadcast messages and delegation skip clients
  not admitted.
* ``ecs::SnapshotApplied``: a client singleton tag added once the initial snapshot (every entity visible to the client at
  its first served pass) is spawned, whatever the spawn budget. The ECS wire version goes from 3 to 4.
* ``ecs::GetNetworkId(world, entity)`` and ``ecs::FindByNetworkId(world, id)`` work on both peers, so the network id can
  be the game's shared entity id (the server knows it from the moment the entity is ``Replicated``).
* ``ecs::IsVisibleTo``, ``ecs::VisibleEntities`` and ``ecs::VisibleClients``: what the server's last pass decided each
  client sees, every visibility rule considered.
* ``ecs::ViewerFilter``: a per-entity rule (only these connections, all but these) that replication evaluates for every
  client, later ones included, in place of ``HiddenFrom`` pairs kept by the game.
* ``ecs::SetOwner(world, entity, guid)`` and ``ecs::OwnerGuid``: ownership by guid before the connection's client
  entity exists, turned into ``OwnedBy`` by the next pass that finds it and dropped if the connection ends first.

**Threading and packaging**

* **ThreadPoolExecutor.** ``mafianet/thread_pool_executor.h`` is a ready-made ``ParallelExecutor`` for
  ``ecs::ServerConfig::executor``. A nested or concurrent ``ParallelFor()`` runs inline; an exception thrown by an
  iteration is rethrown once every iteration has returned. See :doc:`advanced/threading`.
* **Owning ToString members.** ``SystemAddress::ToString(writePort, portDelineator)``, ``RakNetGUID::ToString()`` and
  ``AddressOrGUID::ToString(writePort)`` return a ``std::string``, like ``MafiaNet::to_string()``. The buffer
  overloads stay.
* **libsodium from vcpkg without an alias.** The installed ``MafiaNetConfig.cmake`` falls back to vcpkg's
  ``unofficial-sodium`` package when ``Findsodium`` finds nothing (and the other way round for a build made with
  ``MAFIANET_USE_UNOFFICIAL_SODIUM``): a consumer no longer defines a ``sodium`` target for it. How each release
  archive links libsodium is documented in :doc:`getting-started/installation`.
* **ThreadSanitizer release archive.** Each release also attaches ``MafiaNet-<version>-linux-x86_64-tsan``: the static
  libraries built with ``-fsanitize=thread`` (GCC of Ubuntu 24.04), with ``ci/tsan.supp`` as
  ``share/MafiaNet/tsan.supp``, so a consumer's TSan CI need not rebuild MafiaNet.
* **Two worlds on two threads under ThreadSanitizer.** The fetched Flecs is built with ``FLECS_DISABLE_COUNTERS``:
  its process-wide allocation counters raced between a server and a client world in one process. ``ci/tsan.supp``
  covers ``flecs::_::type_impl<T>::init`` (a same-value write by design).
* **Threading documented.** :doc:`advanced/threading` says what may run concurrently with ``sharedPeer`` (the poller's
  ``Receive()`` beside ``world.progress()``: yes; starting or stopping the role: no, ``AttachPlugin`` /
  ``DetachPlugin`` are not synchronized with ``Receive()``) and that the player roster may be read from any thread.
  ``SharedPeerThreadLayout`` runs that layout under the tsan preset.

Version 1.0.0
-------------

MafiaNet 1.0 is the first stable release. Connections are encrypted by default, a default socket serves IPv4 and IPv6,
replication is ECS-first on Flecs, and the RakNet-era containers, allocators, strings and retired extensions are
gone. Changes are measured against 0.26.0; 0.27.0 was never tagged and is folded in here.

**Upgrading from 0.26.0 is a coordinated rollout.** The transport protocol version goes from 7 to 8, ECS replication has a
wire version and protocol hash of its own, and the public C++ API and ABI change throughout. Rebuild every native
consumer and deploy clients and servers together; older peers get ``ID_INCOMPATIBLE_PROTOCOL_VERSION``.

**Requirements**

* C++17, CMake 3.21 and libsodium 1.0.18 or later. Flecs v4.2 is a public dependency, fetched at configure time
  unless the parent project provides ``flecs::flecs_static`` / ``flecs::flecs``.
* libsodium can come from a ``sodium`` target that the parent project defines before ``add_subdirectory()``, or from
  vcpkg's ``unofficial-sodium`` package with ``-DMAFIANET_USE_UNOFFICIAL_SODIUM=ON``. The installed
  ``MafiaNetConfig.cmake`` looks for libsodium the way the build did. See :doc:`getting-started/building`.
* The installed package uses ``SameMajorVersion`` compatibility: ``find_package(MafiaNet 1.0)`` accepts any 1.x.
* On Windows, ``std::`` types now cross the DLL boundary: the application and ``MafiaNet.dll`` must use the same
  compiler toolset and CRT (``/MD`` or ``/MT``, Debug or Release).

**Encrypted connections**

* Every UDP connection is encrypted and authenticated with libsodium by default. The handshake follows
  GameNetworkingSockets: ``ID_OPEN_CONNECTION_REPLY_1`` carries a stateless challenge that the server checks before
  it allocates anything, each side sends an ephemeral X25519 key, and from ``ID_CONNECTION_REQUEST`` on every
  datagram is sealed with a per-session key and checked against a replay window. A datagram that fails to open is
  dropped unparsed and counted in ``RakNetStatistics::droppedUnauthenticatedDatagrams``. See
  :doc:`basics/secure-connections` and :doc:`advanced/encryption-wire-format`.
* ``SetEncryptionMode()`` chooses ``Required`` (the default) or ``Plaintext`` before ``Startup()``; peers in different
  modes refuse each other without allocating (``ID_REMOTE_SYSTEM_REQUIRES_ENCRYPTION``, the new name of
  ``ID_REMOTE_SYSTEM_REQUIRES_PUBLIC_KEY``, which stays as a deprecated alias). ``ServerBuilder`` and
  ``ClientBuilder`` take ``encryption(EncryptionMode)``.
* A server can prove its identity: ``SetIdentityKey()`` / ``GetIdentityPublicKey()`` on the server, a pinned key on
  the client, and ``GetRemoteIdentityKey()`` while the connection is open.
* Removed: ``InitializeSecurity()``, ``DisableSecurity()``, the security exception list,
  ``GetClientPublicKeyFromSystemAddress()``, ``PublicKeyMode``, ``SECURITY_INITIALIZATION_FAILED``, libcat, OpenSSL
  (experimental crypto, TCP TLS, Rackspace) and the ``crypto/`` file encryption headers. ``Connect()`` returns
  ``INVALID_PARAMETER`` for a non-null ``PublicKey``.
* When two peers connect to each other at once, the handshake started by the lower GUID wins on both sides, so both
  hold the same keys; a ``Connect()`` absorbed this way is still answered.

**IPv6**

* IPv6 is always compiled in; ``RAKNET_SUPPORT_IPV6`` is gone (``defines.h`` refuses ``=0``).
* ``SocketDescriptor::socketFamily`` defaults to ``AF_UNSPEC``: one dual-stack socket on which IPv4 peers appear as
  plain ``AF_INET`` addresses. Set ``AF_INET`` for the old IPv4-only socket, or ``requireDualStack`` to fail
  ``Startup()`` instead of falling back. A dual-stack socket binds only a port that is free for IPv4 too; on macOS an
  OS-assigned port could otherwise collide with an ``AF_INET`` socket. See :doc:`advanced/ipv6-support`.
* ``Connect()`` on a dual-stack peer races the host's IPv6 and IPv4 addresses (Happy Eyeballs, RFC 8305).
* ``SystemAddress`` has a portable 19-byte IPv6 encoding and IPv4-mapped literals are canonicalized to
  ``AF_INET``. ABI change: ``sizeof(SystemAddress)`` changed.

**ECS replication**

* Replication is ECS-first: the game's ``flecs::world`` is the replicated state (``mafianet/ecs.h``, modelled on
  bevy_replicon and lightyear). The library is the ``ecs::Replication`` module and a protocol is a module both peers
  import. Rules are traits on component entities (``Replicate``, ``Predict``, ``Interpolate``, ``Validate``,
  ``Input``, ``Message``, ``Codec``); values travel through Flecs reflection as bit-packed lanes
  (``Quantize``, ``SmallestThree``, ``Extrapolate``, ``Token``, ``ecs::ReflectVector<T>``), delta-encoded against
  what each client acknowledged. Ownership and visibility are relationships (``OwnedBy``, ``VisibleTo``,
  ``HiddenFrom``, ``RelevantWith``); the role is the ``ecs::Server`` / ``ecs::Client`` singleton; received messages
  are Flecs events; the simulation is ``ecs::SimulatePhase``, which rollbacks replay. One message id,
  ``ID_ECS_REPLICATION``, carries it all. See :doc:`guide/replication` and ``Samples/EcsReplication``.
* Interest management on an ``InterestGrid`` (``Spatial``, ``InterestScope``, ``InterestObserver`` with an optional
  camera focus, ``AlwaysRelevant``, ``RetainOnClients``), component audiences (``Audience::Owner``,
  ``ecs::VisibleAmong``) and replicated hierarchies (``ChildOf``; a child is visible exactly when its parent is).
* Authority: ``Writer::Owner`` components written by the owner are validated and relayed with their origin time,
  ``CorrectOwner`` resynchronises an owner, ``DespawnWithOwner`` ties an entity to its client, and
  ``ecs::Delegated`` lets the server elect the nearest client to simulate an entity (``ElectSimulator``,
  ``SimulationCapacity``), handing it on when that client goes silent.
* Time, inputs and prediction: a client ``Timeline`` steered by the server, inputs on entities
  (``ClientConfig::inputDelayTicks``), ``Predicted`` entities that roll back and replay ``SimulatePhase``,
  ``ecs::PredictLocal`` state restored by rollbacks, predicted spawns (``PreSpawned``) and despawns
  (``PredictedDespawn``), smoothed mispredictions (``ClientConfig::correctionTicks``) and lag compensation
  (``LagCompensate``, ``ecs::Rewind<T>``).
* Presentation: an interpolation clock of its own, per-entity delays, ``Interpolate::Smooth()`` and
  ``ExtrapolateFor()``, blends across owner changes, frame interpolation (``ecs::PresentFrame``) and
  ``ecs::Presentation`` on every presented entity.
* Bandwidth: per-client byte and spawn budgets with accumulated priority, distance rate bands, proximity tiers ranked
  by distance, ownership, priority and facing, ``SendInterval``, opt-in entropy coding and ``ComponentTraffic``
  profiling. ``Ecs_GameServer`` (300 players who all see each other) goes from 15.2 KB per client per tick with plain
  floats to 1.2 KB with quantization, deltas, extrapolation, rate bands and compression.
* Scale: a server's pass, the recording of changed values and the interest grid's rebuilds run on a
  ``ParallelExecutor`` (``ServerConfig::executor``). ``Ecs_CityServer`` (5,000 players on an 8 km map, 8 threads)
  takes 13 ms a pass and 47 kbit/s per player at 30 Hz when they are spread out.
* Beside ``MafiaNet::Server`` / ``Client``: ``ServerConfig::sharedPeer`` / ``ClientConfig::sharedPeer`` take
  replication's packets through a peer plugin as the session layer polls. A client's ``ConnectedClient`` entity
  outlives ``PlayerLeft`` and ``ClientDisconnected`` under any ``PollBudget``, and ``ecs::FindClient(world, guid)``
  finds it in constant time.
* ``ServerConfig::messageRateLimit`` (an ``InboundRateLimit``) and ``ecs::ClientMessageLimit`` bound the
  ``ClientToServer`` messages a server accepts from each client, counted in ``ReplicationStats::messagesRateLimited``
  and ``messageFloods``.
* Removed: ``ReplicaManager3``, ``Connection_RM3``, ``NetworkIDManager``, ``NetworkIDObject``, ``VirtualWorldReplica3``
  and the replica enums, with no shim. Port replicas to components; :doc:`guide/replication` shows the model.

**Player sessions**

* ``MafiaNet::Server`` (``mafianet/server.h``) is a listening game server: it owns the peer, asks the application to
  accept or reject each session (``ConnectionRequested``), admits players with server-local ids and a roster
  (``accept_player()``, ``PlayerJoined``, ``PlayerLeft`` with a ``LeaveReason``) and dispatches typed messages. See
  :doc:`guide/player-server`.
* ``MafiaNet::Client`` (``mafianet/client.h``) connects with a session payload and an optional identity pin, and its
  ``poll()`` reports queue status, the session response, a typed ``ConnectionFailure`` and the end of the session.
  Rejections and graceful closes carry an application reason code on both ends. See
  :doc:`guide/player-session-protocol`.
* ``Server::poll(PollBudget)`` bounds a poll to ``maxPackets`` and ``maxPacketsPerConnection`` application packets.
  The rest wait, in order, for later polls; ``last_poll()`` and ``backlog()`` report them.
* ``SetInboundRateLimit()`` bounds the application messages a peer accepts from each connection: a token bucket and a
  flood threshold that drops the rest of the second or disconnects with a reason (``DisconnectCause::InboundFlood``,
  ``LeaveReason::InboundFlood``). Dropped messages are counted in ``RakNetStatistics::rateLimitedMessages`` and
  ``inboundFloods``. ``CloseConnectionForFlood()`` closes a connection the same way.
* ``AcceptSession()`` returns a ``SessionAcceptResult`` and takes a ``ConnectionSlot``.

**Built-in RPC**

* RPC is a service every peer owns: ``peer->GetRPC()`` and ``mafianet/remote_procedure_call.h`` for named calls,
  slots and signals; message filters run before RPC handlers. ``RPC4Plugin`` is gone (remove it from
  ``MAFIANET_DISABLED_FEATURES``), and so is RPC3 with its Boost dependency. See :doc:`guide/rpc`.

**Connections and delivery**

* Application messages that overtake the session reply are held and delivered right after
  ``ID_CONNECTION_REQUEST_ACCEPTED``, instead of being dropped after the reliability layer had acknowledged them.
  What is held is bounded; a remote that exceeds it fails the attempt.
* Session handshake edge cases: an oversized ``ID_SESSION_CONFIG`` fails the attempt with
  ``ID_CONNECTION_ATTEMPT_FAILED`` instead of closing silently, and ``ID_CONNECTION_REQUEST_ACCEPTED`` is taken only on
  a connection this peer initiated.
* ``CancelConnectionAttempt()`` also cancels an attempt that already reached the server, which then reports
  ``ID_SESSION_CONFIG_ABANDONED`` (or ``ID_DISCONNECTION_NOTIFICATION`` if it had accepted it). Cancelled requests are
  flagged and freed by the network thread only.
* A connection that is closing gives its slot to a new connection that needs it, so a server sized to its capacity
  no longer refuses newcomers while kicked players finish disconnecting. See :doc:`guide/admission-queue`.
* ``WaitForPackets(timeoutMs)`` blocks until a packet is waiting for ``Receive()``, the timeout passes or the peer
  shuts down.
* ``GetMaxUnfragmentedPayload()`` reports a peer's single-datagram payload ceiling and ``SendDatagram()`` refuses a
  message that would be fragmented.
* ``GetSystemList()`` returns a consistent snapshot of the connected peers.
* ``NotifyOnDeallocate(packet, plugin)`` has ``PluginInterface2::OnPacketDeallocated()`` called when the application
  gives a packet back.
* ``ApplyNetworkSimulator()`` (loss, latency and jitter) works in every build configuration, not only Debug.

**Reliability and congestion control**

* The MTU steps down only on a real black hole: twelve failed transmissions in a row of datagrams that would shrink,
  with no datagram that large acknowledged meanwhile. Lossy links no longer step down routinely
  (``RakNetStatistics::mtuStepDowns`` counts it), and a step-down retires the old copy's message numbers, so an
  ordered channel can no longer stall or deliver a re-split message twice.
* Bandwidth caps pace traffic across updates instead of stalling, the congestion window grows additively per
  acknowledged flight, each acknowledged datagram is credited once, the window halves on sustained loss while ACKs
  advance, and the timeout window recovers from newly acknowledged bytes. In the five-seed simulated benchmark of
  #167 (four 60 Hz snapshot streams, 100 ms RTT, a 300 ms outage), the worst reliable ordered p99 fell from 1,909 ms
  to 574 ms.
* NAKs are deferred on paths that have shown reordering, so reordered datagrams are no longer resent needlessly.
* A peer's network thread sends all its connections' datagrams through one batch per update cycle; on Linux that is
  one ``sendmmsg`` per up to 64 datagrams. In the ``RakPeer_NetworkThreadCpu`` benchmark (400 connections) the
  server makes 384 send system calls per second instead of 20,667. The ban check no longer formats each sender's
  address.

**Standard C++ throughout**

* The ``DataStructures`` containers are gone: the library uses ``std::vector``, ``std::deque``, ``std::map``,
  ``std::set`` and ``std::unordered_map``, and list-returning APIs fill a ``std::vector<T>&``. ``RangeList``,
  ``Table`` and ``HuffmanEncodingTree`` remain in ``MafiaNet``; new helpers are ``SwapRemove``, ``InstancePtr``,
  ``LockedQueue`` and ``ObjectPool``. See :doc:`advanced/migrating-to-std-containers`.
* The custom allocator layer is gone (``memory_override.h``, ``SetMalloc``, ``rakMalloc``, ``OP_NEW``, dlmalloc,
  ``alloca``, ``_FILE_AND_LINE_``). Replace the global ``operator new`` / ``delete`` to control allocation.
  ``RakNetSmartPtr`` is ``std::shared_ptr``; owned buffers come back as ``std::unique_ptr<unsigned char[]>``.
* ``RakString`` and ``RakWString`` are replaced by ``std::string`` (UTF-8). BitStream strings carry a 32-bit byte count,
  keep embedded NULs and are limited to 16 MiB. See :doc:`basics/creating-packets`.
* ``MafiaNet::to_string(value)`` replaces the pointer-returning ``SystemAddress::ToString`` / ``AddressOrGUID::ToString``
  overloads and ``ToString_Old``. ``FormatText()`` replaces ``FormatString`` / ``FormatStringTS``. ``PacketLogger::FormatLine``
  takes the destination capacity. ``StringTable`` owns its strings (``AddString(text)``) and enforces its wire
  capacity. ``LocklessUint32_t`` is ``std::atomic<uint32_t>``. ``EpochTimeToString``, ``CSHA1`` / ``dr_sha1.h`` and
  ``find_first.h`` are removed. Sleeps, events and directory searches use the standard library; Base64 uses libsodium.

**Removed extensions and platforms**

* Removed: Lobby2, Rooms and the Steam lobby adapter; CloudClient and CloudServer; ``TwoWayAuthentication``;
  ``TeamManager`` and ``TeamBalancer``; RPC3; the SQLite, MySQL and PostgreSQL extensions; Autopatcher; the Scaleform
  samples. Remove their names from ``MAFIANET_DISABLED_FEATURES``. Their wire ids are gone: application message ids
  start at ``ID_USER_PACKET_ENUM`` (90).
* Dead platforms (Xbox 360, PS3, PS4, Vita, Native Client) and their preprocessor branches are removed.
  MafiaNet targets Linux, macOS and Windows.

**Other changes**

* ``RakVoice::SetEncoderComplexity()`` sets the Opus encoder complexity, 0 to 10. See :doc:`plugins/rakvoice`.
* File writes report failures and create parent directories safely; user packet ids are logged consistently.

**Security and robustness fixes**

* UDPProxyServer accepted forwarding requests from any connected system; it now accepts them only from a coordinator
  it logged in to.
* Peer-supplied names were used as printf format strings in RPC and MessageFilter lookups and in
  ``Table::Cell::ToString``; they are now used verbatim.
* Peer input is checked instead of trusted or asserted on: a Huffman decoder out-of-bounds write, ``DataCompressor``
  sizes, ``TableSerializer`` and ``StringTable`` input, UDPProxyCoordinator ping lists, NatPunchthroughServer
  self-punches, ConnectionGraph2 truncated lists, Router2 ping overflow, a truncated
  ``ID_CONNECTION_REQUEST_ACCEPTED``, and an ``ID_NEW_INCOMING_CONNECTION`` repeated on an established connection
  (a leak per message). The fuzz harnesses cover the transport, the session handshake, ``TableSerializer`` and the ECS
  wire.
* Leaks, use-after-frees and data races fixed in RakPeer (a command-drain livelock, ``connectMode`` and the request
  queue), ``ThreadPool``, ``FileListTransfer``, ``PacketizedTCP``, ``StatisticsHistory``, ``Table``,
  ``StringCompressor``, FullyConnectedMesh2 and ConnectionGraph2. ``PacketizedTCP`` disconnects a peer whose length
  prefix exceeds ``SetMaxMessageLength()`` (64 MiB by default).
* ``ReliabilityLayer`` no longer reports ``ID_DOWNLOAD_PROGRESS`` nobody asked for.
* A replication client no longer builds a ``ChildOf`` cycle (which made Flecs recurse until the stack overflowed)
  when a server swaps a parent and its child in one pass, or sends a cyclic hierarchy.
* A ``Connect()`` absorbed by the cross-connection tie-break is answered with ``ID_CONNECTION_ATTEMPT_FAILED`` when the
  winning connection's session handshake times out, instead of never.

Version 0.26.0
--------------

**RakPeer**

* **``WaitForPackets(timeoutMs)``** blocks until a packet is waiting for ``Receive()``, the timeout passes or the peer shuts down, so a receive thread can sleep instead of polling. It can return true during shutdown: a receive loop exits on ``IsActive()``. Plugin ``Update()`` still runs only inside ``Receive()``, so wait with a short timeout.

**ReplicaManager3**

* **Receive on one thread while the pass runs on another.** ``Update()`` may run on one thread while ``Receive()`` (so ``OnReceive``, ``OnNewConnection`` and ``OnClosedConnection``) runs on another. Each connection has a lock of its own: inbound state for a connection waits only while that connection is being served or its lists edited, never for the whole pass. A replica-set lock keeps replicas and the ``NetworkIDManager`` table safe from the receive thread. Construction and destruction messages, and connecting and disconnecting, still wait for a running pass. The lock order is documented on ``Update()``.
* **``ReplicaManager3::WorldGuard``** holds the world for a scope, for an owner that walks connections after its pass.
* **``StateDelivery``** lets a subclass deliver state from a message format of its own under the rules ``OnSerialize`` follows.
* ``GetConnectionsThatHaveReplicaConstructed()``, ``HasReplicaConstructed()`` and ``GetConstructedReplicas()`` no longer take the world and may be called from ``Deserialize()`` during a pass.
* **Behaviour change**: ``Dereference()`` also takes a replica that left its last world out of the ``NetworkIDManager``; ``Reference()`` tracks it again under the same id. State for a replica this manager does not reference is dropped.
* **With two threads**, ``Deserialize()`` and the download callbacks run under the sender's connection lock and must not call what takes the world (listed in the header), and a replica must be dereferenced before it is deleted.

**DataStructures**

* ``List``'s copy constructor initialises its array pointer when copying an empty list.

**Breaking (ABI)**: ``RakPeerInterface`` gains a pure virtual and ``ReplicaManager3`` and ``Connection_RM3`` gain members; consumers must rebuild. **Wire-compatible**: no message changes.

Version 0.25.1
--------------

**RakPeer**

* **Fix: a remote's library message ids are only delivered where a conforming peer sends them.** Messages the library generates locally are told apart from a remote's by their first byte, while readers take the id behind an ``ID_TIMESTAMP`` prefix as the message. Behind a timestamp, a connected peer's message now reaches the plugins and the application only if it carries an application id (``ID_USER_PACKET_ENUM`` and up), a ReplicaManager3 id or ``ID_NAT_CONNECT_AT_TIME``. A timestamp with nothing behind it and a bare ``ID_SESSION_CONFIG_ABANDONED`` from a remote are dropped.
* **Behaviour change**: an application that sent any other library id behind a timestamp no longer receives it.

**Wire-compatible**: no message changes.

Version 0.25.0
--------------

**ReplicaManager3**

* **Broadcasts are serialized once per pass.** A replica whose ``Replica3::BroadcastsIdentically()`` returns true is serialized once per serialize pass, with no destination connection, and handed to a connection only when it has something to send, instead of being passed to every connection's ``SendSerialize()`` every pass. Construction is unchanged. Off by default.
* **Connections can be served in parallel.** With an ``RM3SerializeExecutor`` set through ``SetSerializeExecutor()``, those replicas are serialized first on the calling thread and connections are then served their share of the pass across the executor; everything else is served on the calling thread as before. The executor contract lists what callbacks on its threads may not do.
* ``Connection_RM3::SendSerialize()`` copies a channel from its bytes and leaves the source bitstream untouched.
* **Fix: a list-mode connection no longer leaks a record each time a replica streams out of it.** ``QueryReplicaList``'s destroy list took the ``LastSerializationResult`` off the connection's lists without deleting it.
* **Fix: a connection's own serialization list is read from its records.** Entries were resolved through ``replica->lsr``, which every connection overwrote and which could name another connection's freed record. ``Replica3::lsr`` is no longer maintained.
* **Fix: game callbacks can change the world mid-pass.** Dereferencing a replica or popping a connection from ``QuerySerialization()``, ``Serialize()`` or ``QuerySerializationList()`` no longer leaves the pass using freed records or connections, or skipping the next replica or connection; ``GetMembershipGeneration()`` tracks those changes. ``Update()`` called from inside the pass returns at once instead of starting a second pass, which locked the world mutex twice on POSIX.
* **Breaking (ABI)**: ``Replica3``, ``Connection_RM3``, ``LastSerializationResult`` and ``ReplicaManager3`` gain members.

**TCPInterface**

* **Fix: the TLS client builds with ``OPEN_SSL_CLIENT_SUPPORT=1``** against OpenSSL 1.1+: ``TLS_client_method()`` returns a ``const SSL_METHOD *``.

**Wire-compatible**: no message changes.

Version 0.24.0
--------------

**RakVoice**

* **Relay hosts forward voice on the network thread.** ``SetRelayHost()`` now takes the function that relays each ``ID_RAKVOICE_RELAY_DATA`` packet, called on RakPeer's update thread before the packet is queued for ``Receive()``, so a stalled server tick no longer breaks voice up. Passing ``nullptr`` stops being a relay host.
* **The codec can run on the network thread.** ``SetNetworkThreadCodec(true)`` moves encoding, sending, decoding and the reorder timers onto RakPeer's update thread behind one codec lock, so a stalled client keeps sending its own voice and decoding everyone else's, and every public ``RakVoice`` method can be called from any thread. ``SetSpeakerFrameHandler()`` hands each decoded frame straight out instead of buffering it for ``ReceiveFrameFrom()``. Both are off by default.
* **Fix: ``Deinit()`` with offline loopback on no longer frees the loopback channel twice.** Its close was delivered back to the plugin inside ``CloseAllChannels()``, which then indexed past the shrunken channel list.
* **Breaking**: ``SetRelayHost(bool)`` is replaced by ``SetRelayHost(std::function<void(Packet *)>)``.

**PluginInterface2**

* ``OnReceiveNetworkThread()`` sees each message from a connected system on the update thread before it is queued, and ``UpdateNetworkThread()`` is ticked once per update cycle before the send queue is drained. Both are opt-in.

**RakPeer**

* **Fix: constructing a peer on Windows no longer takes ~125 ms.** GUID generation slept eight timer ticks for jitter the OS entropy source already made redundant.

**Tooling**

* One ``.clang-format`` style for the whole tree, pinned to clang-format 18.1.8 and checked in CI.
* **Wire-compatible**: no message changes.

Version 0.23.1
--------------

**VariableDeltaSerializer**

* **Fix: a variable whose serialized size changes no longer clears the next variable's dirty flag.** ``VariableListDeltaTracker::WriteVar`` advanced its index before clearing the flag, so the resized variable was resent on the next pass for nothing, the following one lost a resend requested through ``FlagDirtyFromBitArray`` or a lost-send receipt, and resizing the last variable wrote one past the end of the list.
* **Wire-compatible**: no message changes.

Version 0.23.0
--------------

**RakPeer / FileListTransfer**

* **Fix: a shutdown from inside receive dispatch no longer frees what its callers still use.** ``Shutdown()`` called from a plugin callback, a ``FileListTransfer`` download callback, or code handling a packet ``Receive`` returned cleared the packet pool under the packet being dispatched, and ``FileListTransfer::Clear()`` deleted the receiver whose callback was running, which was then dereferenced and deleted again (an access violation or a ``0xC0000374`` double free). The pool is now kept while any packet is out, ``Receive`` stops a packet whose callbacks shut the peer down, and every ``FileListTransfer`` path re-checks its receiver after each callback, which also covers ``RemoveReceiver`` and ``CancelReceive`` from a callback.

**PacketLogger**

* **Fix: message names are no longer shifted by one.** The name table was missing ``ID_RAKVOICE_RELAY_DATA``, so every id from 48 to 132 printed the next id's name.

**FileList / DirectoryDeltaTransfer**

* **Fix: directory walks never terminated on Linux.** ``FileList::AddFilesFromDirectory`` (and so every ``DirectoryDeltaTransfer`` download) looped forever on Linux, allocating until the process was killed. The ``_findnext`` emulation copied each entry name with a count equal to the destination size; the ``strncpy_s`` shim then read one byte past the end of ``dirent::d_name`` to decide whether the copy fit, saw garbage, returned ``ERANGE`` and an empty name. The empty name defeated the ``"."``/``".."`` filter and the walk recursed into ``dir//`` without end. macOS happened to read a zero byte there and never showed it. ``_findnext`` now copies with ``_TRUNCATE``, and the shim reads at most ``count`` bytes of the source and rejects a copy that would not fit, as MSVC does, instead of writing its terminator one byte past the destination. Unit tests cover the shim's bounds and the walk's termination.

**Build**

* **CI runs only where it is useful.** Build & Test runs on pull requests (and on demand); pushes to master no longer rebuild or retest, since master only changes through a PR that already passed. A release tag triggers the release packaging workflow and the documentation deploy, neither of which runs tests. A new push to a PR cancels that PR's run still in flight.

* **New CMake options: ``MAFIANET_DISABLED_FEATURES`` and ``MAFIANET_MINIMAL``.** The ``_RAKNET_SUPPORT_<Name>`` plugin flags from ``native_feature_includes.h`` can now be set from CMake (``-DMAFIANET_DISABLED_FEATURES="ReplicaManager3;RPC4Plugin"`` or ``-DMAFIANET_MINIMAL=ON`` for the core transport alone). The definitions are ``PUBLIC`` on the library targets so consumers see the same configuration. Unknown names are a configure error. A ``linux-minimal`` CI job builds the ``MAFIANET_MINIMAL`` configuration. See :doc:`/getting-started/building`.

**File names are snake_case.** Every header and source under ``Source/`` is now lowercase ``snake_case`` (``BitStream.h`` → ``bit_stream.h``, ``ReliabilityLayer.h`` → ``reliability_layer.h``, ``peerinterface.h`` → ``peer_interface.h``, ``DS_List.h`` → ``ds_list.h``, ``HTTPConnection2.h`` → ``http_connection2.h``), and the RakNet prefix is gone from file names (``RakVoice.h`` → ``voice.h``, ``RakPeer.cpp`` → ``peer.cpp``, ``CCRakNetUDT.h`` → ``cc_udt.h``). Class names are unchanged. The umbrella header stays ``mafianet/mafianet.h`` and the ``crypto/`` headers were already lowercase. Since almost every rename differs from the old name only by case, no forwarding headers are possible: on Windows and macOS the old spellings still resolve, on Linux every ``#include "mafianet/..."`` must be updated (a case-insensitive search-and-replace over the names above). Library headers now include each other only as ``"mafianet/<name>.h"``; a CI check rejects bare quoted includes inside ``include/mafianet/`` so that ``string.h``, ``time.h`` and ``assert.h`` can never shadow the C headers.

**Extras library.** ``EmailSender``, ``HTTPConnection``, ``HTTPConnection2``, ``TelnetTransport``, ``RakNetTransport2``, ``ConsoleServer``, ``CommandParserInterface``, ``RakNetCommandParser``, ``LogCommandParser`` and ``PacketConsoleLogger`` moved out of the core library into ``MafiaNetExtras`` (``MafiaNet::MafiaNetExtras``), built with ``MAFIANET_BUILD_EXTRAS=ON`` (forced on by ``MAFIANET_BUILD_SAMPLES``). Headers and include paths are unchanged; code using these classes must link the extras target. See :doc:`/getting-started/building`.

**Deprecated containers.** ``ds_binary_search_tree.h``, ``ds_queue_linked_list.h``, ``ds_huffman_encoding_tree_factory.h``, ``ds_ordered_channel_heap.h`` and ``ds_byte_pool.h`` have no consumer in the library. They now emit a ``#pragma message`` on inclusion and will be removed in the next minor release; copy them into your project if you depend on them.

**Removed: dead platform code.** Xbox 360, PlayStation 3, PlayStation 4, PlayStation Vita and Google Native Client could not be targeted for years; their remaining headers were already empty. Removed in this release:

* ``XBox360Includes.h``, ``PS3Includes.h``, ``PS4Includes.h``, ``VitaIncludes.h`` and the matching empty source files, plus ``Samples/nacl_sdk``.
* ``socket.h`` / ``RakNetSocket.cpp``, the pre-``RakNetSocket2`` socket class, which had no remaining consumers and survived only as commented-out console code.
* Every ``__native_client__``, ``_PS3`` / ``__PS3__`` / ``SN_TARGET_PS3``, ``_PS4`` and ``SN_TARGET_PSP2`` preprocessor branch.
* ``SocketDescriptor::remotePortRakNetWasStartedOn_PS3_PSP2`` and ``SocketDescriptor::chromeInstance``, and ``RNS2_BerkleyBindParameters::remotePortRakNetWasStartedOn_PS3_PS4_PSP2``. These were only read by the removed console and Native Client paths. Code that initialised them must drop those lines; ``SocketDescriptor`` is now smaller, so code built against 0.22 must be rebuilt.
* The ``RNS2_Windows_Linux_360`` mix-in is now ``RNS2_Windows_Linux`` and its send function ``Send_Windows_Linux``; both are internal to the socket layer.

The ``ID_XBOX_360_*`` and ``ID_XBOX_LOBBY`` message identifiers are kept as reserved values so the wire values that follow them do not shift.

**Wire-compatible.** No message changes.

Version 0.22.1
--------------

**DirectoryDeltaTransfer**

* **Fix: files added with ``AddFile()`` are compared by hash.** ``AddFile`` stored each upload's whole contents while a downloader sends the hash of each file it already has, so the comparison never matched and every download re-sent every file added that way. The server also held every such upload in memory, and refused any file over 536MB. ``AddFile`` now records the hash and length, as ``AddUploadsFromSubdirectory`` does; call ``ClearUploads()`` and add a file again after it changes.

* **Fix: streamed downloads are written as they arrive.** A file pushed through an ``IncrementalReadInterface`` was buffered whole by the downloader and written when its last chunk arrived. Each chunk is now written at its offset as it arrives, so a download costs one chunk of memory however large its files are. A file sent in one piece is written when it completes, as before.

* **Wire-compatible.** No message changes.

Version 0.22.0
--------------

**FileListTransfer**

* **New API: ``SetReferencePushWindow(chunksInFlight)``.** A transfer read through an ``IncrementalReadInterface`` sent one chunk, then waited for the recipient's ``ID_FILE_LIST_REFERENCE_PUSH_ACK`` before the next, so it moved one chunk per round trip whatever the link could carry. With a window of N, ``Send()`` primes N chunks and every acknowledgement sends one more, lifting the ceiling to N chunks per round trip. The chunks still go out in order on the transfer's ordering channel, so recipients need no change. Each in-flight chunk is buffered by the sender. The window is treated as 1 once ``StartIncrementalReadThreads()`` has run, since worker threads could then send one transfer's chunks out of order. The default, 1, keeps the previous behaviour exactly.

* **Wire-compatible.** No message changes; a windowed sender works with any recipient. ``FileListTransfer`` gains a member, so code built against 0.21 must be rebuilt.

Version 0.21.1
--------------

**RakVoice**

* **Fix: nothing is sent while a talker is silent.** With VAD on, Opus's DTX stops coding a silent talker, but every 400ms it still codes one full frame to refresh the far end's comfort noise. Only the 1-2 byte DTX packets were dropped, so those refresh frames went out; the receiver has no comfort-noise generation and cannot tell DTX from the talker stopping, so each arrived alone and played as an isolated burst of noise in the middle of the silence. A frame coded while the encoder reports ``OPUS_GET_IN_DTX`` is now dropped too. The decision lives in the new protected ``EncodeFrame()``.

* **Wire-compatible.** Fewer frames are sent; their format is unchanged.

Version 0.21.0
--------------

**RakPeer: session handshake for admission control**

* **New API: ``SetMaximumPendingSessions(total, perAddress)``.** A peer in the session handshake used to count against ``SetMaximumIncomingConnections()``, so peers that stalled it -- or an interactive server still deciding on them -- took the slots meant for players. With a pool, every remote-initiated peer that is not yet ``CONNECTED``, from its first open-connection request on, counts against ``total`` instead, and at most ``perAddress`` of them may come from one IP. The incoming limit then bounds ``CONNECTED`` peers only: a handshake may start on a full server, so an interactive server can queue, and an ``AcceptSession()`` that would exceed the limit refuses the peer instead. ``Startup()``'s ``maxConnections`` must leave room for both. ``total`` 0, the default, keeps the previous accounting exactly.

* **New API: ``SetSessionTimeout()``.** Bounds how long a session handshake waits for its answer, on either end, instead of the connection timeout. 0, the default, keeps using the connection timeout.

* **New API: ``SendSessionStatus()`` and ``ID_SESSION_CONFIG_STATUS``.** An interactive server can tell a peer awaiting its decision what is happening ("checking the whitelist", a queue position). The client receives it before any connection is reported, and it restarts the session timeout on both ends. A client cannot push one at a server.

* **New: ``ID_SESSION_CONFIG_ABANDONED``.** An interactive server is told when a request it was holding goes away unanswered -- the client left, the transport dropped, or the session timeout passed -- so it can drop the decision it was working on. Sent once, never for a request the application answered.

* **New header: ``session_admission.h``.** The slot accounting as pure functions, unit tested directly.

* **New guide: Admission and Queues.** How the pool, the session timeout, status and abandonment fit together, with a complete queue.

* **Wire-compatible.** ``RAKNET_PROTOCOL_VERSION`` stays at 7; both message ids take reserved slots (``ID_RESERVED_6`` and ``ID_RESERVED_7``), so every other id keeps its value. ``RakPeerInterface`` gains virtual functions, so code built against 0.20 must be rebuilt.

Version 0.20.0
--------------

**ReplicaManager3**

* **Fix: no message for a channel group with nothing to send.** ``Connection_RM3::SendSerialize`` split the channels into messages wherever neighbouring channels had different send parameters, and sent every message it opened. A state-only change on a replica with an unreliable pose channel and a reliable state channel also sent an empty unreliable message for the pose channel. Channels are now grouped by their send parameters wherever they sit, and a group is sent only when one of its channels is selected and carries data. Channels that share parameters without being adjacent now share one message.

* **Fix: world 255 has a slot.** ``worldsArray`` held 255 entries for a ``uint8_t`` ``WorldId``, and ``OnReceive`` indexes it with the world id read off the wire before checking it, so a packet naming world 255 read past the array.

* **Fix: ``GetWorldCount()`` and ``GetWorldIdAtIndex()`` are defined.** Both were declared in the public header and never implemented, so any caller failed to link.

**TwoWayAuthentication**

* **New API: ``SetTimeout()`` / ``GetTimeout()``.** One value bounds both how long a ``Challenge()`` waits for its answer and how long a nonce handed to another system stays redeemable, so the two ends of a handshake cannot disagree. The default, ``TWO_WAY_AUTHENTICATION_DEFAULT_TIMEOUT_MS``, is five seconds; challenges used to time out after three to six. Expiry is now exact rather than checked every three seconds.

* **Fix: every expired nonce is removed at once.** ``NonceGenerator::Update`` removed at most one per call, so a busy peer kept expired nonces long past their lifetime. It now takes the lifetime as an argument.

**StatisticsHistoryPlugin**

* **New API: ``SetSampleInterval()``.** RakPeer updates every plugin on each ``Receive()``, so a busy receive loop sampled every connection once per packet. The interval sets a minimum time between samples; the default, 0, samples on every update as before.

**Documentation**

* The TwoWayAuthentication page listed setters that do not exist; the statistics guide attached ``StatisticsHistory``, which is not a plugin. Both are corrected.

* **Non-breaking on the wire.** ``RAKNET_PROTOCOL_VERSION`` stays at 7, no message ids move, and ReplicaManager3 serialize messages keep their layout. ``NonceGenerator::Update`` gains a parameter and ``ReplicaManager3``'s layout changes, so code built against 0.19 must be rebuilt.

Version 0.19.0
--------------

**RakVoice**

* **Relayed frames are put back in order before they are decoded.** ``DecodeIntoChannel`` decoded each frame on arrival and concealed any sequence gap right then. On an unordered link every reordering became a concealed frame followed by the real one discarded as late, and a loss after a stall was concealed only once the next frame landed -- after the silence the stall had already cost, so the listener heard a cut followed by the decaying echo of the word before it. A frame behind a gap is now held for up to ``RAKVOICE_REORDER_WAIT_MS`` (40ms) for the missing one, or until ``RAKVOICE_REORDER_MAX_HELD`` later frames have arrived. ``Update()`` settles gaps whose wait has run out.

* **Gaps are filled in place.** A gap that stays open is filled so everything after it keeps its timing. The frame right before the held one is rebuilt from that frame's in-band FEC; any before it are extrapolated while that can still land in time (``RAKVOICE_CONCEAL_WINDOW_MS``, 250ms since the last decoded frame), and silence after, with the decoder reset rather than left to extrapolate from a word the listener may have heard cut off. At most ``RAKVOICE_MAX_CONCEALED_FRAMES`` are filled; the rest of a longer gap is skipped.

* **In-band FEC is on.** The encoder now sets ``OPUS_SET_INBAND_FEC(1)`` and plans for ``RAKVOICE_FEC_LOSS_PERCENT`` (10%) loss, so each frame carries a low-bitrate copy of the one before it. Packets stay standard Opus: an older receiver decodes them as before and ignores the extra data.

* **Fix: a speaker's receive sequence is seeded from the first frame heard.** It started at zero, so every frame of a sender whose counter had passed 32767 -- about eleven minutes of talking -- read as late and was dropped until the counter wrapped. That happened whenever a decoder was re-created: after the 30s relay reap, or after eviction under ``SetMaxDecodedSpeakers``.

* ``VoiceChannel`` gains the receive-ordering state (``incomingSeeded``, ``lastEmit``, ``held``), about 20KB per channel.

**Peer**

* **Fix: two peers in one process no longer share a GUID on Linux and macOS.** Off Windows the GUID was ``gettimeofday()`` in microseconds and nothing else, so two peers constructed within the same microsecond -- a server and a client created back to back -- got the same one. A peer then resolved the other's GUID to itself, and ``CloseConnection()`` silently did nothing. The GUID now also mixes in ``std::random_device`` and a per-process counter, and is never 0 or ``UNASSIGNED_RAKNET_GUID``.

* **Non-breaking.** ``RAKNET_PROTOCOL_VERSION`` stays at 7, no message ids move, and the relay wire format is unchanged.

Version 0.18.0
--------------

**RakVoice**

* **New API: ``RakVoice::SetOrderingChannels(frameChannel, controlChannel)``.** RakVoice sent every audio frame and every channel open/close control message on ordering channel 0, the channel most applications also use for their own sequenced stream. A voice frame that overtook one of the application's sequenced messages made the receiver discard that message as stale, and a lost control message held back every later sequenced message on the channel until it was retransmitted. Both channels default to 0, so existing callers keep the old behaviour. Values outside ``0..NUMBER_OF_ORDERED_STREAMS-1`` are rejected and the call returns ``false`` with both channels unchanged.

* The frame channel applies to the relay-mode ``UnreliableSequenced`` send from a client to its relay host. Frames the relay host forwards, and frames sent directly between peers, go out plain ``Unreliable`` and carry no ordering channel; the relay header's per-speaker sequence number orders them, so several speakers never compete for one sequenced stream.

**Documentation**

* The reliability guide now explains what an ordering channel protects against -- a lost ``ReliableOrdered`` message holds back every later sequenced message on its channel, and a sequenced stream discards by channel rather than by object -- gives the layout that follows, and tables where each plugin's channel is set. Examples that put a position stream on the same channel as reliable events are corrected, and the RakVoice, RPC4, ReplicaManager3, FileListTransfer and DirectoryDeltaTransfer pages each gain an ordering-channel section.

* **Non-breaking.** ``RAKNET_PROTOCOL_VERSION`` stays at 7, no message ids move, and ordering channels are a sender-side choice that any receiver decodes.

Version 0.17.0
--------------

**Reliability layer**

* **In-session path-MTU black-hole detection and recovery** -- the follow-up 0.16.0 deferred. The handshake still probes the path in one direction only, so a tunnel that drops large datagrams on the *return* path only (OpenVPN's default configuration does not fragment oversized UDP, and its drops are direction-asymmetric), or a path that shrinks mid-session, passed the probe and then hung the connection on the first split payload while the same too-large datagram was resent until timeout. The reliability layer now recognises the black-hole signature -- a reliable packet that has gone unacked through its resend budget *and* that would actually shrink if the MTU dropped a rung -- steps the connection's MTU one rung down the same ladder the handshake probes, and re-splits every queued message that no longer fits. Detection completes within a few retransmission timeouts, well inside the connection timeout.

* Packets that already fit the next rung down can never trigger a step-down, no matter how often they are resent: resending them at the same size after a step-down would change nothing on the wire, so their failures indicate loss, not size. Ordinary packet loss therefore never shrinks a healthy connection's MTU.

* Stuck split messages are rebuilt at full length from the shared data block their fragments reference and re-sent re-split under a fresh split id, with ordering and sequencing indices, exact bit length, and ack-receipt serials preserved -- the receiver's stalled partial reassembly is superseded in place and ordered channels resume exactly where they blocked. Oversized unsplit reliable messages are simply split; oversized unsplit unreliable messages are dropped, which is what the network was already doing to them.

* New API: ``ReliabilityLayer::GetCurrentMtuBytes()``, and ``RakPeerInterface::GetMTUSize()`` now reports the stepped-down value after a recovery instead of the stale handshake result.

* **Non-breaking.** ``RAKNET_PROTOCOL_VERSION`` stays at 7, no message ids move, and the split/reassembly wire format is unchanged -- the new per-fragment bookkeeping is sender-side only. A step-down is permanent for the life of the connection; the MTU never probes back up.

Version 0.16.0
--------------

**Peer**

* **Fixed: tunnelled clients could not connect, because the negotiated MTU black-holed their traffic.** The connection handshake probes the path in one direction only -- the connecting peer pads ``ID_OPEN_CONNECTION_REQUEST_1`` down the MTU ladder and the accepting peer echoes back whatever size arrived -- and the result is then frozen for the life of the connection and applied to *both* directions. Nothing re-probes, and nothing detects a path-MTU black hole afterwards, so a datagram too large for the return path is resent at the same size until the connection times out. Every handshake packet is small enough to survive that, so the failure landed on the first split payload instead: the peer connected and then hung or dropped. Which tunnelled peers it hit depended entirely on their exit node's encapsulation overhead, which is why it looked intermittent.

* ``MAXIMUM_MTU_SIZE`` 1492 -> **1400**, so the top rung clears WireGuard (1420) and typical IPSec/IKEv2 (1400) on a 1500-byte path without the peer having to discover anything. The ladder gains 1280 -- the IPv6 minimum MTU, and where WireGuard-derived tunnels commonly sit -- and 1024, so a peer that does step down gives up far less payload capacity than the old 1492 -> 1200 jump cost it. Lowering ``MAXIMUM_MTU_SIZE`` further is safe; raising it past ~1420 reintroduces the failure, and a unit test now fails if it is.

* **Security: an MTU reported by a remote peer is clamped to ``MAXIMUM_MTU_SIZE``.** It arrives in ``ID_OPEN_CONNECTION_REQUEST_2`` / ``ID_OPEN_CONNECTION_REPLY_2`` before any authentication and sizes every datagram the reliability layer builds into ``MAXIMUM_MTU_SIZE``-byte buffers, so a larger value wrote past the end of them. A peer built against a higher cap produces one; a hostile peer can name any ``uint16``. The only guard was a ``RakAssert``, compiled out of exactly the builds that ship -- a release build would adopt an MTU of 65535 from a single forged datagram.

* **Fixed:** a connection attempt whose datagram the local interface refused outright spent that MTU rung's entire attempt budget on sends that never left the machine. The check compared ``Send()``'s return value against ``10040``, which ``sendto`` never yields -- it yields ``SOCKET_ERROR`` -- so the branch was dead. New portable helpers ``RNS2_GetLastSocketError()`` and ``RNS2_IsDatagramTooLargeError()`` read the real error instead.

* **Fixed:** a single ``sendto`` blocking for over 100 ms abandoned the whole connection attempt when the peer was already on the lowest MTU rung, turning a transient stall on a virtual adapter -- a tunnel renegotiating, a full transmit queue -- into ``ID_CONNECTION_ATTEMPT_FAILED`` with attempts to spare. It still drops to the lowest MTU, but keeps trying.

* **Fixed:** ``Connect()`` divided ``sendConnectionAttemptCount`` by the number of MTU rungs and enforced no lower bound on it, so any value below the rung count divided by zero on the first tick of the network thread. Latent only because the default (12) exceeded the ladder.

* **Non-breaking.** ``RAKNET_PROTOCOL_VERSION`` stays at 7 and no message ids move. Two peers converge on the smaller of their two caps, because the accepting side clamps to its own ``MAXIMUM_MTU_SIZE`` before replying and both sides clamp what they are told -- so a server rebuilt on 0.16.0 caps every connection, including peers still built against 0.15.0, with no client update required.

Version 0.15.0
--------------

**Peer**

* **Session handshake: connection reporting is now gated on a session-config exchange.** An opaque application payload is exchanged in both directions after the transport connection is up but before either side reports a connection. ``ID_CONNECTION_REQUEST_ACCEPTED`` and ``ID_NEW_INCOMING_CONNECTION`` are withheld until the exchange completes, so those packets mean "the remote peer's session payload is in hand" -- an application can no longer act on a connection whose configuration has not arrived yet.

* New API, modelled on ``SetOfflinePingResponse``/``GetOfflinePingResponse``: ``SetSessionConfig`` / ``GetSessionConfig`` / ``GetRemoteSessionConfig``, plus ``SetSessionConfigInteractive`` / ``AcceptSession`` / ``RejectSession`` for servers that want to inspect a client's payload before admitting it. Static mode needs no application code beyond ``SetSessionConfig``; interactive mode surfaces ``ID_SESSION_CONFIG_REQUEST`` through the normal ``Receive()`` loop -- no network-thread callbacks. The exchange is client-first, so a refused peer is refused having received nothing.

* The handshake payload crosses the wire before any application-level authentication, so it was hardened accordingly: admission control counts peers still in the handshake (a stalled handshake cannot push past ``SetMaximumIncomingConnections`` invisibly), server-to-client handshake messages are bound to the connection's initiator (a client cannot forge ``ID_CONNECTION_ATTEMPT_FAILED`` into a listening server's queue), ``GetRemoteSessionConfig()`` buffers always carry a NUL terminator beyond the reported length, payloads are capped at 64 KB in both directions, and application traffic is blocked across a connection that has not been reported -- outbound broadcasts skip handshaking peers, directed sends to them are refused, and inbound application data from them is dropped. A rejected peer never produces ``ID_DISCONNECTION_NOTIFICATION`` for a connection the application was never told existed. See ``advanced/session-handshake-security.rst`` for the trust model.

* **Breaking**: ``RAKNET_PROTOCOL_VERSION`` 6 -> 7. Peers built against an older MafiaNet are rejected during the offline connection phase with ``ID_INCOMPATIBLE_PROTOCOL_VERSION`` rather than stalling in the new handshake state. The three new message ids are carved out of the reserved block, so ``ID_USER_PACKET_ENUM`` does not move.

* **Fixed:** ``GetNumberOfAddresses()`` always returned ``MAXIMUM_NUMBER_OF_INTERNAL_IDS`` (10): the loop's unassigned-entry check was dead code, so callers iterating ``GetLocalIP(0..count-1)`` printed ``UNASSIGNED_SYSTEM_ADDRESS`` garbage entries. Inherited from SLikeNet.

**RPC4**

* **Fixed:** the four ``RPC4GlobalRegistration`` constructors never wrote a terminating NUL, so a function name of exactly the maximum length filled the buffer and the later ``strlen`` read past the array. The copy is now clamped to what fits and always terminated; ``RakAssert`` still flags truncation in debug builds.

Version 0.14.0
--------------

**Voice**

* **Bounded relay decode.** ``SetMaxDecodedSpeakers(n)`` caps how many relay speakers may hold a decoder at once. Relay frames are decoded in ``OnReceive``, inside ``RakPeer::Receive``, so by the time an application sees a frame the codec work is already done -- a speaker cap applied above this layer bounds mixing rather than CPU, and there was previously no way to bound decode at all.

* At the cap, a newly-heard speaker takes the decoder of whichever current speaker has been silent longest, provided it has been idle for at least ``RAKVOICE_RELAY_EVICT_IDLE_MS``; otherwise its frame is dropped undecoded. Preferring eviction over outright refusal keeps decoders following whoever is actually talking, and the idle requirement is what stops a steady stream of talkers past the cap from creating and destroying a decoder every frame.

* The count excludes the self-keyed channel, which in relay mode carries outgoing encoder state rather than a remote talker, so a caller asking for ``n`` decoders gets ``n``.

* Additive and off by default: ``0`` leaves only the existing ``RAKVOICE_MAX_RELAY_SPEAKERS`` memory backstop. Only the relay path is affected -- direct peer-to-peer voice does not go through ``GetOrCreateChannel``. No message ids move, so peers built against 0.13.0 stay wire-compatible.

Version 0.13.0
--------------

**Voice**

* **Relay mode for RakVoice.** ``SendFrame`` has always transmitted peer-to-peer,
  which a dedicated-server game cannot use: clients are connected only to the
  server, never to each other. In relay mode clients send frames to a host that
  forwards them **without decoding**, so the server stays authoritative over who
  hears whom without paying for a codec -- a hacked client cannot hear players it
  is not allowed to, because it never receives their bytes.

  The relay frame carries the talker's GUID, since the sender is now the relay
  rather than the speaker, plus a format-version byte::

    [id][format version][origin guid][channel id][sequence][opus payload]

  The version byte is a deliberate escape hatch: a future layout change is
  rejected by today's build instead of being misparsed. Every offset derives from
  the one before it, so the writer and both readers cannot drift apart.

* **Origin-keyed channels.** In relay mode a frame is looked up by its origin GUID
  rather than ``packet->guid``; otherwise every speaker arrives under the relay's
  GUID and collapses into a single decoder.

* **Per-speaker output.** ``SetPerSpeakerOutput`` stops ``ReceiveFrame`` mixing all
  speakers into one buffer, and ``ReceiveFrameFrom`` pulls one speaker's decoded
  PCM. The pre-mix leaves no way to position speakers individually, so this is what
  makes 3D voice possible above this layer.

* **Bounded relay state.** Concurrent relay speakers are capped
  (``RAKVOICE_MAX_RELAY_SPEAKERS``) because origins are attacker-influenced and each
  costs a decoder plus two ring buffers. Idle relay channels are reaped:
  ``OnClosedConnection`` never fires for them, since relay speakers are peers of the
  host rather than of us.

* ``RelayFrame`` validates centrally -- origin against the transport-authenticated
  sender, frame size, packet id, recipient list -- rather than trusting each host to
  remember. A host that forgets the impersonation check is otherwise silently
  exploitable.

* Peer-to-peer behaviour is unchanged when relay mode is off.

**Security / robustness**

Five pre-existing remote-input bugs, all reachable by any connected peer and none
requiring relay mode, found while auditing RakVoice's packet entry points:

* ``OnVoiceData`` read out of bounds on a 1-2 byte ``ID_RAKVOICE_DATA`` packet: the
  header ``memcpy`` ran past the buffer and ``packet->length - headerSize``
  underflowed to a huge unsigned value passed to ``opus_decode`` as the payload
  length.
* ``OpenChannel`` called ``RakAssert`` on a **remotely supplied** sample rate.
  ``RakAssert`` is a real ``assert()`` in debug builds, so a single malformed
  channel-open packet aborted a debug server.
* ``OpenChannel`` used that sample rate without checking the read succeeded; a
  packet too short to carry it left the value indeterminate.
* ``OnReceive`` dispatched on ``data[0]`` with no length check.
* ``OnOpenChannelReply`` lacked the initialisation guard ``OnOpenChannelRequest``
  has, so an unsolicited reply on an uninitialised instance opened a channel with
  ``bufferSizeBytes`` of 0 and allocated empty rings.

Two further latent bugs fixed: the constructor never initialised
``zeroBufferedOutput`` or ``bufferedOutputCount``, so ``Update()`` read
indeterminate values on any attached-but-uninitialised instance; and
``CloseVoiceChannel`` sent ``ID_RAKVOICE_CLOSE_CHANNEL`` unconditionally, so a peer
that never opened a channel still received one on disconnect.

**Testing**

* ``Tests/Unit/RakVoiceRelayTests.cpp`` (23 cases) covers the wire layout, hostile
  relay input (truncation, unknown format versions, the sentinel origin, the
  origin/sender mismatch a host must reject), the concurrent-speaker cap, and the
  channel-open parsing paths.

.. warning::

   **Breaking change.** ``ID_RAKVOICE_RELAY_DATA`` is inserted after
   ``ID_RAKVOICE_DATA`` and shifts every subsequent message id, including
   ``ID_READY_EVENT_SET``, the RPC4 and two-way-authentication ids, and
   ``ID_USER_PACKET_ENUM``. Peers must be rebuilt together: a peer built against the
   old header misparses everything past that point.

Version 0.12.0
--------------

**Networking**

* **Batched datagram I/O** (``recvmmsg`` / ``sendmmsg``). On Linux the reliability
  layer now coalesces a tick's outgoing datagrams into a single ``sendmmsg`` and
  drains the socket with a single ``recvmmsg`` per burst, instead of one
  ``sendto``/``recvfrom`` per packet. Measured at **~31x fewer system calls** on a
  2560-message reliable-ordered burst (5525 to 178, median of 3 runs under
  ``strace -c``); at low packet rates it changes nothing measurable.

  There is **nothing to configure**: batching is a platform capability, guarded by
  a plain ``#if defined(__linux__)``, and is always on where the syscalls exist.
  Every other platform (macOS, Windows, the BSDs) compiles the portable
  per-datagram paths. Delivery semantics are identical either way -- the same
  datagrams arrive, in the same order, with the same reliability.

* **Runtime fallback when the syscalls are unavailable.** If ``recvmmsg`` or
  ``sendmmsg`` report ``ENOSYS`` -- a seccomp profile, gVisor, user-mode emulation,
  or a kernel older than the syscall -- the process latches the condition once and
  both paths revert to the portable per-datagram code for the rest of its life.
  Only ``ENOSYS`` latches: ``EPERM`` is excluded because a firewall rejecting a
  single destination reports it too. Verified end to end under a seccomp profile
  forcing ``errno`` 38.

* ``RakNetSocket2::SendBatch`` is a new virtual on the socket interface, with a
  portable ``Send()``-loop default and a ``sendmmsg`` override on Linux. It returns
  a datagram **count** (not a byte total), or a negative error only when nothing at
  all went out, mirroring ``sendmmsg(2)``. A datagram that fails on its own is
  dropped and the rest of the batch is still sent.

**Testing / CI**

* ``Tests/Unit/MmsgBatchTests.cpp`` (58 cases) covers the partial-send resume state
  machine, the transient-vs-permanent ``errno`` split, missing-syscall detection,
  ``sockaddr`` decoding, and the recv-slot carry-over including a 500-pass
  fixed-seed stress that no slot is leaked or double-freed.
* ``Tests/Integration/MmsgBatchLiveTests.cpp`` drives bursts far past the batch
  boundary -- the rest of the suite sends about one datagram per tick and never
  fills a batch. Each message is its own checksum, so truncation, payload aliasing
  and reordering each fail a distinct assertion.
* New ``linux-native`` CI job builds and tests Debug and Release natively. The
  hermetic unit suite now runs exactly once; ``--repeat until-pass:3`` is reserved
  for the integration suite, where it absorbs loopback timing misses rather than
  masking nondeterminism.

Version 0.11.0
--------------

**Core / API**

* **Range-based receive** ``Peer::incoming()``. Wraps the drain loop in a
  single-pass input range: each iteration yields a fresh ``PacketPtr`` that is
  deallocated when the loop body scope ends, and ``pkt.id()`` returns the
  ``ID_TIMESTAMP``-aware message identifier. The ChatExample client is updated
  to use it.

* **Startup builders** ``Peer::server()`` / ``Peer::client()``. Fluent builders
  that fold the multi-call startup dance (``SocketDescriptor``, ``Startup``,
  result check, ``SetMaximumIncomingConnections`` / ``Connect``) into a single
  chain. ``start()`` returns a move-only ``Result<Peer>`` carrying the live
  ``Peer`` on success, or a ``PeerError`` preserving the underlying
  ``StartupResult`` / ``ConnectionAttemptResult`` (tagged by ``PeerStage``) on
  failure — never collapsed to a bool. Security stays opt-in
  (``ServerBuilder::secure()``, ``ClientBuilder::public_key()``).

* **Serialization archives** in ``mafianet/archive.h``. A single
  ``serialize()`` convention over ``BitStream``: a user type describes its wire
  format once (``template <class Ar> void serialize(Ar& ar) { ar & a & b; }``)
  and ``WriteArchive`` / ``ReadArchive`` run it in either direction. Fields
  with their own ``serialize()`` recurse; everything else falls through to
  ``BitStream``'s ``operator<<`` / ``operator>>`` and its per-type
  specializations. Exported from the umbrella header.

* **Typed message dispatcher** in ``mafianet/dispatcher.h``.
  ``MafiaNet::Dispatcher`` replaces the giant switch-on-first-byte receive
  loop: ``on<T>(handler)`` registers a typed handler (auto-assigning
  identifiers from ``ID_USER_PACKET_ENUM`` in registration order — a documented
  wire contract, with ``on<T>(id, handler)`` to pin explicit ids), ``on(id,
  handler)`` handles system identifiers, and ``dispatch()`` skips any
  ``ID_TIMESTAMP`` prefix, deserializes via the archives, and invokes the
  handler with a ``Sender`` (``guid()`` / ``peer_guid()`` / ``address()`` /
  ``guid_string()``). ``encode()`` is the symmetric write path. Opt-in sugar —
  the raw ``switch`` path stays fully usable. Exported from the umbrella
  header.

* **Typed send / broadcast** ``Peer::send<T>()`` / ``Peer::broadcast<T>()``.
  Encode a registered message (id + archived body) via the dispatcher's
  registry and forward to ``Send(const BitStream*, ...)``, with overridable
  defaults (``Priority::High``, ``Reliability::ReliableOrdered``, channel 0).
  The destination accepts an ``AddressOrGUID`` (implicit from
  ``SystemAddress`` or ``RakNetGUID``); raw ``Send()`` is untouched.

**Build**

* **RakVoice is built into the core library.** ``voice.h`` moved to
  ``mafianet/voice.h`` and its codec dependencies (Opus, RNNoise) are
  fetched and linked into the core library automatically — no separate
  extension build required.

**Testing / CI**

* **Full GoogleTest migration.** All 29 legacy tests are ported and the
  homegrown ``TestInterface`` harness (``Samples/Tests``) is deleted. Tests now
  live under ``Tests/`` — a hermetic ``UnitTests`` binary (``Tests/Unit``,
  label ``unit``) and a loopback ``IntegrationTests`` binary
  (``Tests/Integration``, label ``integration``), with shared helpers in
  ``Tests/Support``. Each test runs in its own process under CTest
  (``RUN_SERIAL`` + timeout for integration); ``MAFIANET_BUILD_TESTS`` now
  builds everything test-related (and requires ``MAFIANET_BUILD_STATIC``). CI
  runs ctest with JUnit artifacts on all platforms and retries transient
  integration misses. Two latent uninitialized-variable bugs in ported tests
  were fixed along the way.

Version 0.10.0
--------------

**Core / API**

* **Real umbrella header** ``mafianet/mafianet.h``. Aggregates the core public
  headers (``RakPeerInterface``, types, message IDs, ``PacketPriority``,
  ``BitStream``, ``GetTime``, ``Statistics``) behind a single include, so the
  common client/server path only needs ``#include "mafianet/mafianet.h"``.
  Purely additive — the granular headers remain for advanced users. Encryption
  headers are intentionally omitted; connection security stays opt-in via
  ``RakPeerInterface::InitializeSecurity()``.

* **Canonical type aliases** in ``mafianet/aliases.h`` over the legacy
  RakNet-named public types: ``PeerInterface`` (``RakPeerInterface``), ``Guid``
  (``RakNetGUID``), ``Statistics`` (``RakNetStatistics``) and ``UnassignedGuid``
  (``UNASSIGNED_RAKNET_GUID``). These are ``using`` aliases denoting the exact
  same types/objects, so old and new names interoperate freely. The legacy
  declarations are left untouched and un-deprecated. Pulled into the umbrella
  header.

* **RAII handles** ``Peer`` and ``PacketPtr`` in ``mafianet/peer_handle.h``
  (exported from the umbrella header). ``Peer`` owns a ``RakPeerInterface``
  instance and destroys it on scope exit; ``PacketPtr`` owns a received
  ``Packet`` and deallocates it automatically — removing manual
  ``DestroyInstance`` / ``DeallocatePacket`` bookkeeping. The ChatExample client
  is rewritten to demonstrate them.

* **Thread-safe value-type GUID accessors** in ``mafianet/guid_util.h``:
  ``std::string MafiaNet::to_string(const RakNetGUID&)`` owns its buffer and is
  thread-safe, and ``std::optional<SystemAddress> connected_address(...)`` maps
  the ``UNASSIGNED_SYSTEM_ADDRESS`` sentinel to ``std::nullopt``.

**Spatial**

* **PointGridSectorizer** — a uniform grid over point entries that keeps a
  per-entry record (cell + slot) in a pointer-keyed hash, giving O(1)
  ``RemoveEntry`` and ``MoveEntry`` (swap-remove within a cell, with a cheap
  early-out when a move stays in its current cell). ``AddEntry`` / ``MoveEntry``
  share upsert semantics (one entry per pointer), and ``GetEntries`` never
  returns duplicates. Out-of-bounds positions and query rectangles clamp to the
  edge cells. ``GridSectorizer`` is left untouched.

**Breaking changes**

* **Scoped enum classes for priority and reliability.** The unscoped global C
  enums ``PacketPriority`` / ``PacketReliability`` (which leaked their
  enumerators into the global namespace) are removed and replaced with scoped
  ``MafiaNet::Priority`` / ``MafiaNet::Reliability`` enum classes. Enumerator
  order is preserved, so underlying integer values — and the 3-bit reliability
  wire field — are unchanged and remain wire-compatible. Public
  ``Send()`` / ``CloseConnection()`` / etc. now take the new types; update call
  sites (e.g. ``HIGH_PRIORITY`` → ``MafiaNet::Priority::High``,
  ``RELIABLE_ORDERED`` → ``MafiaNet::Reliability::ReliableOrdered``). The
  ``NUMBER_OF_PRIORITIES`` / ``NUMBER_OF_RELIABILITIES`` sentinels are now
  ``constexpr unsigned int`` counts (4 and 8) in namespace ``MafiaNet``.

* **Removed the non-thread-safe** ``RakNetGUID::ToString(void)`` member (which
  returned a shared static buffer). Use ``MafiaNet::to_string(g).c_str()``
  instead. ``AddressOrGUID::ToString(bool)`` now self-contains its rotating
  buffer; ``SystemAddress`` / ``AddressOrGUID`` ``ToString`` calls are otherwise
  unchanged.

**Bug fix**

* ``PeerHandle`` no longer dereferences a moved-from ``Peer`` in ``receive()``;
  corrected the header copyright.

**Testing**

* Added ``PointGridSectorizerTest``, ``PeerHandleTest`` and ``GuidUtilTest``;
  hardened ``DisconnectReasonTest`` against CI scheduler starvation with a
  bounded retry.

Version 0.9.0
-------------

**Core**

* **Strong-typed** ``PeerGuid``. A new ``enum class PeerGuid : uint64_t`` names a
  peer's ``RakNetGUID`` value distinctly from ``NetworkID`` (an object id), so the
  two can no longer be passed interchangeably in a ``uint64_t``-typed signature —
  removing a class of silent "passed the wrong id" bugs in ReplicaManager3 glue
  and ``void(uint64_t)`` callbacks. Convert with ``ToPeerGuid()`` / ``ToGuid()``,
  and compare against the ``UNASSIGNED_PEER_GUID`` sentinel. Being a
  trivially-copyable 8-byte scoped enum, it serializes byte-identically through
  ``BitStream`` (and therefore ``VariableDeltaSerializer``) to the raw
  ``uint64_t`` it replaces, so it is fully wire-compatible and requires no
  netcode/protocol bump. Purely additive — no behavioural change.

Version 0.8.0
-------------

**Core**

* **Optional disconnect reason on graceful disconnects.** ``CloseConnection``
  gains a final optional ``const BitStream *reasonData`` argument whose bytes are
  appended right after the ``ID_DISCONNECTION_NOTIFICATION`` message ID, so the
  remote peer can learn *why* it was dropped (e.g. a kick/ban enum plus a custom
  string). The receiver reads it exactly like any other message body —
  ``packet->data + 1`` for ``packet->length - 1`` bytes. Only graceful
  disconnects carry a reason; locally-synthesized notifications
  (``ID_CONNECTION_LOST`` and the timeout/dead-connection path) stay
  payload-less, so consumers must tolerate a zero-length body. Appending bytes
  after the 1-byte ID is wire-backward-compatible: peers that only inspect
  ``data[0]`` are unaffected.

**Bug fix**

* ``RakPeer::CloseConnection`` no longer coerces an unresolved target index
  (``-1`` from ``GetIndexFromSystemAddress``) to ``0`` and then reads
  ``remoteSystemList[0]`` — which targeted an unrelated peer's slot or crashed
  when the list was unallocated. The close socket is now resolved without
  assuming a valid slot index.

**Documentation**

* Added a "Disconnect with a reason" section to the connecting guide and a
  cross-reference from the disconnect-debugging guide.

**Testing**

* Added ``DisconnectReasonTest`` covering reason round-trip, the ``nullptr``
  default, and the empty-but-non-null ``BitStream`` guard.

Version 0.7.0
-------------

**Plugins**

* **Virtual worlds (dimensions) for ReplicaManager3.** A new lightweight
  per-entity / per-observer ``VirtualWorldId`` tag scopes visibility at runtime —
  the SA-MP ``SetPlayerVirtualWorld`` / routing-bucket model for instanced
  interiors such as apartments. Players only see entities sharing their virtual
  world (or the ``VIRTUAL_WORLD_GLOBAL`` sentinel), switchable on the fly with no
  reconnect, while staying on the same connection and the same RM3 ``WorldId``.
  Derive entities from the new ``VirtualWorldReplica3`` base
  (``mafianet/virtual_world_replica3.h``); ``Connection_RM3`` gains
  ``Get/SetVirtualWorld``; ``ReplicaManager3`` gains
  ``GetConnectionsInVirtualWorld`` / ``GetGuidsInVirtualWorld`` (recipient-filter
  helpers for scoping non-replica traffic like chat and RPC) and
  ``SetPlayerVirtualWorld``. The filter is applied only by the authority for an
  (entity, connection) pair, so a downloaded copy never despawns the entity at
  its owner. See ``mafianet/virtual_world.h`` and the ``Samples/VirtualWorld`` demo.

**Documentation**

* Added a "Virtual Worlds (Dimensions)" plugin guide and expanded the
  contributing guide with how to test networked features (unit + end-to-end), the
  ReplicaManager3 authority model, and multi-peer-in-one-process gotchas.

**Testing**

* Added ``VirtualWorldTest`` (deterministic unit coverage, including the
  non-authority case) and a self-contained ``Samples/VirtualWorld`` smoke test.
* Fixed the test harness so a subset run (``Tests <name>``) calls
  ``DestroyPeers()`` on the test that actually ran.

Version 0.6.1
-------------

**Plugins**

* **ReplicaManager3::GetReplicaAtIndex is now const.** It was the only one of the four read accessors (``GetReplicaCount``, ``GetReplicaAtIndex``, ``GetConnectionCount``, ``GetConnectionAtIndex``) that was non-const, which forced ``const`` methods on derived managers to ``const_cast`` away constness just to iterate replicas. The accessor only reads the world's replica list and returns an existing pointer, so the qualifier is accurate; the returned ``Replica3*`` stays non-const, matching ``GetConnectionAtIndex``. Source-compatible — adding ``const`` to a read accessor doesn't break existing non-const call sites.

Version 0.6.0
-------------

**Plugins**

* **RPC4 handlers now carry user context.** ``RegisterFunction``, ``RegisterSlot``, ``RegisterBlockingFunction`` and the ``RPC4GlobalRegistration`` handler constructors take an opaque ``void *context`` that is passed back to the handler on every invocation. This removes the need for file-static global pointers to route an RPC back to an object instance; each registration carries its own context, so the same handler may serve multiple object instances under one identifier. The ``void*`` approach preserves RPC4's zero-external-dependency design.

**Bug Fixes**

* ``RakPeer::CloseConnection`` no longer dereferences a null ``rakNetSocket`` during connection teardown (a pre-existing crash in release builds, where the assertion is compiled out); it now falls back to the primary socket, matching the existing buffered-close path.

**Testing**

* Added ``RPC4ContextTest`` covering slot, nonblocking, and blocking handler context.
* Quarantined the flaky ``ManyClientsOneServerDeallocateBlockingTest`` under CI while a pre-existing multithreaded teardown race is investigated.

**Breaking Changes**

* RPC4 handler signatures gained a trailing ``void *context`` parameter, and the registration / global-registration functions take a context argument. There are no compatibility overloads — update handlers and registration calls (pass ``nullptr`` when no context is needed).

Version 0.5.1
-------------

**Plugins**

* Added ``DirectoryDeltaTransfer::AddFile(const char *filePath, const char *fileName)`` to queue a single file for upload, complementing the recursive ``AddUploadsFromSubdirectory``. It forwards to the existing ``FileList::AddFile`` overload, making the fork self-sufficient for downstream consumers (MafiaHub Framework) that depend on this helper.

Version 0.5.0
-------------

**API & Namespace Cleanup**

* Standardized on the ``MafiaNet`` namespace throughout the library
* Removed the legacy ``SLNet`` compatibility macro and replaced it with an ``MNet`` short-hand alias that expands to ``MafiaNet``
* Dropped stale ``RakNet`` namespace-alias references (the alias no longer existed in code) and migrated the remaining sample code to ``MafiaNet::``
* Collapsed the three header layers inherited from the RakNet/SLikeNet lineage down to the single canonical ``Source/include/mafianet/`` set; the redirect-only ``Source/*.h`` and ``Source/mafianet/*.h`` stubs were removed and all includes now use the ``mafianet/...`` form

**Bug Fixes**

* Guarded ``BitStream``'s catch-all ``Write``/``Read`` templates with a ``std::is_trivially_copyable`` ``static_assert``, preventing silent pointer-aliasing and double-frees when serializing types that own heap memory (e.g. ``std::string``)
* Added binary-safe, length-prefixed ``std::string`` ``BitStream`` specializations (wire-compatible with ``RakString``)
* Fixed ``Ranking_GetMatches`` serializing ``SubmittedMatch`` through the unsafe catch-all instead of its own ``Serialize()``

**Testing**

* Added the ``BitStreamStringTest`` regression test

**Breaking Changes**

* Legacy include spellings are gone — include public headers via the ``mafianet/...`` path (e.g. ``mafianet/string.h`` instead of ``RakString.h``)
* The ``SLNet`` namespace macro has been removed — use ``MafiaNet`` (or the new ``MNet`` shorthand)
* Serializing a non-trivially-copyable type through the generic ``BitStream::Write``/``Read`` now fails to compile by design; provide an explicit ``Serialize()`` or a type specialization

Version 0.4.0
-------------

**Cross-Platform Support**

* Full macOS and Linux compatibility, including merged ``Socket2`` definitions
* Removed deprecated platform back-ends to simplify the socket layer
* Fixed IPv6 connectivity and initialization issues
* Guarded the ``<sys/io.h>`` include to x86/x86_64 only (fixes ARM builds)

**Dependencies**

* Build pipeline upgraded to OpenSSL 3.6.0 (3.0+ still required)
* Updated miniupnpc 2.2.8 → 2.3.3
* Updated Opus 1.5.2 → 1.6.1
* Dependencies are now fetched on demand via CMake ``FetchContent`` instead of being bundled in-tree

**Bug Fixes**

* Fixed undefined behaviour from a negative ``double`` → ``unsigned`` cast in congestion control
* Guard against a null socket in ``BCS_CLOSE_CONNECTION`` handling
* Fixed DLL exports on Windows
* Fixed sample compilation across all platforms

**Testing & CI**

* CI now builds and runs the full test suite on Linux, macOS and Windows (stress tests included)
* Added a Dockerfile for running the test suite in a container
* Numerous test-stability improvements: mesh-convergence waits, race-condition fixes, and a thread-safe plugin lifecycle for ``PacketChangerPlugin``

Version 0.3.0
-------------

**RakVoice: Speex to Opus Migration**

* Replaced deprecated Speex codec with Opus 1.5.2
* Added RNNoise for neural network-based noise suppression
* Supported sample rates changed to native Opus rates: 8000, 16000, 24000, 48000 Hz
* VAD now uses Opus DTX (Discontinuous Transmission)
* Added ``SetSignalType()`` for voice/music optimization hints
* Removed ``SetEncoderComplexity()`` / ``GetEncoderComplexity()`` (Opus handles internally)
* Bundled Opus and RNNoise sources (no external dependencies)
* Removed Speex and SpeexDSP from DependentExtensions

**Breaking Changes:**

* Sample rate 32000 Hz is no longer supported (use 24000 or 48000)
* ``SendFrame()`` and ``RequestVoiceChannel()`` now use ``RakNetGUID`` instead of ``SystemAddress``

Version 0.2.0
-------------

* Rebranded from SLikeNet to MafiaNet
* Updated to C++17 standard
* Modernized CMake build system
* Added Sphinx documentation with Breathe integration
* Removed pre-generated Visual Studio solution files
* Updated dependencies (miniupnpc, OpenSSL)

Version 0.1.0
-------------

* Initial fork from SLikeNet
* Basic project structure established
