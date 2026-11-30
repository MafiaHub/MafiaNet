// Copyright (c) 2026, MafiaHub. MIT license.

#include "mafianet/ecs.h"

#include "mafianet/get_time.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"

#include <algorithm>
#include <deque>
#include <map>
#include <unordered_set>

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
	Update,      // server -> client, reliable ordered
	Mutation,    // server -> client, unreliable
	Ack,         // client -> server, reliable: mutation indices
	Message,     // either way: varuint message index, payload
};

// Bounds on what a remote peer may make us allocate or loop over.
constexpr uint64_t MaxRecordBits = 8ull * 1024 * 1024;
constexpr uint64_t MaxListLength = 1u << 20;
// Header bytes (ID, kind, ticks, index) plus RakNet/crypto overhead kept out of a datagram.
constexpr int MutationHeadroomBytes = 128;
constexpr uint32_t MinMutationMessageBytes = 256;

void WriteVarUInt(BitStream &out, uint64_t value)
{
	do
	{
		uint8_t byte = static_cast<uint8_t>(value & 0x7f);
		value >>= 7;
		if (value)
			byte |= 0x80;
		out.Write(byte);
	} while (value);
}

bool ReadVarUInt(BitStream &in, uint64_t &value)
{
	value = 0;
	for (unsigned shift = 0; shift < 64; shift += 7)
	{
		uint8_t byte;
		if (!in.Read(byte))
			return false;
		value |= static_cast<uint64_t>(byte & 0x7f) << shift;
		if (!(byte & 0x80))
			return true;
	}
	return false;
}

namespace
{
uint64_t Fnv1a(uint64_t hash, const void *data, std::size_t size)
{
	const auto *bytes = static_cast<const unsigned char *>(data);
	for (std::size_t i = 0; i < size; ++i)
	{
		hash ^= bytes[i];
		hash *= 1099511628211ull;
	}
	return hash;
}
uint64_t HashString(uint64_t hash, const std::string &text)
{
	const uint64_t size = text.size();
	hash = Fnv1a(hash, &size, sizeof(size));
	return Fnv1a(hash, text.data(), text.size());
}

// A value written to its own stream, then framed as varuint bit length + bits.
void WriteFramed(BitStream &out, BitStream &payload)
{
	WriteVarUInt(out, payload.GetNumberOfBitsUsed());
	payload.ResetReadPointer();
	out.Write(payload, payload.GetNumberOfBitsUsed());
}

bool ReadFramed(BitStream &in, BitStream &payload)
{
	uint64_t bits;
	if (!ReadVarUInt(in, bits) || bits > MaxRecordBits || bits > in.GetNumberOfUnreadBits())
		return false;
	payload.Reset();
	if (bits && !in.Read(payload, static_cast<BitSize_t>(bits)))
		return false;
	payload.ResetReadPointer();
	return true;
}

Reliability ReliabilityOf(Channel channel)
{
	switch (channel)
	{
	case Channel::Ordered:
		return Reliability::ReliableOrdered;
	case Channel::Unordered:
		return Reliability::Reliable;
	case Channel::Unreliable:
		return Reliability::Unreliable;
	}
	return Reliability::ReliableOrdered;
}

bool TickNewer(uint32_t a, uint32_t b)
{
	return static_cast<int32_t>(a - b) > 0;
}
}

// -------------------------------------------------------------------------------------------
// Server side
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
};

// What one client knows about one entity.
struct KnownEntity
{
	uint64_t mask = 0;      // components the client has
	uint32_t ackedTick = 0; // every change up to this tick has reached the client
};

struct PendingMutation
{
	uint32_t tick = 0;
	TimeMS sentAt = 0;
	std::vector<flecs::entity_t> entities;
};

struct OutgoingMessage
{
	Channel channel;
	BitStream bits;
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
};

// -------------------------------------------------------------------------------------------
// Client side
// -------------------------------------------------------------------------------------------

struct RemoteEntity
{
	flecs::entity_t local = 0;
	uint32_t mutationTick = 0; // tick of the newest mutation applied
};

struct BufferedMutation
{
	uint32_t requiredUpdateTick;
	std::vector<unsigned char> bytes;
	BitSize_t bits;
};

struct ClientSide
{
	ClientConfig config;
	ClientStatus::State state = ClientStatus::State::Disconnected;
	PeerGuid server{};
	SystemAddress serverAddress;
	std::unordered_map<uint64_t, RemoteEntity> remote;
	uint32_t lastUpdateTick = 0;
	bool receivedUpdate = false;
	std::deque<BufferedMutation> buffered;
	std::vector<uint32_t> acks;
	std::vector<std::unique_ptr<OutgoingMessage>> outgoing;
	ReplicationStats stats;
	flecs::world_t *world = nullptr;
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
	std::unordered_map<flecs::id_t, uint32_t> ruleByComponent;
	std::unordered_map<std::type_index, uint32_t> messageByType;
	bool frozen = false;
	uint64_t hash = 0;

	Role role = Role::None;
	RakPeerInterface *peer = nullptr;
	std::unique_ptr<ServerSide> server;
	std::unique_ptr<ClientSide> client;

	void Freeze();
	static ReadContext MakeReadContext(flecs::world_t *world, ClientSide *client, uint32_t tick)
	{
		ReadContext context;
		context.world = world;
		context.tick = tick;
		context.client = client;
		return context;
	}
};

void State::Freeze()
{
	if (frozen)
		return;
	frozen = true;
	std::sort(rules.begin(), rules.end(), [](const Rule &a, const Rule &b)
	          { return a.name < b.name; });
	std::sort(messages.begin(), messages.end(), [](const MessageType &a, const MessageType &b)
	          { return a.name < b.name; });
	ruleByComponent.clear();
	messageByType.clear();
	uint64_t h = 1469598103934665603ull;
	const char tag[] = "mafianet.ecs.1";
	h = Fnv1a(h, tag, sizeof(tag));
	for (uint32_t i = 0; i < rules.size(); ++i)
	{
		ruleByComponent[rules[i].component] = i;
		h = HashString(h, rules[i].name);
		h = HashString(h, rules[i].codecId);
		h = Fnv1a(h, &rules[i].codecVersion, sizeof(rules[i].codecVersion));
	}
	for (uint32_t i = 0; i < messages.size(); ++i)
	{
		messageByType[messages[i].type] = i;
		h = HashString(h, messages[i].name);
		h = HashString(h, messages[i].codecId);
		h = Fnv1a(h, &messages[i].codecVersion, sizeof(messages[i].codecVersion));
		const uint8_t direction = static_cast<uint8_t>(messages[i].direction), channel = static_cast<uint8_t>(messages[i].channel);
		h = Fnv1a(h, &direction, 1);
		h = Fnv1a(h, &channel, 1);
	}
	hash = h;
}

namespace
{
std::shared_ptr<State> StateOf(flecs::world &world)
{
	world.import <Module>();
	auto &runtime = world.ensure<Runtime>();
	if (!runtime.state)
		runtime.state = std::make_shared<State>();
	return runtime.state;
}

std::shared_ptr<State> FindState(const flecs::world &world)
{
	const auto *runtime = world.try_get<Runtime>();
	return runtime ? runtime->state : nullptr;
}

void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, PeerGuid to)
{
	state.peer->Send(&bits, Priority::High, reliability, channel, ToGuid(to), false);
}

void BeginRecord(BitStream &out, Kind kind)
{
	out.Write(static_cast<MessageID>(ID_ECS_REPLICATION));
	out.Write(static_cast<uint8_t>(kind));
}
}

bool RegisterRule(flecs::world &world, Rule rule)
{
	auto state = StateOf(world);
	if (state->frozen || state->rules.size() >= MaxReplicatedComponents)
		return false;
	for (const auto &existing : state->rules)
		if (existing.name == rule.name || existing.component == rule.component)
			return false;
	state->rules.push_back(std::move(rule));
	return true;
}

bool RegisterMessage(flecs::world &world, MessageType type)
{
	auto state = StateOf(world);
	if (state->frozen)
		return false;
	for (const auto &existing : state->messages)
		if (existing.name == type.name || existing.type == type.type)
			return false;
	state->messages.push_back(std::move(type));
	return true;
}

bool QueueServerMessage(flecs::world &world, std::type_index type, const void *message, ToClients target)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Server)
		return false;
	auto found = state->messageByType.find(type);
	if (found == state->messageByType.end())
		return false;
	const MessageType &messageType = state->messages[found->second];
	if (messageType.direction != MessageDirection::ServerToClient)
		return false;
	auto &server = *state->server;
	if (target.mode == ToClients::Mode::Direct)
	{
		auto client = server.clientByEntity.find(target.client);
		if (client == server.clientByEntity.end() || !server.clients[client->second].authorized)
			return false;
	}
	BitStream body;
	BeginRecord(body, Kind::Message);
	WriteVarUInt(body, found->second);
	WriteContext context{world.c_ptr(), server.tick};
	messageType.write(message, body, context);
	for (auto &[guid, client] : server.clients)
	{
		if (!client.authorized)
			continue;
		const bool chosen = target.mode == ToClients::Mode::Broadcast ||
		                    (target.mode == ToClients::Mode::Direct && client.entity == target.client) ||
		                    (target.mode == ToClients::Mode::BroadcastExcept && client.entity != target.client);
		if (!chosen)
			continue;
		auto outgoing = std::make_unique<OutgoingMessage>();
		outgoing->channel = messageType.channel;
		body.ResetReadPointer();
		outgoing->bits.Write(body);
		client.outgoing.push_back(std::move(outgoing));
	}
	return true;
}

bool QueueClientMessage(flecs::world &world, std::type_index type, const void *message)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Client || state->client->state != ClientStatus::State::Authorized)
		return false;
	auto found = state->messageByType.find(type);
	if (found == state->messageByType.end())
		return false;
	const MessageType &messageType = state->messages[found->second];
	if (messageType.direction != MessageDirection::ClientToServer)
		return false;
	auto outgoing = std::make_unique<OutgoingMessage>();
	outgoing->channel = messageType.channel;
	BeginRecord(outgoing->bits, Kind::Message);
	WriteVarUInt(outgoing->bits, found->second);
	WriteContext context{world.c_ptr(), state->client->lastUpdateTick};
	messageType.write(message, outgoing->bits, context);
	state->client->outgoing.push_back(std::move(outgoing));
	return true;
}

// -------------------------------------------------------------------------------------------
// Server implementation
// -------------------------------------------------------------------------------------------

namespace
{
void InstallServerObservers(flecs::world &world, const std::shared_ptr<State> &state)
{
	auto &server = *state->server;
	std::weak_ptr<State> weak = state;
	for (uint32_t ruleIndex = 0; ruleIndex < state->rules.size(); ++ruleIndex)
	{
		const Rule &rule = state->rules[ruleIndex];
		// A tag has no value: only its addition matters, and that is seen from the entity's type.
		if (rule.tag)
			continue;
		auto observer = world.observer()
		                    .with(rule.component)
		                    .event(flecs::OnSet)
		                    .each([weak, ruleIndex](flecs::iter &it, size_t row)
		                          {
			auto locked = weak.lock();
			if (!locked || locked->role != Role::Server)
				return;
			auto &side = *locked->server;
			auto record = side.entities.find(it.entity(row).id());
			if (record == side.entities.end())
				return;
			const uint32_t tick = side.tick + 1;
			record->second.changeTick[ruleIndex] = tick;
			record->second.lastChange = tick; });
		server.observers.push_back(observer.id());
	}
	// Tracking starts when the tag is added; values set before count as changed then.
	auto added = world.observer().with<Replicated>().event(flecs::OnAdd).each([weak](flecs::iter &it, size_t row)
	                                                                          {
		auto locked = weak.lock();
		if (!locked || locked->role != Role::Server)
			return;
		auto &side = *locked->server;
		EntityRecord record;
		record.changeTick.assign(locked->rules.size(), side.tick + 1);
		record.lastChange = side.tick + 1;
		side.entities[it.entity(row).id()] = std::move(record); });
	server.observers.push_back(added.id());
	auto removed = world.observer().with<Replicated>().event(flecs::OnRemove).each([weak](flecs::iter &it, size_t row)
	                                                                               {
		auto locked = weak.lock();
		if (!locked || locked->role != Role::Server)
			return;
		auto &side = *locked->server;
		const flecs::entity_t entity = it.entity(row).id();
		if (side.entities.erase(entity))
			side.despawned.push_back(entity); });
	server.observers.push_back(removed.id());
}

template <class Fn>
void ForEachReplicated(flecs::world_t *world, Fn &&fn)
{
	ecs_iter_t it = ecs_each_id(world, flecs::_::type<Replicated>::id(world));
	while (ecs_each_next(&it))
		for (int32_t i = 0; i < it.count; ++i)
			fn(it.entities[i]);
}

uint64_t ComponentMask(flecs::world_t *world, flecs::entity_t entity, const State &state)
{
	uint64_t mask = 0;
	for (uint32_t i = 0; i < state.rules.size(); ++i)
		if (ecs_has_id(world, entity, state.rules[i].component))
			mask |= uint64_t(1) << i;
	return mask;
}

uint32_t MutationBudget(const State &state, const ClientRecord &client)
{
	if (state.server->config.mutationMessageBytes)
		return state.server->config.mutationMessageBytes;
	const int mtu = state.peer->GetMTUSize(client.address);
	const int budget = mtu - MutationHeadroomBytes;
	return budget > static_cast<int>(MinMutationMessageBytes) ? static_cast<uint32_t>(budget) : MinMutationMessageBytes;
}

void WriteValues(BitStream &out, flecs::world_t *world, flecs::entity_t entity, const State &state, uint64_t mask, const WriteContext &context)
{
	uint64_t count = 0;
	for (uint64_t m = mask; m; m &= m - 1)
		++count;
	WriteVarUInt(out, count);
	BitStream payload;
	for (uint32_t i = 0; i < state.rules.size(); ++i)
	{
		if (!(mask & (uint64_t(1) << i)))
			continue;
		WriteVarUInt(out, i);
		payload.Reset();
		state.rules[i].write(world, entity, payload, context);
		WriteFramed(out, payload);
	}
}

void ServeClient(flecs::world &world, State &state, ClientRecord &client, const std::vector<flecs::entity_t> &order)
{
	auto &server = *state.server;
	flecs::world_t *w = world.c_ptr();
	const uint32_t tick = server.tick;
	const WriteContext context{w, tick};
	const ClientVisibility *visibility = ecs_is_alive(w, client.entity) ? flecs::entity(w, client.entity).try_get<ClientVisibility>() : nullptr;
	auto visible = [&](flecs::entity_t entity)
	{ return visibility ? visibility->IsVisible(entity, server.config.visibility) : server.config.visibility == VisibilityPolicy::All; };

	// --- Update: despawns, spawns, insertions and removals (reliable, ordered) ---
	BitStream despawns;
	uint64_t despawnCount = 0;
	for (flecs::entity_t entity : server.despawned)
	{
		if (client.known.erase(entity))
		{
			WriteVarUInt(despawns, entity);
			++despawnCount;
		}
	}
	// Entities the client knows that it may no longer see.
	for (auto it = client.known.begin(); it != client.known.end();)
	{
		if (!visible(it->first))
		{
			WriteVarUInt(despawns, it->first);
			++despawnCount;
			it = client.known.erase(it);
		}
		else
			++it;
	}

	BitStream changes;
	uint64_t changeCount = 0;
	// Components inserted this pass are sent reliably; mutations skip them.
	std::unordered_map<flecs::entity_t, uint64_t> insertedNow;
	for (flecs::entity_t entity : order)
	{
		if (!visible(entity))
			continue;
		const EntityRecord &record = server.entities[entity];
		auto known = client.known.find(entity);
		if (known == client.known.end())
		{
			changes.Write(true); // spawn
			WriteVarUInt(changes, entity);
			WriteVarUInt(changes, 0); // removals
			WriteValues(changes, w, entity, state, record.mask, context);
			KnownEntity fresh;
			fresh.mask = record.mask;
			fresh.ackedTick = tick;
			client.known.emplace(entity, fresh);
			++changeCount;
			++client.stats.spawns;
			continue;
		}
		const uint64_t inserted = record.mask & ~known->second.mask;
		const uint64_t removed = known->second.mask & ~record.mask;
		if (!inserted && !removed)
			continue;
		changes.Write(false);
		WriteVarUInt(changes, entity);
		uint64_t removedCount = 0;
		for (uint64_t m = removed; m; m &= m - 1)
			++removedCount;
		WriteVarUInt(changes, removedCount);
		for (uint32_t i = 0; i < state.rules.size(); ++i)
			if (removed & (uint64_t(1) << i))
				WriteVarUInt(changes, i);
		WriteValues(changes, w, entity, state, inserted, context);
		known->second.mask = record.mask;
		insertedNow[entity] = inserted;
		++changeCount;
		client.stats.insertions += static_cast<uint64_t>(inserted ? 1 : 0);
		client.stats.removals += removedCount;
	}

	if (despawnCount || changeCount)
	{
		BitStream update;
		BeginRecord(update, Kind::Update);
		update.Write(tick);
		WriteVarUInt(update, despawnCount);
		update.Write(despawns);
		WriteVarUInt(update, changeCount);
		update.Write(changes);
		SendBits(state, update, Reliability::ReliableOrdered, server.config.updateChannel, client.guid);
		client.lastUpdateTick = tick;
		++client.stats.updateMessages;
		client.stats.updateBytes += update.GetNumberOfBytesUsed();
		client.stats.despawns += despawnCount;
	}

	// Ordered messages follow the update on its channel; the others go their own way.
	for (auto &message : client.outgoing)
	{
		const Reliability reliability = ReliabilityOf(message->channel);
		const char channel = message->channel == Channel::Ordered ? server.config.updateChannel : 0;
		SendBits(state, message->bits, reliability, channel, client.guid);
	}
	client.outgoing.clear();

	// --- Mutations: values changed since the client's last acknowledged tick (unreliable) ---
	const uint32_t budgetBytes = MutationBudget(state, client);
	BitStream body;
	uint64_t bodyEntities = 0;
	std::vector<flecs::entity_t> bodyList;
	BitStream entry;
	auto flush = [&]()
	{
		if (!bodyEntities)
			return;
		const uint32_t index = client.nextMutationIndex++;
		BitStream message;
		BeginRecord(message, Kind::Mutation);
		message.Write(tick);
		message.Write(client.lastUpdateTick);
		message.Write(index);
		WriteVarUInt(message, bodyEntities);
		message.Write(body);
		SendBits(state, message, Reliability::Unreliable, 0, client.guid);
		PendingMutation pending;
		pending.tick = tick;
		pending.sentAt = GetTimeMS();
		pending.entities = std::move(bodyList);
		client.pending[index] = std::move(pending);
		++client.stats.mutationMessages;
		client.stats.mutationBytes += message.GetNumberOfBytesUsed();
		body.Reset();
		bodyEntities = 0;
		bodyList.clear();
	};
	for (flecs::entity_t entity : order)
	{
		auto known = client.known.find(entity);
		if (known == client.known.end())
			continue;
		const EntityRecord &record = server.entities[entity];
		if (!TickNewer(record.lastChange, known->second.ackedTick))
			continue;
		uint64_t changed = 0;
		const auto inserted = insertedNow.find(entity);
		const uint64_t skip = inserted == insertedNow.end() ? 0 : inserted->second;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			const uint64_t bit = uint64_t(1) << i;
			if ((known->second.mask & bit) && !(skip & bit) && !state.rules[i].tag && TickNewer(record.changeTick[i], known->second.ackedTick))
				changed |= bit;
		}
		if (!changed)
			continue;
		entry.Reset();
		WriteVarUInt(entry, entity);
		WriteValues(entry, w, entity, state, changed, context);
		if (bodyEntities && BITS_TO_BYTES(body.GetNumberOfBitsUsed() + entry.GetNumberOfBitsUsed()) > budgetBytes)
			flush();
		body.Write(entry);
		++bodyEntities;
		bodyList.push_back(entity);
		++client.stats.mutations;
	}
	flush();

	// Bound the bookkeeping of mutation messages that were never acknowledged.
	const TimeMS now = GetTimeMS();
	for (auto it = client.pending.begin(); it != client.pending.end();)
	{
		if (now - it->second.sentAt > server.config.mutationTimeoutMs)
			it = client.pending.erase(it);
		else
			++it;
	}
}

void ServerSend(flecs::world &world, State &state)
{
	auto &server = *state.server;
	++server.tick;
	world.ensure<ReplicationTick>().value = server.tick;
	flecs::world_t *w = world.c_ptr();

	// One pass over the replicated entities: current component masks, a stable order.
	std::vector<flecs::entity_t> order;
	order.reserve(server.entities.size());
	ForEachReplicated(w, [&](flecs::entity_t entity)
	                  {
		auto record = server.entities.find(entity);
		if (record == server.entities.end())
			return;
		record->second.mask = ComponentMask(w, entity, state);
		order.push_back(entity); });

	for (auto &[guid, client] : server.clients)
		if (client.authorized)
			ServeClient(world, state, client, order);
	server.despawned.clear();
}

void ServerAccept(flecs::world &world, State &state, const Packet &packet)
{
	auto &server = *state.server;
	const PeerGuid guid = ToPeerGuid(packet.guid);
	if (server.clients.count(guid))
		return;
	flecs::entity entity = world.entity().set<ConnectedClient>({guid, packet.systemAddress});
	ClientRecord record;
	record.entity = entity.id();
	record.guid = guid;
	record.address = packet.systemAddress;
	server.clientByEntity[entity.id()] = guid;
	server.clients.emplace(guid, std::move(record));
}

void ServerDrop(flecs::world &world, State &state, PeerGuid guid)
{
	auto &server = *state.server;
	auto found = server.clients.find(guid);
	if (found == server.clients.end())
		return;
	const flecs::entity_t entity = found->second.entity;
	server.clientByEntity.erase(entity);
	server.clients.erase(found);
	if (ecs_is_alive(world.c_ptr(), entity))
		ecs_delete(world.c_ptr(), entity);
}

void ServerHandleRecord(flecs::world &world, State &state, const Packet &packet, BitStream &in, Kind kind)
{
	auto &server = *state.server;
	auto found = server.clients.find(ToPeerGuid(packet.guid));
	if (found == server.clients.end())
		return;
	ClientRecord &client = found->second;
	switch (kind)
	{
	case Kind::Hello:
	{
		uint64_t hash;
		if (!in.Read(hash) || client.authorized)
			return;
		const bool accepted = hash == state.hash;
		BitStream reply;
		BeginRecord(reply, Kind::HelloResult);
		reply.Write(static_cast<uint8_t>(accepted ? 1 : 0));
		reply.Write(state.hash);
		SendBits(state, reply, Reliability::ReliableOrdered, server.config.updateChannel, client.guid);
		if (accepted)
		{
			client.authorized = true;
			if (ecs_is_alive(world.c_ptr(), client.entity))
				flecs::entity(world, client.entity).add<AuthorizedClient>();
		}
		else
		{
			// The reply is queued before the close, so the client learns why.
			state.peer->CloseConnection(ToGuid(client.guid), true, static_cast<unsigned char>(server.config.updateChannel));
			ServerDrop(world, state, client.guid);
		}
		return;
	}
	case Kind::Ack:
	{
		uint64_t count;
		if (!client.authorized || !ReadVarUInt(in, count) || count > MaxListLength)
			return;
		for (uint64_t i = 0; i < count; ++i)
		{
			uint32_t index;
			if (!in.Read(index))
			{
				++client.stats.rejected;
				return;
			}
			auto pending = client.pending.find(index);
			if (pending == client.pending.end())
				continue;
			for (flecs::entity_t entity : pending->second.entities)
			{
				auto known = client.known.find(entity);
				if (known != client.known.end() && TickNewer(pending->second.tick, known->second.ackedTick))
					known->second.ackedTick = pending->second.tick;
			}
			client.pending.erase(pending);
			++client.stats.acks;
		}
		return;
	}
	case Kind::Message:
	{
		uint64_t index;
		if (!client.authorized || !ReadVarUInt(in, index) || index >= state.messages.size())
		{
			++client.stats.rejected;
			return;
		}
		const MessageType &type = state.messages[index];
		ReadContext context = State::MakeReadContext(world.c_ptr(), nullptr, server.tick);
		if (type.direction != MessageDirection::ClientToServer || !type.deliver(world.c_ptr(), client.entity, in, context))
			++client.stats.rejected;
		return;
	}
	default:
		++client.stats.rejected;
		return;
	}
}

// -------------------------------------------------------------------------------------------
// Client implementation
// -------------------------------------------------------------------------------------------

void SetClientState(flecs::world &world, ClientSide &client, ClientStatus::State next)
{
	client.state = next;
	auto &status = world.ensure<ClientStatus>();
	status.state = next;
	status.server = client.server;
}

void ClientResetEntities(flecs::world &world, ClientSide &client)
{
	for (auto &[serverEntity, remote] : client.remote)
		if (ecs_is_alive(world.c_ptr(), remote.local))
			ecs_delete(world.c_ptr(), remote.local);
	client.remote.clear();
	client.buffered.clear();
	client.acks.clear();
	client.outgoing.clear();
	client.lastUpdateTick = 0;
	client.receivedUpdate = false;
}

bool ApplyValues(flecs::world_t *world, State &state, flecs::entity_t local, BitStream &in, ReadContext &context, bool onlyExisting, uint64_t &applied)
{
	uint64_t count;
	if (!ReadVarUInt(in, count) || count > state.rules.size())
		return false;
	BitStream payload;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t ruleIndex;
		if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size() || !ReadFramed(in, payload))
			return false;
		const Rule &rule = state.rules[ruleIndex];
		// A late mutation never brings back a component a newer update removed.
		if (onlyExisting && !ecs_has_id(world, local, rule.component))
			continue;
		if (!rule.apply(world, local, payload, context) || payload.GetNumberOfUnreadBits() != 0)
			return false;
		++applied;
	}
	return true;
}

flecs::entity_t ClientSpawn(flecs::world &world, ClientSide &client, uint64_t serverEntity)
{
	auto &remote = client.remote[serverEntity];
	if (!remote.local || !ecs_is_alive(world.c_ptr(), remote.local))
		remote.local = world.entity().id();
	flecs::entity(world, remote.local).set<Remote>({serverEntity});
	return remote.local;
}

bool ClientApplyUpdate(flecs::world &world, State &state, BitStream &in)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	uint32_t tick;
	uint64_t despawns;
	if (!in.Read(tick) || !ReadVarUInt(in, despawns) || despawns > MaxListLength)
		return false;
	for (uint64_t i = 0; i < despawns; ++i)
	{
		uint64_t serverEntity;
		if (!ReadVarUInt(in, serverEntity))
			return false;
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end())
			continue;
		if (ecs_is_alive(w, found->second.local))
			ecs_delete(w, found->second.local);
		client.remote.erase(found);
		++client.stats.despawns;
	}
	uint64_t changes;
	if (!ReadVarUInt(in, changes) || changes > MaxListLength)
		return false;
	ReadContext context = State::MakeReadContext(w, &client, tick);
	for (uint64_t i = 0; i < changes; ++i)
	{
		bool spawn;
		uint64_t serverEntity, removals;
		if (!in.Read(spawn) || !ReadVarUInt(in, serverEntity) || !ReadVarUInt(in, removals) || removals > state.rules.size())
			return false;
		flecs::entity_t local;
		if (spawn)
		{
			local = ClientSpawn(world, client, serverEntity);
			client.remote[serverEntity].mutationTick = tick;
			++client.stats.spawns;
		}
		else
		{
			auto found = client.remote.find(serverEntity);
			if (found == client.remote.end())
				return false;
			local = found->second.local;
		}
		for (uint64_t r = 0; r < removals; ++r)
		{
			uint64_t ruleIndex;
			if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size())
				return false;
			ecs_remove_id(w, local, state.rules[ruleIndex].component);
			++client.stats.removals;
		}
		uint64_t applied = 0;
		if (!ApplyValues(w, state, local, in, context, false, applied))
			return false;
		if (!spawn)
			client.stats.insertions += applied;
	}
	client.lastUpdateTick = tick;
	client.receivedUpdate = true;
	auto &replicationTick = world.ensure<ReplicationTick>();
	if (TickNewer(tick, replicationTick.value))
		replicationTick.value = tick;
	++client.stats.updateMessages;
	return true;
}

// \return false on malformed input.
bool ClientApplyMutation(flecs::world &world, State &state, BitStream &in, uint32_t tick, uint32_t index)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	uint64_t entities;
	if (!ReadVarUInt(in, entities) || entities > MaxListLength)
		return false;
	ReadContext context = State::MakeReadContext(w, &client, tick);
	BitStream skipped;
	for (uint64_t i = 0; i < entities; ++i)
	{
		uint64_t serverEntity;
		if (!ReadVarUInt(in, serverEntity))
			return false;
		auto found = client.remote.find(serverEntity);
		const bool apply = found != client.remote.end() && TickNewer(tick, found->second.mutationTick) && ecs_is_alive(w, found->second.local);
		if (!apply)
		{
			// Despawned since, or a newer mutation already applied: skip its values.
			uint64_t count;
			if (!ReadVarUInt(in, count) || count > state.rules.size())
				return false;
			for (uint64_t c = 0; c < count; ++c)
			{
				uint64_t ruleIndex;
				if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size() || !ReadFramed(in, skipped))
					return false;
			}
			continue;
		}
		uint64_t applied = 0;
		if (!ApplyValues(w, state, found->second.local, in, context, true, applied))
			return false;
		found->second.mutationTick = tick;
		client.stats.mutations += applied;
	}
	auto &replicationTick = world.ensure<ReplicationTick>();
	if (TickNewer(tick, replicationTick.value))
		replicationTick.value = tick;
	client.acks.push_back(index);
	++client.stats.mutationMessages;
	return true;
}

// Mutations whose update has not arrived wait; this applies those that can go now.
void ClientDrainBuffered(flecs::world &world, State &state)
{
	auto &client = *state.client;
	for (auto it = client.buffered.begin(); it != client.buffered.end();)
	{
		if (!client.receivedUpdate || TickNewer(it->requiredUpdateTick, client.lastUpdateTick))
		{
			++it;
			continue;
		}
		BitStream in(it->bytes.data(), static_cast<unsigned int>(it->bytes.size()), false);
		in.SetWriteOffset(it->bits);
		uint32_t tick, required, index;
		in.Read(tick);
		in.Read(required);
		in.Read(index);
		if (!ClientApplyMutation(world, state, in, tick, index))
			++client.stats.rejected;
		it = client.buffered.erase(it);
	}
}

void ClientHandleRecord(flecs::world &world, State &state, const Packet &packet, BitStream &in, Kind kind)
{
	auto &client = *state.client;
	if (ToPeerGuid(packet.guid) != client.server)
		return;
	switch (kind)
	{
	case Kind::HelloResult:
	{
		uint8_t accepted;
		uint64_t serverHash;
		if (!in.Read(accepted) || !in.Read(serverHash) || client.state != ClientStatus::State::Connected)
			return;
		SetClientState(world, client, accepted ? ClientStatus::State::Authorized : ClientStatus::State::Rejected);
		return;
	}
	case Kind::Update:
		if (client.state != ClientStatus::State::Authorized || !ClientApplyUpdate(world, state, in))
		{
			++client.stats.rejected;
			return;
		}
		ClientDrainBuffered(world, state);
		return;
	case Kind::Mutation:
	{
		if (client.state != ClientStatus::State::Authorized)
			return;
		const BitSize_t start = in.GetReadOffset();
		uint32_t tick, required, index;
		if (!in.Read(tick) || !in.Read(required) || !in.Read(index))
		{
			++client.stats.rejected;
			return;
		}
		if (required && (!client.receivedUpdate || TickNewer(required, client.lastUpdateTick)))
		{
			if (client.buffered.size() >= client.config.maxBufferedMutations)
				client.buffered.pop_front();
			BufferedMutation buffered;
			buffered.requiredUpdateTick = required;
			in.SetReadOffset(start);
			BitStream copy;
			copy.Write(in);
			buffered.bits = copy.GetNumberOfBitsUsed();
			buffered.bytes.assign(copy.GetData(), copy.GetData() + copy.GetNumberOfBytesUsed());
			client.buffered.push_back(std::move(buffered));
			return;
		}
		if (!ClientApplyMutation(world, state, in, tick, index))
			++client.stats.rejected;
		return;
	}
	case Kind::Message:
	{
		uint64_t index;
		if (client.state != ClientStatus::State::Authorized || !ReadVarUInt(in, index) || index >= state.messages.size())
		{
			++client.stats.rejected;
			return;
		}
		const MessageType &type = state.messages[index];
		ReadContext context = State::MakeReadContext(world.c_ptr(), &client, client.lastUpdateTick);
		if (type.direction != MessageDirection::ServerToClient || !type.deliver(world.c_ptr(), 0, in, context))
			++client.stats.rejected;
		return;
	}
	default:
		++client.stats.rejected;
		return;
	}
}

void ClientSend(flecs::world &world, State &state)
{
	(void) world;
	auto &client = *state.client;
	if (client.state != ClientStatus::State::Authorized)
		return;
	if (!client.acks.empty())
	{
		BitStream ack;
		BeginRecord(ack, Kind::Ack);
		WriteVarUInt(ack, client.acks.size());
		for (uint32_t index : client.acks)
			ack.Write(index);
		SendBits(state, ack, Reliability::Reliable, 0, client.server);
		client.stats.acks += client.acks.size();
		client.acks.clear();
	}
	for (auto &message : client.outgoing)
	{
		const char channel = message->channel == Channel::Ordered ? client.config.updateChannel : 0;
		SendBits(state, message->bits, ReliabilityOf(message->channel), channel, client.server);
	}
	client.outgoing.clear();
}

void ClientConnected(flecs::world &world, State &state, const Packet &packet)
{
	auto &client = *state.client;
	ClientResetEntities(world, client);
	client.server = ToPeerGuid(packet.guid);
	client.serverAddress = packet.systemAddress;
	SetClientState(world, client, ClientStatus::State::Connected);
	BitStream hello;
	BeginRecord(hello, Kind::Hello);
	hello.Write(state.hash);
	SendBits(state, hello, Reliability::ReliableOrdered, client.config.updateChannel, client.server);
}

void ClientDisconnected(flecs::world &world, State &state, const Packet &packet)
{
	auto &client = *state.client;
	if (ToPeerGuid(packet.guid) != client.server)
		return;
	ClientResetEntities(world, client);
	const bool rejected = client.state == ClientStatus::State::Rejected;
	client.server = PeerGuid{};
	SetClientState(world, client, rejected ? ClientStatus::State::Rejected : ClientStatus::State::Disconnected);
}

void ClearMessageQueues(flecs::world &world, State &state)
{
	for (const auto &type : state.messages)
		type.clear(world.c_ptr());
	if (auto *packets = world.try_get_mut<ReceivedPackets>())
		packets->packets.clear();
}

void KeepPacket(flecs::world &world, const Packet &packet, flecs::entity_t client)
{
	ReceivedPacket kept;
	kept.guid = ToPeerGuid(packet.guid);
	kept.address = packet.systemAddress;
	kept.client = client;
	kept.data.assign(packet.data, packet.data + packet.length);
	world.ensure<ReceivedPackets>().packets.push_back(std::move(kept));
}

flecs::entity_t ClientEntityOf(const ServerSide &server, PeerGuid guid)
{
	auto found = server.clients.find(guid);
	return found == server.clients.end() ? 0 : found->second.entity;
}
}
}

// -------------------------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------------------------

flecs::entity_t ReadContext::MapEntity(uint64_t serverEntity)
{
	if (!client)
	{
		// Server side: the id is ours; refuse ids that are not live entities.
		return world && ecs_is_alive(world, serverEntity) ? static_cast<flecs::entity_t>(serverEntity) : 0;
	}
	auto &remote = client->remote[serverEntity];
	if (!remote.local || !ecs_is_alive(world, remote.local))
		remote.local = ecs_new(world);
	return remote.local;
}

Module::Module(flecs::world &world)
{
	world.module<Module>("mafianet::ecs");
	world.component<Replicated>("Replicated");
	world.component<Remote>("Remote");
	world.component<ConnectedClient>("ConnectedClient");
	world.component<AuthorizedClient>("AuthorizedClient");
	world.component<ClientVisibility>("ClientVisibility");
	world.component<ReplicationTick>("ReplicationTick").add(flecs::Singleton);
	world.component<ClientStatus>("ClientStatus").add(flecs::Singleton);
	world.component<ReceivedPackets>("ReceivedPackets").add(flecs::Singleton);
	world.component<detail::Runtime>("Runtime").add(flecs::Singleton);
	world.system("Receive").kind(flecs::OnLoad).immediate().run([](flecs::iter &it)
	                                                            {
		flecs::world real = it.world().get_world();
		Receive(real); });
	world.system("Send").kind(flecs::OnStore).immediate().run([](flecs::iter &it)
	                                                          {
		flecs::world real = it.world().get_world();
		Send(real); });
}

bool StartServer(flecs::world &world, RakPeerInterface &peer, ServerConfig config)
{
	auto state = detail::StateOf(world);
	if (state->role != detail::Role::None)
		return false;
	state->Freeze();
	state->peer = &peer;
	state->role = detail::Role::Server;
	state->server = std::make_unique<detail::ServerSide>();
	state->server->config = config;
	world.ensure<ReplicationTick>().value = 0;
	detail::InstallServerObservers(world, state);
	// Entities tagged before the start are tracked from now.
	detail::ForEachReplicated(world.c_ptr(), [&](flecs::entity_t entity)
	                          {
		detail::EntityRecord record;
		record.changeTick.assign(state->rules.size(), 1);
		record.lastChange = 1;
		state->server->entities[entity] = std::move(record); });
	return true;
}

bool StartClient(flecs::world &world, RakPeerInterface &peer, ClientConfig config)
{
	auto state = detail::StateOf(world);
	if (state->role != detail::Role::None)
		return false;
	state->Freeze();
	state->peer = &peer;
	state->role = detail::Role::Client;
	state->client = std::make_unique<detail::ClientSide>();
	state->client->config = config;
	state->client->world = world.c_ptr();
	world.ensure<ReplicationTick>().value = 0;
	detail::SetClientState(world, *state->client, ClientStatus::State::Disconnected);
	return true;
}

void Stop(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state || state->role == detail::Role::None)
		return;
	if (state->role == detail::Role::Server)
	{
		auto server = std::move(state->server);
		state->role = detail::Role::None;
		for (flecs::entity_t observer : server->observers)
			if (ecs_is_alive(world.c_ptr(), observer))
				ecs_delete(world.c_ptr(), observer);
		for (auto &[guid, client] : server->clients)
			if (ecs_is_alive(world.c_ptr(), client.entity))
				ecs_delete(world.c_ptr(), client.entity);
	}
	else
	{
		detail::ClientResetEntities(world, *state->client);
		detail::SetClientState(world, *state->client, ClientStatus::State::Disconnected);
		state->client.reset();
		state->role = detail::Role::None;
	}
	state->peer = nullptr;
}

void Receive(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state || state->role == detail::Role::None)
		return;
	detail::ClearMessageQueues(world, *state);
	RakPeerInterface &peer = *state->peer;
	for (Packet *packet = peer.Receive(); packet; peer.DeallocatePacket(packet), packet = peer.Receive())
	{
		if (state->role == detail::Role::None)
			continue; // stopped from inside a handler: drain the rest unprocessed
		if (packet->length == 0)
			continue;
		const MessageID id = packet->data[0];
		if (state->role == detail::Role::Server)
		{
			auto &server = *state->server;
			switch (id)
			{
			case ID_SESSION_CONFIG_REQUEST:
				if (server.config.acceptSessions)
				{
					peer.AcceptSession(packet->guid, nullptr, 0);
					continue;
				}
				break;
			case ID_NEW_INCOMING_CONNECTION:
				detail::ServerAccept(world, *state, *packet);
				break; // also surfaced
			case ID_DISCONNECTION_NOTIFICATION:
			case ID_CONNECTION_LOST:
				detail::ServerDrop(world, *state, ToPeerGuid(packet->guid));
				break; // also surfaced, so the game sees why
			case ID_ECS_REPLICATION:
			{
				BitStream in(packet->data, packet->length, false);
				in.IgnoreBytes(1);
				uint8_t kind;
				if (in.Read(kind))
					detail::ServerHandleRecord(world, *state, *packet, in, static_cast<detail::Kind>(kind));
				continue;
			}
			default:
				break;
			}
			detail::KeepPacket(world, *packet, detail::ClientEntityOf(server, ToPeerGuid(packet->guid)));
		}
		else
		{
			switch (id)
			{
			case ID_CONNECTION_REQUEST_ACCEPTED:
				detail::ClientConnected(world, *state, *packet);
				break; // also surfaced
			case ID_DISCONNECTION_NOTIFICATION:
			case ID_CONNECTION_LOST:
				detail::ClientDisconnected(world, *state, *packet);
				break;
			case ID_ECS_REPLICATION:
			{
				BitStream in(packet->data, packet->length, false);
				in.IgnoreBytes(1);
				uint8_t kind;
				if (in.Read(kind))
					detail::ClientHandleRecord(world, *state, *packet, in, static_cast<detail::Kind>(kind));
				continue;
			}
			default:
				break;
			}
			detail::KeepPacket(world, *packet, 0);
		}
	}
}

void Send(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state || state->role == detail::Role::None)
		return;
	if (state->role == detail::Role::Server)
		detail::ServerSend(world, *state);
	else
		detail::ClientSend(world, *state);
}

uint64_t ProtocolHash(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state)
		return 0;
	if (!state->frozen)
	{
		// Hash what is registered so far without freezing it.
		detail::State copy;
		copy.rules = state->rules;
		copy.messages = state->messages;
		copy.Freeze();
		return copy.hash;
	}
	return state->hash;
}

ReplicationStats GetStats(flecs::world &world, flecs::entity_t client)
{
	auto state = detail::FindState(world);
	if (!state)
		return {};
	if (state->role == detail::Role::Client)
		return state->client->stats;
	if (state->role == detail::Role::Server)
	{
		auto guid = state->server->clientByEntity.find(client);
		if (guid != state->server->clientByEntity.end())
			return state->server->clients[guid->second].stats;
	}
	return {};
}

flecs::entity_t FindRemote(flecs::world &world, uint64_t serverEntity)
{
	auto state = detail::FindState(world);
	if (!state || state->role != detail::Role::Client)
		return 0;
	auto found = state->client->remote.find(serverEntity);
	return found == state->client->remote.end() ? 0 : found->second.local;
}
}
}
