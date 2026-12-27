// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs.h
/// \brief ECS-first replication: the game's flecs::world is the replicated state.
///
/// \details Modelled on bevy_replicon (replication) and lightyear (interest, authority, inputs,
/// prediction, interpolation), written the Flecs way: the library is a module, a protocol is a
/// module, replication rules are traits on component entities, values travel through Flecs
/// reflection, ownership and visibility are relationships, roles are singletons, messages are
/// events, and the game's simulation is a phase.
///
/// \code
/// namespace game
/// {
/// struct Position { float x, y; };
///
/// struct Protocol                                        // imported by both peers
/// {
///     Protocol(flecs::world &world)
///     {
///         world.module<Protocol>();
///         world.import<MafiaNet::ecs::Replication>();
///         world.component<Position>().member<float>("x").member<float>("y").add<MafiaNet::ecs::Replicate>();
///     }
/// };
/// }
///
/// world.import<game::Protocol>();
/// world.set(MafiaNet::ecs::Server{peer});                // server
/// world.entity().add<MafiaNet::ecs::Replicated>().set(game::Position{1, 2});
///
/// world.set(MafiaNet::ecs::Client{peer});                // client, then peer->Connect(...)
///
/// while (running) world.progress();                      // ReceivePhase ... SimulatePhase ... SendPhase
/// \endcode
///
/// Model:
/// - **Connections are entities.** The server creates one entity per connection (ConnectedClient),
///   adds AuthorizedClient once the protocol hashes match and destroys it on disconnect. Per-client
///   state (interest, budgets, stats) are components on that entity; FindClient() gives it from
///   the connection's guid.
/// - **Protocol.** Components with the Replicate trait replicate; Input and Message traits declare
///   inputs and messages. Both peers import the same protocol module; a protocol hash over the
///   names, traits and reflected layouts, checked in the handshake, rejects mismatches.
/// - **Change detection.** A write is replicated when Flecs reports it: set<T>(), or a write
///   through ensure<T>()/get_mut<T>() followed by modified<T>(). Insertions and removals are
///   detected from the entity's type.
/// - **Two streams.** Updates (spawns, despawns, insertions, removals, authority, ordered server
///   messages) are reliable and ordered. Mutations (new values of components the client already
///   has) are unreliable and acknowledged; the latest value is resent until acknowledged, and a
///   mutation never applies before the update it depends on.
/// - **Interest.** Spatial entities are streamed through an InterestGrid against InterestObserver
///   components on client entities; (VisibleTo, client) and (HiddenFrom, client) override it.
/// - **Authority.** (OwnedBy, client) gives a client control of an entity (it gets Controlled).
///   Writer::Owner components are written by that client and replicated upstream, validated by
///   the server, then to everyone else. Delegated elects the owner by proximity.
/// - **Time.** The client Timeline estimates the server tick, presents remote entities at an
///   interpolation tick and simulates its own at a simulation tick ahead of the server, so that
///   inputs stamped with it reach the server in time. Inputs, prediction with rollback and
///   interpolation build on it.
///
/// Threading: everything runs on the thread that calls world.progress().

#pragma once

#include "mafianet/ecs_codec.h"
#include "mafianet/ecs_components.h"
#include "mafianet/ecs_events.h"
#include "mafianet/ecs_traits.h"
#include "mafianet/export.h"

#include <flecs.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace MafiaNet
{
struct Packet;
class InterestGrid;

namespace ecs
{
/// The library module: registers the components, traits, relationships and phases, Flecs
/// reflection for std::string, and the Receive / Send systems. Import it from your protocol
/// module. Its Flecs path is mafianet.ecs.
struct RAK_DLL_EXPORT Replication
{
	explicit Replication(flecs::world &world);
};

/// Server: who receives a message.
struct ToClients
{
	enum class Mode : uint8_t
	{
		Broadcast, ///< every authorized client
		Direct, ///< only \a client
		BroadcastExcept ///< every authorized client but \a client
	};
	Mode mode = Mode::Broadcast;
	flecs::entity_t client = 0;

	static ToClients All() { return {}; }

	static ToClients Only(flecs::entity_t client) { return {Mode::Direct, client}; }

	static ToClients AllExcept(flecs::entity_t client) { return {Mode::BroadcastExcept, client}; }
};

namespace detail
{
RAK_DLL_EXPORT bool QueueServerMessage(flecs::world &world, flecs::entity_t type, const void *message, ToClients target);
RAK_DLL_EXPORT bool QueueClientMessage(flecs::world &world, flecs::entity_t type, const void *message);
/// Test and fuzzing seam: handles \a packet as if ReceivePhase had taken it from the peer.
RAK_DLL_EXPORT void HandlePacket(flecs::world &world, const Packet &packet);
RAK_DLL_EXPORT bool RewindValue(flecs::world &world, flecs::entity_t entity, flecs::entity_t component, double tick, void *out);
} // namespace detail

/// Client, with ClientConfig::frameInterpolation: call it when rendering between two ticks, with
/// how far the frame is into the next tick (the game's accumulator over its step, 0 to 1; clamped).
/// Every Interpolated<T> is set to that \a fraction of the way from what the tick before the last
/// showed to what the last tick showed, with the component's lerp; a value first shown at the last
/// tick, or a teleport (Interpolate's discontinuity, Presentation::snapped), is shown as it is. The
/// values are written in place, without OnSet, and the next tick puts its own back at the start of
/// ReceivePhase (a system before it, in flecs::OnLoad, still reads the last frame's). Does nothing
/// in a world that is not such a client.
///
///     accumulator += frameSeconds;
///     for (; accumulator >= step; accumulator -= step)
///         world.progress();
///     ecs::PresentFrame(world, static_cast<float>(accumulator / step));
///     Render(world);                                  // reads Interpolated<T>
RAK_DLL_EXPORT void PresentFrame(flecs::world &world, float fraction);

/// Server: the value of \a entity's T (a replicated component with the LagCompensate trait) as it
/// was at server tick \a tick, which may be fractional: interpolated with the Interpolate lerp
/// when T has one, else the value it held then. Empty when the server is not running, T is not
/// kept, or \a tick is further back than LagCompensate::ticks or before the entity had T. A tick
/// at or past the newest value gives the current one.
template <class T>
std::optional<T> Rewind(flecs::world &world, flecs::entity entity, double tick)
{
	T value{};
	if (detail::RewindValue(world, entity.id(), world.component<T>().id(), tick, &value))
	{
		return value;
	}
	return std::nullopt;
}

/// Server: encodes \a message (a ServerToClient Message type) for \a target now; it is sent by the
/// next SendPhase, after that pass's updates. \return false when M is not a ServerToClient
/// message, the server is not running, or a Direct target is not an authorized client.
template <class M>
bool SendToClients(flecs::world &world, const M &message, ToClients target = ToClients::All())
{
	return detail::QueueServerMessage(world, world.component<M>().id(), &message, target);
}

/// Client: encodes \a message (a ClientToServer Message type) now; it is sent to the server by
/// the next SendPhase. \return false when M is not a ClientToServer message or the client is not
/// authorized. True says the message was queued, not that the server will act on it: a server
/// with a ServerConfig::messageRateLimit drops the messages over it without telling the client,
/// on any channel.
template <class M>
bool SendToServer(flecs::world &world, const M &message)
{
	return detail::QueueClientMessage(world, world.component<M>().id(), &message);
}

/// Client: the local entity replicating the server entity with \a id, or 0.
RAK_DLL_EXPORT flecs::entity_t FindRemote(flecs::world &world, NetworkId id);
/// Client: the local entity replicating \a serverEntity (a server world's entity, for a server and
/// a client in one process: tests, tools), or 0.
RAK_DLL_EXPORT flecs::entity_t FindRemote(flecs::world &world, flecs::entity serverEntity);
/// The network id both peers know an entity by, to use as the game's shared entity id. Server: the
/// id of a Replicated entity, from the moment it is tracked (before the pass that sets its NetworkId
/// component). Client: the id of the server entity a remote entity (or placeholder) replicates. Zero
/// for any other entity, and in a world that is not a running server or client. An id is never
/// given twice (see NetworkId): keep it as long as you like, it names its entity or nothing.
RAK_DLL_EXPORT NetworkId GetNetworkId(flecs::world &world, flecs::entity_t entity);
/// The entity with network id \a id, on either peer: on a server its Replicated entity, on a client
/// FindRemote(world, id). 0 when none: also for the id of an entity that is gone, whoever has its
/// index now.
RAK_DLL_EXPORT flecs::entity_t FindByNetworkId(flecs::world &world, NetworkId id);
/// Server: the ConnectedClient entity of the connection with \a guid, or 0: the world is not a
/// running server, no such connection, or it ended. A lookup in the index replication keeps, in
/// constant time. The entity is returned from the moment its ConnectedClient is added (OnAdd and
/// OnSet observers of ConnectedClient find it) until replication handles the disconnect: it is
/// no longer returned while replication deletes the entity (OnRemove observers get 0), after the
/// server stopped, or if the game deleted the entity itself. Replication sees a connection, and its
/// end, in ReceivePhase. With ServerConfig::sharedPeer a connection is found from the first
/// ReceivePhase after the poll that reported it, so not yet inside that poll's handlers
/// (MafiaNet::Server's PlayerJoined), and an ended one until the first ReceivePhase after the poller
/// deallocated the closure's packet: MafiaNet::Server does that once PlayerLeft and
/// ClientDisconnected have run, so both find the entity, also when a PollBudget made the leave wait
/// several polls (the entity is then returned all that time, without AuthorizedClient). A guid
/// that connects again while its previous connection's entity lives gives that entity until the
/// ReceivePhase that deletes it and creates the new connection's, and the new one from then on.
RAK_DLL_EXPORT flecs::entity_t FindClient(flecs::world &world, PeerGuid guid);
/// Server: whether \a entity is visible to the client of ConnectedClient entity \a client, as the
/// last pass decided, everything considered (interest, the visibility policy, VisibleTo, HiddenFrom,
/// ViewerFilter, ownership, hierarchy, admission): the client was sent its spawn and has it live,
/// not paused out of view (RetainOnClients). False for anything else, and when the world is not a
/// running server. A change takes effect at the next SendPhase.
RAK_DLL_EXPORT bool IsVisibleTo(flecs::world &world, flecs::entity_t entity, flecs::entity_t client);
/// Server: every entity IsVisibleTo() \a client, into \a out (cleared first; no order).
RAK_DLL_EXPORT void VisibleEntities(flecs::world &world, flecs::entity_t client, std::vector<flecs::entity_t> &out);
/// Server: the ConnectedClient entity of every client \a entity IsVisibleTo(), into \a out (cleared
/// first; no order).
RAK_DLL_EXPORT void VisibleClients(flecs::world &world, flecs::entity_t entity, std::vector<flecs::entity_t> &out);
/// Server: gives \a entity to the connection with \a guid: (OwnedBy, client) at once when its
/// ConnectedClient entity exists, else ecs::OwnerGuid when the peer has the connection (it becomes
/// (OwnedBy, client) once the entity does, or is dropped when the connection ends first).
/// UNASSIGNED_PEER_GUID gives the entity back to the server (removes both). \return false, and
/// changes nothing, when the world is not a running server or no such connection exists.
RAK_DLL_EXPORT bool SetOwner(flecs::world &world, flecs::entity entity, PeerGuid guid);
/// Server: the interest grid, for settings beyond the components (category limits, distance
/// bands, observer refresh, look-ahead); null when interest is off or the server is not running.
RAK_DLL_EXPORT InterestGrid *GetInterestGrid(flecs::world &world);
/// The hash peers compare in the handshake, over the protocol registered so far (frozen once
/// replication starts); 0 when it cannot be built (ProtocolError says why).
RAK_DLL_EXPORT uint64_t ProtocolHash(flecs::world &world);
/// The ReceivePhase and SendPhase work, for a world driven without world.progress(): call
/// Receive() before the game's systems and Send() after them (SimulatePhase systems still run
/// during rollbacks).
RAK_DLL_EXPORT void Receive(flecs::world &world);
RAK_DLL_EXPORT void Send(flecs::world &world);
} // namespace ecs
} // namespace MafiaNet
