ECS replication
===============

MafiaNet replication is ECS-first. The game's ``flecs::world`` *is* the replicated state: there
are no replica classes, no ``Serialize()`` overrides and no object registry. The core follows
`bevy_replicon <https://github.com/simgine/bevy_replicon>`_; interest, authority, inputs,
prediction and interpolation follow `lightyear <https://github.com/cBournhonesque/lightyear>`_.
The API is written the Flecs way:

* the library is a Flecs module (``ecs::Replication``), and so is your protocol;
* replication rules are **traits** on component entities (``ecs::Replicate``, ``ecs::Predict``,
  ``ecs::Interpolate``, ``ecs::Validate``, ``ecs::Input``, ``ecs::Message``, ``ecs::Codec``);
* values travel through **Flecs reflection** (``.member<>()``), entity references included;
* ownership and visibility are **relationships** (``(OwnedBy, client)``, ``(VisibleTo, client)``);
* the role is a **singleton** (``ecs::Server`` / ``ecs::Client``): set it to start, remove it to stop;
* received messages are **Flecs events**;
* the simulation is a **phase** (``ecs::SimulatePhase``) that rollbacks replay.

Header: ``mafianet/ecs.h``. Flecs (v4.2) is a public dependency of MafiaNet; see
:ref:`ecs-build` for how to share one Flecs with your game.

Quick start
-----------

.. code-block:: cpp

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
           world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
           world.component<Health>().member<int32_t>("value").member<std::string>("label").add<ecs::Replicate>();
       }
   };
   }

   // Server
   flecs::world world;
   world.import<game::Protocol>();
   world.set(ecs::Server{serverPeer});                 // a started, listening peer
   world.entity().add<ecs::Replicated>().set(game::Position{1, 2}).set(game::Health{100, "hero"});
   while (running)
       world.progress();

   // Client
   flecs::world world;
   world.import<game::Protocol>();
   world.set(ecs::Client{clientPeer});
   clientPeer->Connect(host, port, nullptr, 0);
   while (running)
       world.progress();                               // replicated entities carry ecs::Remote

``ecs::Replication`` adds three phases: ``ecs::ReceivePhase`` (after ``OnLoad``) drains the peer,
``ecs::SimulatePhase`` (after ``OnUpdate``) is where the game's fixed-tick simulation goes, and
``ecs::SendPhase`` (after ``OnStore``) replicates what the frame changed. Setting ``ecs::Server`` or
``ecs::Client`` outside a frame starts replication at once (inside a frame, at the next
``ReceivePhase``); removing it stops replication and deletes the client or remote entities. If you
do not use ``world.progress()``, call ``ecs::Receive(world)`` and ``ecs::Send(world)`` yourself.

The model
---------

The protocol is a module
   Both peers import the same protocol module. Its types are identified on the wire by their C++
   name (the component's Flecs symbol), so registration order does not matter. Declare protocol
   types in a named namespace: compilers spell anonymous namespaces differently.

Components are the unit of replication
   A component entity with the ``ecs::Replicate`` trait replicates. At most 64 replicated
   components.

Entities opt in
   Only entities with ``ecs::Replicated`` are sent, with every replicated component they have.
   Removing the tag despawns the entity on clients and keeps it on the server.

Connections are entities
   The server creates one entity per connection with ``ecs::ConnectedClient`` (its guid and
   address). Once the client's protocol hash matches, ``ecs::AuthorizedClient`` is added and
   replication to it starts. The entity is deleted when the connection ends, which removes every
   relationship that targets it. Put per-client data on it: ``ecs::InterestObserver``,
   ``ecs::ClientBudget``, your player components. ``ecs::ReplicationStats`` is kept up to date on it.

Change detection
   A component change is replicated when Flecs reports it: ``set<T>()``, or a write through
   ``ensure<T>()`` / ``get_mut<T>()`` / a system's ``T&`` followed by ``modified<T>()``. A raw
   write without ``modified<T>()`` is not seen (as in Bevy, where only ``DerefMut`` marks a
   change). Insertions and removals are always detected.

Protocol hash
   Names, traits, codec ids and versions and the reflected layout of every type (member names,
   kinds, counts) are hashed. The hash is compared in the handshake; on a mismatch the client's
   ``ecs::ClientStatus`` becomes ``Rejected`` and the server closes the connection. A protocol
   that cannot be built (a type with neither reflection nor a codec) sets the
   ``ecs::ProtocolError`` singleton instead of starting.

Values
------

Flecs reflection is the default codec. Every kind it describes travels: booleans, characters,
integers, floats, enums, bitmasks, nested structs, fixed arrays, ``flecs::Entity`` members, and
opaque types. ``ecs::Replication`` registers ``std::string``; ``ecs::ReflectVector<T>(world)``
registers ``std::vector<T>``.

.. code-block:: cpp

   struct Inventory { std::vector<uint32_t> items; std::string owner; flecs::entity_t holder; };

   ecs::ReflectVector<uint32_t>(world);
   world.component<Inventory>()
       .member<std::vector<uint32_t>>("items")
       .member<std::string>("owner")
       .member(flecs::Entity, "holder")                   // an entity reference, mapped
       .add<ecs::Replicate>();

Entity references
   On the wire an entity is the server's entity id. The client keeps a server-to-client map
   (``ecs::FindRemote``) and every received entity carries ``ecs::Remote{serverEntity}``.
   Reflected ``flecs::Entity`` members are mapped automatically; a reference to an entity the
   client has not received yet maps to a placeholder that becomes that entity when it is spawned.

Hand-written codecs
   The ``ecs::Codec`` trait replaces reflection for one type: ``Codec::Of<T>(write, read, id,
   version)`` for quantization or compression, ``Codec::Archive<T>()`` for a type with
   ``serialize(Ar&)`` (``mafianet/archive.h``), ``Codec::Bytes<T>()`` for the raw bytes of a
   trivially copyable type. Bump the version whenever an encoding changes. Hand-written codecs map
   entity references with ``ecs::WriteEntity`` / ``ecs::ReadEntity``.

.. code-block:: cpp

   // Centimetres in 16 bits.
   world.component<Height>().set(ecs::Replicate{}).set(ecs::Codec::Of<Height>(
       [](const Height &h, MafiaNet::BitStream &out, const ecs::WriteContext &)
       { out.Write(static_cast<int16_t>(h.metres * 100)); },
       [](Height &h, MafiaNet::BitStream &in, ecs::ReadContext &)
       {
           int16_t cm;
           if (!in.Read(cm))
               return false;                           // malformed: refuse, never assert
           h.metres = cm / 100.0f;
           return true;
       },
       "height-cm", 2));

A read function must return ``false`` on malformed input and never assert: it reads what a peer
sent.

What travels
------------

Replication runs once per ``SendPhase`` and increments ``ecs::ReplicationTick``. For every
authorized client it produces two streams, the same split replicon uses:

Updates (reliable, ordered)
   Spawns with every component, despawns, component insertions and removals, authority, and
   ``Ordered`` server messages, in server order. A spawn always carries the full current state, so
   a late joiner or a client regaining visibility starts consistent.

Mutations (unreliable, acknowledged)
   New values of components the client already has, packed into datagram-sized messages. The
   client acknowledges every mutation message; until an acknowledgement covers a change, the
   server keeps resending the *latest* value of every component changed since the client's last
   acknowledged tick. A lost mutation is therefore repaired by a later one, never retransmitted
   stale. A mutation carries the tick of the last update the server had sent, and the client
   holds it back until that update arrived, so a mutation never lands before its entity's spawn.

Visibility
----------

``ecs::ServerConfig::visibility`` sets the default: ``All`` (everything visible unless hidden)
or ``Whitelist`` (nothing visible unless revealed). Override it per client with relationships on
the entity; they do not fragment tables and go away with the client:

.. code-block:: cpp

   secretDoor.add<ecs::HiddenFrom>(clientEntity);
   questItem.add<ecs::VisibleTo>(clientEntity);

An entity that becomes invisible is despawned on that client; when it becomes visible again it is
spawned with its current state.

Messages
--------

A message is a component type with the ``ecs::Message`` trait (part of the protocol hash). A
received message is emitted as a Flecs event of its type, with the message as the parameter: on
the sender's ``ConnectedClient`` entity on a server, on the ``ecs::Client`` singleton on a client.

.. code-block:: cpp

   world.component<Chat>().member<std::string>("text").set(ecs::Message{ecs::Direction::ClientToServer});
   world.component<Notice>().member<uint32_t>("code").set(ecs::Message{ecs::Direction::ServerToClient});

   // Send
   ecs::SendToServer(clientWorld, Chat{"hi"});
   ecs::SendToClients(serverWorld, Notice{1});                              // everyone
   ecs::SendToClients(serverWorld, Notice{2}, ecs::ToClients::Only(client));
   ecs::SendToClients(serverWorld, Notice{3}, ecs::ToClients::AllExcept(client));

   // Receive
   serverWorld.observer<const ecs::ConnectedClient>().event<Chat>().each(
       [](flecs::iter &it, size_t row, const ecs::ConnectedClient &) {
           const Chat &chat = *it.param<Chat>();     // sent by it.entity(row)
       });
   clientWorld.observer<const ecs::Client>().event<Notice>().each(
       [](flecs::iter &it, size_t, const ecs::Client &) { const Notice &notice = *it.param<Notice>(); });

``Channel::Ordered`` server messages travel on the update stream after the spawns of the same
pass, so they never arrive before the entities they name. ``Unordered`` and ``Unreliable`` are
available for messages that do not need that.

Packets that replication does not consume (connection lifecycle and other message ids) are left
in the ``ecs::ReceivedPackets`` singleton for the frame, with the sender's client entity.

.. _ecs-build:

Build: one Flecs per process
----------------------------

Flecs keeps process state (its OS API table, component ids), so the game and MafiaNet must use
the same Flecs runtime:

* ``MafiaNet::MafiaNetStatic`` links ``flecs::flecs_static``; ``MafiaNet::MafiaNet`` (shared)
  links the shared ``flecs::flecs``. Link your game against the same flavour.
* A parent project that already provides ``flecs::flecs_static`` / ``flecs::flecs`` (for example
  vcpkg's ``flecs`` package) before ``add_subdirectory(MafiaNet)`` is used as is; otherwise
  MafiaNet fetches Flecs v4.2.0 and bundles it in its install.

Interest management
-------------------

Enable it with a grid in ``ServerConfig::interest`` (bounds and cell size). Entities with
``ecs::Spatial`` are then streamed through an ``InterestGrid`` against the ``ecs::InterestObserver``
on each client entity; entities without ``Spatial`` follow the visibility policy.

.. code-block:: cpp

   ecs::ServerConfig config;
   config.interest = {{0, 0}, {4096, 4096}, 64};              // min, max, cell size
   world.set(ecs::Server{peer, config});

   car.set(ecs::Spatial{{x, y}});                               // move it: set it again
   car.set(ecs::InterestScope{dimension, category, range, priority});
   beacon.add<ecs::AlwaysRelevant>();                          // any distance, same dimension
   passenger.add<ecs::RelevantWith>(car);                      // visible wherever the car is
   clientEntity.set(ecs::InterestObserver{{x, y}, 150, 180});  // enter / leave radius

* A client without ``InterestObserver`` sees no spatial entity. ``InterestObserver::dimension``
  and ``InterestScope::dimension`` separate virtual worlds (``VIRTUAL_WORLD_GLOBAL`` sees all).
* ``VisibleTo`` / ``HiddenFrom`` still win, and a client always sees what it owns.
* ``ecs::GetInterestGrid(world)`` exposes the grid for category limits, distance bands
  (``SetDistanceIntervals``: far entities get mutations less often), observer refresh and look-ahead.
* ``ClientBudget::spawnsPerPass`` (or ``ServerConfig::spawnsPerPass``) spreads spawns over passes,
  owned and nearest first. ``ServerConfig::executor`` rebuilds observers on your thread pool.

Authority
---------

Following lightyear's ``ControlledBy``/``Controlled``, the server gives a client control of an
entity with the ``(ecs::OwnedBy, clientEntity)`` relationship (exclusive); the owner's copy gets
``ecs::Controlled``. Every change of owner (and every correction) starts a new authority epoch.

The ``Replicate`` trait decides who writes and who receives a component:

.. code-block:: cpp

   world.component<Steering>().member<float>("angle").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
   world.component<Wallet>().member<int32_t>("coins").set(ecs::Replicate{ecs::Audience::Owner, ecs::Writer::Server});

   // Server: refuse what the owner may not write.
   world.component<Steering>().set(ecs::Validate::With<Steering>(
       [](flecs::entity car, const Steering &s, flecs::entity client) { return std::abs(s.angle) <= 45; }));

   car.add<ecs::OwnedBy>(clientEntity);                        // hand it over
   avatar.add<ecs::OwnedBy>(clientEntity).add<ecs::DespawnWithOwner>();
   car.add<ecs::CorrectOwner>();                               // teleport / anti-cheat correction

   // Client: just write it, in any system.
   car.set(Steering{12});

* ``Writer::Owner`` components written by the owner (``set`` / ``modified``) are sent upstream
  unreliably, acknowledged, and resent with the latest value until acknowledged. The server
  accepts them only from the current owner with the current epoch, runs the validator, applies
  them, and replicates them to everyone else; they are not echoed back to the owner.
* ``Audience::Owner`` components reach only the owner; they are inserted and removed as the
  owner changes.
* ``ecs::CorrectOwner`` starts a new epoch as soon as it is added (owner writes in flight are
  refused) and the next pass makes the owner adopt the server's values of its owner-written
  components; then the tag is removed.
* When the owner disconnects, Flecs removes the ``OwnedBy`` pair and the server has authority
  again; entities with ``ecs::DespawnWithOwner`` are deleted instead.
* ``ecs::Delegated{policy}`` on a spatial entity lets the server elect its owner among nearby
  observers with ``ElectSimulator`` (acquire and release ranges, stickiness, weights), re-elected
  every ``ServerConfig::delegationInterval`` passes; ``ecs::SimulationCapacity`` on a client entity
  caps the weight it may simulate.

Time and inputs
---------------

The client keeps an ``ecs::Timeline`` singleton, updated every ``ReceivePhase``:

* ``serverTick``: the server tick as received now, from the measured tick duration (``tickMs``) and
  every tick that arrives (the server sends a small heartbeat when nothing else carries the tick).
* ``interpolationTick``: ``serverTick`` minus ``ClientConfig::interpolationDelayTicks`` and twice
  the measured jitter; remote entities are presented there.
* ``simulationTick``: the tick the client simulates this frame, ahead of the server by the round
  trip plus ``ClientConfig::inputMarginTicks``. The server reports how early inputs actually
  arrive and the client steers this tick to keep that margin (skipping or holding a tick, or
  snapping on a large error).

Inputs are lightyear's ``ActionState``: a component type with the ``ecs::Input`` trait, set by the
client on an entity it controls and set by the server on the same entity for the tick it was
stamped for.

.. code-block:: cpp

   world.component<Drive>().member<float>("throttle").member<float>("steer").add<ecs::Input>();

   // Client: give the entity its input when it gains control, then write it every frame before
   // SimulatePhase (in place: the simulation reads it the same frame).
   world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each(
       [](flecs::iter &it, size_t row) { it.entity(row).set(Drive{}); });
   world.system<Drive>().with<ecs::Controlled>().kind(flecs::OnUpdate).each(
       [](Drive &drive) { drive = ReadPad(); });

   // Both: the simulation reads it like any component.
   world.system<Position, const Drive>().kind<ecs::SimulatePhase>().each(
       [](flecs::entity e, Position &p, const Drive &d) { p.x += d.throttle; e.modified<Position>(); });

On the server, ``ecs::InputStatus{tick, fresh}`` on the entity says whether the inputs of the tick
being simulated arrived (``fresh`` is false when one was late or lost and the previous value is
kept). Each input message repeats the last ``inputRedundancy`` inputs, so a lost datagram is
covered by the next one; each tick of ``inputMarginTicks`` survives one more consecutive loss.
Inputs for an entity the client does not own are ignored.

Prediction and interpolation
----------------------------

Both are client-side, opt-in per component, as traits on the same replicated components:

.. code-block:: cpp

   world.component<Position>()
       .add<ecs::Predict>()                                 // Predicted entities keep their own value
       .set(ecs::Interpolate::With(&LerpPosition));         // remote entities: Interpolated<Position>

   ecs::ClientConfig config;
   config.predictControlled = true;                         // what we control is Predicted
   world.set(ecs::Client{peer, config});

* **Interpolation.** Every received value of an interpolated component is kept; each
  ``ReceivePhase`` sets ``ecs::Interpolated<T>`` sampled at ``Timeline::interpolationTick``.
  Render ``Interpolated<T>``; ``T`` holds the newest value. Controlled and Predicted entities are
  not interpolated.
* **Prediction.** On a ``Predicted`` entity, ``T`` is the client's own simulation: the
  ``SimulatePhase`` systems run on it every frame at ``Timeline::simulationTick``. Confirmed
  server values are kept aside, and the value predicted for each tick is recorded. When a
  confirmed value encodes differently from the prediction for its tick, the client restores the
  confirmed state and runs the ``SimulatePhase`` systems again for every tick since, with each
  tick's recorded inputs (``Timeline::rollingBack`` is true meanwhile); beyond
  ``maxRollbackTicks``, or without ``SimulatePhase`` systems, it snaps to the newest confirmed
  value. Keep in ``SimulatePhase`` only what may run several times a frame.

Bandwidth
---------

``ClientBudget::mutationBytesPerPass`` (or ``ServerConfig::mutationBytesPerPass``) caps the mutation
bytes a client gets per pass. Entities that wait accumulate priority every pass by their
``ecs::ReplicationPriority`` (1 by default) and the highest accumulated go first, so nothing starves
and important entities update more often. Unchanged entities send nothing once acknowledged.

Sample
------

``Samples/EcsReplication`` is a small arena written as modules: ``arena::Protocol`` (types, traits
and the simulation, imported by both peers), ``arena::ServerGame`` and ``arena::ClientGame``.
Avatars are owned by their client and driven by inputs, predicted by their owner and interpolated
by the others; crates are streamed by distance; the nickname is owner-written and validated; the
server greets each client with a message. Run it with no argument for a server and two clients in
one process, or as ``server [port]`` and ``client host [port]``.

Limits
------

* ``ecs::Receive`` drains a raw ``RakPeerInterface`` and does not run beside ``MafiaNet::Server``
  / ``MafiaNet::Client``, which poll the same peer.
* A server pass costs what changed since the last one: observers collect the entities whose
  values, components, owner or visibility changed, and each client's pass visits only those,
  what entered or left its view, and what it has not acknowledged yet. A changed value is
  encoded once per pass and the bytes are shared by every client sent the same components
  (``Benchmarks/ecs_replication_bench.cpp`` measures the passes).
* A held simulation tick (when the client must slow down) simulates that tick again; lightyear
  stretches time instead.
* Replication is server-authoritative with owner writes; there is no peer-to-peer replication.
