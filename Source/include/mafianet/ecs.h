// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs.h
/// \brief ECS-first replication: the game's flecs::world is the replicated state.
///
/// \details Modelled on bevy_replicon (replication) and lightyear (interest, authority, inputs,
/// prediction, interpolation). There are no replica classes and no Serialize() overrides: the unit
/// of replication is a component type, an entity opts in with a tag, and change detection decides
/// what travels.
///
/// \code
/// struct Position { float x, y; };
///
/// flecs::world world;                                   // both peers
/// MafiaNet::ecs::Replicate<Position>(world, "Position");
///
/// MafiaNet::ecs::StartServer(world, *peer);             // server
/// world.entity().add<MafiaNet::ecs::Replicated>().set(Position{1, 2});
///
/// MafiaNet::ecs::StartClient(world, *peer);             // client, then peer->Connect(...)
///
/// while (running) world.progress();                     // Receive in OnLoad, Send in OnStore
/// \endcode
///
/// Model:
/// - **Connections are entities.** The server spawns one entity per connection (ConnectedClient),
///   adds AuthorizedClient once the protocol hashes match and destroys it on disconnect. Per-client
///   state (visibility, interest, budgets, inputs) are components on that entity.
/// - **Rules.** Replicate<T>() declares a replicated component with its codec and options. Both
///   peers register the same names; a protocol hash checked in the handshake rejects mismatches.
/// - **Change detection.** A write is replicated when Flecs reports it: set<T>(), or a write
///   through ensure<T>()/get_mut<T>() followed by modified<T>(). Insertions and removals are
///   detected from the entity's type.
/// - **Two streams.** Updates (spawns, despawns, insertions, removals, authority, ordered server
///   messages) are reliable and ordered. Mutations (new values of components the client already
///   has) are unreliable and acknowledged; the latest value is resent until acknowledged, and a
///   mutation never applies before the update it depends on.
/// - **Interest.** Spatial entities are streamed through an InterestGrid against InterestObserver
///   components on client entities; ClientVisibility overrides per entity.
/// - **Authority.** Owner{client} gives a client control of an entity (it gets Controlled).
///   Components registered with Writer::Owner are written by that client and replicated upstream,
///   validated by the server, then to everyone else. Delegated elects the owner by proximity.
/// - **Time.** The client Timeline estimates the server tick, presents remote entities at an
///   interpolation tick and simulates its own at a simulation tick ahead of the server, so that
///   inputs stamped with it reach the server in time. Inputs, prediction with rollback and
///   interpolation build on it.
///
/// Threading: everything runs on the thread that calls world.progress() (or Receive()/Send()).

#pragma once

#include "mafianet/archive.h"
#include "mafianet/bit_stream.h"
#include "mafianet/delegation.h"
#include "mafianet/export.h"
#include "mafianet/interest_grid.h"
#include "mafianet/packet_priority.h"
#include "mafianet/parallel_executor.h"
#include "mafianet/types.h"
#include "mafianet/virtual_world.h"

#include <flecs.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MafiaNet
{
class RakPeerInterface;
struct Packet;

namespace ecs
{
/// Per-client component masks are one 64-bit word: at most this many replicated components.
constexpr std::size_t MaxReplicatedComponents = 64;

// -------------------------------------------------------------------------------------------
// Core components
// -------------------------------------------------------------------------------------------

/// Server: replicate this entity (and its registered components) to authorized clients.
/// Removing the tag despawns the entity on clients without deleting it on the server.
struct Replicated
{
};

/// Client: the entity was spawned by replication. \a serverEntity is its id on the server.
struct Remote
{
	uint64_t serverEntity = 0;
};

/// Server: one entity per connected peer, from ID_NEW_INCOMING_CONNECTION to its disconnect.
struct ConnectedClient
{
	PeerGuid guid{};
	SystemAddress address;
};

/// Server: the client's protocol hash matched; replication to it is active.
struct AuthorizedClient
{
};

/// Server: whether an entity starts visible to a client that has no override for it.
enum class VisibilityPolicy : uint8_t
{
	All,      ///< Every replicated entity is visible unless hidden with ClientVisibility::Set(e, false).
	Whitelist ///< Non-spatial entities are invisible unless revealed with ClientVisibility::Set(e, true).
};

/// Server, on a ConnectedClient entity: per-entity visibility overrides for that client. An
/// override wins over interest management and the policy (true shows, false hides); an entity the
/// client owns is always visible to it.
struct ClientVisibility
{
	void Set(flecs::entity_t entity, bool visible) { overrides[entity] = visible; }
	void Clear(flecs::entity_t entity) { overrides.erase(entity); }
	/// The override for \a entity: 1 visible, 0 hidden, -1 none.
	int Override(flecs::entity_t entity) const
	{
		auto it = overrides.find(entity);
		return it == overrides.end() ? -1 : (it->second ? 1 : 0);
	}
	std::unordered_map<flecs::entity_t, bool> overrides;
};

/// Singleton. Server: the tick of the last replication pass (incremented by every Send()); the
/// frame between two passes simulates tick value + 1. Client: the newest server tick received.
struct ReplicationTick
{
	uint32_t value = 0;
};

/// Client singleton: the session as replication sees it.
struct ClientStatus
{
	enum class State : uint8_t
	{
		Disconnected,
		Connected, ///< Connected; waiting for the server to accept the protocol hash.
		Authorized,
		Rejected ///< The server's protocol hash differs; it closes the connection.
	};
	State state = State::Disconnected;
	PeerGuid server{};
};

/// A packet replication did not consume (connection lifecycle and ID_ECS_REPLICATION are
/// consumed), copied so it outlives the transport's buffer. \a client is the ConnectedClient
/// entity of the sender on a server, 0 elsewhere.
struct ReceivedPacket
{
	PeerGuid guid{};
	SystemAddress address;
	flecs::entity_t client = 0;
	std::vector<unsigned char> data;
};

/// Singleton: the packets of the current frame that replication did not consume. Cleared at the
/// start of every Receive().
struct ReceivedPackets
{
	std::vector<ReceivedPacket> packets;
};

// -------------------------------------------------------------------------------------------
// Interest management (server)
// -------------------------------------------------------------------------------------------

/// Server, on a replicated entity: its position on the interest grid. With interest enabled
/// (ServerConfig::interest), a spatial entity reaches only the clients whose InterestObserver
/// sees it. An entity without Spatial is not spatial and follows the visibility policy.
struct Spatial
{
	SpatialPoint position;
};

/// Server, on a spatial entity: grid scope beyond its position.
struct InterestScope
{
	VirtualWorldId dimension = VIRTUAL_WORLD_DEFAULT;
	/// Budget category (InterestGrid::SetCategoryLimit); 0 is never limited.
	uint16_t category = 0;
	/// Own streaming range; above 0, seen within max(range, observer radius).
	float range = 0;
	/// Higher first when an observer's visible limit binds.
	int priority = 0;
};

/// Server, on a spatial entity: visible to every observer of its dimension, at any distance.
struct AlwaysRelevant
{
};

/// Server, on a spatial entity: visible wherever \a parent is visible (a passenger in a car).
struct RelevantWith
{
	flecs::entity_t parent = 0;
};

/// Server, on a ConnectedClient entity: where the client looks from. Without it (and with
/// interest enabled), the client sees no spatial entity.
struct InterestObserver
{
	SpatialPoint position;
	float enterRadius = 100.0f;
	float leaveRadius = 120.0f;
	VirtualWorldId dimension = VIRTUAL_WORLD_DEFAULT;
	/// Most spatial entities visible at once (nearest and highest priority first); 0 unlimited.
	unsigned visibleLimit = 0;
};

/// Server, on a ConnectedClient entity: per-pass limits for that client (0: the ServerConfig default).
struct ClientBudget
{
	/// Entities spawned on the client per pass; the rest wait for later passes.
	uint32_t spawnsPerPass = 0;
	/// Bytes of mutation data per pass; entities over it wait, ranked by accumulated priority.
	uint32_t mutationBytesPerPass = 0;
};

/// Server, on a replicated entity: how fast it gains priority when a byte budget defers it.
/// An entity's priority accumulates every pass it waits and resets when sent.
struct ReplicationPriority
{
	float value = 1.0f;
};

// -------------------------------------------------------------------------------------------
// Authority (lightyear's ControlledBy / Controlled)
// -------------------------------------------------------------------------------------------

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

/// Options of a replication rule; all are part of the protocol hash.
struct RuleOptions
{
	Audience audience = Audience::All;
	Writer writer = Writer::Server;
	/// Sent when the component is inserted (or the entity spawned), never as a mutation.
	bool once = false;
};

/// Server, on a replicated entity: the ConnectedClient entity that controls it. Set, change or
/// remove it at any time; each change starts a new authority epoch, so writes the previous owner
/// still has in flight are refused. The owner always sees the entity.
struct Owner
{
	flecs::entity_t client = 0;
};

/// Client: the local client owns this entity: it writes its Writer::Owner components.
struct Controlled
{
};

/// Server, on a spatial replicated entity: the server elects its Owner among the clients whose
/// InterestObserver is near it (ElectSimulator), re-elected every ServerConfig::delegationInterval
/// passes. Remove it to keep the current owner, and set Owner yourself to choose.
struct Delegated
{
	DelegationPolicy policy;
};

/// Server, on a ConnectedClient entity: the most Delegated weight it may simulate (0 unlimited).
struct SimulationCapacity
{
	uint32_t maxWeight = 0;
};

// -------------------------------------------------------------------------------------------
// Time, inputs, prediction and interpolation (client)
// -------------------------------------------------------------------------------------------

/// Client singleton: the client's view of server time, updated by every Receive().
struct Timeline
{
	/// The newest server tick received.
	uint32_t latestServerTick = 0;
	/// Estimated server tick as received here now (it lags the server by the one-way latency).
	double serverTick = 0;
	/// Remote entities are presented at this tick (Interpolated<T>).
	double interpolationTick = 0;
	/// The tick this frame simulates locally: inputs set now are for it, predicted entities are
	/// at it. Chosen ahead of the server so that inputs arrive before the server simulates them.
	uint32_t simulationTick = 0;
	/// Measured duration of a server tick, in milliseconds.
	double tickMs = 0;
	/// True once enough ticks were received to estimate the timeline.
	bool synced = false;
	/// True while a rollback replays past ticks (the step function runs inside Receive()).
	bool rollingBack = false;
	uint32_t rollbacks = 0;
	uint32_t resyncs = 0;
};

/// Client: this entity is predicted. Its server-written components registered with Predict<T>()
/// keep the locally simulated value; confirmed server values go to ConfirmedHistory<T>, and a
/// mismatch with the prediction made for that tick rolls the entity back and replays.
struct Predicted
{
};

/// Client: confirmed server values of T, oldest first (predicted and interpolated entities).
template <class T>
struct ConfirmedHistory
{
	std::deque<std::pair<uint32_t, T>> samples;
};

/// Client: the values T had at each simulated tick (predicted entities).
template <class T>
struct PredictionHistory
{
	std::deque<std::pair<uint32_t, T>> samples;
};

/// Client: the value of T to present for a remote entity, interpolated at Timeline::interpolationTick.
template <class T>
struct Interpolated
{
	T value{};
};

/// Server, on a ConnectedClient entity: the client's input of type I for the tick being simulated
/// (ReplicationTick + 1). \a fresh is false when it did not arrive in time and the last one is repeated.
template <class I>
struct ActionState
{
	I value{};
	uint32_t tick = 0;
	bool fresh = false;
};

// -------------------------------------------------------------------------------------------
// Codecs
// -------------------------------------------------------------------------------------------

namespace detail
{
struct State;
struct ClientSide;
RAK_DLL_EXPORT void WriteVarUInt(BitStream &out, uint64_t value);
RAK_DLL_EXPORT bool ReadVarUInt(BitStream &in, uint64_t &value);
}

/// Handed to a codec's write function.
struct WriteContext
{
	flecs::world_t *world = nullptr;
	uint32_t tick = 0;
};

/// Handed to a codec's read function on the receiving peer.
class RAK_DLL_EXPORT ReadContext
{
public:
	/// The local entity for a server entity id written with WriteEntity(). A client creates an
	/// empty placeholder for an entity it has not received yet, which becomes the replicated
	/// entity when it is spawned. On a server (client messages) the id must be a live entity.
	flecs::entity_t MapEntity(uint64_t serverEntity);
	flecs::world_t *world = nullptr;
	uint32_t tick = 0;

private:
	friend struct detail::State;
	detail::ClientSide *client = nullptr;
};

/// Writes an entity reference. A client writes the server id of a remote entity it names.
RAK_DLL_EXPORT void WriteEntity(BitStream &out, flecs::entity_t entity, const WriteContext &context);
/// Writes an entity reference that is already a server id.
inline void WriteEntity(BitStream &out, flecs::entity_t entity)
{
	detail::WriteVarUInt(out, entity);
}
/// Reads an entity reference written with WriteEntity() and maps it to a local entity.
inline bool ReadEntity(BitStream &in, ReadContext &context, flecs::entity_t &entity)
{
	uint64_t id;
	if (!detail::ReadVarUInt(in, id))
		return false;
	entity = context.MapEntity(id);
	return true;
}

/// How a value of T travels. \a id and \a version are part of the protocol hash: change the
/// version whenever the encoding changes. A read function must return false on malformed
/// input (never assert): it reads what a remote peer sent.
template <class T>
struct Codec
{
	void (*write)(const T &value, BitStream &out, const WriteContext &context) = nullptr;
	bool (*read)(T &value, BitStream &in, ReadContext &context) = nullptr;
	const char *id = "default";
	uint16_t version = 1;
};

/// The default codec: nothing for an empty type (a tag), the type's serialize(Ar&) through
/// WriteArchive/ReadArchive when it has one, otherwise the raw bytes of a trivially copyable
/// type (same layout and endianness on both peers).
template <class T>
Codec<T> DefaultCodec()
{
	Codec<T> codec;
	if constexpr (std::is_empty_v<T>)
	{
		codec.id = "empty";
		codec.write = [](const T &, BitStream &, const WriteContext &) {};
		codec.read = [](T &, BitStream &, ReadContext &)
		{ return true; };
	}
	else if constexpr (HasSerialize<T, ReadArchive>::value)
	{
		codec.id = "archive";
		codec.write = [](const T &value, BitStream &out, const WriteContext &)
		{ WriteArchive(out) & value; };
		codec.read = [](T &value, BitStream &in, ReadContext &)
		{
			ReadArchive archive(in);
			archive & value;
			return archive.Good();
		};
	}
	else
	{
		static_assert(std::is_trivially_copyable_v<T>, "MafiaNet::ecs: give T a serialize(Ar&) or pass a Codec<T>");
		codec.id = "bytes";
		codec.write = [](const T &value, BitStream &out, const WriteContext &)
		{
			unsigned char bytes[sizeof(T)];
			std::memcpy(bytes, &value, sizeof(T));
			out.WriteAlignedBytes(bytes, sizeof(T));
		};
		codec.read = [](T &value, BitStream &in, ReadContext &)
		{
			unsigned char bytes[sizeof(T)];
			if (!in.ReadAlignedBytes(bytes, sizeof(T)))
				return false;
			std::memcpy(&value, bytes, sizeof(T));
			return true;
		};
	}
	return codec;
}

// -------------------------------------------------------------------------------------------
// Messages (replicon's client/server messages)
// -------------------------------------------------------------------------------------------

/// Delivery of a message type. Ordered server messages travel on the update stream, after the
/// spawns and changes of the same pass, so they never arrive before the entities they name.
enum class Channel : uint8_t
{
	Ordered,
	Unordered,
	Unreliable
};

/// Server: a message a client sent, with the sender's ConnectedClient entity.
template <class M>
struct FromClient
{
	flecs::entity_t client = 0;
	M message;
};

/// Server singleton: the messages of type M received this frame (cleared by every Receive()).
template <class M>
struct ClientMessages
{
	std::vector<FromClient<M>> received;
};

/// Client singleton: the messages of type M received this frame (cleared by every Receive()).
template <class M>
struct ServerMessages
{
	std::vector<M> received;
};

/// Server: who receives a message.
struct ToClients
{
	enum class Mode : uint8_t
	{
		Broadcast,      ///< every authorized client
		Direct,         ///< only \a client
		BroadcastExcept ///< every authorized client but \a client
	};
	Mode mode = Mode::Broadcast;
	flecs::entity_t client = 0;
	static ToClients All() { return {}; }
	static ToClients Only(flecs::entity_t client) { return {Mode::Direct, client}; }
	static ToClients AllExcept(flecs::entity_t client) { return {Mode::BroadcastExcept, client}; }
};

// -------------------------------------------------------------------------------------------
// Configuration and statistics
// -------------------------------------------------------------------------------------------

struct ServerConfig
{
	VisibilityPolicy visibility = VisibilityPolicy::All;
	/// Accept every session request (ID_SESSION_CONFIG_REQUEST) with an empty response. When
	/// false, session requests are left in ReceivedPackets for the game to answer.
	bool acceptSessions = true;
	/// Enables interest management over this grid (Spatial, InterestObserver). Zero cellSize: off.
	InterestGridConfig interest{};
	/// Rebuilds the observers' visible sets on these threads (not owned); null: on the caller.
	ParallelExecutor *executor = nullptr;
	/// Defaults of ClientBudget (0: unlimited).
	uint32_t spawnsPerPass = 0;
	uint32_t mutationBytesPerPass = 0;
	/// Bytes of mutation data per unreliable message (one datagram). Zero derives it from the
	/// connection's MTU.
	uint32_t mutationMessageBytes = 0;
	/// Unacknowledged mutation messages are forgotten after this long (their values are resent
	/// anyway while unacknowledged; this only bounds the bookkeeping).
	uint32_t mutationTimeoutMs = 5000;
	/// Passes between two elections of a Delegated entity (staggered by entity).
	uint32_t delegationInterval = 30;
	/// Send every client the pass's tick when nothing else carried it, so its Timeline keeps time.
	bool tickHeartbeat = true;
	/// Inputs further ahead of the server than this many ticks are refused.
	uint32_t maxInputLeadTicks = 128;
	/// Ordering channel of the update stream (and of Ordered messages).
	char updateChannel = 0;
};

struct ClientConfig
{
	/// Mutations waiting for their update are dropped beyond this many.
	uint32_t maxBufferedMutations = 1024;
	/// Remote entities are presented this many ticks (plus measured jitter) behind the server.
	double interpolationDelayTicks = 2.0;
	/// How early (in ticks) the client's inputs should reach the server at worst; the server
	/// reports the actual lead and the simulation tick is steered to it. Each tick of margin
	/// survives one more consecutive lost input datagram, at the cost of one tick of latency.
	uint32_t inputMarginTicks = 2;
	/// Each input message repeats this many past inputs (lost datagrams are covered by later ones).
	uint32_t inputRedundancy = 8;
	/// Predicted ticks kept for rollback; a correction older than this snaps without replay.
	uint32_t maxRollbackTicks = 64;
	/// Mark Controlled entities Predicted automatically.
	bool predictControlled = false;
	/// Confirmed and interpolation samples kept per component.
	uint32_t historyCapacity = 64;
	char updateChannel = 0;
};

/// Replication counters (per client on a server, the session on a client).
struct ReplicationStats
{
	uint64_t updateMessages = 0, updateBytes = 0;
	uint64_t mutationMessages = 0, mutationBytes = 0;
	uint64_t spawns = 0, despawns = 0, insertions = 0, removals = 0, mutations = 0;
	uint64_t acks = 0, rejected = 0;
	/// Server: spawns and mutations held back by a budget, summed over passes.
	uint64_t deferredSpawns = 0, deferredMutations = 0;
	/// Owner writes: sent (client) or applied (server), and refused by validation or epoch (server).
	uint64_t ownerWrites = 0, ownerWritesRefused = 0;
	/// Inputs: sent (client) or received in time (server), and missed (server: repeated the last).
	uint64_t inputs = 0, inputsMissed = 0;
};

// -------------------------------------------------------------------------------------------
// Internals the templates need
// -------------------------------------------------------------------------------------------

namespace detail
{
/// Type-erased replication rule of one component.
struct Rule
{
	std::string name;
	flecs::id_t component = 0;
	std::type_index type{typeid(void)};
	std::string codecId;
	uint16_t codecVersion = 0;
	bool tag = false;
	RuleOptions options;
	bool interpolated = false;
	bool predicted = false;

	/// Encodes the entity's value.
	std::function<void(flecs::world_t *, flecs::entity_t, BitStream &, const WriteContext &)> write;
	/// Decodes a value and sets it on the entity (false: malformed, entity untouched).
	std::function<bool(flecs::world_t *, flecs::entity_t, BitStream &, ReadContext &)> apply;
	/// Server: decodes an owner write and sets it if the validator accepts it.
	/// \return 1 applied, 0 refused by validation, -1 malformed.
	std::function<int(flecs::world_t *, flecs::entity_t, BitStream &, ReadContext &, flecs::entity_t client)> applyOwner;
	/// Server, set by ValidateOwnerWrites<T>(): (world, entity, const T*, client) -> accept.
	std::function<bool(flecs::world_t *, flecs::entity_t, const void *, flecs::entity_t)> validator;
	/// Client: decodes a value into ConfirmedHistory<T> at the context tick without touching T.
	std::function<bool(flecs::world_t *, flecs::entity_t, BitStream &, ReadContext &)> applyConfirmed;
	/// Client: appends the entity's current value to ConfirmedHistory<T> at \a tick.
	std::function<void(flecs::world_t *, flecs::entity_t, uint32_t tick, uint32_t capacity)> pushConfirmed;
	/// Client, interpolated rules: writes Interpolated<T> sampled at \a tick.
	std::function<void(flecs::world_t *, flecs::entity_t, double tick)> sample;
	/// Client, predicted rules: records the current value at \a tick in PredictionHistory<T>.
	std::function<void(flecs::world_t *, flecs::entity_t, uint32_t tick, uint32_t capacity)> recordPrediction;
	/// Client, predicted rules: 1 when the prediction for \a tick encodes like the confirmed value
	/// at \a tick, 0 when it differs, -1 when either is missing.
	std::function<int(flecs::world_t *, flecs::entity_t, uint32_t tick)> checkPrediction;
	/// Client, predicted rules: sets T to the confirmed value at \a tick (or the newest older one).
	std::function<bool(flecs::world_t *, flecs::entity_t, uint32_t tick)> restoreConfirmed;
};

enum class MessageDirection : uint8_t
{
	ClientToServer,
	ServerToClient
};

/// Type-erased message type.
struct MessageType
{
	std::string name;
	std::type_index type{typeid(void)};
	MessageDirection direction = MessageDirection::ClientToServer;
	Channel channel = Channel::Ordered;
	std::string codecId;
	uint16_t codecVersion = 0;
	/// Encodes one message (a const M*).
	std::function<void(const void *, BitStream &, const WriteContext &)> write;
	/// Decodes one message and queues it in the receiving singleton.
	std::function<bool(flecs::world_t *, flecs::entity_t client, BitStream &, ReadContext &)> deliver;
	/// Clears the receiving singleton.
	std::function<void(flecs::world_t *)> clear;
};

/// Type-erased input type.
struct InputType
{
	std::string name;
	std::type_index type{typeid(void)};
	std::string codecId;
	uint16_t codecVersion = 0;
	/// Client: encodes one input (a const I*).
	std::function<void(const void *, BitStream &, const WriteContext &)> encode;
	/// Client: decodes one input into an I* (false: malformed).
	std::function<bool(void *, BitStream &, ReadContext &)> decode;
	/// Server: decodes one input and stores it in ActionState<I> on \a client (fresh).
	std::function<bool(flecs::world_t *, flecs::entity_t client, BitStream &, ReadContext &, uint32_t tick)> applyAction;
	/// Server: marks ActionState<I> on \a client as repeated for \a tick (no input arrived).
	std::function<void(flecs::world_t *, flecs::entity_t client, uint32_t tick)> repeatAction;
};

RAK_DLL_EXPORT bool RegisterRule(flecs::world &world, Rule rule);
/// Client: stores the local input of a registered type for the current simulation tick.
RAK_DLL_EXPORT bool StoreInput(const flecs::world &world, std::type_index type, const void *input);
/// Client: decodes the local input of a registered type for the current simulation tick (or the
/// newest older one) into \a out; false when there is none.
RAK_DLL_EXPORT bool LoadInput(const flecs::world &world, std::type_index type, void *out);
RAK_DLL_EXPORT Rule *FindRule(flecs::world &world, std::type_index type);
RAK_DLL_EXPORT bool RegisterMessage(flecs::world &world, MessageType type);
RAK_DLL_EXPORT bool RegisterInput(flecs::world &world, InputType type);
RAK_DLL_EXPORT bool QueueServerMessage(flecs::world &world, std::type_index type, const void *message, ToClients target);
RAK_DLL_EXPORT bool QueueClientMessage(flecs::world &world, std::type_index type, const void *message);
RAK_DLL_EXPORT uint32_t SimulationTick(const flecs::world &world);
RAK_DLL_EXPORT uint32_t HistoryCapacity(const flecs::world &world);
/// Test and fuzzing seam: handles \a packet as if Receive() had taken it from the peer.
RAK_DLL_EXPORT void HandlePacket(flecs::world &world, const Packet &packet);

/// Singleton holding the replication runtime of a world.
struct Runtime
{
	std::shared_ptr<State> state;
};

template <class T>
void PushSample(std::deque<std::pair<uint32_t, T>> &samples, uint32_t tick, const T &value, uint32_t capacity)
{
	while (!samples.empty() && static_cast<int32_t>(samples.back().first - tick) >= 0)
		samples.pop_back(); // a sample for this tick (or a newer one, after a resync) is replaced
	samples.emplace_back(tick, value);
	while (samples.size() > (capacity ? capacity : 1))
		samples.pop_front();
}

/// The sample at \a tick, or the newest older one; null when there is none.
template <class T>
const T *SampleAtOrBefore(const std::deque<std::pair<uint32_t, T>> &samples, uint32_t tick)
{
	for (auto it = samples.rbegin(); it != samples.rend(); ++it)
		if (static_cast<int32_t>(it->first - tick) <= 0)
			return &it->second;
	return nullptr;
}

template <class T>
bool EncodesEqual(const Codec<T> &codec, const T &a, const T &b)
{
	BitStream x, y;
	WriteContext context;
	codec.write(a, x, context);
	codec.write(b, y, context);
	return x.GetNumberOfBitsUsed() == y.GetNumberOfBitsUsed() &&
	       std::memcmp(x.GetData(), y.GetData(), x.GetNumberOfBytesUsed()) == 0;
}
}

/// The flecs module: registers the components above and two systems, Receive in OnLoad and
/// Send in OnStore. Imported by every function below; import it yourself to name the phases.
struct RAK_DLL_EXPORT Module
{
	explicit Module(flecs::world &world);
};

// -------------------------------------------------------------------------------------------
// Registration
// -------------------------------------------------------------------------------------------

/// Declares a replicated component. Call it on both peers with the same \a name and options
/// before StartServer()/StartClient(); \return false after start, for a duplicate name or type,
/// or beyond MaxReplicatedComponents.
template <class T>
bool Replicate(flecs::world &world, std::string_view name, RuleOptions options, Codec<T> codec = DefaultCodec<T>())
{
	if (!codec.write || !codec.read)
		return false;
	detail::Rule rule;
	rule.name = std::string(name);
	rule.component = world.component<T>().id();
	rule.type = std::type_index(typeid(T));
	rule.codecId = codec.id ? codec.id : "";
	rule.codecVersion = codec.version;
	rule.tag = std::is_empty_v<T>;
	rule.options = options;
	rule.write = [codec](flecs::world_t *w, flecs::entity_t e, BitStream &out, const WriteContext &context)
	{
		if constexpr (std::is_empty_v<T>)
		{
			(void) w;
			(void) e;
			codec.write(T{}, out, context);
		}
		else if (const T *value = flecs::entity(w, e).try_get<T>())
			codec.write(*value, out, context);
	};
	rule.apply = [codec](flecs::world_t *w, flecs::entity_t e, BitStream &in, ReadContext &context)
	{
		T value{};
		if (!codec.read(value, in, context))
			return false;
		if constexpr (std::is_empty_v<T>)
			flecs::entity(w, e).add<T>();
		else
			flecs::entity(w, e).set<T>(std::move(value));
		return true;
	};
	if constexpr (!std::is_empty_v<T>)
	{
		rule.applyConfirmed = [codec](flecs::world_t *w, flecs::entity_t e, BitStream &in, ReadContext &context)
		{
			T value{};
			if (!codec.read(value, in, context))
				return false;
			flecs::world world(w);
			auto &history = flecs::entity(w, e).ensure<ConfirmedHistory<T>>();
			detail::PushSample(history.samples, context.tick, value, detail::HistoryCapacity(world));
			flecs::entity(w, e).modified<ConfirmedHistory<T>>();
			return true;
		};
		rule.pushConfirmed = [](flecs::world_t *w, flecs::entity_t e, uint32_t tick, uint32_t capacity)
		{
			flecs::entity entity(w, e);
			const T *value = entity.try_get<T>();
			if (!value)
				return;
			T copy = *value;
			detail::PushSample(entity.ensure<ConfirmedHistory<T>>().samples, tick, copy, capacity);
		};
		rule.recordPrediction = [](flecs::world_t *w, flecs::entity_t e, uint32_t tick, uint32_t capacity)
		{
			flecs::entity entity(w, e);
			const T *value = entity.try_get<T>();
			if (!value)
				return;
			T copy = *value;
			detail::PushSample(entity.ensure<PredictionHistory<T>>().samples, tick, copy, capacity);
		};
		rule.checkPrediction = [codec](flecs::world_t *w, flecs::entity_t e, uint32_t tick) -> int
		{
			flecs::entity entity(w, e);
			const auto *predicted = entity.try_get<PredictionHistory<T>>();
			const auto *confirmed = entity.try_get<ConfirmedHistory<T>>();
			if (!predicted || !confirmed)
				return -1;
			const T *mine = nullptr;
			for (const auto &sample : predicted->samples)
				if (sample.first == tick)
					mine = &sample.second;
			const T *theirs = nullptr;
			for (const auto &sample : confirmed->samples)
				if (sample.first == tick)
					theirs = &sample.second;
			if (!mine || !theirs)
				return -1;
			return detail::EncodesEqual(codec, *mine, *theirs) ? 1 : 0;
		};
		rule.restoreConfirmed = [](flecs::world_t *w, flecs::entity_t e, uint32_t tick)
		{
			flecs::entity entity(w, e);
			const auto *confirmed = entity.try_get<ConfirmedHistory<T>>();
			if (!confirmed)
				return false;
			const T *value = detail::SampleAtOrBefore(confirmed->samples, tick);
			if (!value)
				return false;
			T copy = *value;
			entity.set<T>(std::move(copy));
			return true;
		};
	}
	// applyOwner needs the validator, which ValidateOwnerWrites<T>() may install later: look it up
	// through the rule at call time.
	rule.applyOwner = [codec](flecs::world_t *w, flecs::entity_t e, BitStream &in, ReadContext &context, flecs::entity_t client) -> int
	{
		T value{};
		if (!codec.read(value, in, context))
			return -1;
		flecs::world world(w);
		const detail::Rule *self = detail::FindRule(world, std::type_index(typeid(T)));
		if (self && self->validator && !self->validator(w, e, &value, client))
			return 0;
		if constexpr (std::is_empty_v<T>)
			flecs::entity(w, e).add<T>();
		else
			flecs::entity(w, e).set<T>(std::move(value));
		return 1;
	};
	return detail::RegisterRule(world, std::move(rule));
}

/// Replicate<T>() with the default options (server-written, everyone).
template <class T>
bool Replicate(flecs::world &world, std::string_view name, Codec<T> codec = DefaultCodec<T>())
{
	return Replicate<T>(world, name, RuleOptions{}, codec);
}

/// Server: accepts or refuses each owner write of T before it is applied. \a validate receives
/// the entity, the proposed value and the writing client entity. Call before StartServer().
template <class T>
bool ValidateOwnerWrites(flecs::world &world, std::function<bool(flecs::entity entity, const T &proposed, flecs::entity client)> validate)
{
	detail::Rule *rule = detail::FindRule(world, std::type_index(typeid(T)));
	if (!rule || rule->options.writer != Writer::Owner)
		return false;
	rule->validator = [validate](flecs::world_t *w, flecs::entity_t e, const void *proposed, flecs::entity_t client)
	{ return validate(flecs::entity(w, e), *static_cast<const T *>(proposed), flecs::entity(w, client)); };
	return true;
}

/// Client: remote entities that are neither Controlled nor Predicted present T through
/// Interpolated<T>, sampled from ConfirmedHistory<T> at Timeline::interpolationTick.
template <class T>
bool Interpolate(flecs::world &world, T (*lerp)(const T &from, const T &to, float fraction))
{
	detail::Rule *rule = detail::FindRule(world, std::type_index(typeid(T)));
	if (!rule || rule->tag || !lerp)
		return false;
	world.component<Interpolated<T>>();
	world.component<ConfirmedHistory<T>>();
	rule->interpolated = true;
	rule->sample = [lerp](flecs::world_t *w, flecs::entity_t e, double tick)
	{
		flecs::entity entity(w, e);
		const auto *history = entity.try_get<ConfirmedHistory<T>>();
		if (!history || history->samples.empty())
			return;
		const auto &samples = history->samples;
		T value;
		if (tick <= static_cast<double>(samples.front().first))
			value = samples.front().second;
		else if (tick >= static_cast<double>(samples.back().first))
			value = samples.back().second;
		else
		{
			std::size_t upper = 1;
			while (upper < samples.size() && static_cast<double>(samples[upper].first) < tick)
				++upper;
			const auto &a = samples[upper - 1];
			const auto &b = samples[upper];
			const double span = static_cast<double>(b.first - a.first);
			const float fraction = span > 0 ? static_cast<float>((tick - static_cast<double>(a.first)) / span) : 1.0f;
			value = lerp(a.second, b.second, fraction);
		}
		entity.set<Interpolated<T>>({std::move(value)});
	};
	return true;
}

/// Client: Predicted entities keep their locally simulated T; confirmed values are compared with
/// the prediction for their tick and a mismatch rolls back (SetRollbackStep()).
template <class T>
bool Predict(flecs::world &world)
{
	detail::Rule *rule = detail::FindRule(world, std::type_index(typeid(T)));
	if (!rule || rule->tag || rule->options.writer != Writer::Server)
		return false;
	world.component<PredictionHistory<T>>();
	world.component<ConfirmedHistory<T>>();
	rule->predicted = true;
	return true;
}

/// Client: simulates one tick of the predicted entities during a rollback. It runs inside
/// Receive() for each tick being replayed, with Timeline::simulationTick set to that tick and
/// Timeline::rollingBack true; GetInput<I>() returns the local input of that tick. Without a
/// step, a misprediction snaps the entity to the newest confirmed value.
RAK_DLL_EXPORT void SetRollbackStep(flecs::world &world, std::function<void(flecs::world &, uint32_t tick)> step);

/// Declares a message the client sends and the server receives as ClientMessages<M>.
template <class M>
bool AddClientMessage(flecs::world &world, std::string_view name, Channel channel = Channel::Ordered, Codec<M> codec = DefaultCodec<M>())
{
	if (!codec.write || !codec.read)
		return false;
	detail::MessageType type;
	type.name = std::string(name);
	type.type = std::type_index(typeid(M));
	type.direction = detail::MessageDirection::ClientToServer;
	type.channel = channel;
	type.codecId = codec.id ? codec.id : "";
	type.codecVersion = codec.version;
	world.component<ClientMessages<M>>();
	type.deliver = [codec](flecs::world_t *w, flecs::entity_t client, BitStream &in, ReadContext &context)
	{
		FromClient<M> item;
		item.client = client;
		if (!codec.read(item.message, in, context))
			return false;
		flecs::world(w).ensure<ClientMessages<M>>().received.push_back(std::move(item));
		return true;
	};
	type.clear = [](flecs::world_t *w)
	{
		if (auto *messages = flecs::world(w).try_get_mut<ClientMessages<M>>())
			messages->received.clear();
	};
	type.write = [codec](const void *message, BitStream &out, const WriteContext &context)
	{ codec.write(*static_cast<const M *>(message), out, context); };
	return detail::RegisterMessage(world, std::move(type));
}

/// Declares a message the server sends and the client receives as ServerMessages<M>.
template <class M>
bool AddServerMessage(flecs::world &world, std::string_view name, Channel channel = Channel::Ordered, Codec<M> codec = DefaultCodec<M>())
{
	if (!codec.write || !codec.read)
		return false;
	detail::MessageType type;
	type.name = std::string(name);
	type.type = std::type_index(typeid(M));
	type.direction = detail::MessageDirection::ServerToClient;
	type.channel = channel;
	type.codecId = codec.id ? codec.id : "";
	type.codecVersion = codec.version;
	world.component<ServerMessages<M>>();
	type.deliver = [codec](flecs::world_t *w, flecs::entity_t, BitStream &in, ReadContext &context)
	{
		M message{};
		if (!codec.read(message, in, context))
			return false;
		flecs::world(w).ensure<ServerMessages<M>>().received.push_back(std::move(message));
		return true;
	};
	type.clear = [](flecs::world_t *w)
	{
		if (auto *messages = flecs::world(w).try_get_mut<ServerMessages<M>>())
			messages->received.clear();
	};
	type.write = [codec](const void *message, BitStream &out, const WriteContext &context)
	{ codec.write(*static_cast<const M *>(message), out, context); };
	return detail::RegisterMessage(world, std::move(type));
}

/// Declares an input type (lightyear's ActionState). The client sets its input every frame with
/// SetInput(); it is sent stamped with Timeline::simulationTick, with redundancy, and the server
/// exposes it as ActionState<I> on the client entity on the tick it was stamped for.
template <class I>
bool AddInput(flecs::world &world, std::string_view name, Codec<I> codec = DefaultCodec<I>())
{
	if (!codec.write || !codec.read)
		return false;
	detail::InputType type;
	type.name = std::string(name);
	type.type = std::type_index(typeid(I));
	type.codecId = codec.id ? codec.id : "";
	type.codecVersion = codec.version;
	world.component<ActionState<I>>();
	type.encode = [codec](const void *input, BitStream &out, const WriteContext &context)
	{ codec.write(*static_cast<const I *>(input), out, context); };
	type.decode = [codec](void *out, BitStream &in, ReadContext &context)
	{ return codec.read(*static_cast<I *>(out), in, context); };
	type.applyAction = [codec](flecs::world_t *w, flecs::entity_t client, BitStream &in, ReadContext &context, uint32_t tick)
	{
		I value{};
		if (!codec.read(value, in, context))
			return false;
		flecs::entity(w, client).set<ActionState<I>>({std::move(value), tick, true});
		return true;
	};
	type.repeatAction = [](flecs::world_t *w, flecs::entity_t client, uint32_t tick)
	{
		flecs::entity entity(w, client);
		ActionState<I> state;
		if (const auto *previous = entity.try_get<ActionState<I>>())
			state.value = previous->value;
		state.tick = tick;
		state.fresh = false;
		entity.set<ActionState<I>>(std::move(state));
	};
	return detail::RegisterInput(world, std::move(type));
}

/// Client: the local input for the current Timeline::simulationTick. Call it every frame before
/// Send(), from any system (a frame without a call repeats the previous input). \return false
/// when I is not a registered input or the world is not a client.
template <class I>
bool SetInput(const flecs::world &world, const I &input)
{
	return detail::StoreInput(world, std::type_index(typeid(I)), &input);
}

/// Client: the local input for the current Timeline::simulationTick (the replayed tick during a
/// rollback), or a default I when none was set.
template <class I>
I GetInput(const flecs::world &world)
{
	I input{};
	if (!detail::LoadInput(world, std::type_index(typeid(I)), &input))
		return I{};
	return input;
}

/// Server: encodes \a message for \a target now; it is sent by the next Send(), after that
/// pass's updates. \return false when M is not a registered server message, this world is not
/// a running server, or a Direct target is not an authorized client.
template <class M>
bool SendToClients(flecs::world &world, const M &message, ToClients target = ToClients::All())
{
	return detail::QueueServerMessage(world, std::type_index(typeid(M)), &message, target);
}

/// Client: encodes \a message now; it is sent to the server by the next Send(). \return false
/// when M is not a registered client message or the client is not authorized.
template <class M>
bool SendToServer(flecs::world &world, const M &message)
{
	return detail::QueueClientMessage(world, std::type_index(typeid(M)), &message);
}

// -------------------------------------------------------------------------------------------
// Lifecycle
// -------------------------------------------------------------------------------------------

/// Starts replicating \a world as a server over \a peer (started, accepting connections). The
/// peer must outlive the world or a Stop(). Freezes the registered rules, messages and inputs.
RAK_DLL_EXPORT bool StartServer(flecs::world &world, RakPeerInterface &peer, ServerConfig config = {});
/// Starts receiving replication into \a world as a client over \a peer. Connect the peer
/// yourself; replication starts when the connection is accepted.
RAK_DLL_EXPORT bool StartClient(flecs::world &world, RakPeerInterface &peer, ClientConfig config = {});
/// Stops replication. Server: client entities are destroyed. Client: remote entities are
/// destroyed. Registrations are kept; Start again to resume.
RAK_DLL_EXPORT void Stop(flecs::world &world);
/// Drains the peer: connection lifecycle, replication records, messages and inputs; then, on a
/// client, the timeline, rollbacks and interpolation. Run by the module's OnLoad system.
RAK_DLL_EXPORT void Receive(flecs::world &world);
/// Server: advances ReplicationTick and replicates to every authorized client. Client: records
/// predictions, sends inputs, owner writes, acknowledgements and messages, then advances the
/// simulation tick. Run by the module's OnStore system.
RAK_DLL_EXPORT void Send(flecs::world &world);
/// The hash peers compare in the handshake: registered components, messages and inputs, by
/// name, with their options and codec ids and versions. Zero before any registration.
RAK_DLL_EXPORT uint64_t ProtocolHash(flecs::world &world);
/// Server: counters for one client entity. Client: \a client is ignored.
RAK_DLL_EXPORT ReplicationStats GetStats(flecs::world &world, flecs::entity_t client = 0);
/// Client: the local entity for a server entity id, or 0.
RAK_DLL_EXPORT flecs::entity_t FindRemote(flecs::world &world, uint64_t serverEntity);
/// Server: the interest grid, for settings beyond the components (category limits, distance
/// bands, observer refresh, look-ahead); null when interest is off.
RAK_DLL_EXPORT InterestGrid *GetInterestGrid(flecs::world &world);
/// Server: starts a new authority epoch for \a entity and sends its owner the server's values of
/// its Writer::Owner components, which the owner adopts (a teleport, an anti-cheat correction).
RAK_DLL_EXPORT bool CorrectOwner(flecs::world &world, flecs::entity_t entity);
}
}
