ECS replication
===============

MafiaNet replication is ECS-first. The game's ``flecs::world`` *is* the replicated state: there
are no replica classes, no ``Serialize()`` overrides and no object registry. You declare which
component types replicate, tag the entities that should, and write your game as Flecs systems.
The core follows `bevy_replicon <https://github.com/simgine/bevy_replicon>`_; interest,
authority, inputs, prediction and interpolation follow
`lightyear <https://github.com/cBournhonesque/lightyear>`_.

Header: ``mafianet/ecs.h``. Flecs (v4.2) is a public dependency of MafiaNet; see
:ref:`ecs-build` for how to share one Flecs with your game.

Quick start
-----------

.. code-block:: cpp

   #include "mafianet/ecs.h"
   namespace ecs = MafiaNet::ecs;

   struct Position { float x, y; };                    // trivially copyable: raw bytes
   struct Health
   {
       int value;
       std::string label;
       template <class Ar> void serialize(Ar &ar) { ar & value & label; }
   };

   // Shared by both peers (order does not matter, names do):
   void RegisterProtocol(flecs::world &world)
   {
       ecs::Replicate<Position>(world, "Position");
       ecs::Replicate<Health>(world, "Health");
   }

   // Server
   flecs::world world;
   RegisterProtocol(world);
   ecs::StartServer(world, *serverPeer);               // a started, listening peer
   world.entity().add<ecs::Replicated>().set(Position{1, 2}).set(Health{100, "hero"});
   while (running)
       world.progress();                               // Receive (OnLoad) ... Send (OnStore)

   // Client
   flecs::world world;
   RegisterProtocol(world);
   ecs::StartClient(world, *clientPeer);
   clientPeer->Connect(host, port, nullptr, 0);
   while (running)
       world.progress();                               // replicated entities carry ecs::Remote

``StartServer`` / ``StartClient`` import ``ecs::Module``, which adds two systems: ``Receive``
in ``flecs::OnLoad`` drains the peer, ``Send`` in ``flecs::OnStore`` replicates what your systems
changed during the frame. If you do not use ``world.progress()``, call ``ecs::Receive(world)``
and ``ecs::Send(world)`` yourself.

The model
---------

Components are the unit of replication
   ``ecs::Replicate<T>(world, name, codec)`` declares a rule. The default codec sends nothing for
   an empty type (a tag), uses ``serialize(Ar&)`` when ``T`` has one (see ``mafianet/archive.h``),
   and otherwise copies the bytes of a trivially copyable ``T``. Pass an ``ecs::Codec<T>`` for
   quantization, compression or entity references. At most 64 replicated components.

Entities opt in
   Only entities with ``ecs::Replicated`` are sent, with every registered component they have.
   Removing the tag despawns the entity on clients and keeps it on the server.

Connections are entities
   The server spawns one entity per connection with ``ecs::ConnectedClient`` (its guid and
   address). Once the client's protocol hash matches, ``ecs::AuthorizedClient`` is added and
   replication to it starts. The entity is deleted when the connection ends. Put per-client data
   on it: ``ecs::ClientVisibility``, your player components, anything.

Change detection
   A component change is replicated when Flecs reports it: ``set<T>()``, or a write through
   ``ensure<T>()`` / ``get_mut<T>()`` followed by ``modified<T>()``. A raw write through a
   reference without ``modified<T>()`` is not seen (as in Bevy, where only ``DerefMut`` marks a
   change). Insertions and removals are always detected.

Protocol hash
   Both peers must register the same component and message names with the same codec ids and
   versions. The hash is compared in the handshake; on a mismatch the client's
   ``ecs::ClientStatus`` becomes ``Rejected`` and the server closes the connection. Bump
   ``Codec::version`` whenever an encoding changes.

What travels
------------

Replication runs once per ``Send()`` and increments ``ecs::ReplicationTick``. For every
authorized client it produces two streams, the same split replicon uses:

Updates (reliable, ordered)
   Spawns with every component, despawns, component insertions and removals, and ``Ordered``
   server messages, in server order. A spawn always carries the full current state, so a late
   joiner or a client regaining visibility starts consistent.

Mutations (unreliable, acknowledged)
   New values of components the client already has, packed into datagram-sized messages. The
   client acknowledges every mutation message; until an acknowledgement covers a change, the
   server keeps resending the *latest* value of every component changed since the client's last
   acknowledged tick. A lost mutation is therefore repaired by a later one, never retransmitted
   stale. A mutation carries the tick of the last update the server had sent, and the client
   holds it back until that update arrived, so a mutation never lands before its entity's spawn.
   A mutation older than one already applied to an entity is ignored.

Entity references
   On the wire an entity is the server's entity id. The client keeps a server-to-client map
   (``ecs::FindRemote``) and every received entity carries ``ecs::Remote{serverEntity}``. A codec
   writes a reference with ``ecs::WriteEntity`` and reads it with ``ecs::ReadEntity``, which maps
   it; a reference to an entity the client has not received yet maps to a placeholder that becomes
   that entity when it is spawned.

.. code-block:: cpp

   struct Target { flecs::entity_t entity; };
   ecs::Codec<Target> codec;
   codec.id = "target";
   codec.write = [](const Target &t, MafiaNet::BitStream &out, const ecs::WriteContext &)
   { ecs::WriteEntity(out, t.entity); };
   codec.read = [](Target &t, MafiaNet::BitStream &in, ecs::ReadContext &context)
   { return ecs::ReadEntity(in, context, t.entity); };
   ecs::Replicate<Target>(world, "Target", codec);

A read function must return ``false`` on malformed input and never assert: it reads what a peer
sent. ``ReadArchive::Good()`` reports truncated input for archive-based codecs.

Visibility
----------

``ecs::ServerConfig::visibility`` sets the default: ``All`` (everything visible unless hidden)
or ``Whitelist`` (nothing visible unless revealed). Override it per client on the client entity:

.. code-block:: cpp

   clientEntity.ensure<ecs::ClientVisibility>().Set(secretDoor, false);

An entity that becomes invisible is despawned on that client; when it becomes visible again it is
spawned with its current state.

Messages
--------

Typed messages, registered like components (part of the protocol hash):

.. code-block:: cpp

   struct Chat { std::string text; template <class Ar> void serialize(Ar &ar) { ar & text; } };
   ecs::AddClientMessage<Chat>(world, "Chat");                    // client -> server
   ecs::AddServerMessage<Announce>(world, "Announce");           // server -> client

   ecs::SendToServer(clientWorld, Chat{"hi"});
   ecs::SendToClients(serverWorld, Announce{1});                              // everyone
   ecs::SendToClients(serverWorld, Announce{2}, ecs::ToClients::Only(client));
   ecs::SendToClients(serverWorld, Announce{3}, ecs::ToClients::AllExcept(client));

   // Read them in a system: cleared at the start of every Receive().
   if (auto *chat = serverWorld.try_get<ecs::ClientMessages<Chat>>())
       for (const auto &m : chat->received)   // m.client is the ConnectedClient entity
           ...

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
on each client entity; entities without ``Spatial`` follow the visibility policy as before.

.. code-block:: cpp

   ecs::ServerConfig config;
   config.interest = {{0, 0}, {4096, 4096}, 64};              // min, max, cell size
   ecs::StartServer(world, *peer, config);

   car.set(ecs::Spatial{{x, y}});                               // move it: set it again
   car.set(ecs::InterestScope{dimension, category, range, priority});
   beacon.add<ecs::AlwaysRelevant>();                          // any distance, same dimension
   passenger.set(ecs::RelevantWith{car.id()});                // visible wherever the car is
   clientEntity.set(ecs::InterestObserver{{x, y}, 150, 180});  // enter / leave radius

* A client without ``InterestObserver`` sees no spatial entity. ``InterestObserver::dimension``
  and ``InterestScope::dimension`` separate virtual worlds (``VIRTUAL_WORLD_GLOBAL`` sees all).
* ``ClientVisibility`` overrides still win, and a client always sees what it owns.
* ``ecs::GetInterestGrid(world)`` exposes the grid for category limits, distance bands
  (``SetDistanceIntervals``: far entities get mutations less often), observer refresh and look-ahead.
* ``ClientBudget::spawnsPerPass`` (or ``ServerConfig::spawnsPerPass``) spreads spawns over passes,
  owned and nearest first. ``ServerConfig::executor`` rebuilds observers on your thread pool.

Authority
---------

Following lightyear's ``ControlledBy``/``Controlled``, the server gives a client control of an
entity with ``ecs::Owner{clientEntity}``; the owner's copy gets ``ecs::Controlled``. Every change of
owner (and every correction) starts a new authority epoch.

A rule's ``RuleOptions`` decide who writes and who receives it:

.. code-block:: cpp

   using ecs::RuleOptions, ecs::Audience, ecs::Writer;
   ecs::Replicate<Steering>(world, "Steering", RuleOptions{Audience::All, Writer::Owner});
   ecs::Replicate<Inventory>(world, "Inventory", RuleOptions{Audience::Owner, Writer::Server});

   // Server: refuse what the owner may not write.
   ecs::ValidateOwnerWrites<Steering>(world, [](flecs::entity car, const Steering &s, flecs::entity client)
   { return std::abs(s.angle) <= 45; });

   // Client: just write it, in any system.
   car.set(Steering{12});

* ``Writer::Owner`` components written by the owner (``set`` / ``modified``) are sent upstream
  unreliably, acknowledged, and resent with the latest value until acknowledged. The server
  accepts them only from the current owner with the current epoch, runs the validator, applies
  them, and replicates them to everyone else; they are not echoed back to the owner.
* ``Audience::Owner`` components reach only the owner; they are inserted and removed as the
  owner changes.
* ``ecs::CorrectOwner(world, entity)`` starts a new epoch and makes the owner adopt the server's
  values of its owner-written components (a teleport, an anti-cheat correction).
* When the owner disconnects, ``Owner`` is removed: the server has authority again.
* ``ecs::Delegated{policy}`` on a spatial entity lets the server elect its owner among nearby
  observers with ``ElectSimulator`` (acquire and release ranges, stickiness, weights), re-elected
  every ``ServerConfig::delegationInterval`` passes; ``ecs::SimulationCapacity`` on a client entity
  caps the weight it may simulate.

Time and inputs
---------------

The client keeps an ``ecs::Timeline`` singleton, updated by every ``Receive()``:

* ``serverTick``: the server tick as received now, from the measured tick duration (``tickMs``) and
  every tick that arrives (the server sends a small heartbeat when nothing else carries the tick).
* ``interpolationTick``: ``serverTick`` minus ``ClientConfig::interpolationDelayTicks`` and twice
  the measured jitter; remote entities are presented there.
* ``simulationTick``: the tick the client simulates this frame, ahead of the server by the round
  trip plus ``ClientConfig::inputMarginTicks``. The server reports how early inputs actually
  arrive and the client steers this tick to keep that margin (skipping or holding a tick, or
  snapping on a large error).

Inputs are lightyear's ``ActionState``: declare them on both peers, set them on the client every
frame, read them on the server on the tick they were stamped for.

.. code-block:: cpp

   ecs::AddInput<Drive>(world, "Drive");

   // Client, in a system: the input for Timeline::simulationTick.
   ecs::SetInput(world, Drive{throttle, steer});

   // Server, in a system: the input for the tick being simulated (ReplicationTick + 1).
   if (auto *drive = clientEntity.try_get<ecs::ActionState<Drive>>())
       Simulate(car, drive->value);     // drive->fresh is false when it was late and repeated

Each input message repeats the last ``inputRedundancy`` inputs, so a lost datagram is covered by
the next one; each tick of ``inputMarginTicks`` survives one more consecutive loss.

Prediction and interpolation
----------------------------

Both are client-side, opt-in per component, on top of the same replicated components:

.. code-block:: cpp

   ecs::Interpolate<Position>(world, &LerpPosition);   // remote entities: Interpolated<Position>
   ecs::Predict<Position>(world);                       // Predicted entities keep their own value

   ecs::ClientConfig config;
   config.predictControlled = true;                     // what we control is Predicted
   ecs::SetRollbackStep(world, [](flecs::world &w, uint32_t tick)
   {
       // simulate one tick of the Predicted entities, with ecs::GetInput<Drive>(w)
   });

* **Interpolation.** Every received value of an interpolated component is kept in
  ``ConfirmedHistory<T>``; each ``Receive()`` writes ``Interpolated<T>`` sampled at
  ``Timeline::interpolationTick``. Render ``Interpolated<T>``; ``T`` holds the newest value.
  Controlled and Predicted entities are not interpolated.
* **Prediction.** On a ``Predicted`` entity, ``T`` is the client's own simulation: run your game
  systems on it every frame at ``Timeline::simulationTick`` with ``GetInput``. Confirmed server
  values go to ``ConfirmedHistory<T>`` instead of ``T``, and the value predicted for each tick is
  kept in ``PredictionHistory<T>``. When a confirmed value encodes differently from the prediction
  for its tick, the client restores the confirmed state and replays the ticks since with the
  rollback step (``Timeline::rollingBack`` is true meanwhile); without a step, or beyond
  ``maxRollbackTicks``, it snaps to the newest confirmed value.

Bandwidth
---------

``ClientBudget::mutationBytesPerPass`` (or ``ServerConfig::mutationBytesPerPass``) caps the mutation
bytes a client gets per pass. Entities that wait accumulate priority every pass by their
``ecs::ReplicationPriority`` (1 by default) and the highest accumulated go first, so nothing starves
and important entities update more often. Unchanged entities send nothing once acknowledged.

Sample
------

``Samples/EcsReplication`` is a small arena: avatars owned by their client and driven by inputs,
predicted by their owner and interpolated by the others, crates streamed by distance, and a
validated owner-written nickname. Run it with no argument for a server and two clients in one
process, or as ``server [port]`` and ``client host [port]``.

Limits
------

* ``ecs::Receive`` drains a raw ``RakPeerInterface`` and does not run beside ``MafiaNet::Server``
  / ``MafiaNet::Client``, which poll the same peer.
* Change tracking is per entity and component; the server visits every replicated entity per
  client per pass (no archetype skipping yet).
* Replication is server-authoritative with owner writes; there is no peer-to-peer replication.
