// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication, client half: applying updates and mutations, authority and owner writes,
// the timeline, inputs, prediction with rollback, and interpolation.

#include "ecs_internal.h"

#include "mafianet/get_time.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"

#include <algorithm>
#include <cmath>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
namespace
{
// Unacknowledged owner writes are forgotten after this long (they are resent anyway).
constexpr TimeMS OwnerPendingTimeoutMs = 5000;
// A simulation tick further than this from its target is snapped to it.
constexpr int32_t ResyncTicks = 8;
// Received ticks needed before the timeline is trusted.
constexpr uint32_t SyncSamples = 4;

// A tick estimate as the 32-bit wrapping tick it stands for (any finite value, even one a
// hostile server's ticks pushed far out of range; NaN and infinities give 0).
uint32_t WrapTick(double tick)
{
	if (!std::isfinite(tick))
		return 0;
	double wrapped = std::fmod(std::floor(tick), 4294967296.0);
	if (wrapped < 0)
		wrapped += 4294967296.0;
	return static_cast<uint32_t>(wrapped);
}

double NowMs()
{
	return static_cast<double>(GetTimeUS()) / 1000.0;
}

// Marks the one component replication is writing, so the owner-write observer ignores that
// write (and only that one: a game observer reacting to it may write owner components).
struct Applying
{
	Applying(ClientSide &c, flecs::entity_t entity, flecs::id_t component)
	    : client(c), previousEntity(c.applyingEntity), previousComponent(c.applyingComponent)
	{
		client.applyingEntity = entity;
		client.applyingComponent = component;
	}
	~Applying()
	{
		client.applyingEntity = previousEntity;
		client.applyingComponent = previousComponent;
	}
	ClientSide &client;
	flecs::entity_t previousEntity;
	flecs::id_t previousComponent;
};

void SetStatus(flecs::world &world, ClientSide &client, ClientStatus::State next)
{
	client.state = next;
	auto &status = world.ensure<ClientStatus>();
	status.state = next;
	status.server = client.server;
}

void ResetSession(flecs::world &world, ClientSide &client)
{
	for (auto &[serverEntity, remote] : client.remote)
		if (ecs_is_alive(world.c_ptr(), remote.local))
			ecs_delete(world.c_ptr(), remote.local);
	client.remote.clear();
	client.serverOf.clear();
	client.controlled.clear();
	client.buffered.clear();
	client.acks.clear();
	client.outgoing.clear();
	client.ownerPending.clear();
	client.rollbackChecks.clear();
	client.inputHistory.clear();
	client.lastUpdateTick = 0;
	client.receivedUpdate = false;
	client.timelineSamples = 0;
	client.tickMs = 0;
	client.tickSamples.clear();
	client.leadCorrection = 0;
	client.jitterTicks = 0;
	client.simulationStarted = false;
	world.ensure<Timeline>() = Timeline{};
}

// -------------------------------------------------------------------------------------------
// Timeline
// -------------------------------------------------------------------------------------------

// The estimate is an anchor (a server tick as received at a local time) advanced at the
// measured tick rate. Each received tick corrects it: quickly when the sample is ahead (it
// arrived early: less latency than assumed), slowly when it is behind (a late datagram).
void SampleTick(flecs::world &world, ClientSide &client, uint32_t tick)
{
	const double now = NowMs();
	auto &replicationTick = world.ensure<ReplicationTick>();
	if (TickNewer(tick, replicationTick.value))
		replicationTick.value = tick;
	if (client.timelineSamples && !TickNewer(tick, client.lastSampleTick))
		return;
	client.tickSamples.emplace_back(tick, now);
	while (client.tickSamples.size() > 128)
		client.tickSamples.pop_front();
	if (client.tickSamples.size() >= 2)
	{
		const auto &oldest = client.tickSamples.front();
		const double span = static_cast<double>(tick - oldest.first);
		const double measured = (now - oldest.second) / span;
		if (measured > 0)
			client.tickMs = measured;
	}
	client.lastSampleTick = tick;
	client.lastSampleMs = now;
	++client.timelineSamples;
	if (client.tickMs <= 0)
	{
		client.anchorTick = tick;
		client.anchorMs = now;
		return;
	}
	const double predicted = client.anchorTick + (now - client.anchorMs) / client.tickMs;
	const double error = static_cast<double>(tick) - predicted;
	if (client.timelineSamples <= 2 || std::fabs(error) > 4 * ResyncTicks)
	{
		client.anchorTick = tick; // first estimate, or the server's clock jumped
		client.jitterTicks = 0;
	}
	else
	{
		client.anchorTick = predicted + error * (error > 0 ? 0.5 : 0.05);
		client.jitterTicks = client.jitterTicks * 0.9 + std::fabs(error) * 0.1;
	}
	client.anchorMs = now;
}

void UpdateTimeline(flecs::world &world, State &state)
{
	auto &client = *state.client;
	auto &timeline = world.ensure<Timeline>();
	timeline.latestServerTick = client.lastSampleTick;
	timeline.tickMs = client.tickMs;
	timeline.synced = client.timelineSamples >= SyncSamples && client.tickMs > 0;
	if (!timeline.synced)
	{
		if (!client.simulationStarted)
			timeline.simulationTick = client.lastSampleTick + 1;
		timeline.serverTick = client.lastSampleTick;
		timeline.interpolationTick = client.lastSampleTick;
		return;
	}
	const double now = NowMs();
	timeline.serverTick = client.anchorTick + (now - client.anchorMs) / client.tickMs;
	timeline.interpolationTick = timeline.serverTick - client.config.interpolationDelayTicks - 2.0 * client.jitterTicks;
	int ping = state.peer->GetAveragePing(ToGuid(client.server));
	if (ping < 0)
		ping = 0;
	const double target = std::ceil(timeline.serverTick + ping / client.tickMs + client.leadCorrection) + client.config.inputMarginTicks;
	const uint32_t targetTick = WrapTick(target);
	const int32_t drift = static_cast<int32_t>(targetTick - timeline.simulationTick);
	if (!client.simulationStarted)
	{
		timeline.simulationTick = targetTick;
		client.simulationStarted = true;
	}
	else if (std::abs(drift) > ResyncTicks)
	{
		timeline.simulationTick = targetTick;
		++timeline.resyncs;
	}
	else if (drift >= 2)
		++timeline.simulationTick; // catch up: this frame skips a tick
	else if (drift <= -2)
		--timeline.simulationTick; // slow down: this frame repeats the last tick
}

// -------------------------------------------------------------------------------------------
// Applying server records
// -------------------------------------------------------------------------------------------

enum class ApplyMode
{
	Spawn,     // a new entity: every value, live
	Insert,    // components the entity did not have
	Mutation,  // new values of components the entity has
	Correction // the server's values of owner-written components, adopted by their owner
};

bool SkipValues(BitStream &in, const State &state)
{
	uint64_t count;
	if (!ReadVarUInt(in, count) || count > state.rules.size())
		return false;
	BitStream skipped;
	for (uint64_t c = 0; c < count; ++c)
	{
		uint64_t ruleIndex;
		if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size() || !ReadFramed(in, skipped))
			return false;
	}
	return true;
}

bool ApplyValues(flecs::world &world, State &state, flecs::entity_t local, BitStream &in, ReadContext &context, ApplyMode mode, uint64_t &applied)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	uint64_t count;
	if (!ReadVarUInt(in, count) || count > state.rules.size())
		return false;
	flecs::entity entity(w, local);
	const bool controlled = entity.has<Controlled>();
	const bool predicted = entity.has<Predicted>();
	BitStream payload;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t ruleIndex;
		if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size() || !ReadFramed(in, payload))
			return false;
		const Rule &rule = state.rules[ruleIndex];
		const bool has = ecs_has_id(w, local, rule.component);
		// A late mutation never brings back a component a newer update removed.
		if (mode == ApplyMode::Mutation && !has)
			continue;
		// The owner is the authority on what it writes: only a correction overrides it.
		if (controlled && rule.options.writer == Writer::Owner && mode != ApplyMode::Correction && has)
			continue;
		bool ok;
		Applying guard(client, local, rule.component);
		if (predicted && rule.predicted && mode == ApplyMode::Mutation)
		{
			ok = rule.applyConfirmed(w, local, payload, context);
			if (ok)
				client.rollbackChecks.push_back({local, context.tick});
		}
		else
		{
			ok = rule.apply(w, local, payload, context);
			if (ok && rule.pushConfirmed && (rule.predicted || rule.interpolated))
				rule.pushConfirmed(w, local, context.tick, client.config.historyCapacity);
		}
		if (!ok || payload.GetNumberOfUnreadBits() != 0)
			return false;
		++applied;
	}
	return true;
}

flecs::entity_t Spawn(flecs::world &world, ClientSide &client, uint64_t serverEntity)
{
	auto &remote = client.remote[serverEntity];
	if (!remote.local || !ecs_is_alive(world.c_ptr(), remote.local))
		remote.local = world.entity().id();
	client.serverOf[remote.local] = serverEntity;
	flecs::entity(world, remote.local).set<Remote>({serverEntity});
	return remote.local;
}

void Despawn(flecs::world &world, ClientSide &client, uint64_t serverEntity)
{
	auto found = client.remote.find(serverEntity);
	if (found == client.remote.end())
		return;
	client.serverOf.erase(found->second.local);
	client.controlled.erase(serverEntity);
	if (ecs_is_alive(world.c_ptr(), found->second.local))
		ecs_delete(world.c_ptr(), found->second.local);
	client.remote.erase(found);
	++client.stats.despawns;
}

bool ApplyAuthority(flecs::world &world, State &state, BitStream &in, ReadContext &context)
{
	auto &client = *state.client;
	uint64_t count;
	if (!ReadVarUInt(in, count) || count > MaxListLength)
		return false;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t serverEntity;
		uint32_t epoch = 0;
		bool owned, correction;
		if (!ReadVarUInt(in, serverEntity) || !in.Read(epoch) || !in.Read(owned) || !in.Read(correction))
			return false;
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(world.c_ptr(), found->second.local))
		{
			if (correction && !SkipValues(in, state))
				return false;
			continue;
		}
		RemoteEntity &remote = found->second;
		flecs::entity entity(world, remote.local);
		remote.epoch = epoch;
		// A new epoch drops whatever this client wrote under the previous one.
		remote.ownerChange.assign(state.rules.size(), 0);
		remote.ownerAcked = 0;
		// The bookkeeping first: game observers of Controlled may write owner components at once.
		const bool wasControlled = remote.controlled;
		remote.controlled = owned;
		if (owned)
			client.controlled.insert(serverEntity);
		else
			client.controlled.erase(serverEntity);
		const flecs::entity_t local = remote.local;
		if (owned && !wasControlled)
		{
			entity.add<Controlled>();
			if (client.config.predictControlled)
				entity.add<Predicted>();
		}
		else if (!owned && wasControlled)
		{
			entity.remove<Controlled>();
			if (client.config.predictControlled)
				entity.remove<Predicted>();
		}
		if (correction)
		{
			uint64_t applied = 0;
			if (!ApplyValues(world, state, local, in, context, ApplyMode::Correction, applied))
				return false;
		}
	}
	return true;
}

bool ApplyUpdate(flecs::world &world, State &state, BitStream &in)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	uint32_t tick = 0;
	uint64_t despawns;
	if (!in.Read(tick) || !ReadVarUInt(in, despawns) || despawns > MaxListLength)
		return false;
	for (uint64_t i = 0; i < despawns; ++i)
	{
		uint64_t serverEntity;
		if (!ReadVarUInt(in, serverEntity))
			return false;
		Despawn(world, client, serverEntity);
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
			local = Spawn(world, client, serverEntity);
			client.remote[serverEntity].mutationTick = tick;
			++client.stats.spawns;
		}
		else
		{
			auto found = client.remote.find(serverEntity);
			if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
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
		if (!ApplyValues(world, state, local, in, context, spawn ? ApplyMode::Spawn : ApplyMode::Insert, applied))
			return false;
		if (!spawn)
			client.stats.insertions += applied;
	}
	if (!ApplyAuthority(world, state, in, context))
		return false;
	client.lastUpdateTick = tick;
	client.receivedUpdate = true;
	SampleTick(world, client, tick);
	++client.stats.updateMessages;
	return true;
}

// \return false on malformed input.
bool ApplyMutation(flecs::world &world, State &state, BitStream &in, uint32_t tick, uint32_t index)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	uint64_t entities;
	if (!ReadVarUInt(in, entities) || entities > MaxListLength)
		return false;
	ReadContext context = State::MakeReadContext(w, &client, tick);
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
			if (!SkipValues(in, state))
				return false;
			continue;
		}
		uint64_t applied = 0;
		if (!ApplyValues(world, state, found->second.local, in, context, ApplyMode::Mutation, applied))
			return false;
		found->second.mutationTick = tick;
		client.stats.mutations += applied;
	}
	SampleTick(world, client, tick);
	client.acks.push_back(index);
	++client.stats.mutationMessages;
	return true;
}

// Mutations whose update has not arrived wait; this applies those that can go now.
void DrainBuffered(flecs::world &world, State &state)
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
		uint32_t tick = 0, required = 0, index = 0;
		bool ok = in.Read(tick) && in.Read(required) && in.Read(index);
		ok = ok && ApplyMutation(world, state, in, tick, index);
		if (!ok)
			++client.stats.rejected;
		it = client.buffered.erase(it);
	}
}

void HandleRecord(flecs::world &world, State &state, const Packet &packet, BitStream &in, Kind kind)
{
	auto &client = *state.client;
	if (ToPeerGuid(packet.guid) != client.server)
		return;
	if (kind != Kind::HelloResult && client.state != ClientStatus::State::Authorized)
		return;
	switch (kind)
	{
	case Kind::HelloResult:
	{
		uint8_t accepted;
		uint64_t serverHash;
		if (!in.Read(accepted) || !in.Read(serverHash) || client.state != ClientStatus::State::Connected)
			return;
		SetStatus(world, client, accepted ? ClientStatus::State::Authorized : ClientStatus::State::Rejected);
		return;
	}
	case Kind::Update:
		if (!ApplyUpdate(world, state, in))
		{
			++client.stats.rejected;
			return;
		}
		DrainBuffered(world, state);
		return;
	case Kind::Mutation:
	{
		const BitSize_t start = in.GetReadOffset();
		uint32_t tick = 0, required = 0, index = 0;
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
		if (!ApplyMutation(world, state, in, tick, index))
			++client.stats.rejected;
		return;
	}
	case Kind::Message:
	{
		uint64_t index;
		if (!ReadVarUInt(in, index) || index >= state.messages.size())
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
	case Kind::OwnerAck:
	{
		uint64_t count;
		if (!ReadVarUInt(in, count) || count > MaxListLength)
		{
			++client.stats.rejected;
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			uint32_t sequence = 0;
			if (!in.Read(sequence))
			{
				++client.stats.rejected;
				return;
			}
			auto pending = client.ownerPending.find(sequence);
			if (pending == client.ownerPending.end())
				continue;
			for (uint64_t serverEntity : pending->second.entities)
			{
				auto remote = client.remote.find(serverEntity);
				if (remote != client.remote.end() && TickNewer(pending->second.clock, remote->second.ownerAcked))
					remote->second.ownerAcked = pending->second.clock;
			}
			client.ownerPending.erase(pending);
		}
		return;
	}
	case Kind::Tick:
	{
		uint32_t tick = 0;
		if (in.Read(tick))
			SampleTick(world, client, tick);
		return;
	}
	case Kind::InputLead:
	{
		// How far ahead the client's inputs arrived at worst lately: steer it to the margin.
		int32_t lead;
		if (!in.Read(lead))
			return;
		// Late inputs are repeated by the server: catch up at once. Early ones only cost latency:
		// ease off slowly, and not at all within a two-tick band, so the tick stays steady.
		const int32_t margin = static_cast<int32_t>(client.config.inputMarginTicks);
		if (lead < margin)
			client.leadCorrection += margin - lead;
		else if (lead > margin + 2)
			client.leadCorrection -= 0.5;
		client.leadCorrection = std::max(-64.0, std::min(64.0, client.leadCorrection));
		return;
	}
	default:
		++client.stats.rejected;
		return;
	}
}

void KeepPacket(flecs::world &world, const Packet &packet)
{
	ReceivedPacket kept;
	kept.guid = ToPeerGuid(packet.guid);
	kept.address = packet.systemAddress;
	kept.data.assign(packet.data, packet.data + packet.length);
	world.ensure<ReceivedPackets>().packets.push_back(std::move(kept));
}

// -------------------------------------------------------------------------------------------
// Prediction and interpolation
// -------------------------------------------------------------------------------------------

std::vector<flecs::entity_t> PredictedEntities(flecs::world &world)
{
	std::vector<flecs::entity_t> entities;
	ForEachWith(world.c_ptr(), world.id<Predicted>(), [&](flecs::entity_t entity)
	            {
		if (flecs::entity(world, entity).has<Remote>())
			entities.push_back(entity); });
	return entities;
}

void RecordPredictions(flecs::world &world, State &state, const std::vector<flecs::entity_t> &entities, uint32_t tick)
{
	const uint32_t capacity = state.client->config.maxRollbackTicks + 8;
	for (flecs::entity_t entity : entities)
		for (const Rule &rule : state.rules)
			if (rule.predicted && ecs_has_id(world.c_ptr(), entity, rule.component))
				rule.recordPrediction(world.c_ptr(), entity, tick, capacity);
}

void Rollback(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.rollbackChecks.empty())
		return;
	flecs::world_t *w = world.c_ptr();
	auto &timeline = world.ensure<Timeline>();
	// The oldest confirmed tick whose value differs from what was predicted for it.
	bool mismatch = false;
	uint32_t from = 0;
	for (const RollbackCheck &check : client.rollbackChecks)
	{
		if (!ecs_is_alive(w, check.local))
			continue;
		for (const Rule &rule : state.rules)
		{
			if (!rule.predicted || !ecs_has_id(w, check.local, rule.component))
				continue;
			if (rule.checkPrediction(w, check.local, check.tick) != 1)
			{
				if (!mismatch || TickNewer(from, check.tick))
					from = check.tick;
				mismatch = true;
				break;
			}
		}
	}
	client.rollbackChecks.clear();
	if (!mismatch)
		return;
	const std::vector<flecs::entity_t> entities = PredictedEntities(world);
	const uint32_t current = timeline.simulationTick;
	const bool replay = client.rollbackStep && TickNewer(current, from) && current - from <= client.config.maxRollbackTicks;
	const uint32_t restoreTick = replay ? from : timeline.latestServerTick;
	{
		for (flecs::entity_t entity : entities)
			for (const Rule &rule : state.rules)
				if (rule.predicted && ecs_has_id(w, entity, rule.component))
					rule.restoreConfirmed(w, entity, restoreTick);
	}
	if (!replay)
		return;
	RecordPredictions(world, state, entities, from);
	timeline.rollingBack = true;
	for (uint32_t tick = from + 1; tick != current; ++tick)
	{
		timeline.simulationTick = tick;
		client.rollbackStep(world, tick);
		RecordPredictions(world, state, entities, tick);
	}
	auto &after = world.ensure<Timeline>();
	after.simulationTick = current;
	after.rollingBack = false;
	++after.rollbacks;
}

void InterpolateRemote(flecs::world &world, State &state)
{
	auto &client = *state.client;
	bool any = false;
	for (const Rule &rule : state.rules)
		any = any || rule.interpolated;
	if (!any)
		return;
	flecs::world_t *w = world.c_ptr();
	const double tick = world.get<Timeline>().interpolationTick;
	for (auto &[serverEntity, remote] : client.remote)
	{
		if (!ecs_is_alive(w, remote.local))
			continue;
		flecs::entity entity(w, remote.local);
		if (entity.has<Controlled>() || entity.has<Predicted>())
			continue;
		for (const Rule &rule : state.rules)
			if (rule.interpolated && ecs_has_id(w, remote.local, rule.component))
				rule.sample(w, remote.local, tick);
	}
}

// -------------------------------------------------------------------------------------------
// Sending
// -------------------------------------------------------------------------------------------

void SendOwnerWrites(flecs::world &world, State &state)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const uint32_t clock = ++client.ownerClock;
	BitStream entries;
	uint64_t entryCount = 0;
	std::vector<uint64_t> sent;
	BitStream payload;
	const WriteContext context{w, world.get<Timeline>().simulationTick};
	for (uint64_t serverEntity : client.controlled)
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
			continue;
		RemoteEntity &remote = found->second;
		if (remote.ownerChange.size() != state.rules.size())
			remote.ownerChange.assign(state.rules.size(), 0);
		uint64_t mask = 0;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
			if (state.rules[i].options.writer == Writer::Owner && remote.ownerChange[i] && TickNewer(remote.ownerChange[i], remote.ownerAcked) &&
			    ecs_has_id(w, remote.local, state.rules[i].component))
				mask |= uint64_t(1) << i;
		if (!mask)
			continue;
		WriteVarUInt(entries, serverEntity);
		entries.Write(remote.epoch);
		WriteVarUInt(entries, PopCount(mask));
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (!(mask & (uint64_t(1) << i)))
				continue;
			WriteVarUInt(entries, i);
			payload.Reset();
			state.rules[i].write(w, remote.local, payload, context);
			WriteFramed(entries, payload);
			++client.stats.ownerWrites;
		}
		sent.push_back(serverEntity);
		++entryCount;
	}
	const TimeMS now = GetTimeMS();
	for (auto it = client.ownerPending.begin(); it != client.ownerPending.end();)
	{
		if (now - it->second.sentAt > OwnerPendingTimeoutMs)
			it = client.ownerPending.erase(it);
		else
			++it;
	}
	if (!entryCount)
		return;
	const uint32_t sequence = ++client.ownerSeq;
	BitStream message;
	BeginRecord(message, Kind::OwnerUpdate);
	message.Write(sequence);
	WriteVarUInt(message, entryCount);
	message.Write(entries);
	SendBits(state, message, Reliability::Unreliable, 0, client.server);
	PendingOwnerUpdate pending;
	pending.clock = clock;
	pending.sentAt = now;
	pending.entities = std::move(sent);
	client.ownerPending[sequence] = std::move(pending);
}

void SendInputs(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (state.inputs.empty())
		return;
	const uint32_t newest = world.get<Timeline>().simulationTick;
	const uint32_t count = std::max<uint32_t>(1, std::min<uint32_t>(client.config.inputRedundancy, static_cast<uint32_t>(MaxInputsPerMessage)));
	client.inputHistory.resize(state.inputs.size());
	BitStream value;
	for (uint32_t i = 0; i < state.inputs.size(); ++i)
	{
		auto &history = client.inputHistory[i];
		if (history.empty())
			continue; // the game never set this input
		BitStream message;
		BeginRecord(message, Kind::Input);
		WriteVarUInt(message, i);
		message.Write(newest);
		WriteVarUInt(message, count);
		for (uint32_t back = 0; back < count; ++back)
		{
			// A tick without its own input repeats the newest older one (or the oldest kept).
			const BufferedInput *input = SampleAtOrBefore(history, newest - back);
			if (!input)
				input = &history.front().second;
			value.Reset();
			value.Write(reinterpret_cast<const char *>(input->bytes.data()), static_cast<unsigned int>(input->bytes.size()));
			value.SetWriteOffset(input->bits);
			WriteFramed(message, value);
		}
		SendBits(state, message, Reliability::Unreliable, 0, client.server);
		++client.stats.inputs;
		const uint32_t keepFrom = newest - client.config.maxRollbackTicks - count;
		while (history.size() > 1 && static_cast<int32_t>(history[1].first - keepFrom) <= 0)
			history.pop_front();
	}
}

void InstallObservers(flecs::world &world, const std::shared_ptr<State> &state)
{
	std::weak_ptr<State> weak = state;
	for (uint32_t ruleIndex = 0; ruleIndex < state->rules.size(); ++ruleIndex)
	{
		const Rule &rule = state->rules[ruleIndex];
		if (rule.options.writer != Writer::Owner)
			continue;
		const flecs::entity_t event = rule.tag ? flecs::OnAdd : flecs::OnSet;
		auto observer = world.observer().with(rule.component).event(event).each([weak, ruleIndex](flecs::iter &it, size_t row)
		                                                                        {
			auto locked = weak.lock();
			if (!locked || locked->role != Role::Client)
				return;
			auto &client = *locked->client;
			const flecs::entity_t entity = it.entity(row).id();
			if (client.applyingEntity == entity && client.applyingComponent == locked->rules[ruleIndex].component)
				return;
			auto server = client.serverOf.find(it.entity(row).id());
			if (server == client.serverOf.end())
				return;
			auto remote = client.remote.find(server->second);
			if (remote == client.remote.end() || !remote->second.controlled)
				return;
			if (remote->second.ownerChange.size() != locked->rules.size())
				remote->second.ownerChange.assign(locked->rules.size(), 0);
			remote->second.ownerChange[ruleIndex] = client.ownerClock + 1; });
		state->client->observers.push_back(observer.id());
	}
}
}

// -------------------------------------------------------------------------------------------
// Entry points
// -------------------------------------------------------------------------------------------

void ClientStart(flecs::world &world, const std::shared_ptr<State> &state)
{
	world.ensure<ReplicationTick>().value = 0;
	world.ensure<Timeline>() = Timeline{};
	SetStatus(world, *state->client, ClientStatus::State::Disconnected);
	InstallObservers(world, state);
}

void ClientStop(flecs::world &world, State &state)
{
	auto &client = *state.client;
	ResetSession(world, client);
	for (flecs::entity_t observer : client.observers)
		if (ecs_is_alive(world.c_ptr(), observer))
			ecs_delete(world.c_ptr(), observer);
	client.server = PeerGuid{};
	SetStatus(world, client, ClientStatus::State::Disconnected);
	state.client.reset();
}

void ClientHandlePacket(flecs::world &world, State &state, const Packet &packet)
{
	auto &client = *state.client;
	switch (packet.data[0])
	{
	case ID_CONNECTION_REQUEST_ACCEPTED:
	{
		ResetSession(world, client);
		client.server = ToPeerGuid(packet.guid);
		client.serverAddress = packet.systemAddress;
		SetStatus(world, client, ClientStatus::State::Connected);
		BitStream hello;
		BeginRecord(hello, Kind::Hello);
		hello.Write(state.hash);
		SendBits(state, hello, Reliability::ReliableOrdered, client.config.updateChannel, client.server);
		break; // also surfaced
	}
	case ID_DISCONNECTION_NOTIFICATION:
	case ID_CONNECTION_LOST:
		if (ToPeerGuid(packet.guid) == client.server)
		{
			ResetSession(world, client);
			const bool rejected = client.state == ClientStatus::State::Rejected;
			client.server = PeerGuid{};
			SetStatus(world, client, rejected ? ClientStatus::State::Rejected : ClientStatus::State::Disconnected);
		}
		break;
	case ID_ECS_REPLICATION:
	{
		BitStream in(packet.data, packet.length, false);
		in.IgnoreBytes(1);
		uint8_t kind;
		if (in.Read(kind))
			HandleRecord(world, state, packet, in, static_cast<Kind>(kind));
		return;
	}
	default:
		break;
	}
	KeepPacket(world, packet);
}

void ClientAfterReceive(flecs::world &world, State &state)
{
	if (state.client->state != ClientStatus::State::Authorized)
		return;
	UpdateTimeline(world, state);
	Rollback(world, state);
	InterpolateRemote(world, state);
}

void ClientSend(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.state != ClientStatus::State::Authorized)
		return;
	const uint32_t tick = world.get<Timeline>().simulationTick;
	RecordPredictions(world, state, PredictedEntities(world), tick);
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
	SendOwnerWrites(world, state);
	SendInputs(world, state);
	for (auto &message : client.outgoing)
	{
		const char channel = message->channel == Channel::Ordered ? client.config.updateChannel : 0;
		SendBits(state, message->bits, ReliabilityOf(message->channel), channel, client.server);
	}
	client.outgoing.clear();
	world.ensure<Timeline>().simulationTick = tick + 1;
}
}
}
}
