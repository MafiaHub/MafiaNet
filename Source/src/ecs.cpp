// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication: registry, protocol hash, lifecycle and packet dispatch. The server and client
// halves live in ecs_server.cpp and ecs_client.cpp.

#include "ecs_internal.h"

#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"

#include <algorithm>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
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

void BeginRecord(BitStream &out, Kind kind)
{
	out.Write(static_cast<MessageID>(ID_ECS_REPLICATION));
	out.Write(static_cast<uint8_t>(kind));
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

uint64_t HashByte(uint64_t hash, uint8_t value)
{
	return Fnv1a(hash, &value, 1);
}

void ClearFrameQueues(flecs::world &world, State &state)
{
	for (const auto &type : state.messages)
		type.clear(world.c_ptr());
	if (auto *packets = world.try_get_mut<ReceivedPackets>())
		packets->packets.clear();
}
}

void State::Freeze()
{
	if (frozen)
		return;
	frozen = true;
	std::sort(rules.begin(), rules.end(), [](const Rule &a, const Rule &b)
	          { return a.name < b.name; });
	std::sort(messages.begin(), messages.end(), [](const MessageType &a, const MessageType &b)
	          { return a.name < b.name; });
	std::sort(inputs.begin(), inputs.end(), [](const InputType &a, const InputType &b)
	          { return a.name < b.name; });
	ruleByComponent.clear();
	messageByType.clear();
	uint64_t h = 1469598103934665603ull;
	const char tag[] = "mafianet.ecs.2";
	h = Fnv1a(h, tag, sizeof(tag));
	for (uint32_t i = 0; i < rules.size(); ++i)
	{
		const Rule &rule = rules[i];
		ruleByComponent[rule.component] = i;
		h = HashString(h, rule.name);
		h = HashString(h, rule.codecId);
		h = Fnv1a(h, &rule.codecVersion, sizeof(rule.codecVersion));
		h = HashByte(h, static_cast<uint8_t>(rule.options.audience));
		h = HashByte(h, static_cast<uint8_t>(rule.options.writer));
		h = HashByte(h, rule.options.once ? 1 : 0);
	}
	h = HashByte(h, 0xfe);
	for (uint32_t i = 0; i < messages.size(); ++i)
	{
		const MessageType &message = messages[i];
		messageByType[message.type] = i;
		h = HashString(h, message.name);
		h = HashString(h, message.codecId);
		h = Fnv1a(h, &message.codecVersion, sizeof(message.codecVersion));
		h = HashByte(h, static_cast<uint8_t>(message.direction));
		h = HashByte(h, static_cast<uint8_t>(message.channel));
	}
	h = HashByte(h, 0xfd);
	inputByType.clear();
	for (uint32_t i = 0; i < inputs.size(); ++i)
		inputByType[inputs[i].type] = i;
	for (const InputType &input : inputs)
	{
		h = HashString(h, input.name);
		h = HashString(h, input.codecId);
		h = Fnv1a(h, &input.codecVersion, sizeof(input.codecVersion));
	}
	hash = h;
}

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

Rule *FindRule(flecs::world &world, std::type_index type)
{
	auto state = FindState(world);
	if (!state)
		return nullptr;
	for (auto &rule : state->rules)
		if (rule.type == type)
			return &rule;
	return nullptr;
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

bool RegisterInput(flecs::world &world, InputType type)
{
	auto state = StateOf(world);
	if (state->frozen)
		return false;
	for (const auto &existing : state->inputs)
		if (existing.name == type.name || existing.type == type.type)
			return false;
	state->inputs.push_back(std::move(type));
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

bool StoreInput(const flecs::world &world, std::type_index type, const void *input)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Client)
		return false;
	auto found = state->inputByType.find(type);
	if (found == state->inputByType.end())
		return false;
	auto &client = *state->client;
	client.inputHistory.resize(state->inputs.size());
	auto &history = client.inputHistory[found->second];
	const uint32_t tick = SimulationTick(world);
	BitStream bits;
	state->inputs[found->second].encode(input, bits, WriteContext{world.c_ptr(), tick});
	BufferedInput stored;
	stored.bits = bits.GetNumberOfBitsUsed();
	stored.bytes.assign(bits.GetData(), bits.GetData() + bits.GetNumberOfBytesUsed());
	while (!history.empty() && static_cast<int32_t>(history.back().first - tick) >= 0)
		history.pop_back();
	history.emplace_back(tick, std::move(stored));
	while (history.size() > 512)
		history.pop_front();
	return true;
}

bool LoadInput(const flecs::world &world, std::type_index type, void *out)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Client)
		return false;
	auto found = state->inputByType.find(type);
	auto &client = *state->client;
	if (found == state->inputByType.end() || found->second >= client.inputHistory.size())
		return false;
	const BufferedInput *input = SampleAtOrBefore(client.inputHistory[found->second], SimulationTick(world));
	if (!input)
		return false;
	BitStream in(const_cast<unsigned char *>(input->bytes.data()), static_cast<unsigned int>(input->bytes.size()), false);
	in.SetWriteOffset(input->bits);
	ReadContext context = State::MakeReadContext(world.c_ptr(), &client, SimulationTick(world));
	return state->inputs[found->second].decode(out, in, context);
}

uint32_t SimulationTick(const flecs::world &world)
{
	if (const auto *timeline = world.try_get<Timeline>())
		return timeline->simulationTick;
	if (const auto *tick = world.try_get<ReplicationTick>())
		return tick->value + 1;
	return 0;
}

uint32_t HistoryCapacity(const flecs::world &world)
{
	auto state = FindState(world);
	return state && state->client ? state->client->config.historyCapacity : 64;
}

void HandlePacket(flecs::world &world, const Packet &packet)
{
	auto state = FindState(world);
	if (!state || state->role == Role::None || packet.length == 0)
		return;
	if (state->role == Role::Server)
		ServerHandlePacket(world, *state, packet);
	else
		ClientHandlePacket(world, *state, packet);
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
	{
		remote.local = ecs_new(world);
		client->serverOf[remote.local] = serverEntity;
	}
	return remote.local;
}

void WriteEntity(BitStream &out, flecs::entity_t entity, const WriteContext &context)
{
	if (context.world && entity && ecs_is_alive(context.world, entity))
		if (const auto *remote = flecs::entity(context.world, entity).try_get<Remote>())
		{
			detail::WriteVarUInt(out, remote->serverEntity);
			return;
		}
	detail::WriteVarUInt(out, entity);
}

Module::Module(flecs::world &world)
{
	world.module<Module>("mafianet::ecs");
	world.component<Replicated>("Replicated");
	world.component<Remote>("Remote");
	world.component<ConnectedClient>("ConnectedClient");
	world.component<AuthorizedClient>("AuthorizedClient");
	world.component<ClientVisibility>("ClientVisibility");
	world.component<Spatial>("Spatial");
	world.component<InterestScope>("InterestScope");
	world.component<AlwaysRelevant>("AlwaysRelevant");
	world.component<RelevantWith>("RelevantWith");
	world.component<InterestObserver>("InterestObserver");
	world.component<ClientBudget>("ClientBudget");
	world.component<ReplicationPriority>("ReplicationPriority");
	world.component<Owner>("Owner");
	world.component<Controlled>("Controlled");
	world.component<Delegated>("Delegated");
	world.component<SimulationCapacity>("SimulationCapacity");
	world.component<Predicted>("Predicted");
	world.component<ReplicationTick>("ReplicationTick").add(flecs::Singleton);
	world.component<ClientStatus>("ClientStatus").add(flecs::Singleton);
	world.component<Timeline>("Timeline").add(flecs::Singleton);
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
	auto server = std::make_unique<detail::ServerSide>();
	server->config = config;
	if (config.interest.cellSize > 0)
	{
		server->grid = std::make_unique<InterestGrid>();
		if (!server->grid->Configure(config.interest))
			return false;
	}
	state->peer = &peer;
	state->role = detail::Role::Server;
	state->server = std::move(server);
	detail::ServerStart(world, state);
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
	state->client->rollbackStep = state->pendingRollbackStep;
	detail::ClientStart(world, state);
	return true;
}

void Stop(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state || state->role == detail::Role::None)
		return;
	if (state->role == detail::Role::Server)
		detail::ServerStop(world, *state);
	else
		detail::ClientStop(world, *state);
	state->role = detail::Role::None;
	state->peer = nullptr;
}

void Receive(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state || state->role == detail::Role::None)
		return;
	detail::ClearFrameQueues(world, *state);
	RakPeerInterface &peer = *state->peer;
	for (Packet *packet = peer.Receive(); packet; peer.DeallocatePacket(packet), packet = peer.Receive())
	{
		if (state->role == detail::Role::None)
			continue; // stopped from inside a handler: drain the rest unprocessed
		detail::HandlePacket(world, *packet);
	}
	if (state->role == detail::Role::Server)
		detail::ServerAfterReceive(world, *state);
	else if (state->role == detail::Role::Client)
		detail::ClientAfterReceive(world, *state);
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
		copy.inputs = state->inputs;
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

InterestGrid *GetInterestGrid(flecs::world &world)
{
	auto state = detail::FindState(world);
	return state && state->role == detail::Role::Server ? state->server->grid.get() : nullptr;
}

bool CorrectOwner(flecs::world &world, flecs::entity_t entity)
{
	auto state = detail::FindState(world);
	if (!state || state->role != detail::Role::Server)
		return false;
	auto record = state->server->entities.find(entity);
	if (record == state->server->entities.end() || !record->second.owner)
		return false;
	++record->second.epoch;
	record->second.correction = true;
	record->second.lastOwnerSeq = 0;
	return true;
}

void SetRollbackStep(flecs::world &world, std::function<void(flecs::world &, uint32_t tick)> step)
{
	auto state = detail::StateOf(world);
	state->pendingRollbackStep = step;
	if (state->client)
		state->client->rollbackStep = std::move(step);
}
}
}
