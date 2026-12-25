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
	All, ///< every client that sees the entity
	Owner ///< only the client that owns the entity
};

/// Relationship trait, on a replicated component entity, to a relationship of the game's:
/// `world.component<Health>().add<ecs::VisibleAmong>(world.id<Team>())`. The component then goes
/// only to the clients whose connection entity shares a target of that relationship with the
/// entity (the soldier has (Team, red): the clients with (Team, red) get its Health), and to the
/// entity's owner. The others see the entity without the component, as if it did not have it;
/// when a client or the entity changes sides the component is inserted or removed on the client.
/// Server-side only: it costs nothing on the wire and is not part of the protocol hash. A
/// component is either Audience::Owner or VisibleAmong, not both.
struct VisibleAmong
{
};

/// Who writes a replicated component.
enum class Writer : uint8_t
{
	Server, ///< the server; clients only receive it
	Owner ///< the owning client; it is replicated upstream, validated, then to everyone else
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

/// Trait, on a struct type (a component, or a struct one contains): floats travel as integers of \a precision
/// (a value is rounded to the nearest multiple). With bounds (this trait's min < max, else the
/// member's Flecs `.range(min, max)`), a float takes ceil(log2((max - min) / precision + 1)) bits and
/// is clamped to the bounds; without bounds it travels as a signed integer of \a precision. It
/// applies to the float members that struct declares (Flecs 4 creates no member entities to put
/// a trait on). Integers with a Flecs range travel in the bits that range needs (clamped).
///
/// \code
/// world.component<Position>()
///     .member<float>("x").range(-4096, 4096)
///     .member<float>("y").range(-4096, 4096)
///     .member<float>("z").range(-64, 1024)
///     .set(ecs::Quantize{0.01f})             // centimetres: x and y 20 bits, z 17
///     .add<ecs::Replicate>();
/// \endcode
struct Quantize
{
	double precision = 0.01;
	double min = 0, max = 0;
};

/// Trait, on a struct type of four float members (a quaternion x, y, z, w): it travels as the
/// index of its largest component and the other three in \a bits each ("smallest three"). The
/// quaternion should be normalized.
struct SmallestThree
{
	uint8_t bits = 10;
};

/// Trait, on a server-written replicated component entity: its std::string members travel as
/// small ids the server gives them, and each client receives every string itself once (Unreal
/// Iris's NetTokens). For strings that repeat: model and asset paths, kinds, names; keep free
/// text in another component. A string no value has used for a while is reclaimed and its id
/// given to a new one (ecs::TokenStats counts them). Not for
/// owner-written components, inputs or messages (the server refuses to start).
/// \code
/// world.component<Look>().member<std::string>("model").member<uint32_t>("tint").add<ecs::Replicate>().add<ecs::Token>();
/// \endcode
struct Token
{
};

/// Trait, on a replicated component entity: mutations are encoded against a linear extrapolation
/// of the client's last two acknowledged values instead of the last one, so steady motion costs a
/// few bits (Unity Netcode's predictive delta compression). Worth it for values that change
/// steadily every tick (positions in motion, timers); for others it can cost more.
struct Extrapolate
{
};

/// Trait, on a replicated server-written component entity: Predicted entities keep their locally
/// simulated value, and a confirmed value that differs from the prediction for its tick rolls
/// back and replays SimulatePhase.
struct Predict
{
};

/// Trait, on a component that is not replicated: state the simulation keeps beside the replicated
/// values (a cooldown, an ammunition count, a random state) is part of the prediction. On Predicted
/// entities, on the entities a client spawned with PreSpawned, and for a singleton component
/// (flecs::Singleton), the client records it every tick and a rollback that replays restores it to
/// what it was at the restored tick: its value, or its absence (a component the prediction added
/// since is removed, one it removed is put back). Without it a replay starts from the state the
/// client had got to and counts the replayed ticks twice. The component must have a value Flecs can
/// copy. Nothing travels, and it is not part of the protocol hash: a server ignores it.
struct PredictLocal
{
};

/// Trait, on a replicated component entity: remote entities that are neither Controlled nor
/// Predicted present the component as Interpolated<T>, sampled at Timeline::interpolationTick.
struct Interpolate
{
	/// Sets Interpolated<T> on \a entity from two decoded values of T.
	std::function<void(flecs::entity entity, const void *from, const void *to, float fraction)> apply;
	/// Optional: true when two consecutive values, \a ticks apart, are not a motion to interpolate
	/// (a teleport, a respawn). The older one is then presented until the newer one's time.
	std::function<bool(const void *from, const void *to, float ticks)> discontinuous;
	/// The lerp into \a out (which may be \a from or \a to: compute, then assign), Interpolated<T>
	/// on an entity set from a value and read back (null without one). With() fills them; a trait without them is presented with apply alone, and
	/// neither smoothed, extrapolated nor blended.
	std::function<void(const void *from, const void *to, float fraction, void *out)> mix;
	std::function<void(flecs::entity entity, const void *value)> present;
	std::function<const void *(flecs::entity entity)> presented;
	/// Removes Interpolated<T> from an entity (corrections turned off). With() fills it.
	std::function<void(flecs::entity entity)> withdraw;
	/// Past its newest value an entity keeps moving the way its last two values did, for at most
	/// this many ticks, then comes back to the newest value over as many (0: it stays on the newest
	/// value). Values less than a tick apart go on for as many of their steps, not ticks. The lerp is called with fractions above 1. Costs nothing on the wire.
	float extrapolateTicks = 0;
	/// Curved motion between values: the path bends through the previous value's direction
	/// instead of turning at each value (a vehicle cornering at a low update rate). The lerp is
	/// called with fractions outside [0, 1]. Costs nothing on the wire and adds no delay.
	bool smooth = false;

	/// A trait from \a lerp, the value at \a fraction of the way from one value to another. It
	/// must go on along the same line outside [0, 1] (fractions from -1 to 4 are used: by blends,
	/// for every trait made here, and by Smooth(); ExtrapolateFor() goes up to 1 + its ticks): a lerp that clamps its
	/// fraction shows steps when an entity changes owner. A rotation normalizes its result.
	template <class T>
	static Interpolate With(T (*lerp)(const T &from, const T &to, float fraction))
	{
		Interpolate trait;
		trait.apply = [lerp](flecs::entity entity, const void *from, const void *to, float fraction)
		{ entity.set<Interpolated<T>>({lerp(*static_cast<const T *>(from), *static_cast<const T *>(to), fraction)}); };
		trait.mix = [lerp](const void *from, const void *to, float fraction, void *out)
		{ *static_cast<T *>(out) = lerp(*static_cast<const T *>(from), *static_cast<const T *>(to), fraction); };
		trait.present = [](flecs::entity entity, const void *value)
		{ entity.set<Interpolated<T>>({*static_cast<const T *>(value)}); };
		trait.presented = [](flecs::entity entity) -> const void *
		{
			const Interpolated<T> *shown = entity.try_get<Interpolated<T>>();
			return shown ? &shown->value : nullptr;
		};
		trait.withdraw = [](flecs::entity entity)
		{ entity.remove<Interpolated<T>>(); };
		return trait;
	}

	/// This trait, extrapolating for at most \a ticks (see extrapolateTicks).
	Interpolate ExtrapolateFor(float ticks) const
	{
		Interpolate trait = *this;
		trait.extrapolateTicks = ticks;
		return trait;
	}

	/// This trait, with curved motion (see smooth).
	Interpolate Smooth() const
	{
		Interpolate trait = *this;
		trait.smooth = true;
		return trait;
	}

	/// \a discontinuous: bool(const T &from, const T &to, float ticks).
	template <class T>
	static Interpolate With(T (*lerp)(const T &from, const T &to, float fraction), bool (*discontinuous)(const T &from, const T &to, float ticks))
	{
		Interpolate trait = With(lerp);
		trait.discontinuous = [discontinuous](const void *from, const void *to, float ticks)
		{ return discontinuous(*static_cast<const T *>(from), *static_cast<const T *>(to), ticks); };
		return trait;
	}
};

/// Trait, on a replicated component entity: the server keeps its values for the last \a ticks ticks,
/// on the time clients present them at (an owner's values on their owner's time, the server's on
/// the tick it set them for), so that ecs::Rewind() gives what a client saw (lag compensation:
/// check a hit against where the target was on the shooter's screen). Not part of the wire; read
/// when the server starts.
struct LagCompensate
{
	uint32_t ticks = 32;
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
	/// SendToServer(); emitted on the sender's ConnectedClient entity. A server may limit how many
	/// each client sends (ServerConfig::messageRateLimit); one over the limit is dropped, not emitted.
	ClientToServer,
	ServerToClient ///< SendToClients(); emitted on the client world's Client singleton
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
} // namespace ecs
} // namespace MafiaNet
