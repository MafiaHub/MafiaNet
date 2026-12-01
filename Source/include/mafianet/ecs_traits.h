// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs_traits.h
/// \brief ECS replication: the traits a protocol sets on component entities. Part of
/// mafianet/ecs.h.
///
/// A protocol is a Flecs module that both peers import. It describes its types with Flecs
/// reflection and marks them with these traits:
///
/// \code
/// namespace game
/// {
/// struct Protocol
/// {
///     Protocol(flecs::world &world)
///     {
///         world.module<Protocol>();
///         world.import<MafiaNet::ecs::Replication>();
///         world.component<Position>().member<float>("x").member<float>("y")
///             .add<ecs::Replicate>().set(ecs::Interpolate::With(&Lerp)).add<ecs::Predict>();
///         world.component<Steering>().member<float>("wheel")
///             .set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
///         world.component<Drive>().member<float>("throttle").add<ecs::Input>();
///         world.component<Chat>().member<std::string>("text")
///             .set(ecs::Message{ecs::Direction::ClientToServer});
///     }
/// };
/// }
/// \endcode
///
/// The wire name of a type is its C++ name (the component's Flecs symbol): declare protocol
/// types in a named namespace so every compiler spells them alike.

#pragma once

#include "mafianet/ecs_components.h"

#include <flecs.h>

#include <cstdint>
#include <functional>

namespace MafiaNet
{
namespace ecs
{
/// Who receives a replicated component.
enum class Audience : uint8_t
{
	All,  ///< every client that sees the entity
	Owner ///< only the client that owns the entity
};

/// Who writes a replicated component.
enum class Writer : uint8_t
{
	Server, ///< the server; clients only receive it
	Owner   ///< the owning client; it is replicated upstream, validated, then to everyone else
};

/// Trait, on a component entity: the component replicates. All fields are part of the protocol
/// hash.
struct Replicate
{
	Audience audience = Audience::All;
	Writer writer = Writer::Server;
	/// Sent when the component is inserted (or the entity spawned), never as a mutation.
	bool once = false;
};

/// Trait, on a replicated server-written component entity: Predicted entities keep their locally
/// simulated value, and a confirmed value that differs from the prediction for its tick rolls
/// back and replays SimulatePhase.
struct Predict
{
};

/// Trait, on a replicated component entity: remote entities that are neither Controlled nor
/// Predicted present the component as Interpolated<T>, sampled at Timeline::interpolationTick.
struct Interpolate
{
	/// Sets Interpolated<T> on \a entity from two decoded values of T.
	std::function<void(flecs::entity entity, const void *from, const void *to, float fraction)> apply;

	template <class T>
	static Interpolate With(T (*lerp)(const T &from, const T &to, float fraction))
	{
		Interpolate trait;
		trait.apply = [lerp](flecs::entity entity, const void *from, const void *to, float fraction)
		{ entity.set<Interpolated<T>>({lerp(*static_cast<const T *>(from), *static_cast<const T *>(to), fraction)}); };
		return trait;
	}
};

/// Trait, on a Writer::Owner component entity (server): accepts or refuses each owner write
/// before it is applied, given the entity, the proposed value and the writing client entity.
/// Refusals are counted in ReplicationStats::ownerWritesRefused.
struct Validate
{
	std::function<bool(flecs::entity entity, const void *proposed, flecs::entity client)> accept;

	/// \a accept: bool(flecs::entity entity, const T &proposed, flecs::entity client).
	template <class T, class Accept>
	static Validate With(Accept accept)
	{
		Validate trait;
		trait.accept = [accept](flecs::entity entity, const void *proposed, flecs::entity client) -> bool
		{ return accept(entity, *static_cast<const T *>(proposed), client); };
		return trait;
	}
};

/// Trait, on a component entity: the component is an input (lightyear's ActionState). A client
/// sets it on an entity it controls every frame before SimulatePhase; it travels stamped with
/// Timeline::simulationTick, with redundancy, and the server sets it on the same entity for the
/// tick it was stamped for (with InputStatus). Rollbacks replay the recorded inputs.
struct Input
{
};

/// Delivery of a message type. Ordered server messages travel on the update stream, after the
/// spawns and changes of the same pass, so they never arrive before the entities they name.
enum class Channel : uint8_t
{
	Ordered,
	Unordered,
	Unreliable
};

enum class Direction : uint8_t
{
	ClientToServer, ///< SendToServer(); emitted on the sender's ConnectedClient entity
	ServerToClient  ///< SendToClients(); emitted on the client world's Client singleton
};

/// Trait, on a component entity: the type is a message. A received message is emitted as a
/// Flecs event of that type, with the message as the event's parameter:
///
/// \code
/// world.observer<const ecs::ConnectedClient>().event<Chat>().each(
///     [](flecs::iter &it, size_t row, const ecs::ConnectedClient &) {
///         const Chat &chat = *it.param<Chat>();   // sent by it.entity(row)
///     });
/// world.observer<const ecs::Client>().event<Notice>().each(          // on a client
///     [](flecs::iter &it, size_t, const ecs::Client &) { const Notice &n = *it.param<Notice>(); });
/// \endcode
struct Message
{
	Direction direction = Direction::ClientToServer;
	Channel channel = Channel::Ordered;
};
}
}
