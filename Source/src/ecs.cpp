// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication: the module, the protocol (built from traits), the lifecycle (the Server /
// Client singletons) and packet dispatch. The server and client halves live in ecs_server.cpp
// and ecs_client.cpp, values and reflection in ecs_values.cpp.

#include "ecs_internal.h"

#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"

#include <cmath>
#include <cstdio>
#include <type_traits>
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
		{
			byte |= 0x80;
		}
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
		{
			return false;
		}
		value |= static_cast<uint64_t>(byte & 0x7f) << shift;
		if (!(byte & 0x80))
		{
			return true;
		}
	}
	return false;
}

void WriteFramed(BitStream &out, BitStream &payload)
{
	WriteVarUInt(out, payload.GetNumberOfBitsUsed());
	AppendStream(out, payload);
}

bool ReadFramed(BitStream &in, BitStream &payload)
{
	uint64_t bits;
	if (!ReadVarUInt(in, bits) || bits > MaxRecordBits || bits > in.GetNumberOfUnreadBits())
	{
		return false;
	}
	payload.Reset();
	if (bits && !in.Read(payload, static_cast<BitSize_t>(bits)))
	{
		return false;
	}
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

std::vector<flecs::entity_t> CollectWith(flecs::world_t *world, flecs::id_t id)
{
	std::vector<flecs::entity_t> entities;
	ForEachWith(world, id, [&](flecs::entity_t entity)
	            { entities.push_back(entity); });
	return entities;
}

namespace ecs_detail
{
uint64_t Fnv1a(uint64_t hash, const void *data, std::size_t size)
{
	const auto *bytes = static_cast<const unsigned char *>(data);
	for (std::size_t i = 0; i < size; ++i)
	{
		hash ^= bytes[i];
		hash *= 1'099'511'628'211ull;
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

uint64_t HashValueType(uint64_t hash, const ValueType &type)
{
	hash = HashString(hash, type.name);
	hash = HashString(hash, type.codecId);
	hash = Fnv1a(hash, &type.codecVersion, sizeof(type.codecVersion));
	return Fnv1a(hash, &type.layout, sizeof(type.layout));
}

template <class T>
bool SortUnique(std::vector<T> &types, std::string &error)
{
	std::sort(types.begin(), types.end(), [](const T &a, const T &b)
	          { return a.value.name < b.value.name; });
	for (std::size_t i = 1; i < types.size(); ++i)
	{
		if (types[i].value.name == types[i - 1].value.name)
		{
			error = types[i].value.name + ": two protocol types share this name";
			return false;
		}
	}
	return true;
}
} // namespace ecs_detail

using namespace ecs_detail;

bool BuildProtocol(flecs::world &world, State &state, std::string &error)
{
	flecs::world_t *w = world.c_ptr();
	state.rules.clear();
	state.messages.clear();
	state.inputs.clear();
	state.localRules.clear();
	for (flecs::entity_t component : CollectWith(w, world.id<PredictLocal>()))
	{
		flecs::entity traits(w, component);
		LocalRule rule;
		rule.value.id = component;
		rule.value.name = traits.symbol().c_str();
		rule.value.info = ecs_get_type_info(w, component);
		if (traits.has<Replicate>() || traits.has<Input>() || traits.has<Message>())
		{
			error = rule.value.name + ": PredictLocal is for components that are not replicated (Predict is for those that are)";
			return false;
		}
		if (!rule.value.info || rule.value.info->size <= 0 || (rule.value.info->hooks.flags & ECS_TYPE_HOOK_COPY_ILLEGAL))
		{
			error = rule.value.name + ": PredictLocal needs a copyable component with a value";
			return false;
		}
		rule.singleton = ecs_has_id(w, component, EcsSingleton);
		state.localRules.push_back(std::move(rule));
	}
	for (flecs::entity_t component : CollectWith(w, world.id<Replicate>()))
	{
		flecs::entity traits(w, component);
		Rule rule;
		if (!ResolveValueType(w, component, rule.value, error))
		{
			return false;
		}
		rule.options = traits.get<Replicate>();
		if (traits.has<Input>() || traits.has<Message>())
		{
			error = rule.value.name + ": a type is either replicated, an input or a message";
			return false;
		}
		if (traits.has<Predict>())
		{
			if (rule.value.empty || rule.options.writer != Writer::Server)
			{
				error = rule.value.name + ": Predict needs a server-written component with a value";
				return false;
			}
			rule.predicted = true;
		}
		if (const auto *interpolate = traits.try_get<Interpolate>())
		{
			if (rule.value.empty || !interpolate->apply)
			{
				error = rule.value.name + ": Interpolate needs a component with a value";
				return false;
			}
			rule.interpolate = *interpolate;
		}
		if (traits.has<Extrapolate>())
		{
			if (rule.value.empty)
			{
				error = rule.value.name + ": Extrapolate needs a component with a value";
				return false;
			}
			rule.extrapolate = true;
		}
		if (const auto *validate = traits.try_get<Validate>())
		{
			if (rule.options.writer != Writer::Owner || !validate->accept)
			{
				error = rule.value.name + ": Validate needs a Writer::Owner component";
				return false;
			}
			rule.validate = *validate;
		}
		if (const auto *lagCompensate = traits.try_get<LagCompensate>())
		{
			if (rule.value.empty || (rule.value.info->hooks.flags & ECS_TYPE_HOOK_COPY_ILLEGAL))
			{
				error = rule.value.name + ": LagCompensate needs a copyable component with a value";
				return false;
			}
			rule.rewindTicks = std::max<uint32_t>(1, lagCompensate->ticks);
		}
		if (const flecs::entity_t among = ecs_get_target(w, component, world.id<VisibleAmong>(), 0))
		{
			if (rule.options.audience == Audience::Owner)
			{
				error = rule.value.name + ": a component is either Audience::Owner or VisibleAmong";
				return false;
			}
			rule.among = among;
		}
		if (!rule.value.tokenLanes.empty() && rule.options.writer != Writer::Server)
		{
			error = rule.value.name + ": ecs::Token is for server-written components";
			return false;
		}
		state.rules.push_back(std::move(rule));
	}
	if (state.rules.size() > MaxReplicatedComponents)
	{
		error = "more than MaxReplicatedComponents replicated components";
		return false;
	}
	for (flecs::entity_t component : CollectWith(w, world.id<Input>()))
	{
		InputType input;
		if (!ResolveValueType(w, component, input.value, error))
		{
			return false;
		}
		if (input.value.empty || flecs::entity(w, component).has<Message>())
		{
			error = input.value.name + ": an input needs a value, and is not a message";
			return false;
		}
		if (!input.value.tokenLanes.empty())
		{
			error = input.value.name + ": ecs::Token is for server-written components, not inputs";
			return false;
		}
		state.inputs.push_back(std::move(input));
	}
	for (flecs::entity_t component : CollectWith(w, world.id<Message>()))
	{
		MessageType message;
		if (!ResolveValueType(w, component, message.value, error))
		{
			return false;
		}
		message.options = flecs::entity(w, component).get<Message>();
		if (!message.value.tokenLanes.empty())
		{
			error = message.value.name + ": ecs::Token is for server-written components, not messages";
			return false;
		}
		state.messages.push_back(std::move(message));
	}
	if (!SortUnique(state.rules, error) || !SortUnique(state.inputs, error) || !SortUnique(state.messages, error))
	{
		return false;
	}
	state.anyTokens = std::any_of(state.rules.begin(), state.rules.end(), [](const Rule &rule)
	                              { return !rule.value.tokenLanes.empty(); });

	state.ruleByComponent.clear();
	state.messageByComponent.clear();
	state.inputByComponent.clear();
	uint64_t h = 1'469'598'103'934'665'603ull;
	const char tag[] = "mafianet.ecs.8";
	h = Fnv1a(h, tag, sizeof(tag));
	for (uint32_t i = 0; i < state.rules.size(); ++i)
	{
		const Rule &rule = state.rules[i];
		state.ruleByComponent[rule.value.id] = i;
		h = HashValueType(h, rule.value);
		h = HashByte(h, static_cast<uint8_t>(rule.options.audience));
		h = HashByte(h, static_cast<uint8_t>(rule.options.writer));
		h = HashByte(h, rule.options.once ? 1 : 0);
		h = HashByte(h, rule.extrapolate ? 1 : 0);
	}
	h = HashByte(h, 0xfe);
	for (uint32_t i = 0; i < state.messages.size(); ++i)
	{
		const MessageType &message = state.messages[i];
		state.messageByComponent[message.value.id] = i;
		h = HashValueType(h, message.value);
		h = HashByte(h, static_cast<uint8_t>(message.options.direction));
		h = HashByte(h, static_cast<uint8_t>(message.options.channel));
	}
	h = HashByte(h, 0xfd);
	for (uint32_t i = 0; i < state.inputs.size(); ++i)
	{
		state.inputByComponent[state.inputs[i].value.id] = i;
		h = HashValueType(h, state.inputs[i].value);
	}
	state.hash = HashByte(h, WireVersion);
	return true;
}

namespace ecs_detail
{
std::string LaneText(const Lane &lane)
{
	char text[96];
	switch (lane.source)
	{
	case LaneSource::RangedInt:
		std::snprintf(text, sizeof(text), "int:%u(from %.17g)", static_cast<unsigned>(lane.bits), lane.min);
		return text;
	case LaneSource::QuantF32:
	case LaneSource::QuantF64:
		std::snprintf(text, sizeof(text), "float:%u(from %.17g by %.17g)", static_cast<unsigned>(lane.bits), lane.min, lane.precision);
		return text;
	case LaneSource::ScaledF32:
	case LaneSource::ScaledF64:
		std::snprintf(text, sizeof(text), "float(by %.17g)", lane.precision);
		return text;
	case LaneSource::QuatIndex:
	case LaneSource::QuatPart:
		std::snprintf(text, sizeof(text), "quat:%u", static_cast<unsigned>(lane.bits));
		return text;
	case LaneSource::BlobCodec:
		return "codec";
	case LaneSource::BlobVector:
		return "vector";
	case LaneSource::TokenString:
		return "token";
	default:
		break;
	}
	switch (lane.kind)
	{
	case LaneKind::Fixed:
		std::snprintf(text, sizeof(text), "u%u", static_cast<unsigned>(lane.bits));
		return text;
	case LaneKind::Signed:
		return "int";
	case LaneKind::Float32:
		return "f32";
	case LaneKind::Float64:
		return "f64";
	case LaneKind::Entity:
		return "entity";
	default:
		return "reflected";
	}
}

// What HashValueType() hashes. The layout's hash comes too: it also covers what the lanes do not show.
std::string ValueTypeText(const ValueType &type)
{
	std::string text;
	if (!type.codecId.empty())
	{
		text += " codec=" + type.codecId + "/" + std::to_string(type.codecVersion);
	}
	text += " values=[";
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		text += (i ? " " : "") + LaneText(type.lanes[i]);
	}
	char layout[32];
	std::snprintf(layout, sizeof(layout), "] layout=%016llx\n", static_cast<unsigned long long>(type.layout));
	return text + layout;
}
} // namespace ecs_detail

std::string ProtocolText(const State &state)
{
	char header[64];
	std::snprintf(header, sizeof(header), "protocol %016llx wire=%u\n", static_cast<unsigned long long>(state.hash), static_cast<unsigned>(WireVersion));
	std::string text = header;
	for (const Rule &rule : state.rules)
	{
		text += "component " + rule.value.name + " audience=" + (rule.options.audience == Audience::Owner ? "owner" : "all") +
		        " writer=" + (rule.options.writer == Writer::Owner ? "owner" : "server") + (rule.options.once ? " once" : "") + (rule.extrapolate ? " extrapolate" : "") +
		        ValueTypeText(rule.value);
	}
	for (const MessageType &message : state.messages)
	{
		const Channel channel = message.options.channel;
		text += "message " + message.value.name + " to=" + (message.options.direction == Direction::ClientToServer ? "server" : "client") +
		        " channel=" + (channel == Channel::Ordered ? "ordered" : channel == Channel::Unordered ? "unordered"
		                                                                                               : "unreliable") +
		        ValueTypeText(message.value);
	}
	for (const InputType &input : state.inputs)
	{
		text += "input " + input.value.name + ValueTypeText(input.value);
	}
	return text;
}

// Blends keep values of the game's types: dropped before the world takes those types down.
static void ReleasePresentedValues(ecs_world_t *world, void *)
{
	const flecs::world wrapper(world);
	const auto *runtime = wrapper.try_get<Runtime>();
	if (!runtime || !runtime->state || !runtime->state->client)
	{
		return;
	}
	for (auto &remote : runtime->state->client->remote)
	{
		remote.second.presentState.clear();
	}
}

std::shared_ptr<State> StateOf(flecs::world &world)
{
	world.import <Replication>();
	auto &runtime = world.ensure<Runtime>();
	if (!runtime.state)
	{
		runtime.state = std::make_shared<State>();
		runtime.state->presentSystem = world.lookup("mafianet::ecs::PresentPredicted");
		runtime.state->delaySystem = world.lookup("mafianet::ecs::DelayInputs");
		runtime.state->clientSingleton = world.id<Client>();
		world.atfini(&ReleasePresentedValues);
	}
	return runtime.state;
}

std::shared_ptr<State> FindState(const flecs::world &world)
{
	const auto *runtime = world.try_get<Runtime>();
	return runtime ? runtime->state : nullptr;
}

void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, PeerGuid to)
{
	if (state.stopRequested)
	{
		return; // the game removed the role: nothing more goes out
	}
	state.peer->Send(&bits, Priority::High, reliability, channel, ToGuid(to), false);
}

void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, const RakNetGUID &to)
{
	if (state.stopRequested)
	{
		return;
	}
	state.peer->Send(&bits, Priority::High, reliability, channel, to, false);
}

void EmitMessage(flecs::world &world, const MessageType &type, const void *message, flecs::entity_t entity, flecs::id_t component)
{
	flecs::id_t ids[] = {component};
	ecs_type_t emitted{ids, 1};
	ecs_event_desc_t desc{};
	desc.event = type.value.id;
	desc.ids = &emitted;
	desc.entity = entity;
	desc.param = const_cast<void *>(message);
	ecs_emit(world.c_ptr(), &desc);
}

void RefreshWatched(flecs::world &world, State &state)
{
	if (!state.watchStale)
	{
		return;
	}
	state.watchStale = false;
	state.watched = 0;
	flecs::world_t *w = world.c_ptr();
	const auto idOf = [&](auto bit, flecs::entity_t event)
	{
		using T = typename decltype(bit)::type;
		return event == world.id<T>() || event == EcsWildcard ? EventBit<T> : 0u;
	};
	for (flecs::entity_t entity : CollectWith(w, EcsObserver))
	{
		const ecs_observer_t *observer = ecs_observer_get(w, entity);
		for (int32_t i = 0; observer && i < observer->event_count; ++i)
		{
			const flecs::entity_t event = observer->events[i];
			state.watched |= idOf(EventTag<EnteredView>{}, event) | idOf(EventTag<LeftView>{}, event) | idOf(EventTag<OwnerWriteRefused>{}, event) |
			                 idOf(EventTag<RecordRejected>{}, event) | idOf(EventTag<ProtocolMismatch>{}, event) | idOf(EventTag<MessageFlood>{}, event) |
			                 idOf(EventTag<Mispredicted>{}, event);
		}
	}
}

void EmitEvent(flecs::world &world, const RecordedEvent &event, Role role)
{
	const flecs::id_t component = role == Role::Server ? world.id<ConnectedClient>() : world.id<Client>();
	if (!ecs_is_alive(world.c_ptr(), event.on) || !ecs_has_id(world.c_ptr(), event.on, component))
	{
		return; // the client left
	}
	std::visit([&](const auto &value)
	           {
		using T = std::decay_t<decltype(value)>;
		flecs::id_t ids[] = {component};
		ecs_type_t emitted{ids, 1};
		ecs_event_desc_t desc{};
		desc.event = world.id<T>();
		desc.ids = &emitted;
		desc.entity = event.on;
		if constexpr (!std::is_empty_v<T>){
			desc.const_param = &value;
		}
		ecs_emit(world.c_ptr(), &desc); }, event.value);
}

void EmitEvents(flecs::world &world, State &state)
{
	if (state.events.empty())
	{
		return;
	}
	// Taken out: the observers may cause more, which wait for the next time.
	std::vector<RecordedEvent> batch;
	batch.swap(state.events);
	for (const RecordedEvent &event : batch)
	{
		if (!state.Running())
		{
			return;
		}
		EmitEvent(world, event, state.role);
	}
	if (state.events.empty()) // the storage is used again
	{
		batch.clear();
		batch.swap(state.events);
	}
}

RecordKind RecordKindOf(Kind kind)
{
	switch (kind)
	{
	case Kind::Update:
		return RecordKind::Update;
	case Kind::Mutation:
		return RecordKind::Mutation;
	case Kind::Ack:
	case Kind::OwnerAck:
		return RecordKind::Acknowledgement;
	case Kind::Message:
		return RecordKind::Message;
	case Kind::OwnerUpdate:
		return RecordKind::OwnerUpdate;
	case Kind::Input:
		return RecordKind::Input;
	case Kind::Tokens:
		return RecordKind::Tokens;
	default:
		return RecordKind::Unknown;
	}
}

bool QueueServerMessage(flecs::world &world, flecs::entity_t type, const void *message, ToClients target)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Server)
	{
		return false;
	}
	auto found = state->messageByComponent.find(type);
	if (found == state->messageByComponent.end())
	{
		return false;
	}
	const MessageType &messageType = state->messages[found->second];
	if (messageType.options.direction != Direction::ServerToClient)
	{
		return false;
	}
	auto &server = *state->server;
	if (target.mode == ToClients::Mode::Direct)
	{
		const ClientRecord *client = ConnectionOf(world.c_ptr(), server, target.client);
		if (!client || !client->authorized)
		{
			return false;
		}
	}
	BitStream body;
	BeginRecord(body, Kind::Message);
	WriteVarUInt(body, found->second);
	const WriteContext context{world.c_ptr(), server.tick};
	WriteValue(messageType.value, message, body, context);
	for (auto &[guid, client] : server.clients)
	{
		if (!client.authorized)
		{
			continue;
		}
		// Broadcasts go to the clients replicated to (admitted ones, with ServerConfig::requireAdmission).
		const bool served = client.Served(server.config);
		const bool chosen = (target.mode == ToClients::Mode::Broadcast && served) ||
		                    (target.mode == ToClients::Mode::Direct && client.entity == target.client) ||
		                    (target.mode == ToClients::Mode::BroadcastExcept && served && client.entity != target.client);
		if (!chosen)
		{
			continue;
		}
		auto outgoing = std::make_unique<OutgoingMessage>();
		outgoing->channel = messageType.options.channel;
		AppendStream(outgoing->bits, body);
		client.outgoing.push_back(std::move(outgoing));
	}
	return true;
}

bool QueueClientMessage(flecs::world &world, flecs::entity_t type, const void *message)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Client || state->client->state != ClientStatus::State::Authorized)
	{
		return false;
	}
	auto found = state->messageByComponent.find(type);
	if (found == state->messageByComponent.end())
	{
		return false;
	}
	const MessageType &messageType = state->messages[found->second];
	if (messageType.options.direction != Direction::ClientToServer)
	{
		return false;
	}
	auto outgoing = std::make_unique<OutgoingMessage>();
	outgoing->channel = messageType.options.channel;
	BeginRecord(outgoing->bits, Kind::Message);
	WriteVarUInt(outgoing->bits, found->second);
	const WriteContext context{world.c_ptr(), state->client->lastUpdateTick};
	WriteValue(messageType.value, message, outgoing->bits, context);
	state->client->outgoing.push_back(std::move(outgoing));
	return true;
}

void HandlePacket(flecs::world &world, const Packet &packet)
{
	auto state = FindState(world);
	if (!state || !state->Running() || packet.length == 0)
	{
		return;
	}
	const ActiveCall active(world, state);
	if (state->role == Role::Server)
	{
		ServerHandlePacket(world, *state, packet);
	}
	else
	{
		ClientHandlePacket(world, *state, packet);
	}
}

// std::string's opaque reflection, with the exact signatures Flecs calls.
int SerializeString(const ecs_serializer_t *s, const void *data)
{
	const char *text = static_cast<const std::string *>(data)->c_str();
	return s->value(flecs::String, &text);
}

void AssignString(void *data, const char *value)
{
	*static_cast<std::string *>(data) = value ? value : "";
}

void AssignNullString(void *data)
{
	static_cast<std::string *>(data)->clear();
}

void StopRole(flecs::world &world, State &state)
{
	if (state.active > 0)
	{
		state.stopRequested = true;
		return;
	}
	++state.active; // a stop requested by the observers the teardown runs is this one
	if (state.tap && state.peer)
	{
		state.peer->DetachPlugin(state.tap.get());
	}
	state.tap.reset();
	if (state.role == Role::Server)
	{
		ServerStop(world, state);
	}
	else if (state.role == Role::Client)
	{
		ClientStop(world, state);
	}
	state.role = Role::None;
	state.peer = nullptr;
	--state.active;
	state.stopRequested = false;
	state.events.clear();
}

namespace ecs_detail
{

void Fail(flecs::world &world, State &state, RakPeerInterface *peer, std::string message)
{
	state.failedPeer = peer;
	world.set(ProtocolError{std::move(message)});
}

// Starts, stops and reconfigures replication from the Server / Client singletons.
// The PresentPredicted system runs only for a client with ClientConfig::correctionTicks or
// frameInterpolation: an immediate system makes a sync point, which no other world should pay for.
void SyncPresentSystem(flecs::world &world, State &state)
{
	const bool wanted = state.role == Role::Client && (state.client->config.correctionTicks > 0 || state.client->config.frameInterpolation);
	if (wanted == state.presenting)
	{
		return;
	}
	if (!wanted && state.role == Role::Client)
	{
		ClientWithdrawPredicted(world, state);
	}
	flecs::entity system(world, state.presentSystem);
	if (!state.presentSystem)
	{
		return;
	}
	if (wanted)
	{
		system.enable();
	}
	else
	{
		system.disable();
	}
	state.presenting = wanted;
}

// The DelayInputs system likewise: only for a client with ClientConfig::inputDelayTicks.
void SyncDelaySystem(flecs::world &world, State &state)
{
	const bool wanted = state.role == Role::Client && state.client->config.inputDelayTicks > 0;
	if (wanted == state.delaying)
	{
		return;
	}
	flecs::entity system(world, state.delaySystem);
	if (!state.delaySystem)
	{
		return;
	}
	if (wanted)
	{
		system.enable();
	}
	else
	{
		system.disable();
	}
	state.delaying = wanted;
}

void ReconcileRole(flecs::world &world, const std::shared_ptr<State> &state);

void Reconcile(flecs::world &world, const std::shared_ptr<State> &state)
{
	ReconcileRole(world, state);
	SyncPresentSystem(world, *state);
	SyncDelaySystem(world, *state);
}

void ReconcileRole(flecs::world &world, const std::shared_ptr<State> &state)
{
	const Server *server = world.try_get<Server>();
	const Client *client = world.try_get<Client>();
	if (state->role == Role::Server && (!server || server->peer != state->peer))
	{
		StopRole(world, *state);
	}
	if (state->role == Role::Client && (!client || client->peer != state->peer))
	{
		StopRole(world, *state);
	}
	RakPeerInterface *wanted = server ? server->peer : client ? client->peer
	                                                          : nullptr;
	if (!wanted)
	{
		state->failedPeer = nullptr;
	}
	if (state->role == Role::None && wanted && wanted != state->failedPeer)
	{
		if (server && client)
		{
			Fail(world, *state, wanted, "both ecs::Server and ecs::Client are set");
			return;
		}
		std::string error;
		if (!BuildProtocol(world, *state, error))
		{
			Fail(world, *state, wanted, error);
			return;
		}
		if (client && !(std::isfinite(client->config.correctionTicks) && client->config.correctionTicks >= 0))
		{
			Fail(world, *state, wanted, "ClientConfig::correctionTicks must be a finite number of ticks, 0 or more");
			return;
		}
		if (server)
		{
			auto side = std::make_unique<ServerSide>();
			side->config = server->config;
			if (server->config.interest.cellSize > 0)
			{
				side->grid = std::make_unique<InterestGrid>();
				side->grid->SetOrdered(false); // the ECS ranks the views itself (tiers, spawns)
				if (!side->grid->Configure(server->config.interest))
				{
					Fail(world, *state, wanted, "ServerConfig::interest is not a valid grid");
					return;
				}
			}
			state->peer = server->peer;
			state->role = Role::Server;
			state->server = std::move(side);
			if (server->config.sharedPeer)
			{
				state->tap = std::make_unique<SharedPeerTap>(true);
				state->peer->AttachPlugin(state->tap.get());
			}
			ServerStart(world, state);
		}
		else
		{
			state->peer = client->peer;
			state->role = Role::Client;
			state->client = std::make_unique<ClientSide>();
			state->client->config = client->config;
			state->client->world = world.c_ptr();
			if (client->config.sharedPeer)
			{
				state->tap = std::make_unique<SharedPeerTap>(false);
				state->peer->AttachPlugin(state->tap.get());
			}
			ClientStart(world, state);
		}
		world.remove<ProtocolError>();
		return;
	}
	// Live configuration; what is read only at start is kept.
	if (state->role == Role::Server)
	{
		ServerConfig config = server->config;
		config.interest = state->server->config.interest;
		config.updateChannel = state->server->config.updateChannel;
		if (config.visibility != state->server->config.visibility || config.requireAdmission != state->server->config.requireAdmission)
		{
			for (auto &entry : state->server->clients)
			{
				entry.second.fullScan = true;
			}
		}
		state->server->config = config;
	}
	else if (state->role == Role::Client)
	{
		ClientConfig config = client->config;
		config.updateChannel = state->client->config.updateChannel;
		if (!(std::isfinite(config.correctionTicks) && config.correctionTicks >= 0))
		{
			config.correctionTicks = state->client->config.correctionTicks; // refused: the running value stays
		}
		state->client->config = config;
	}
}
} // namespace ecs_detail

using namespace ecs_detail;
} // namespace detail

// -------------------------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------------------------

flecs::entity_t ReadContext::MapEntity(uint64_t networkId)
{
	if (networkId == 0 || !NetworkId::Valid(networkId) || !world)
	{
		return 0;
	}
	if (!client)
	{
		// Server side: the id must name one of our live replicated entities.
		if (!server)
		{
			return 0;
		}
		const flecs::entity_t found = FindReplicated(*server, networkId);
		return found && ecs_is_alive(world, found) ? found : 0;
	}
	const uint64_t index = NetworkId{networkId}.Index();
	const uint32_t generation = NetworkId{networkId}.Generation();
	if (lookup)
	{
		// A value kept to be presented: what it names is not waited for, and an entity kept
		// until its despawn is presented still names itself. Such a value is not kept decoded.
		++client->presentLookups;
		auto known = client->remote.find(index);
		if (known != client->remote.end() && known->second.generation == generation)
		{
			return known->second.local && ecs_is_alive(world, known->second.local) ? known->second.local : 0;
		}
		for (const auto &deferred : client->despawning)
		{
			if (deferred.networkId == index && deferred.remote.generation == generation && ecs_is_alive(world, deferred.remote.local))
			{
				return deferred.remote.local;
			}
		}
		return 0;
	}
	auto known = client->remote.find(index);
	if (known != client->remote.end() && known->second.local && ecs_is_alive(world, known->second.local))
	{
		if (known->second.generation == generation)
		{
			return known->second.local;
		}
		// The index is another entity's here. Spawned, or named later than the one read now: that
		// one is gone. A placeholder for an earlier one, which then never came, makes way.
		if (ecs_has_id(world, known->second.local, flecs::world(world).id<Remote>()) || known->second.generation > generation)
		{
			return 0;
		}
		ecs_delete(world, known->second.local);
	}
	auto &remote = client->remote[index];
	remote.local = ecs_new(world);
	remote.generation = generation;
	flecs::entity(world, remote.local).set(detail::Placeholder{NetworkId::Of(static_cast<uint32_t>(index), generation).value});
	return remote.local;
}

void WriteEntity(BitStream &out, flecs::entity_t entity, const WriteContext &context)
{
	detail::WriteNetworkId(out, detail::WireEntity(context.world, entity));
}

namespace detail
{
uint64_t WireEntity(flecs::world_t *world, flecs::entity_t entity)
{
	if (!world || !entity || !ecs_is_alive(world, entity))
	{
		return 0;
	}
	flecs::world wrapper(world);
	if (auto state = FindState(wrapper))
	{
		if (state->role == Role::Server)
		{
			auto &side = *state->server;
			auto found = side.entities.find(entity);
			if (found != side.entities.end())
			{
				return found->second.Id().value;
			}
			// Not replicated (yet): an id is reserved for it.
			auto reserved = side.reservedNetIds.find(entity);
			if (reserved != side.reservedNetIds.end())
			{
				return reserved->second.value;
			}
			const NetworkId id = AllocateNetId(side);
			side.reservedNetIds[entity] = id;
			return id.value;
		}
		if (state->role == Role::Client)
		{
			return ServerIdOf(*state->client, entity).value;
		}
	}
	return 0;
}

NetworkId ServerIdOf(const ClientSide &client, flecs::entity_t local)
{
	flecs::world_t *w = client.world;
	if (!local || !ecs_is_alive(w, local))
	{
		return {};
	}
	const flecs::entity entity(w, local);
	if (const auto *placeholder = entity.try_get<Placeholder>())
	{
		return NetworkId{placeholder->networkId};
	}
	// A despawned entity kept to be presented (Despawning) names nothing any more.
	const auto *remote = entity.try_get<Remote>();
	return remote && !entity.has<Despawning>() ? NetworkId{remote->networkId} : NetworkId{};
}

void WriteRuleSet(BitStream &out, uint64_t mask, uint32_t ruleCount)
{
	const unsigned width = BitsFor(ruleCount > 0 ? ruleCount - 1 : 0);
	const uint64_t count = PopCount(mask);
	const uint64_t listBits = BitsFor(ruleCount) + count * width;
	if (ruleCount <= listBits)
	{
		out.Write0();
		WriteBitsU(out, mask, ruleCount);
		return;
	}
	out.Write1();
	WriteBitsU(out, count, BitsFor(ruleCount));
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if (mask & (uint64_t(1) << i))
		{
			WriteBitsU(out, i, width);
		}
	}
}

void WriteRuleSet(FastBitWriter &out, uint64_t mask, uint32_t ruleCount)
{
	const unsigned width = BitsFor(ruleCount > 0 ? ruleCount - 1 : 0);
	const uint64_t count = PopCount(mask);
	const uint64_t listBits = BitsFor(ruleCount) + count * width;
	if (ruleCount <= listBits)
	{
		out.Bit(false);
		out.Value(mask, ruleCount);
		return;
	}
	out.Bit(true);
	out.Value(count, BitsFor(ruleCount));
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if (mask & (uint64_t(1) << i))
		{
			out.Value(i, width);
		}
	}
}

bool ReadRuleSet(BitStream &in, uint64_t &mask, uint32_t ruleCount)
{
	mask = 0;
	bool list;
	if (!in.Read(list))
	{
		return false;
	}
	if (!list)
	{
		return ReadBitsU(in, mask, ruleCount);
	}
	const unsigned width = BitsFor(ruleCount > 0 ? ruleCount - 1 : 0);
	uint64_t count;
	if (!ReadBitsU(in, count, BitsFor(ruleCount)) || count > ruleCount)
	{
		return false;
	}
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t index;
		if (!ReadBitsU(in, index, width) || index >= ruleCount)
		{
			return false;
		}
		mask |= uint64_t(1) << index;
	}
	return true;
}
} // namespace detail

Replication::Replication(flecs::world &world)
{
	world.module<Replication>("mafianet::ecs");

	world.component<ReceivePhase>("ReceivePhase").add(flecs::Phase).depends_on(flecs::OnLoad);
	world.component<SimulatePhase>("SimulatePhase").add(flecs::Phase).depends_on(flecs::OnUpdate);
	world.component<SendPhase>("SendPhase").add(flecs::Phase).depends_on(flecs::OnStore);

	// Traits.
	world.component<Replicate>("Replicate");
	world.component<VisibleAmong>("VisibleAmong");
	world.component<Predict>("Predict");
	world.component<PredictLocal>("PredictLocal");
	world.component<Interpolate>("Interpolate");
	world.component<Validate>("Validate");
	world.component<Input>("Input");
	world.component<Message>("Message");
	world.component<Codec>("Codec");
	world.component<Quantize>("Quantize");
	world.component<SmallestThree>("SmallestThree");
	world.component<Extrapolate>("Extrapolate");
	world.component<Token>("Token");
	world.component<LagCompensate>("LagCompensate").member<uint32_t>("ticks");

	// Roles and singletons. Server and Client are not flecs::Singleton: a client's messages are
	// emitted on the Client singleton's entity.
	world.component<Server>("Server");
	world.component<Client>("Client");
	world.component<ProtocolError>("ProtocolError").add(flecs::Singleton);
	world.component<ReplicationTick>("ReplicationTick").add(flecs::Singleton);
	world.component<ClientStatus>("ClientStatus").add(flecs::Singleton);
	world.component<SnapshotApplied>("SnapshotApplied").add(flecs::Singleton);
	world.component<Timeline>("Timeline").add(flecs::Singleton);
	world.component<ReceivedPackets>("ReceivedPackets").add(flecs::Singleton);
	world.component<detail::Runtime>("Runtime").add(flecs::Singleton);
	world.component<detail::PredictedDespawnTick>("PredictedDespawnTick");
	world.component<detail::Placeholder>("Placeholder");
	world.component<ReplicationStats>("ReplicationStats");
	world.component<ComponentTraffic>("ComponentTraffic");
	world.component<TokenStats>("TokenStats");

	// Entities and connections.
	world.component<Replicated>("Replicated");
	world.component<Remote>("Remote");
	world.component<NetworkId>("NetworkId");
	world.component<ConnectedClient>("ConnectedClient");
	world.component<AuthorizedClient>("AuthorizedClient");
	world.component<Admitted>("Admitted");
	world.component<ViewerFilter>("ViewerFilter");
	world.component<VisibleTo>("VisibleTo").add(flecs::DontFragment).add(flecs::OnDeleteTarget, flecs::Remove);
	world.component<HiddenFrom>("HiddenFrom").add(flecs::DontFragment).add(flecs::OnDeleteTarget, flecs::Remove);

	// Interest.
	world.component<Spatial>("Spatial");
	world.component<InterestScope>("InterestScope");
	world.component<AlwaysRelevant>("AlwaysRelevant");
	world.component<RelevantWith>("RelevantWith").add(flecs::Exclusive).add(flecs::OnDeleteTarget, flecs::Remove);
	world.component<InterestObserver>("InterestObserver");
	world.component<ClientBudget>("ClientBudget");
	world.component<ClientMessageLimit>("ClientMessageLimit");
	world.component<ReplicationPriority>("ReplicationPriority");
	world.component<SendInterval>("SendInterval");
	world.component<RetainOnClients>("RetainOnClients");

	// Authority.
	world.component<OwnedBy>("OwnedBy").add(flecs::Exclusive).add(flecs::OnDeleteTarget, flecs::Remove);
	world.component<OwnerGuid>("OwnerGuid");
	world.component<DespawnWithOwner>("DespawnWithOwner");
	world.component<CorrectOwner>("CorrectOwner");
	world.component<Controlled>("Controlled");
	world.component<Delegated>("Delegated");
	world.component<SimulationCapacity>("SimulationCapacity");

	// Time and prediction.
	world.component<InputStatus>("InputStatus");
	world.component<Predicted>("Predicted");
	world.component<PreSpawned>("PreSpawned").member<uint64_t>("salt");
	// Despawned in the simulation: no query sees the entity from then on.
	world.component<PredictedDespawn>("PredictedDespawn").add(flecs::With, flecs::Disabled);
	world.component<Despawning>("Despawning");
	world.component<Presentation>("Presentation");

	// Events.
	world.component<EnteredView>("EnteredView");
	world.component<LeftView>("LeftView");
	world.component<OwnerWriteRefused>("OwnerWriteRefused");
	world.component<RecordRejected>("RecordRejected");
	world.component<ProtocolMismatch>("ProtocolMismatch");
	world.component<MessageFlood>("MessageFlood");
	world.component<Mispredicted>("Mispredicted");

	// std::string members replicate from reflection.
	const flecs::entity_t string = world.component<std::string>().id();
	if (!ecs_has(world.c_ptr(), string, EcsOpaque))
	{
		ecs_opaque_desc_t desc{};
		desc.entity = string;
		desc.type.as_type = flecs::String;
		desc.type.serialize = &detail::SerializeString;
		desc.type.assign_string = &detail::AssignString;
		desc.type.assign_null = &detail::AssignNullString;
		ecs_opaque_init(world.c_ptr(), &desc);
	}

	// Setting a role starts replication at once when the world can take it (otherwise at the next
	// ReceivePhase); a failed start is retried once the role is set again.
	auto retry = [](flecs::iter &it, size_t)
	{
		flecs::world world = it.world().get_world();
		auto state = detail::StateOf(world);
		state->failedPeer = nullptr;
		if (!ecs_stage_is_readonly(world.c_ptr()) && state->active == 0) // else at the next ReceivePhase
		{
			detail::Reconcile(world, state);
		}
	};
	world.observer("RetryServer").with<Server>().event(flecs::OnSet).each(retry);
	world.observer("RetryClient").with<Client>().event(flecs::OnSet).each(retry);
	// Removing a role stops replication at once and lets go of the peer, so the game may destroy the
	// peer before the world. The singleton is still there while OnRemove runs: stopped directly.
	auto stop = [](flecs::iter &it, detail::Role role)
	{
		flecs::world world = it.world().get_world();
		if (ecs_is_fini(world.c_ptr()))
		{
			return; // the world is going: ~State lets go of the peer, which outlives it
		}
		auto state = detail::FindState(world);
		if (state && state->role == role)
		{
			detail::StopRole(world, *state);
		}
	};
	world.observer("StopServer").with<Server>().event(flecs::OnRemove).each([stop](flecs::iter &it, size_t)
	                                                                        { stop(it, detail::Role::Server); });
	world.observer("StopClient").with<Client>().event(flecs::OnRemove).each([stop](flecs::iter &it, size_t)
	                                                                        { stop(it, detail::Role::Client); });

	// Which events (ecs_events.h) are observed is read again only after an observer came or went.
	world.observer("WatchObservers").with(flecs::Observer).event(flecs::OnAdd).event(flecs::OnRemove).each([](flecs::iter &it, size_t)
	                                                                                                       {
		const flecs::world world = it.world().get_world();
		if (ecs_is_fini(world.c_ptr())){
			return;
		}
		if (auto state = detail::FindState(world)){
			state->watchStale = true;
		} });

	world.system("Receive").kind<ReceivePhase>().immediate().run([](flecs::iter &it)
	                                                             {
		flecs::world real = it.world().get_world();
		Receive(real); });
	// What Predicted entities present, from this frame's prediction (after SimulatePhase, before
	// the game's OnStore systems draw it).
	// Enabled only while the world is a client with ClientConfig::correctionTicks.
	world.system("PresentPredicted").kind(flecs::PreStore).immediate().run([](flecs::iter &it)
	                                                                       {
		flecs::world real = it.world().get_world();
		auto state = detail::FindState(real);
		if (state && state->role == detail::Role::Client){
			detail::ClientPresentPredicted(real, *state);
} })
	    .disable();
	// Input delay: created here, before any system of the game, so it runs first in SimulatePhase
	// (after the game's OnUpdate systems wrote the inputs). Enabled only for a client with
	// ClientConfig::inputDelayTicks; never replayed by a rollback.
	world.system("DelayInputs").kind<SimulatePhase>().immediate().run([](flecs::iter &it)
	                                                                  {
		flecs::world real = it.world().get_world();
		auto state = detail::FindState(real);
		if (state && state->role == detail::Role::Client){
			detail::ClientDelayInputs(real, *state);
} })
	    .disable();
	world.system("Send").kind<SendPhase>().immediate().run([](flecs::iter &it)
	                                                       {
		flecs::world real = it.world().get_world();
		Send(real); });
}

void Receive(flecs::world &world)
{
	auto state = detail::StateOf(world);
	detail::Reconcile(world, state);
	if (state->role == detail::Role::None)
	{
		return;
	}
	const detail::ActiveCall active(world, state);
	detail::RefreshWatched(world, *state);
	++state->reportFrame;
	if (state->role == detail::Role::Client)
	{
		detail::ClientRestoreFrame(world, *state); // before anything reads what was shown
	}
	if (auto *packets = world.try_get_mut<ReceivedPackets>(); packets && !packets->packets.empty())
	{
		packets->packets.clear();
		world.modified<ReceivedPackets>();
	}
	RakPeerInterface &peer = *state->peer;
	if (state->tap)
	{
		// Shared peer: another poller receives; the plugin queued what replication needs.
		for (detail::SharedPeerTap::Received &received : state->tap->Take())
		{
			if (!state->Running())
			{
				break;
			}
			if (received.closing)
			{
				if (state->role == detail::Role::Server)
				{
					detail::ServerConnectionClosing(world, *state, ToPeerGuid(received.guid));
				}
				continue;
			}
			Packet packet{};
			packet.data = received.data.data();
			packet.length = static_cast<unsigned int>(received.data.size());
			packet.bitSize = BYTES_TO_BITS(packet.length);
			packet.guid = received.guid;
			packet.systemAddress = received.address;
			detail::HandlePacket(world, packet);
		}
	}
	else
	{
		for (Packet *packet = peer.Receive(); packet; peer.DeallocatePacket(packet), packet = peer.Receive())
		{
			if (!state->Running())
			{
				continue; // stopped from inside a handler: drain the rest unprocessed
			}
			detail::HandlePacket(world, *packet);
		}
	}
	if (!state->Running())
	{
		return;
	}
	if (state->role == detail::Role::Server)
	{
		detail::ServerAfterReceive(world, *state);
	}
	else if (state->role == detail::Role::Client)
	{
		detail::ClientAfterReceive(world, *state);
	}
	detail::EmitEvents(world, *state);
}

void Send(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (!state)
	{
		detail::DeleteDespawned(world);
		return;
	}
	const detail::ActiveCall active(world, state);
	if (state->role == detail::Role::Client)
	{
		detail::ClientTakeDespawns(world, *state);
	}
	else
	{
		detail::DeleteDespawned(world); // before the server's pass: their despawns go now
	}
	// Read now: the deletions above run game observers, which may have stopped replication.
	if (!state->Running())
	{
		return;
	}
	detail::RefreshWatched(world, *state);
	if (state->role == detail::Role::Server)
	{
		detail::ServerSend(world, *state);
	}
	else
	{
		detail::ClientSend(world, *state);
	}
	detail::EmitEvents(world, *state);
}

void PresentFrame(flecs::world &world, float fraction)
{
	auto state = detail::FindState(world);
	if (state && state->role == detail::Role::Client)
	{
		detail::ClientPresentFrame(world, *state, fraction);
	}
}

uint64_t ProtocolHash(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (state && state->role != detail::Role::None)
	{
		return state->hash;
	}
	world.import <Replication>();
	detail::State scratch;
	std::string error;
	return detail::BuildProtocol(world, scratch, error) ? scratch.hash : 0;
}

std::string DescribeProtocol(flecs::world &world)
{
	auto state = detail::FindState(world);
	if (state && state->role != detail::Role::None)
	{
		return detail::ProtocolText(*state);
	}
	world.import <Replication>();
	detail::State scratch;
	std::string error;
	return detail::BuildProtocol(world, scratch, error) ? detail::ProtocolText(scratch) : error + "\n";
}

flecs::entity_t FindRemote(flecs::world &world, NetworkId id)
{
	auto state = detail::FindState(world);
	if (!state || state->role != detail::Role::Client || id.value == 0 || !NetworkId::Valid(id.value))
	{
		return 0;
	}
	auto found = state->client->remote.find(id.Index());
	return found == state->client->remote.end() || found->second.generation != id.Generation() ? 0 : found->second.local;
}

flecs::entity_t FindRemote(flecs::world &world, flecs::entity serverEntity)
{
	if (!serverEntity.is_valid() || !serverEntity.is_alive())
	{
		return 0;
	}
	const auto *id = serverEntity.try_get<NetworkId>();
	return id ? FindRemote(world, *id) : 0;
}

NetworkId GetNetworkId(flecs::world &world, flecs::entity_t entity)
{
	auto state = detail::FindState(world);
	if (!state || !entity)
	{
		return {};
	}
	if (state->role == detail::Role::Server)
	{
		auto found = state->server->entities.find(entity);
		return found == state->server->entities.end() ? NetworkId{} : found->second.Id();
	}
	if (state->role == detail::Role::Client)
	{
		return detail::ServerIdOf(*state->client, entity);
	}
	return {};
}

flecs::entity_t FindByNetworkId(flecs::world &world, NetworkId id)
{
	auto state = detail::FindState(world);
	if (!state || id.value == 0)
	{
		return 0;
	}
	if (state->role == detail::Role::Server)
	{
		return detail::FindReplicated(*state->server, id.value);
	}
	return FindRemote(world, id);
}

namespace detail
{
// The record of the running server's client with ConnectedClient entity \a client, or null.
static ClientRecord *ClientOf(flecs::world &world, flecs::entity_t client)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Server)
	{
		return nullptr;
	}
	return ConnectionOf(world.c_ptr(), *state->server, client);
}

static bool LiveOn(const ClientRecord &client, flecs::entity_t entity)
{
	auto known = client.known.find(entity);
	return known != client.known.end() && !known->second.paused;
}
} // namespace detail

bool IsVisibleTo(flecs::world &world, flecs::entity_t entity, flecs::entity_t client)
{
	const detail::ClientRecord *record = detail::ClientOf(world, client);
	return record && detail::LiveOn(*record, entity);
}

void VisibleEntities(flecs::world &world, flecs::entity_t client, std::vector<flecs::entity_t> &out)
{
	out.clear();
	if (const detail::ClientRecord *record = detail::ClientOf(world, client))
	{
		for (const auto &[entity, known] : record->known)
		{
			if (!known.paused)
			{
				out.push_back(entity);
			}
		}
	}
}

void VisibleClients(flecs::world &world, flecs::entity_t entity, std::vector<flecs::entity_t> &out)
{
	out.clear();
	auto state = detail::FindState(world);
	if (!state || state->role != detail::Role::Server)
	{
		return;
	}
	auto record = state->server->entities.find(entity);
	if (record == state->server->entities.end())
	{
		return;
	}
	for (const detail::EntityRecord::Knower &knower : record->second.knownBy)
	{
		if (detail::LiveOn(*knower.client, entity))
		{
			out.push_back(knower.client->entity);
		}
	}
}

bool SetOwner(flecs::world &world, flecs::entity entity, PeerGuid guid)
{
	auto state = detail::FindState(world);
	if (!state || state->role != detail::Role::Server || !entity.is_alive())
	{
		return false;
	}
	if (guid == UNASSIGNED_PEER_GUID)
	{
		entity.remove<OwnerGuid>();
		entity.remove<OwnedBy>(flecs::Wildcard);
		return true;
	}
	// A closed connection's entity, kept until its closure is handled, is not the GUID's next one.
	const flecs::entity_t client = detail::ServerClientClosed(*state, guid) ? 0 : FindClient(world, guid);
	if (client)
	{
		entity.remove<OwnerGuid>();
		entity.add<OwnedBy>(client);
		return true;
	}
	if (state->peer->GetConnectionState(ToGuid(guid)) != IS_CONNECTED)
	{
		return false;
	}
	entity.set(OwnerGuid{guid});
	return true;
}

flecs::entity_t FindClient(flecs::world &world, PeerGuid guid)
{
	auto state = detail::FindState(world);
	if (!state || state->role != detail::Role::Server)
	{
		return 0;
	}
	const flecs::entity_t entity = detail::ServerClientEntity(*state, guid);
	// A client entity the game deleted itself is not a connection's entity any more.
	return entity && ecs_is_alive(world.c_ptr(), entity) ? entity : 0;
}

InterestGrid *GetInterestGrid(flecs::world &world)
{
	auto state = detail::FindState(world);
	return state && state->role == detail::Role::Server ? state->server->grid.get() : nullptr;
}
} // namespace ecs
} // namespace MafiaNet

MafiaNet::PluginReceiveResult MafiaNet::ecs::detail::SharedPeerTap::OnReceive(Packet *packet)
{
	if (!packet || packet->length == 0)
	{
		return RR_CONTINUE_PROCESSING;
	}
	const unsigned char id = packet->data[0];
	const bool ours = id == ID_ECS_REPLICATION;
	const bool lifecycle = id == ID_DISCONNECTION_NOTIFICATION || id == ID_CONNECTION_LOST || (server ? id == ID_NEW_INCOMING_CONNECTION : id == ID_CONNECTION_REQUEST_ACCEPTED);
	if (!ours && !lifecycle)
	{
		return RR_CONTINUE_PROCESSING;
	}
	Received received;
	received.data.assign(packet->data, packet->data + packet->length);
	received.guid = packet->guid;
	received.address = packet->systemAddress;
	if (server && (id == ID_DISCONNECTION_NOTIFICATION || id == ID_CONNECTION_LOST))
	{
		// Asked before taking the lock: the peer notifies under its own. A closure already followed was
		// pushed back and received again.
		if (!rakPeerInterface->NotifyOnDeallocate(packet, this))
		{
			return RR_CONTINUE_PROCESSING;
		}
		received.held = packet;
	}
	{
		std::lock_guard<std::mutex> guard(lock);
		if (received.held)
		{
			++heldCount;
		}
		queue.push_back(std::move(received));
	}
	return ours ? RR_STOP_PROCESSING_AND_DEALLOCATE : RR_CONTINUE_PROCESSING;
}

void MafiaNet::ecs::detail::SharedPeerTap::OnPacketDeallocated(const Packet *packet)
{
	std::lock_guard<std::mutex> guard(lock);
	for (Received &received : queue)
	{
		if (received.held == packet)
		{
			received.held = nullptr;
			--heldCount;
			return;
		}
	}
}

std::vector<MafiaNet::ecs::detail::SharedPeerTap::Received> MafiaNet::ecs::detail::SharedPeerTap::Take()
{
	std::lock_guard<std::mutex> guard(lock);
	std::vector<Received> taken;
	if (heldCount == 0)
	{
		taken.swap(queue);
		return taken;
	}
	// A held closure stays, with everything its GUID sent after it; the rest goes, in order.
	std::vector<Received> kept;
	std::vector<RakNetGUID> waiting;
	for (Received &received : queue)
	{
		const bool behind = std::find(waiting.begin(), waiting.end(), received.guid) != waiting.end();
		if (!behind && !received.held)
		{
			taken.push_back(std::move(received));
			continue;
		}
		if (!behind)
		{
			if (!received.announced)
			{
				Received closing;
				closing.guid = received.guid;
				closing.address = received.address;
				closing.closing = true;
				taken.push_back(std::move(closing));
				received.announced = true;
			}
			waiting.push_back(received.guid);
		}
		kept.push_back(std::move(received));
	}
	queue.swap(kept);
	return taken;
}

MafiaNet::ecs::detail::State::~State()
{
	if (tap && peer)
	{
		peer->DetachPlugin(tap.get());
	}
}
