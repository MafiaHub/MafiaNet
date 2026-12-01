// Copyright (c) 2026, MafiaHub. MIT license.
//
// Private state of ECS replication (mafianet/ecs.h), shared by ecs.cpp (protocol, lifecycle,
// dispatch), ecs_values.cpp (type-erased values and reflection codecs), ecs_server.cpp and
// ecs_client.cpp.

#pragma once

#include "mafianet/ecs.h"
#include "mafianet/packet_priority.h"
#include "mafianet/time.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
// Record kinds, the byte after ID_ECS_REPLICATION.
enum class Kind : uint8_t
{
	Hello = 1,   // client -> server: u64 protocol hash
	HelloResult, // server -> client: u8 accepted, u64 server hash
	Update,      // server -> client, reliable ordered: despawns, changes, authority
	Mutation,    // server -> client, unreliable: u32 tick, u32 required update tick, u32 index, entities
	Ack,         // client -> server, reliable: mutation indices
	Message,     // either way: varuint message index, payload
	OwnerUpdate, // client -> server, unreliable: u32 sequence, owned entities' Writer::Owner values
	OwnerAck,    // server -> client, reliable: owner update sequences
	Input,       // client -> server, unreliable: varuint input index, varuint entity, u32 newest tick, framed inputs
	Tick,        // server -> client, unreliable: u32 tick (heartbeat for the timeline)
	InputLead,   // server -> client, unreliable: i32 smallest lead of the client's inputs lately
};

// Passes between two InputLead reports to a client that sends inputs.
constexpr uint32_t InputLeadInterval = 10;

// Bounds on what a remote peer may make us allocate or loop over.
constexpr uint64_t MaxRecordBits = 8ull * 1024 * 1024;
constexpr uint64_t MaxListLength = 1u << 20;
constexpr uint64_t MaxInputsPerMessage = 64;
constexpr uint64_t MaxCollectionLength = 1u << 16;
constexpr uint64_t MaxStringLength = 1u << 20;
// Header bytes (ID, kind, ticks, index) plus RakNet/crypto overhead kept out of a datagram.
constexpr int MutationHeadroomBytes = 128;
constexpr uint32_t MinMutationMessageBytes = 256;

void WriteFramed(BitStream &out, BitStream &payload);
bool ReadFramed(BitStream &in, BitStream &payload);
Reliability ReliabilityOf(Channel channel);
inline bool TickNewer(uint32_t a, uint32_t b)
{
	return static_cast<int32_t>(a - b) > 0;
}
inline uint64_t PopCount(uint64_t mask)
{
	uint64_t count = 0;
	for (; mask; mask &= mask - 1)
		++count;
	return count;
}
void BeginRecord(BitStream &out, Kind kind);

// -------------------------------------------------------------------------------------------
// Values (ecs_values.cpp)
// -------------------------------------------------------------------------------------------

// An encoded value, kept to compare, replay or resend it.
struct Encoded
{
	std::vector<unsigned char> bytes;
	BitSize_t bits = 0;
	bool operator==(const Encoded &other) const { return bits == other.bits && bytes == other.bytes; }
	static Encoded From(const BitStream &bits);
};

// A read-only stream over an Encoded value (valid while the value lives).
class EncodedReader : public BitStream
{
public:
	explicit EncodedReader(const Encoded &value)
	    : BitStream(const_cast<unsigned char *>(value.bytes.data()), static_cast<unsigned int>(value.bytes.size()), false)
	{
		SetWriteOffset(value.bits);
	}
};

template <class T>
void PushSample(std::deque<std::pair<uint32_t, T>> &samples, uint32_t tick, T value, uint32_t capacity)
{
	while (!samples.empty() && static_cast<int32_t>(samples.back().first - tick) >= 0)
		samples.pop_back(); // a sample for this tick (or a newer one, after a resync) is replaced
	samples.emplace_back(tick, std::move(value));
	while (samples.size() > (capacity ? capacity : 1))
		samples.pop_front();
}

// The sample at \a tick, or the newest older one; null when there is none.
template <class T>
const T *SampleAtOrBefore(const std::deque<std::pair<uint32_t, T>> &samples, uint32_t tick)
{
	for (auto it = samples.rbegin(); it != samples.rend(); ++it)
		if (static_cast<int32_t>(it->first - tick) <= 0)
			return &it->second;
	return nullptr;
}

// A type the protocol carries (a replicated component, an input or a message), with its codec.
struct ValueType
{
	std::string name; // the wire name
	flecs::entity_t id = 0;
	const ecs_type_info_t *info = nullptr;
	bool empty = false; // a tag: no value
	std::function<void(const void *, BitStream &, const WriteContext &)> write;
	std::function<bool(void *, BitStream &, ReadContext &)> read;
	std::string codecId;
	uint16_t codecVersion = 0;
	uint64_t layout = 0; // hash of the reflected layout (0 for a hand-written codec)
};

// A default-constructed value of a type, destroyed with it.
class Scratch
{
public:
	explicit Scratch(const ValueType &type);
	~Scratch();
	Scratch(const Scratch &) = delete;
	Scratch &operator=(const Scratch &) = delete;
	void *Get() { return pointer; }

private:
	const ecs_type_info_t *info;
	std::vector<std::max_align_t> storage;
	void *pointer = nullptr;
};

// Resolves the codec of \a type: its Codec trait, else nothing for a tag, else its reflection.
bool ResolveValueType(flecs::world_t *world, flecs::entity_t type, ValueType &out, std::string &error);
// Encodes the entity's value of \a type (nothing for a tag).
void EncodeComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, BitStream &out, const WriteContext &context);
Encoded EncodeComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, const WriteContext &context);
// Sets the entity's component from a decoded value (adds a tag).
void SetComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, const void *value);
// Decodes a value and sets it on the entity; false on malformed input, the entity untouched.
bool ApplyComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, BitStream &in, ReadContext &context);

// -------------------------------------------------------------------------------------------
// Protocol
// -------------------------------------------------------------------------------------------

struct Rule
{
	ValueType value;
	Replicate options;
	bool predicted = false;
	Interpolate interpolate;
	Validate validate;
};

struct MessageType
{
	ValueType value;
	Message options;
};

struct InputType
{
	ValueType value;
};

struct OutgoingMessage
{
	Channel channel;
	BitStream bits;
};

// -------------------------------------------------------------------------------------------
// Server
// -------------------------------------------------------------------------------------------

// What the server tracks for one replicated entity.
struct EntityRecord
{
	// Per rule: the tick of the last observed write (0: never).
	std::vector<uint32_t> changeTick;
	// Components present at the start of the current pass.
	uint64_t mask = 0;
	// Highest changeTick, to skip unchanged entities quickly.
	uint32_t lastChange = 0;
	// The owning client entity (0: the server) and the authority epoch, bumped by every change of
	// owner and every correction.
	flecs::entity_t owner = 0;
	uint32_t epoch = 0;
	bool correction = false;
	// Newest owner write sequence applied (per epoch).
	uint32_t lastOwnerSeq = 0;
	// Tracked in the interest grid.
	bool spatial = false;
};

// What one client knows about one entity.
struct KnownEntity
{
	uint64_t mask = 0;      // components the client has
	uint32_t ackedTick = 0; // every change up to this tick has reached the client
	uint32_t epochSent = 0; // the authority epoch the client was told about
	bool owned = false;     // the client was told it owns the entity
	float accumulated = 0;  // priority accumulated while a budget deferred it
};

struct PendingMutation
{
	uint32_t tick = 0;
	TimeMS sentAt = 0;
	std::vector<flecs::entity_t> entities;
};

// Inputs of one type for one entity, by tick.
struct InputBuffer
{
	std::map<uint32_t, Encoded> ticks;
	bool seen = false;
};

struct ClientRecord
{
	flecs::entity_t entity = 0;
	PeerGuid guid{};
	SystemAddress address;
	bool authorized = false;
	std::unordered_map<flecs::entity_t, KnownEntity> known;
	std::map<uint32_t, PendingMutation> pending; // by mutation index
	uint32_t nextMutationIndex = 1;
	uint32_t lastUpdateTick = 0;
	std::vector<std::unique_ptr<OutgoingMessage>> outgoing;
	std::vector<uint32_t> ownerAcks;
	// The pass visits only what changed. The first pass after authorization (or a change of the
	// visibility policy) checks every entity instead.
	bool fullScan = true;
	// Spatial entities the client's observer saw at the last pass (diffed against the grid).
	std::unordered_set<flecs::entity_t> inView;
	// Visible entities waiting for the spawn budget.
	std::unordered_set<flecs::entity_t> pendingSpawns;
	// Known entities that may have values the client has not acknowledged.
	std::unordered_set<flecs::entity_t> unacked;
	// By (entity, input index).
	std::map<std::pair<flecs::entity_t, uint32_t>, InputBuffer> inputs;
	// Smallest (newest input tick - tick being simulated) seen since the last InputLead report.
	int32_t minInputLead = INT32_MAX;
	ReplicationStats stats;
};

struct ServerSide
{
	ServerConfig config;
	std::unordered_map<flecs::entity_t, EntityRecord> entities;
	std::vector<flecs::entity_t> despawned; // since the last pass
	std::unordered_map<PeerGuid, ClientRecord> clients;
	std::unordered_map<flecs::entity_t, PeerGuid> clientByEntity;
	uint32_t tick = 0;
	std::vector<flecs::entity_t> observers;
	std::unique_ptr<InterestGrid> grid;
	std::unordered_set<flecs::entity_t> interestDirty;
	std::unordered_set<flecs::entity_t> observerDirty;
	std::unordered_set<flecs::entity_t> ownerDirty;
	// Since the last pass, filled by observers so a pass never walks the whole world: entities
	// whose replicated components were added or removed, whose values were set, whose visibility
	// may have changed (new, spatial or not, VisibleTo / HiddenFrom), and pending corrections.
	std::unordered_set<flecs::entity_t> structureDirty;
	std::unordered_set<flecs::entity_t> valueDirty;
	std::unordered_set<flecs::entity_t> visibilityDirty;
	std::unordered_set<flecs::entity_t> corrections;
	// Values encoded during the current pass, by entity and component mask: every client sent
	// the same components of an entity gets the same bytes (encoding does not depend on the
	// client). Cleared at each pass.
	std::unordered_map<flecs::entity_t, std::vector<std::pair<uint64_t, Encoded>>> encoded;
	bool shareEncodings = false; // more than one authorized client this pass
	// Rule masks by option.
	uint64_t ownerOnlyMask = 0, ownerWriterMask = 0, onceMask = 0, tagMask = 0;
};

// -------------------------------------------------------------------------------------------
// Client
// -------------------------------------------------------------------------------------------

using History = std::deque<std::pair<uint32_t, Encoded>>;

struct RemoteEntity
{
	flecs::entity_t local = 0;
	uint32_t mutationTick = 0; // tick of the newest mutation applied
	bool controlled = false;
	uint32_t epoch = 0;
	// Owner writes: per rule, the owner clock of the last local write; and the newest clock the
	// server acknowledged.
	std::vector<uint32_t> ownerChange;
	uint32_t ownerAcked = 0;
	// Per rule: confirmed server values (predicted and interpolated rules) and predicted values.
	std::vector<History> confirmed, predicted;
	// Per input type: the local inputs by simulation tick (controlled entities).
	std::vector<History> inputs;
};

struct BufferedMutation
{
	uint32_t requiredUpdateTick;
	std::vector<unsigned char> bytes;
	BitSize_t bits;
};

struct PendingOwnerUpdate
{
	uint32_t clock = 0;
	TimeMS sentAt = 0;
	std::vector<uint64_t> entities; // server ids
};

struct RollbackCheck
{
	uint64_t serverEntity;
	uint32_t tick;
};

struct ClientSide
{
	ClientConfig config;
	ClientStatus::State state = ClientStatus::State::Disconnected;
	PeerGuid server{};
	SystemAddress serverAddress;
	std::unordered_map<uint64_t, RemoteEntity> remote;
	std::unordered_map<flecs::entity_t, uint64_t> serverOf; // local -> server id
	uint32_t lastUpdateTick = 0;
	bool receivedUpdate = false;
	std::deque<BufferedMutation> buffered;
	std::vector<uint32_t> acks;
	std::vector<std::unique_ptr<OutgoingMessage>> outgoing;
	ReplicationStats stats;
	flecs::world_t *world = nullptr;
	// The component replication is writing right now (entity, component id), so the owner-write
	// observer ignores exactly that write and not what game observers do in reaction to it.
	flecs::entity_t applyingEntity = 0;
	flecs::id_t applyingComponent = 0;

	// Owner writes.
	std::unordered_set<uint64_t> controlled;
	uint32_t ownerClock = 0;
	uint32_t ownerSeq = 0;
	std::map<uint32_t, PendingOwnerUpdate> ownerPending;
	std::vector<flecs::entity_t> observers;

	// Timeline: the measured tick duration, and an anchor (a server tick as received at a local
	// time, in ms) advanced at that rate and corrected by every received tick.
	uint32_t timelineSamples = 0;
	uint32_t lastSampleTick = 0;
	double lastSampleMs = 0;
	double tickMs = 0;
	// Recent (tick, local ms) samples: the tick duration is the slope across them, which
	// averages the jitter out.
	std::deque<std::pair<uint32_t, double>> tickSamples;
	double anchorTick = 0, anchorMs = 0, jitterTicks = 0;
	bool simulationStarted = false;
	// Ticks added to the simulation target from the server's InputLead reports.
	double leadCorrection = 0;

	// Prediction.
	std::vector<RollbackCheck> rollbackChecks;
};

// -------------------------------------------------------------------------------------------
// Runtime
// -------------------------------------------------------------------------------------------

enum class Role : uint8_t
{
	None,
	Server,
	Client
};

struct State
{
	std::vector<Rule> rules;
	std::vector<MessageType> messages;
	std::vector<InputType> inputs;
	std::unordered_map<flecs::id_t, uint32_t> ruleByComponent;
	std::unordered_map<flecs::id_t, uint32_t> messageByComponent;
	std::unordered_map<flecs::id_t, uint32_t> inputByComponent;
	uint64_t hash = 0;

	Role role = Role::None;
	RakPeerInterface *peer = nullptr;
	// The peer replication failed to start on (ProtocolError): not retried until the role changes.
	RakPeerInterface *failedPeer = nullptr;
	std::unique_ptr<ServerSide> server;
	std::unique_ptr<ClientSide> client;

	static ReadContext MakeReadContext(flecs::world_t *world, ClientSide *client, uint32_t tick)
	{
		ReadContext context;
		context.world = world;
		context.tick = tick;
		context.client = client;
		return context;
	}
	// The grid's private members (VisibleOf, RefreshObservers) are reached through State.
	static const std::vector<NetworkID> *VisibleOf(InterestGrid &grid, PeerGuid guid) { return grid.VisibleOf(guid); }
	static void RefreshObservers(InterestGrid &grid, const std::vector<PeerGuid> &guids, ParallelExecutor &executor) { grid.RefreshObservers(guids, executor); }
	static bool ScopeOf(const InterestGrid &grid, NetworkID id, SpatialScope &out) { return grid.ScopeOf(id, out); }
};

// Singleton holding the replication runtime of a world.
struct Runtime
{
	std::shared_ptr<State> state;
};

// Builds the protocol from the traits registered in \a world: false (with a reason) when a type
// cannot be carried.
bool BuildProtocol(flecs::world &world, State &state, std::string &error);
std::shared_ptr<State> StateOf(flecs::world &world);
std::shared_ptr<State> FindState(const flecs::world &world);
void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, PeerGuid to);
// Emits a received message as a Flecs event of its type on \a entity (which has \a component).
void EmitMessage(flecs::world &world, const MessageType &type, const void *message, flecs::entity_t entity, flecs::id_t component);
template <class Fn>
void ForEachWith(flecs::world_t *world, flecs::id_t id, Fn &&fn)
{
	ecs_iter_t it = ecs_each_id(world, id);
	while (ecs_each_next(&it))
		for (int32_t i = 0; i < it.count; ++i)
			fn(it.entities[i]);
}
// The entities with \a id, collected (safe to change them afterwards).
std::vector<flecs::entity_t> CollectWith(flecs::world_t *world, flecs::id_t id);

// Server (ecs_server.cpp).
void ServerStart(flecs::world &world, const std::shared_ptr<State> &state);
void ServerStop(flecs::world &world, State &state);
void ServerHandlePacket(flecs::world &world, State &state, const Packet &packet);
void ServerAfterReceive(flecs::world &world, State &state);
void ServerSend(flecs::world &world, State &state);
flecs::entity_t ServerClientEntity(const State &state, PeerGuid guid);

// Client (ecs_client.cpp).
void ClientStart(flecs::world &world, const std::shared_ptr<State> &state);
void ClientStop(flecs::world &world, State &state);
void ClientHandlePacket(flecs::world &world, State &state, const Packet &packet);
void ClientAfterReceive(flecs::world &world, State &state);
void ClientSend(flecs::world &world, State &state);
}
}
}
