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
``ReceivePhase``); removing it stops replication at once (inside a frame, when the frame's commands
are applied) and deletes the client or remote entities. Replication then holds nothing of the peer,
so the peer may be destroyed before the world: remove the role first. A world destroyed while it
still replicates detaches from its peer, which must then outlive it. If you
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
   relationship that targets it (beside ``MafiaNet::Server``, after ``PlayerLeft`` and
   ``ClientDisconnected``: see ``sharedPeer`` under Limits). Put per-client data on it: ``ecs::InterestObserver``,
   ``ecs::ClientBudget``, your player components. ``ecs::ReplicationStats`` is kept up to date on it.

   ``ecs::FindClient(world, guid)`` returns the entity of the connection with that guid, or 0, in
   constant time: use it when the guid comes from somewhere else (a packet, a plugin, a
   ``MafiaNet::Server`` player) instead of keeping your own map or scanning the clients. It finds
   the entity from the moment ``ecs::ConnectedClient`` is added, so also inside ``OnAdd`` and
   ``OnSet`` observers of ``ecs::ConnectedClient``, until replication handles the disconnect (with
   ``sharedPeer``, once the peer's poller has: see Limits). It
   returns 0 while replication deletes the entity (``OnRemove`` observers), once the server stopped,
   in a world that is not a running server, and for a client entity the game deleted itself.

   .. code-block:: cpp

      flecs::entity client(world, ecs::FindClient(world, guid));
      if (client)
          client.set(Account{name});                      // your per-client component

Initial snapshot
   A client knows when the world it joined is in: the ``ecs::SnapshotApplied`` singleton tag is
   added once every entity the server found visible to it at its first pass (after admission with
   ``requireAdmission``) has been spawned with its values, however many passes the spawn budget
   took. It is added once per session and removed when the session ends.

   .. code-block:: cpp

      world.observer().with<ecs::SnapshotApplied>().event(flecs::OnAdd).each([](flecs::iter &, size_t)
                                                                             { HideLoadingScreen(); });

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

Quantization
   Values travel bit-packed, as *lanes*: each reflected member becomes an integer of the bits it
   needs. A float member of a struct with the ``ecs::Quantize{precision}`` trait (the component,
   or a struct type it contains) travels as an integer of that precision: with bounds (the trait's
   ``min``/``max``, else the member's Flecs ``.range(min, max)``) in ``ceil(log2((max - min) /
   precision + 1))`` bits, clamped; without bounds as a signed integer. An integer member with a
   Flecs range takes the bits that range needs. A struct type of four floats with
   ``ecs::SmallestThree{bits}`` (a quaternion) travels as the index of its largest component and
   the other three in ``bits`` each. A ``std::vector`` registered with ``ecs::ReflectVector``
   travels element by element: a change is an edit of the list the client acknowledged, its
   elements matched by content (the next one, one copied from elsewhere, a changed one, an
   inserted one), or the whole list when that is smaller. An inventory of a hundred items costs
   its new or changed elements and a bit per kept one, whether items change, move, are inserted
   at the front or removed from the middle (Unreal's fast arrays, without element ids). Other strings, collections and opaque types travel whole, except
   the ``std::string`` members of a component with ``ecs::Token``: each string gets an id on the
   server and travels as that id, the string itself going to each client once, reliably, before
   the first value that uses it (Unreal Iris's NetTokens). Worth it for model and asset paths,
   kinds and names on entities that spawn often; only on server-written components. Strings no
   value has used for four delta windows (at least 64 passes) are reclaimed and their ids given to
   new strings, whose definitions go to every client again; ``ecs::TokenStats`` (a server
   singleton) counts the live strings and the reuses. All of it
   is part of the protocol hash.

.. code-block:: cpp

   world.component<Rotation>().member<float>("x").member<float>("y").member<float>("z")
       .member<float>("w").set(ecs::SmallestThree{10});   // 32 bits instead of 128
   world.component<Transform>()
       .member<float>("x").range(-8192, 8192)               // 21 bits at 1 cm
       .member<float>("y").range(-8192, 8192)
       .member<float>("z").range(-512, 1536)                // 18 bits
       .member<Rotation>("rotation")
       .set(ecs::Quantize{0.01})                            // centimetres
       .add<ecs::Replicate>();

Entity references
   On the wire an entity is its *network id*, which the server gives every ``Replicated`` entity
   (the ``ecs::NetworkId`` component, read-only). It is an index and a generation. Indices are
   small and dense: a freed one is given to a new entity once its quarantine is over, with the
   next generation, so no two entities ever have the same id. Among the entities a client has, an
   entity is named by its index alone (a few bits); the generation travels once with its spawn,
   and with the index wherever an id travels alone (a reference in a value or a message, an
   owner's write, an input), and only when it is not zero. Every received entity carries
   ``ecs::Remote{networkId}``, and
   ``ecs::FindRemote(world, id)`` finds it (or ``FindRemote(world, serverEntity)`` with a server
   world's entity, in-process). Reflected ``flecs::Entity`` members are mapped automatically; a
   reference to an entity the client has not received yet (or that is not replicated yet) maps to
   a placeholder that becomes that entity when it is spawned.

   The network id is the id both peers share, so a game needs no id component of its own:
   ``ecs::GetNetworkId(world, entity)`` gives it on either peer (on the server from the moment the
   entity is ``Replicated``, before its ``NetworkId`` component is set at the next pass), and
   ``ecs::FindByNetworkId(world, id)`` gives back the server's entity on a server and the mirror
   on a client. An id may be kept past its entity (a script's handle, a key in the game's tables,
   a client's late request): it then finds nothing, whichever entity has its index now.
   ``NetworkId::value`` is exact in a double (53 bits: a 32-bit index, a 21-bit generation), and
   equal to the index for an index never used before. An index that used all its generations is
   not given again.

Hand-written codecs
   The ``ecs::Codec`` trait replaces reflection for one type: ``Codec::Of<T>(write, read, id,
   version)`` for quantization or compression, ``Codec::Archive<T>()`` for a type with
   ``serialize(Ar&)`` (``mafianet/archive.h``), ``Codec::Bytes<T>()`` for the raw bytes of a
   trivially copyable type. Bump the version whenever an encoding changes. Hand-written codecs map
   entity references with ``ecs::WriteEntity`` / ``ecs::ReadEntity``. A changed
   value of a hand-written codec travels as one run of bytes, from the first that differs from the
   client's copy to the last (or whole, when that is smaller): prefer the quantization traits,
   which get per-member deltas.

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

The encoding (Gaffer on Games' snapshot compression, Quake 3, Unity Netcode, replicon's framing):

* Entities are named by network id, sorted, as gaps (a few bits each). An entry names its
  changed components as a bitmask or an index list, whichever is smaller; there are no
  per-component lengths.
* Each value is written lane by lane against a *baseline*: a changed bit, then a short zigzag
  difference (or the value). Spawns and insertions are encoded against the type's
  default-constructed value. Mutations are encoded against the value the client acknowledged last,
  which both sides keep for ``ServerConfig::deltaHistoryTicks`` ticks (32 by default; older, or 0,
  against defaults). A value with strings, collections or a hand-written codec is encoded against
  an older one too, when the client acknowledged the last mutation of the entity before the
  change. A steadily moving position costs a few bits per axis.
* ``ecs::Extrapolate`` on a component encodes it against a linear extrapolation of the client's
  last two acknowledged values (Unity Netcode's predictive delta compression): constant motion
  costs a bit per lane.
* An encoded entry is shared by every client that acknowledged the same ticks.

Visibility
----------

``ecs::ServerConfig::visibility`` sets the default: ``All`` (everything visible unless hidden)
or ``Whitelist`` (nothing visible unless revealed). Override it per client with relationships on
the entity; they do not fragment tables and go away with the client:

.. code-block:: cpp

   secretDoor.add<ecs::HiddenFrom>(clientEntity);
   questItem.add<ecs::VisibleTo>(clientEntity);

An entity that becomes invisible is despawned on that client; when it becomes visible again it is
spawned with its current state. With ``ecs::RetainOnClients`` it stays on the client instead,
paused, and catches up from what the client holds when it comes back (worth it for entities that
come and go often); ``HiddenFrom`` still despawns it. While it is paused nothing new of it is
sent, values or components: a component it gains meanwhile, or one a new audience would give the
client, is inserted when it comes back. A component the client may no longer have is still removed.

Viewer rules
   ``ecs::ViewerFilter`` on an entity is a rule replication evaluates for every client, those that
   connect later included, instead of pairs the game keeps per connection: ``ViewerFilter::Only({guids})``
   or ``ViewerFilter::AllExcept({guids})``. A client it does not admit is treated as with
   ``HiddenFrom`` (the owner still sees the entity; children follow; a retained entity is
   despawned). Set it again to change the rule, remove it to lift it.

   .. code-block:: cpp

      nameTag.set(ecs::ViewerFilter::AllExcept({playerGuid}));   // everyone but the player it follows
      privateNote.set(ecs::ViewerFilter::Only({a, b}));

What a client sees
   The server answers from what its last pass decided, every rule considered: ``ecs::IsVisibleTo(world,
   entity, client)`` (the client was sent the entity and holds it live, not paused),
   ``ecs::VisibleEntities(world, client, out)`` and ``ecs::VisibleClients(world, entity, out)``. A
   change made this frame shows after the next ``SendPhase``. Use them for game logic that must agree
   with replication (who can hear a sound, whom to send a message about an entity).

Admission
   A client is replicated to as soon as its protocol hash matches, before the game knows who it is.
   With ``ServerConfig::requireAdmission`` nothing reaches an authorized client (not what it owns,
   not ``AlwaysRelevant`` or ``VisibleTo`` entities) until the game adds ``ecs::Admitted`` to its
   connection entity; removing the tag despawns everything on that client, retained entities too.
   Broadcast messages skip clients not admitted, while ``ToClients::Only`` reaches them, for a login
   exchange. ``Delegated`` entities are not given to them.

   .. code-block:: cpp

      config.requireAdmission = true;
      // ... once the player logged in:
      flecs::entity(world, ecs::FindClient(world, guid)).add<ecs::Admitted>();

Component audiences
~~~~~~~~~~~~~~~~~~~

Visibility decides which entities a client gets. Which of an entity's components it gets is the
component's audience: every client that sees the entity (``Audience::All``, the default), its
owner alone (``Audience::Owner``), or the clients on the same side as the entity:

.. code-block:: cpp

   struct Team {};                                         // the game's relationship
   world.component<Health>().add<ecs::Replicate>()
       .add<ecs::VisibleAmong>(world.id<Team>());          // health bars are for the team

   soldier.add<Team>(red);                                 // the entity's side
   clientEntity.add<Team>(red);                            // the connection's side

* A ``VisibleAmong`` component goes to the clients whose connection entity shares a target of the
  relationship with the entity, and to the entity's owner. The others get the entity without the
  component, as if it did not have it: nothing of it is sent to them, so nothing can be read out
  of the traffic.
* An entity or a client can have several targets (a spectator added to both teams); an entity with
  none shows the component to its owner only.
* When the entity or the client changes sides (the pair is added or removed, or its target
  deleted), the component is inserted on the client with its current value, or removed. It costs
  a check of the entity, or of the entities the client knows that have such a component.
* It is the server's rule alone: nothing on the wire, not part of the protocol hash. The
  relationship itself is the game's and is not replicated.

Hierarchies
-----------

A replicated entity whose parent is replicated too has the same parent on the clients:

.. code-block:: cpp

   flecs::entity car = world.entity().add<ecs::Replicated>().set(Transform{});
   flecs::entity wheel = world.entity().add<ecs::Replicated>().set(Transform{}).child_of(car);
   driver.child_of(car);                        // gets in: the clients see the driver under the car
   driver.remove(flecs::ChildOf, car);          // gets out

* The parent is ``ChildOf`` or Flecs' ``Parent`` component on the server; a client always gets
  ``ChildOf`` (read it with ``entity.parent()``). It travels with the entity's spawn and whenever
  it changes, a bit when there is none. A parent that is not ``Replicated`` is not sent: the child
  has no parent on the clients, until the parent becomes replicated.
* A child is visible to a client exactly when its parent is (lightyear's ``ReplicateLike``): the
  wheels of a car out of view are not sent, whatever their own ``Spatial``, ``VisibleTo`` or the
  visibility policy say. Up the hierarchy, an entity the client owns is visible with everything
  under it, an entity ``HiddenFrom`` the client is hidden with everything under it, and the root
  decides the rest with its own rules. Hierarchies deeper than 64 levels are cut there.
* Spawns are written by network id, so a child can arrive before its parent (in the same update,
  or passes earlier when a spawn budget defers the parent). It has no parent until the parent is
  spawned, then goes under it: no placeholder is made for a parent.
* Deleting a parent on the server deletes its children (Flecs), and all are despawned. A client
  deletes the children with the parent, once what it presents has reached their despawn.
* A client can keep a child whose parent leaves its view: its own entity (``OwnedBy`` it) is always
  visible. The child then stays, without a parent, and goes back under the parent when that is
  spawned again. Entities the game itself put under a remote entity are deleted with it, as Flecs
  does.
* Transforms are the game's: replication carries the relationship, not a local-to-world rule. A
  child's replicated position is whatever the server's component holds (relative to its parent,
  if that is what the game stores).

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

Limiting client messages
~~~~~~~~~~~~~~~~~~~~~~~~

Every client message is decoded and emitted as an event on the game thread, so a server should
bound how many each client may send. ``ServerConfig::messageRateLimit`` is an ``InboundRateLimit``,
the type and meaning of the peer's limit on application messages (:doc:`player-server`), applied
by replication to its own messages, which the peer's limit never counts:

.. code-block:: cpp

   ecs::ServerConfig config;
   config.messageRateLimit.messages_per_second = 20;   // sustained rate, per client
   config.messageRateLimit.burst = 40;                 // accepted at once above it
   config.messageRateLimit.flood_per_second = 200;     // more than this in one second is a flood
   config.messageRateLimit.flood_action = FloodAction::Disconnect;
   config.messageRateLimit.flood_reason = "flood";     // sent to the client, opaque to MafiaNet
   world.set(ecs::Server{peer, config});

   // One client on other terms: its limit replaces the server's (a default one exempts it).
   client.set(ecs::ClientMessageLimit{trusted});

* Each client has a token bucket: it starts full with ``burst`` messages (``messages_per_second``
  when ``burst`` is zero) and refills at ``messages_per_second``. ``flood_per_second`` counts the
  client's messages in a one-second window, dropped ones included; the message that crosses it
  starts a flood, which drops the rest of that window.
* Every ``ClientToServer`` message counts, of any type and channel, one budget for all of a
  client's message types. Server messages, owner updates, inputs and acknowledgements do not.
* The limit is checked before the message is decoded. A message over it is dropped: no event is
  emitted, and **the sender is not told**. That holds on ``Ordered`` and ``Unordered`` channels
  too: reliable delivery ends at the transport, which had delivered the message, so it is not
  resent, and later ``Ordered`` messages are still emitted in order. Size the limit above what an
  honest client sends, or have the server answer what must not be lost so the client can retry.
* ``ReplicationStats::messagesRateLimited`` counts the messages a client lost and
  ``messageFloods`` the floods it started, on its ``ConnectedClient`` entity.
* With ``FloodAction::Disconnect`` a flood also closes the connection, as the peer's limit does:
  the client receives ``ID_DISCONNECTION_NOTIFICATION`` followed by ``flood_reason``; the server's
  peer reports ``ID_DISCONNECTION_NOTIFICATION`` with the same reason and
  ``DisconnectCause::InboundFlood`` (``ReceivedPacket::disconnectCause`` in ``ReceivedPackets``),
  and on a shared peer ``MafiaNet::Server`` reports ``PlayerLeft`` and ``ClientDisconnected`` with
  ``LeaveReason::InboundFlood`` and the reason as their detail. From the flood on nothing the
  client sends is applied. Its ``ConnectedClient`` entity, and what it owns, stay until the peer
  reports the close: when the client acknowledged the notification, or the connection timed out
  (with ``sharedPeer``, until the peer's poller has handled that close: see Limits). A later
  connection of the same GUID is a new client, with a full budget.
* The limit is off at zero (the default) and may be changed while the server runs, by setting
  ``ecs::Server`` again; a client's budget carries over. A ``burst`` without a rate is ignored.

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

* ``InterestObserver::camera`` (optional) is a second place the client sees from, with the same
  radii: a spectator, drone, free or scope camera away from the avatar (FiveM's camera focus).
  Rates and tiers measure distances from the nearer of the two.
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

A connection is known by its guid before its client entity exists (the session layer reported it,
replication has not run since). ``ecs::SetOwner(world, entity, guid)`` adds ``OwnedBy`` at once
when the client entity exists, and otherwise, if the peer has that connection, sets
``ecs::OwnerGuid{guid}``: the next pass that finds the connection's entity turns it into
``OwnedBy``, and it is removed if the connection ends first. ``UNASSIGNED_PEER_GUID`` gives the
entity back to the server.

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
  caps the weight it may simulate. A client the server has not heard from for
  ``DelegationPolicy::graceMs`` (its replication loop froze: clients send a keepalive every second)
  loses what it simulates at the next election and is not elected until it is heard again, as
  FiveM force-migrates entities whose owner went silent.

Time and inputs
---------------

The client keeps an ``ecs::Timeline`` singleton, updated every ``ReceivePhase``:

* ``serverTick``: the server tick as received now, from the measured tick duration (``tickMs``) and
  every tick that arrives (the server sends a small heartbeat when nothing else carries the tick).
* ``interpolationTick``: a clock of its own that follows ``serverTick`` from
  ``ClientConfig::interpolationDelayTicks`` and twice the measured jitter behind. It advances with
  time at a rate within ``ClientConfig::interpolationSlew`` (5%) of 1
  (``Timeline::interpolationScale``) and never steps or goes back, short of a resync: corrections
  of the server estimate do not show as hitches. Remote entities are presented there, or earlier
  (see below).
* ``simulationTick``: the tick the client simulates this frame, ahead of the server by the round
  trip plus ``ClientConfig::inputMarginTicks``. The server reports how early inputs actually
  arrive and the client steers this tick to keep that margin (skipping or holding a tick, or
  snapping on a large error). With ``ClientConfig::stretchTime`` it stretches time instead:
  ``Timeline::tickScale`` (0.9 to 1.1) says how much longer or shorter the game should make its
  next fixed steps, and a tick is repeated or skipped only past a 6-tick drift
  (``Timeline::adjustedTicks`` counts them), as lightyear and Unity Netcode do::

     accumulator += frameSeconds;
     while (accumulator >= step * timeline.tickScale)
     {
         accumulator -= step * timeline.tickScale;
         world.progress();
     }

* **Input delay.** With ``ClientConfig::inputDelayTicks`` (0 by default) an input made now is
  for the tick that many ticks ahead. The client simulates that tick with it then, the server has
  it that much earlier, and the client simulates that much less far ahead of the server:
  mispredictions are fewer and replay fewer ticks, for that much latency between pressing and
  seeing (fighting and racing games trade a few ticks this way). Between frames the input
  components hold what the game wrote, whether it writes them every frame or when they change;
  during ``SimulatePhase`` they hold the input of the tick simulated. Until the first delayed
  input's own tick, that input stands for the ticks before it on both peers. A delay longer than the
  client's lead only makes the inputs reach the server earlier: the client stays ahead of what it
  receives. Keep it below ``ServerConfig::maxInputLeadTicks``.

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
Inputs for an entity the client does not own are ignored. ``InputStatus::viewTick`` is the server
tick the client presented the other entities at when it made those inputs (its
``Timeline::interpolationTick``): see `Lag compensation`_.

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
  ``ReceivePhase`` sets ``ecs::Interpolated<T>`` sampled at the entity's presented tick.
  Render ``Interpolated<T>``; ``T`` holds the newest value. Controlled and Predicted entities are
  not interpolated. An entity at rest on a value is not set again until what it presents changes
  (Flecs runs OnSet observers on every ``set``, even of an equal value), so OnSet observers of
  ``Interpolated<T>`` see each change once; ``ecs::Presentation`` is set every frame.

  * **Origin time.** A value written by an owner (``Writer::Owner``: a game that simulates the
    entity, as in a multiplayer mod) is dated by its owner: each owner update says when the owner
    read the values, on a clock that follows server time, and the server relays that time with
    them. The other clients place the value there, so an entity moving at a constant speed is
    presented at a constant speed whatever the owner's uplink did to each datagram. The server
    keeps origin times within ``ServerConfig::maxOwnerLagTicks`` of its tick, never in its future
    and never going back for one owner (``ReplicationStats::originAdjusted`` counts what it had to
    adjust); a value the server writes itself (a correction, a teleport) is dated by its tick.
    The origin time costs one byte per relayed update of an entity with owner-written values
    (``Ecs_OwnedAvatars`` measures it: 5.9 bytes per avatar update instead of 4.9).
  * **Per-entity delay.** An entity is presented at ``interpolationTick`` less its own delay: how
    late its values are when they arrive (an owner's uplink) plus
    ``ClientConfig::interpolationIntervalRatio`` (1.2) of its update interval (rate bands, tiers,
    ``SendInterval``), beyond the delay everything has. The delay moves slowly, like the clock,
    and is capped by ``ClientConfig::interpolationMaxDelayTicks`` (16): an entity updated less
    often than that allows is not smoothed across its whole interval. An entity the server
    writes every tick has none.
  * **Rests and gaps.** A value is moved to from the moment it was known, not from the previous
    value's time: after a rest (or lost updates) the entity moves over the ticks that are left
    and shows no jump.
  * **Teleports.** ``ecs::Interpolate::With(&Lerp, &Discontinuous)`` takes a second function,
    ``bool(const T &from, const T &to, float ticks)``: when it says two consecutive values are
    not a motion, the older one is presented until the newer one's time.
  * **Despawns.** An interpolated entity that is despawned (or leaves the client's view) is
    presented in the past: it stays, tagged ``ecs::Despawning`` and still interpolated, until what
    is presented reaches the despawn, then it is deleted. ``ecs::FindRemote`` no longer returns
    it; if the entity comes back meanwhile, the waiting one is deleted at once and a new one
    spawned.
  * **Curved motion.** ``ecs::Interpolate::With(&Lerp).Smooth()`` presents the path as a curve
    through its values instead of straight lines between them: between two values it follows
    the parabola through them and the value before. A vehicle cornering at a low update rate
    (a far rate band, ``SendInterval``) stays on its lane: on a circle with a value every 23
    degrees, the path is four times closer to the circle than its chords. It costs nothing on
    the wire and adds no delay. The lerp is called with fractions outside ``[0, 1]`` and must
    extrapolate for them.
  * **Extrapolation.** ``.ExtrapolateFor(ticks)`` keeps an entity moving when the presented time
    passes its newest value (updates lost, an owner whose connection stalled): on, the way it
    reached that value, for at most ``ticks``, then back to the newest value over as many, where
    it stays. A few lost updates are not seen at all. An entity that stops does not overshoot:
    its owner (or the server) says it is at rest with the same value at a later time. When
    values come again, what is shown joins them over ``ClientConfig::interpolationBlendTicks``
    (6): the values are followed at once, offset by what is left of the distance, so nothing
    jumps and nothing lags. The lerp is called with fractions above 1.
  * **A new owner.** An owner's times only go forward, so a newer value dated before the last
    ones comes from another owner whose clock or uplink differs. What the previous owner said
    from that time on is dropped, and what is shown joins the new owner's values with the same
    blend (``ReplicationStats::presentedHandoffs``). The lerp given to ``Interpolate::With`` must
    therefore go on along the same line outside ``[0, 1]`` and never clamp its fraction.
  * **Entities the game moves itself.** In a multiplayer mod the engine runs each remote
    entity's physics and animation, and the mod steers it instead of setting its transform.
    ``Interpolated<T>`` is then the target, and ``ecs::Presentation``, set on every presented
    entity each frame, says how to get there:

    .. code-block:: cpp

       world.system<const ecs::Interpolated<Transform>, const ecs::Presentation>("Steer")
           .each([](flecs::entity e, const ecs::Interpolated<Transform> &target, const ecs::Presentation &how) {
               if (how.snapped)
                   Game::Place(e, target.value);        // a first value, a teleport: no motion to it
               else
                   Game::SteerTo(e, target.value);      // velocity toward it; the engine does the rest
               if (how.staleTicks > 30)
                   Game::Idle(e);                       // nothing heard for a while: at rest, or gone quiet
           });

    ``snapped`` also covers a teleport passed within one long frame.

    ``tick`` is the server time presented, ``delayTicks`` the entity's own delay,
    ``extrapolatedTicks`` how much of what is shown is a guess, ``blending`` whether a blend is
    running. ``ReplicationStats`` counts extrapolated entity-frames, placed values and handoffs
    (``presentedExtrapolated``, ``presentedSnaps``, ``presentedHandoffs``).
  * **Clock resyncs.** When the server's tick is far from where the client has it (the 32-bit
    tick wrapped, or the client stalled for long), the interpolation clock is set to it
    (``Timeline::interpolationResyncs``). The times of the values kept mean nothing on the new
    clock: every entity keeps its newest value, is placed on it (``snapped``), and its delay is
    measured afresh.
  * **A server that hitches.** A server whose game stops for a moment and goes on from the tick
    it was at, or runs the ticks it missed at once, moves its ticks against its time. The client
    takes a tick more than 8 ticks ahead of the others at once, and ticks behind once they have
    stayed behind for 4 frames (one late datagram is the network's doing): the tick rate it
    measured stands, and the presentation restarts once, as above.
  * **Cost.** Presenting is client work only: about 0.2 microseconds per interpolated entity per
    frame, 0.3 with a curve and extrapolation (``Ecs_ClientPresent``: 2,000 entities moving every
    tick add 0.4 to 0.6 ms to a frame).
* **Prediction.** On a ``Predicted`` entity, ``T`` is the client's own simulation: the
  ``SimulatePhase`` systems run on it every frame at ``Timeline::simulationTick``. Confirmed
  server values are kept aside, and the value predicted for each tick is recorded. When a
  confirmed value encodes differently from the prediction for its tick, the client restores the
  confirmed state and runs the ``SimulatePhase`` systems again for every tick since, with each
  tick's recorded inputs (``Timeline::rollingBack`` is true meanwhile); beyond
  ``maxRollbackTicks``, or without ``SimulatePhase`` systems, it snaps to the newest confirmed
  value. Keep in ``SimulatePhase`` only what may run several times a frame. Only the components
  the server sent for a tick are compared with the prediction: one that did not change says
  nothing against it.
* **Local state.** A replay starts from the restored tick, so everything the simulation reads
  must be what it was then. What is replicated is; what the simulation keeps beside it (a
  cooldown, an ammunition count, a random state) is not, unless its component has the
  ``ecs::PredictLocal`` trait:

  .. code-block:: cpp

     world.component<Cooldown>().add<ecs::PredictLocal>();            // not replicated
     world.component<Dice>().add(flecs::Singleton).add<ecs::PredictLocal>();

  On ``Predicted`` entities, on the entities the client spawned with ``PreSpawned``, and for a
  singleton component, the client records such a component every tick and a rollback that replays
  restores it: its value, or its absence (a component the prediction added since is removed, one
  it removed is put back). Without the trait a replay counts the replayed ticks twice in that
  state. The component must be one Flecs can copy; nothing of it travels, a server ignores the
  trait, and it is not part of the protocol hash. A rollback that snaps instead of replaying
  leaves local state as it is.
* **Correction.** A rollback changes the prediction at once, and an entity shown from it jumps.
  With ``ClientConfig::correctionTicks`` (0, off, by default), the ``Predict`` components that also
  have ``Interpolate`` get ``Interpolated<T>`` on ``Predicted`` entities: the prediction plus what
  is left of the last rollback's error, which shrinks to nothing over that many ticks (lightyear's
  correction). ``T`` stays the simulation's; render ``Interpolated<T>`` where an entity has it and
  ``T`` otherwise (a shot this client spawned is shown from ``T`` until the server adopts it, unless frame interpolation is on). It is set after ``SimulatePhase`` (in ``flecs::PreStore``), from the same lerp.

  .. code-block:: cpp

     ecs::ClientConfig config;
     config.predictControlled = true;
     config.correctionTicks = 8;                    // a misprediction is joined over 8 ticks

Predicted spawns
~~~~~~~~~~~~~~~~

A projectile fired by an input should appear when the player fires, not a round trip later
(lightyear's ``PreSpawned``). Spawn it in a ``SimulatePhase`` system that both peers run, with
``ecs::PreSpawned``:

.. code-block:: cpp

   world.system<const Fire, const Position>("FireShots").kind<ecs::SimulatePhase>().each(
       [](flecs::entity shooter, const Fire &fire, const Position &p) {
           if (!fire.pressed)
               return;
           // The shooter's network id tells its shots from another shooter's in the same tick.
           const uint64_t id = shooter.has<ecs::NetworkId>() ? shooter.get<ecs::NetworkId>().value
                                                             : shooter.get<ecs::Remote>().networkId;
           shooter.world().entity().add<ecs::Replicated>().set(ecs::PreSpawned{id}).set(p).set(Shot{40});
       });

* The client that predicts the shooter shows its shot at once. The server spawns its own, and
  its spawn carries the shot's key: the tick being simulated when ``PreSpawned`` was set (the
  server's ``ReplicationTick + 1``, the client's ``Timeline::simulationTick``) and the salt. The
  client's shot *becomes* the server's entity (``Remote``, ``Predicted``) instead of a second one
  appearing; the server's values are then checked against what was predicted for their tick, as
  for any prediction, and a difference rolls back.
* The salt must tell apart the entities spawned in one tick that could be confused: the shooter's
  network id, and a shot index when one input fires several.
* A shot the server never spawns (it refused the input, or decided otherwise) is deleted once the
  server is ``ClientConfig::predictionTimeoutTicks`` (16) past its tick. One the server spawns
  later than that (a spawn budget, interest) arrives as an ordinary spawn.
* A rollback that replays deletes the shots spawned after the restored tick, which the replay
  spawns again, and restores the older ones to what was predicted for that tick. A replay that
  spawns a shot the server already adopted spawns nothing: the duplicate is deleted once the
  replay is over. A rollback that snaps instead (past ``maxRollbackTicks``, or without
  ``SimulatePhase`` systems) leaves the shots the server has not adopted as they are, until their
  adoption or timeout.
* Shots the server has not adopted belong to the session: they are deleted when the client stops
  or its connection ends.
* A value that names the shot before its spawn arrives (the shooter's ``LastShot``, sent in the
  same update) makes the client a placeholder for it. The client's own shot still becomes the
  server's: the placeholder is deleted and the entity references that named it (reflected
  ``flecs::Entity`` members of replicated components) name the shot, with an ``OnSet`` for each
  component changed. References inside collections or opaque types are not repointed.
* A replay that starts before a predicted entity existed (a correction from before the shot's
  tick, arriving after its adoption) leaves it out (disabled) until the tick of its first
  confirmed value, which it starts from: it is not moved through ticks it did not exist in.

Predicted despawns
~~~~~~~~~~~~~~~~~~

The shot should also disappear when it hits, not a round trip later (lightyear's prediction
despawn). Where the simulation both peers run decides an entity is gone, add
``ecs::PredictedDespawn`` instead of deleting it:

.. code-block:: cpp

   world.system<const Position>("HitWalls").with<Shot>().kind<ecs::SimulatePhase>().each(
       [](flecs::entity shot, const Position &p) {
           if (Game::HitsAWall(p))
               shot.add<ecs::PredictedDespawn>();
       });

* The tag brings ``flecs::Disabled`` with it: from then on no query sees the entity, the
  simulation's and the renderer's included.
* The server deletes the entity at the end of its tick (``SendPhase``), which despawns it on the
  clients as any deletion does. So does a world that is neither server nor client.
* A client keeps the entity, disabled, until the server's despawn arrives and deletes it. Kept, a
  misprediction can be undone; the client removes the tag and enables the entity again when

  * a rollback replays from before the despawn: the replay despawns it again if it still happens
    (the entity is simulated up to that tick, as the first time);
  * the server sends a value of the entity for the tick of the despawn or a later one: it still
    had it then. A ``Predicted`` entity rolls back to that value; one the client does not predict
    takes it as usual;
  * the server has not despawned it once it is ``ClientConfig::predictionTimeoutTicks`` (16) past
    the tick of the despawn (an entity whose values do not change says nothing otherwise).

* An entity replication does not know of (an effect local to the client) is deleted at the end of
  the frame, as is anything given the tag before the client is authorized.
* Observers do not see disabled entities by default: to react to the tag itself, build the
  observer with ``.query_flags(EcsQueryMatchDisabled)``.

Frame interpolation
~~~~~~~~~~~~~~~~~~~

A game that renders more often than it ticks (a 30 Hz simulation on a 144 Hz display) would show
every entity moving in steps. With ``ClientConfig::frameInterpolation``, call
``ecs::PresentFrame`` before rendering, with how far the frame is into the next tick:

.. code-block:: cpp

   ecs::ClientConfig config;
   config.frameInterpolation = true;

   accumulator += frameSeconds;
   for (; accumulator >= step; accumulator -= step)
       world.progress();                                           // the ticks due
   ecs::PresentFrame(world, static_cast<float>(accumulator / step));
   Render(world);                                                  // reads Interpolated<T>

* Every ``Interpolated<T>`` is then that fraction of the way from what the tick before the last
  showed to what the last tick showed, with the component's lerp (lightyear's
  ``FrameInterpolate``). As any fixed-step interpolation, it shows one tick behind.
* It covers what ticks present: remote entities (their interpolation, extrapolation and blends,
  entities lingering after their despawn included) and ``Predicted`` entities, which get
  ``Interpolated<T>`` for their ``Predict`` components that have ``Interpolate`` (the corrected
  value with ``correctionTicks``, the prediction without). The entities this client spawned with
  ``PreSpawned`` get it too, before the server adopts them. Render ``Interpolated<T>`` where an
  entity has it, ``T`` otherwise.
* A value is not blended from one it does not continue: one first shown at the last tick, a
  teleport (the discontinuity given to ``Interpolate::With``), or an entity placed that tick
  (``Presentation::snapped``) is shown as it is.
* The values are written in place: no ``OnSet`` between ticks, nothing allocated per frame. The
  next tick puts its own value back at the start of ``ReceivePhase``, so the systems from there
  on and what ticks show are the same with or without frames. A system that runs before it
  (``flecs::OnStart``, ``flecs::OnLoad``) still reads the last frame's.
* It costs a copy of each presented value per tick and one lerp per value and frame.

Lag compensation
----------------

A client shows the others in the past (``Timeline::interpolationTick``), so when its player aims
at an entity, the server's entity has moved on. With the ``ecs::LagCompensate{ticks}`` trait on a
replicated component, the server keeps its values for that many ticks, on the time clients
present them at (the tick the server set them for, or the origin time of an owner's update), and
``ecs::Rewind<T>(world, entity, tick)`` gives one as it was at a server tick, interpolated with
the component's ``Interpolate`` lerp (without one, the value it held then).

.. code-block:: cpp

   world.component<Hitbox>().member<float>("x").member<float>("y")
       .add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpHitbox)).set(ecs::LagCompensate{32});

   // Server, while simulating the shooter's input: where was the target on its screen?
   world.system<const Fire, const ecs::InputStatus>("Hits").kind<ecs::SimulatePhase>().each(
       [&](flecs::entity shooter, const Fire &fire, const ecs::InputStatus &status) {
           if (auto hitbox = ecs::Rewind<Hitbox>(world, target, status.viewTick))
               if (Hits(fire, *hitbox))
                   Damage(target);
       });

* ``InputStatus::viewTick`` is the tick the client presented the others at when it made the
  inputs. Each input carries it, as a lag behind its own tick (a bit when it is the newer
  input's), and a repeated input keeps the one it was made with.
* An entity a client presents further back than the others (an owner-written one whose owner's
  uplink is slow, one updated seldom: ``Presentation::delayTicks``) is rewound best to the
  ``Presentation::tick`` the client read when it aimed: send it in the input or in a message.
* A tick further back than ``LagCompensate::ticks`` is refused (empty), so a client cannot ask
  for any past it likes; a tick at or past the newest value gives the current one. A tick when
  the entity did not have the component (removed, not added yet) is empty too, and a rewind never
  interpolates across such a gap. Ticks wrap like ``ReplicationTick``; a view tick from before the
  wrap may be below zero.
* A missed input keeps the previous one, and ``InputStatus::viewTick`` stays that input's. An
  entity with several input types has one view: that of the inputs that arrived for the tick (all
  made at that tick, with the same view), or, when none did, the newest of those kept.
* An entity that gets the component back with ``add<T>()`` rewinds to the value it was constructed
  with from then on, like one given it with ``set()``.
* Values are kept as set, not quantized, and the rewind interpolates between them in a straight line: a
  client that showed the entity curved (``Smooth()``), extrapolated or blending sees it a little
  elsewhere.

Bandwidth
---------

Quantize what you replicate and keep deltas on (the default) first: they do the most. Then:

Send rates
   ``ServerConfig::rateBands`` (``{distance, everyTicks}``, sorted) slows far entities down for each
   client: an entity with ``Spatial`` at that distance or farther from the client's
   ``InterestObserver`` sends its changes once every ``everyTicks`` ticks (the latest value, due
   ticks staggered), with or without the interest grid. ``ecs::SendInterval{ticks}`` caps one
   entity (Unity Netcode's ``MaxSendRate``). Clients interpolate between updates.

Proximity tiers
   ``ServerConfig::rankTiers`` (``{count, everyTicks}``) ranks each client's view by distance (with
   the interest grid) and updates its tiers at their own rates: ``{{32, 1}, {64, 2}, {0, 4}}`` sends
   the 32 nearest every tick, the next 64 every 2nd, the rest every 4th. Unlike distance bands, a
   crowd costs the same whatever its density: in ``Ecs_CityServer`` with 1,000 players crowded in a
   300 m square, tiers halve the bandwidth (249 to 136 kbit/s per player) and the server time
   (140 to 62 ms on 8 threads).
   The ranking is a score, not just the distance: the client's own entities come first,
   ``ReplicationPriority`` divides the distance, and with ``ServerConfig::rankFacing`` and
   ``InterestObserver::facing`` what the player looks at goes before what is behind them (an entity
   straight behind counts ``1 + rankFacing`` times as far), as Unreal Iris's field-of-view
   prioritizer does. Same bytes, spent where the player looks.
   By default the view is ranked again only when it changes, entities spawn, ownership changes or
   the observer turns, so a player walking up to a still observer keeps the tier it had when far.
   ``ServerConfig::rankIntervalTicks`` ranks every view again at least that often (each client on
   its own phase, so a crowd of clients does not rank on the same pass) and
   ``ServerConfig::rankMoveDistance`` as soon as the observer or its camera moved that far. A
   ranking is one pass over the client's view (O(view)); every 10 to 30 passes is plenty.
   ``ClientBudget::tierScale`` multiplies a client's tier intervals (at most 255 ticks) for a slow
   or metered link, and ``ServerConfig::adaptiveTierScaleMax`` fits it to the link by itself: every
   16 passes the client's update rate drops by a quarter of the share of its mutation messages the
   transport dropped unsent (they expire after two passes queued, before a saturated link's queue
   grows), or by 30% while more than ``adaptiveTierQueueBytes`` are queued, and climbs by 1/16 of the
   full rate when nothing was dropped. The farther tiers pay first: the nearest keeps its interval
   until the others are stretched by the maximum. Until it stayed calm for 64 samples, a congested
   client also gets one mutation message per interval of the nearest tier (3 passes at most) instead
   of one a pass, at the same update rates, so less of its link goes to datagram headers.
   ``ReplicationStats::tierScale`` shows the factor in use and ``ReplicationStats::tierRanks`` how
   many times the client's view was ranked.

Budgets
   ``ClientBudget::mutationBytesPerPass`` (or ``ServerConfig::mutationBytesPerPass``) caps the
   mutation bytes a client gets per pass. Entities that wait accumulate priority every pass by their
   ``ecs::ReplicationPriority`` (1 by default) and the highest accumulated go first, so nothing
   starves and important entities update more often. Unchanged entities send nothing once
   acknowledged.

Compression
   ``ServerConfig::compressMessages`` entropy-codes update and mutation messages (an adaptive range
   coder over their bits) and sends them that way only when smaller: a third less on top of the
   rest, at a CPU cost per client and message. Measure before turning it on for many clients.

Inputs
   Each redundant input repeated in an input message costs one bit when it equals the newer one.

Measuring
   ``ecs::ReplicationStats`` counts messages and bytes per client. With
   ``ServerConfig::componentStats``, ``ecs::ComponentTraffic`` adds, per replicated component, the
   values sent and the bits they took (changes, and spawns or insertions), on each
   ``ConnectedClient`` and summed as a world singleton: the component to quantize harder is the one
   at the top. What the messages carry beyond the values (ids, masks, baselines, headers) is the
   difference with ``ReplicationStats``. It costs about 5% of the pass; leave it off in production.

Many clients
   A pass costs, per client, what that client has due. A changed value is offered only to the
   clients that know the entity (a reverse index) and waits in each client's send wheel for the
   tick its rate makes it due (the Replication Graph's frequency buckets): what is not due costs
   nothing. With ``ServerConfig::executor`` each client's whole pass (its view, spawns, update and
   mutations), the recording of changed values and the interest grid's rebuilds run on your
   threads. With thousands of moving observers, let them rebuild their visible sets every few
   passes on small moves (``ecs::GetInterestGrid(world)->SetObserverRefresh(4, 0.5f)``).
   Acknowledgements are applied by each client's own pass and changed values offered by shards
   of clients, so the serial part of a pass stays small; the server's grid skips sorting views it
   does not need ordered (``InterestGrid::SetOrdered(false)``).
   ``Ecs_CityServer``, 5,000 players on an 8 km map (300 m view), 500 vehicles, 1,000 static
   meshes, particle effects, 8 threads, proximity tiers: spread out (~30 visible each) 13 ms per
   pass and 47 kbit/s per player at 30 Hz; with 500 of them in a 300 m square, 19 ms and 71 kbit/s;
   with 1,000 there (~1,000 visible each for them), about 40 ms and 136 kbit/s. ``Ecs_GameServer`` (300
   players who all see each other) takes 2.7 ms per pass on 8 threads, 12 ms on one.

``Benchmarks/ecs_replication_bench.cpp``'s ``Ecs_GameServer`` (300 players who all see each other,
100 vehicles, 500 static objects, 200 NPCs, ~534 moving per tick) measures it: 15.2 KB per client
per tick with plain floats, 7.3 KB with the quantization traits, 3.2 KB with deltas, 2.1 KB with
``Extrapolate`` (547 kbit/s at 30 Hz), 1.5 KB with rate bands, 1.2 KB compressed (the first wire
format took 24.7 KB with plain floats).

Events for what replication decides
-----------------------------------

Replication emits an event when it decides something on its own. Observe them like messages: the server's are on
the ``ConnectedClient`` entity, the client's on the ``ecs::Client`` singleton.

.. code-block:: cpp

   serverWorld.observer<const ecs::ConnectedClient>().event<ecs::EnteredView>().each(
       [](flecs::iter &it, size_t row, const ecs::ConnectedClient &) {
           sendDetails(it.entity(row), it.param<ecs::EnteredView>()->entity);
       });
   clientWorld.observer<const ecs::Client>().event<ecs::Mispredicted>().each(
       [](flecs::iter &it, size_t, const ecs::Client &) {
           const auto &event = *it.param<ecs::Mispredicted>();
           ++mispredictions[event.component];
       });

.. list-table::
   :header-rows: 1
   :widths: 24 12 64

   * - Event
     - Side
     - When
   * - ``EnteredView``, ``LeftView``
     - server
     - The client was sent the spawn or the despawn of ``entity``. With ``RetainOnClients``, pausing it is leaving
       and resuming it is entering. ``LeftView`` may name a deleted entity. A client that disconnects gets none.
   * - ``OwnerWriteRefused``
     - server
     - An owner's value was not applied: ``UnknownEntity``, ``NotOwner``, ``StaleAuthority``, ``NotOwnerWritten``,
       ``Validation`` or ``OwnershipLost``. The first three are normal for a moment after a deletion, a change of
       owner or a ``CorrectOwner``: values were on their way.
   * - ``MessageFlood``
     - server
     - The client crossed ``messageRateLimit.flood_per_second`` with ``FloodAction::Drop``, once per window.
   * - ``RecordRejected``
     - both
     - A record did not decode or is not one this side takes: ``record`` says which kind, ``type`` the component,
       message or input when it is known.
   * - ``ProtocolMismatch``
     - both
     - The two sides registered different protocols; the connection closes. Has both hashes.
   * - ``Mispredicted``
     - client
     - The server's value of a predicted component for ``tick`` differed from the prediction. One per component and
       correction. ``replayed`` is false when the entity was placed instead of simulated again; ``component`` is 0
       when the client predicted a despawn the server did not make.

They are emitted when ``ReceivePhase`` or ``SendPhase`` has finished its work, so an observer may change the world,
delete the client or stop replication. An event type nobody observes is not recorded at all.
``OwnerWriteRefused``, ``RecordRejected`` and ``MessageFlood`` together are capped at ``MaxReportsPerFrame`` (64) a
frame per client, since a client decides how many it causes; ``ReplicationStats`` counts all of them.

To find what differs after a ``ProtocolMismatch``, write ``ecs::DescribeProtocol(world)`` to a file on each side and
diff them. It has one line per component, message and input:

.. code-block:: text

   protocol 5f0c62d1a94be733 wire=6
   component game.Health audience=all writer=server values=[int] layout=8c1f0a77d2e94b05
   message game.Chat to=server channel=ordered values=[reflected] layout=01b7e35c9fd24a68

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

* By default ``ecs::Receive`` drains the peer itself. Beside ``MafiaNet::Server`` /
  ``MafiaNet::Client`` (or any other poller), set ``ServerConfig::sharedPeer`` /
  ``ClientConfig::sharedPeer`` on ``&server.transport()``: replication then takes its own packets
  through a peer plugin as the session layer polls, sees connections come and go alongside it,
  and leaves session admission to it. Replication handles what the plugin took in its next
  ``ReceivePhase``: a connection's entity exists, and ``ecs::FindClient`` finds it, from the first
  ``world.progress()`` after the ``poll()`` that reported the connection. Inside that poll's
  ``PlayerJoined`` the new connection is therefore not found yet: ``ecs::FindClient`` returns 0,
  or, for a GUID that was connected before and whose previous entity is not deleted yet (its leave
  was reported earlier in the same poll), that previous connection's entity.

  On a server the two layers let go of a connection in a fixed order: the ``ConnectedClient``
  entity is deleted by the first ``ReceivePhase`` after the poller has deallocated the closure's
  packet (``ID_DISCONNECTION_NOTIFICATION`` or ``ID_CONNECTION_LOST``), never before.
  ``MafiaNet::Server`` deallocates it when ``PlayerLeft`` and ``ClientDisconnected`` have run, so
  both handlers find the entity alive and can put the leave reason on it, whatever the
  ``PollBudget``. While a budgeted ``poll()`` keeps the closure parked behind the connection's
  earlier packets, the entity stays without ``AuthorizedClient``: replication to the connection
  stopped when it closed, ``Delegated`` entities it simulated go to another client or back to
  the server, what else it owned stays owned until the entity goes, and ``ReplicationStats``
  keeps its last values. ``ecs::FindClient`` returns that entity all the while, in every frame
  the closure is parked and inside ``PlayerLeft`` and ``ClientDisconnected``, and 0 from the
  ``ReceivePhase`` that deletes it (also in the entity's ``OnRemove`` observers). If the same
  GUID connects again meanwhile, the new
  connection gets its entity (and its replication handshake is answered) once the old one is
  deleted: there is at most one ``ConnectedClient`` per GUID, and ``ecs::FindClient`` returns the
  old connection's entity until that ``ReceivePhase``, which deletes it and creates the new one,
  and the new connection's after it. A connection closed for a message flood
  (``ServerConfig::messageRateLimit``) leaves the same way, with ``LeaveReason::InboundFlood``.
  A poller of your own gets the same
  order by deallocating a closure's packet after it has acted on it; one that deallocates it
  first sees the entity deleted by the next ``ReceivePhase``.
* A server pass costs what changed since the last one: observers collect the entities whose
  values, components, owner or visibility changed, and each client's pass visits only those,
  what entered or left its view, and what it has not acknowledged yet. Encoded entries are shared
  by every client that acknowledged the same ticks.
* Delta baselines cost memory: the server keeps each changing component's quantized values for
  ``deltaHistoryTicks`` ticks, a client those it received for twice that.
* Replication is server-authoritative with owner writes; there is no peer-to-peer replication.
* What a client may make the server do is bounded per record, and per second only for messages
  (``ServerConfig::messageRateLimit``, off by default). Owner updates and inputs have no rate
  limit of their own. An input record is decoded into a buffer of at most ``maxInputLeadTicks``
  ticks per owned entity and input type, and one input is applied per tick whatever was sent. An
  owner update applies its values when it arrives: each one accepted runs the component's
  validator and the game's ``OnSet`` observers, as often as the owner sends them, though only
  the latest value is replicated at the next pass. Bound what a validator and those observers
  cost, or count updates per client there (``ReplicationStats::ownerWrites``).
