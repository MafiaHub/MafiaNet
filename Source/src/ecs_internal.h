// Copyright (c) 2026, MafiaHub. MIT license.
//
// Private state of ECS replication (mafianet/ecs.h), shared by ecs.cpp (registry, lifecycle,
// dispatch), ecs_server.cpp and ecs_client.cpp.

#pragma once

#include "mafianet/ecs.h"
#include "mafianet/time.h"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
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
	Input,       // client -> server, unreliable: varuint input index, u32 newest tick, framed inputs
	Tick,        // server -> client, unreliable: u32 tick (heartbeat for the timeline)
	InputLead,   // server -> client, unreliable: i32 smallest lead of the client's inputs lately
};

// Passes between two InputLead reports to a client that sends inputs.
constexpr uint32_t InputLeadInterval = 10;

// Bounds on what a remote peer may make us allocate or loop over.
constexpr uint64_t MaxRecordBits = 8ull * 1024 * 1024;
constexpr uint64_t MaxListLength = 1u << 20;
constexpr uint64_t MaxInputsPerMessage = 64;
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
	float priority = 1.0f;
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

struct BufferedInput
{
	std::vector<unsigned char> bytes;
	BitSize_t bits = 0;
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
	// Per input type: buffered inputs by tick, and whether any input of that type arrived.
	std::vector<std::map<uint32_t, BufferedInput>> inputs;
	std::vector<bool> inputSeen;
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
	// Rule masks by option.
	uint64_t ownerOnlyMask = 0, ownerWriterMask = 0, onceMask = 0, tagMask = 0;
};

// -------------------------------------------------------------------------------------------
// Client
// -------------------------------------------------------------------------------------------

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
	flecs::entity_t local;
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

	// Local inputs, per input type: encoded by simulation tick.
	std::vector<std::deque<std::pair<uint32_t, BufferedInput>>> inputHistory;

	// Prediction.
	std::vector<RollbackCheck> rollbackChecks;
	std::function<void(flecs::world &, uint32_t)> rollbackStep;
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
	std::unordered_map<std::type_index, uint32_t> messageByType;
	std::unordered_map<std::type_index, uint32_t> inputByType;
	bool frozen = false;
	uint64_t hash = 0;

	Role role = Role::None;
	RakPeerInterface *peer = nullptr;
	std::unique_ptr<ServerSide> server;
	std::unique_ptr<ClientSide> client;
	std::function<void(flecs::world &, uint32_t)> pendingRollbackStep;

	void Freeze();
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

std::shared_ptr<State> StateOf(flecs::world &world);
std::shared_ptr<State> FindState(const flecs::world &world);
void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, PeerGuid to);
template <class Fn>
void ForEachWith(flecs::world_t *world, flecs::id_t id, Fn &&fn)
{
	ecs_iter_t it = ecs_each_id(world, id);
	while (ecs_each_next(&it))
		for (int32_t i = 0; i < it.count; ++i)
			fn(it.entities[i]);
}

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
