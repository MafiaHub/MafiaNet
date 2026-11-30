ECS replication
===============

MafiaNet replication is ECS-first. The game's ``flecs::world`` *is* the replicated state: there
are no replica classes, no ``Serialize()`` overrides and no object registry. You declare which
component types replicate, tag the entities that should, and write your game as Flecs systems.
The design follows `bevy_replicon <https://github.com/simgine/bevy_replicon>`_ and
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

Roadmap
-------

The ECS stack replaces ``ReplicaManager3``, ``ReplicationManager``, ``SnapshotReplica`` and
``NetworkIDManager``, which are removed. Following replicon and lightyear, the next pieces are:

* Interest management: ``InterestGrid`` driven from a spatial component and observer components on
  client entities (radius, virtual world/dimension, category limits, dependencies).
* Authority: client-owned entities and owner-authored components replicated upstream, server
  validation, and delegated simulation (``ElectSimulator``).
* Inputs, a tick-synchronized timeline, client prediction with rollback, and snapshot
  interpolation of remote entities, as opt-in rules on the same components.
* Bandwidth: per-client budgets and priority accumulation.
* Sessions as entities: ``ecs::Receive`` drains a raw ``RakPeerInterface``; it does not run beside
  ``MafiaNet::Server`` / ``MafiaNet::Client``, which poll the same peer. Session admission
  (requests, player numbers, kicks) moves onto client entities.
