// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication, server half: change tracking, interest, authority and delegation, inputs,
// and the per-client replication pass.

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
// -------------------------------------------------------------------------------------------
// Observers
// -------------------------------------------------------------------------------------------

template <class Fn>
flecs::entity_t Observe(flecs::world &world, flecs::id_t id, flecs::entity_t event, const std::weak_ptr<State> &weak, Fn fn)
{
	auto observer = world.observer().with(id).event(event).each([weak, fn](flecs::iter &it, size_t row)
	                                                            {
		auto locked = weak.lock();
		if (!locked || locked->role != Role::Server)
			return;
		fn(*locked, *locked->server, it.entity(row).id()); });
	return observer.id();
}

void InstallObservers(flecs::world &world, const std::shared_ptr<State> &state)
{
	auto &server = *state->server;
	std::weak_ptr<State> weak = state;
	auto keep = [&](flecs::entity_t id)
	{ server.observers.push_back(id); };

	auto markStructure = [](State &, ServerSide &side, flecs::entity_t entity)
	{
		if (side.entities.count(entity))
			side.structureDirty.insert(entity);
	};
	for (uint32_t ruleIndex = 0; ruleIndex < state->rules.size(); ++ruleIndex)
	{
		const Rule &rule = state->rules[ruleIndex];
		// Additions and removals change the entity's component mask (read at the next pass).
		keep(Observe(world, rule.value.id, flecs::OnAdd, weak, markStructure));
		keep(Observe(world, rule.value.id, flecs::OnRemove, weak, markStructure));
		// A tag has no value: only its addition matters.
		if (rule.value.empty)
			continue;
		keep(Observe(world, rule.value.id, flecs::OnSet, weak, [ruleIndex](State &, ServerSide &side, flecs::entity_t entity)
		             {
			auto record = side.entities.find(entity);
			if (record == side.entities.end())
				return;
			const uint32_t tick = side.tick + 1;
			record->second.changeTick[ruleIndex] = tick;
			record->second.lastChange = tick;
			side.valueDirty.insert(entity); }));
	}
	// Tracking starts when the tag is added; values set before count as changed then.
	keep(Observe(world, world.id<Replicated>(), flecs::OnAdd, weak, [](State &s, ServerSide &side, flecs::entity_t entity)
	             {
		EntityRecord record;
		record.changeTick.assign(s.rules.size(), side.tick + 1);
		record.lastChange = side.tick + 1;
		side.entities[entity] = std::move(record);
		side.interestDirty.insert(entity);
		side.ownerDirty.insert(entity);
		side.structureDirty.insert(entity);
		side.visibilityDirty.insert(entity); }));
	keep(Observe(world, world.id<Replicated>(), flecs::OnRemove, weak, [](State &, ServerSide &side, flecs::entity_t entity)
	             {
		if (side.entities.erase(entity))
			side.despawned.push_back(entity);
		side.interestDirty.erase(entity);
		side.ownerDirty.erase(entity);
		side.structureDirty.erase(entity);
		side.valueDirty.erase(entity);
		side.visibilityDirty.erase(entity);
		side.corrections.erase(entity);
		if (side.grid)
			side.grid->Remove(entity); }));
	auto markVisibility = [](State &, ServerSide &side, flecs::entity_t entity)
	{
		if (side.entities.count(entity))
			side.visibilityDirty.insert(entity);
	};
	for (flecs::id_t id : {ecs_pair(world.id<VisibleTo>(), EcsWildcard), ecs_pair(world.id<HiddenFrom>(), EcsWildcard)})
	{
		keep(Observe(world, id, flecs::OnAdd, weak, markVisibility));
		keep(Observe(world, id, flecs::OnRemove, weak, markVisibility));
	}

	auto markInterest = [](State &, ServerSide &side, flecs::entity_t entity)
	{
		if (side.grid)
			side.interestDirty.insert(entity);
	};
	for (flecs::id_t id : {world.id<Spatial>(), world.id<InterestScope>()})
	{
		keep(Observe(world, id, flecs::OnSet, weak, markInterest));
		keep(Observe(world, id, flecs::OnRemove, weak, markInterest));
	}
	for (flecs::id_t id : {static_cast<flecs::id_t>(world.id<AlwaysRelevant>()), ecs_pair(world.id<RelevantWith>(), EcsWildcard)})
	{
		keep(Observe(world, id, flecs::OnAdd, weak, markInterest));
		keep(Observe(world, id, flecs::OnRemove, weak, markInterest));
	}

	auto markObserver = [](State &, ServerSide &side, flecs::entity_t entity)
	{ side.observerDirty.insert(entity); };
	keep(Observe(world, world.id<InterestObserver>(), flecs::OnSet, weak, markObserver));
	keep(Observe(world, world.id<InterestObserver>(), flecs::OnRemove, weak, markObserver));

	auto markOwner = [](State &, ServerSide &side, flecs::entity_t entity)
	{ side.ownerDirty.insert(entity); };
	// A correction starts its epoch at once, so owner writes already in flight are refused.
	keep(Observe(world, world.id<CorrectOwner>(), flecs::OnAdd, weak, [](State &, ServerSide &side, flecs::entity_t entity)
	             {
		auto record = side.entities.find(entity);
		if (record == side.entities.end() || !record->second.owner)
			return;
		++record->second.epoch;
		record->second.correction = true;
		record->second.lastOwnerSeq = 0;
		side.corrections.insert(entity); }));
	const flecs::id_t ownedBy = ecs_pair(world.id<OwnedBy>(), EcsWildcard);
	keep(Observe(world, ownedBy, flecs::OnAdd, weak, markOwner));
	keep(Observe(world, ownedBy, flecs::OnRemove, weak, markOwner));
}

// -------------------------------------------------------------------------------------------
// Connections
// -------------------------------------------------------------------------------------------

void Accept(flecs::world &world, State &state, const Packet &packet)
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

void Drop(flecs::world &world, State &state, PeerGuid guid)
{
	auto &server = *state.server;
	auto found = server.clients.find(guid);
	if (found == server.clients.end())
		return;
	const flecs::entity_t entity = found->second.entity;
	// What the client owned goes back to the server (Flecs removes the (OwnedBy, client) pairs
	// with the client entity), unless it goes with its owner.
	for (flecs::entity_t owned : CollectWith(world.c_ptr(), ecs_pair(world.id<OwnedBy>(), entity)))
		if (flecs::entity(world, owned).has<DespawnWithOwner>())
			ecs_delete(world.c_ptr(), owned);
	if (server.grid)
		server.grid->RemoveObserver(guid);
	server.observerDirty.erase(entity);
	server.clientByEntity.erase(entity);
	server.clients.erase(found);
	if (ecs_is_alive(world.c_ptr(), entity))
		ecs_delete(world.c_ptr(), entity);
}

// -------------------------------------------------------------------------------------------
// Records from clients
// -------------------------------------------------------------------------------------------

void HandleOwnerUpdate(flecs::world &world, State &state, ClientRecord &client, BitStream &in)
{
	auto &server = *state.server;
	uint32_t sequence = 0;
	uint64_t count;
	if (!in.Read(sequence) || !ReadVarUInt(in, count) || count > MaxListLength)
	{
		++client.stats.rejected;
		return;
	}
	ReadContext context = State::MakeReadContext(world.c_ptr(), nullptr, server.tick);
	BitStream payload;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t id, values;
		uint32_t epoch = 0;
		if (!ReadVarUInt(in, id) || !in.Read(epoch) || !ReadVarUInt(in, values) || values > state.rules.size())
		{
			++client.stats.rejected;
			return;
		}
		auto record = server.entities.find(static_cast<flecs::entity_t>(id));
		const bool authorized = record != server.entities.end() && record->second.owner == client.entity && record->second.epoch == epoch &&
		                        ecs_is_alive(world.c_ptr(), static_cast<flecs::entity_t>(id));
		// An update older than one already applied (reordered or resent) is superseded, not refused.
		const bool superseded = authorized && record->second.lastOwnerSeq != 0 && !TickNewer(sequence, record->second.lastOwnerSeq);
		const bool accepted = authorized && !superseded;
		for (uint64_t v = 0; v < values; ++v)
		{
			uint64_t ruleIndex;
			if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size() || !ReadFramed(in, payload))
			{
				++client.stats.rejected;
				return;
			}
			const Rule &rule = state.rules[ruleIndex];
			if (!accepted || rule.options.writer != Writer::Owner)
			{
				if (!superseded)
					++client.stats.ownerWritesRefused;
				continue;
			}
			const flecs::entity_t entity = static_cast<flecs::entity_t>(id);
			Scratch value(rule.value);
			if ((!rule.value.empty && !rule.value.read(value.Get(), payload, context)) || payload.GetNumberOfUnreadBits() != 0)
			{
				++client.stats.rejected;
				return;
			}
			if (rule.validate.accept && !rule.validate.accept(flecs::entity(world, entity), value.Get(), flecs::entity(world, client.entity)))
			{
				++client.stats.ownerWritesRefused;
				continue;
			}
			SetComponent(world.c_ptr(), entity, rule.value, value.Get());
			++client.stats.ownerWrites;
		}
		if (accepted)
			record->second.lastOwnerSeq = sequence;
	}
	client.ownerAcks.push_back(sequence);
}

void HandleInput(State &state, ClientRecord &client, BitStream &in)
{
	auto &server = *state.server;
	uint64_t index, id, count;
	uint32_t newest;
	if (!ReadVarUInt(in, index) || index >= state.inputs.size() || !ReadVarUInt(in, id) || !in.Read(newest) || !ReadVarUInt(in, count) ||
	    count > MaxInputsPerMessage)
	{
		++client.stats.rejected;
		return;
	}
	// Inputs for an entity the client does not own (any more) are ignored.
	const flecs::entity_t entity = static_cast<flecs::entity_t>(id);
	auto record = server.entities.find(entity);
	if (record == server.entities.end() || record->second.owner != client.entity)
		return;
	const uint32_t first = server.tick + 1; // the tick the next frame simulates
	client.minInputLead = std::min(client.minInputLead, static_cast<int32_t>(newest - first));
	BitStream payload;
	auto &buffer = client.inputs[{entity, static_cast<uint32_t>(index)}];
	for (uint64_t i = 0; i < count; ++i)
	{
		if (!ReadFramed(in, payload))
		{
			++client.stats.rejected;
			return;
		}
		const uint32_t tick = newest - static_cast<uint32_t>(i);
		if (TickNewer(first, tick) || TickNewer(tick, first + server.config.maxInputLeadTicks))
			continue; // too late, or implausibly early
		if (buffer.ticks.count(tick))
			continue;
		buffer.ticks.emplace(tick, Encoded::From(payload));
	}
	buffer.seen = true;
}

void HandleRecord(flecs::world &world, State &state, const Packet &packet, BitStream &in, Kind kind)
{
	auto &server = *state.server;
	auto found = server.clients.find(ToPeerGuid(packet.guid));
	if (found == server.clients.end())
		return;
	ClientRecord &client = found->second;
	if (kind != Kind::Hello && !client.authorized)
	{
		++client.stats.rejected;
		return;
	}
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
			server.observerDirty.insert(client.entity);
			if (ecs_is_alive(world.c_ptr(), client.entity))
				flecs::entity(world, client.entity).add<AuthorizedClient>();
		}
		else
		{
			// The reply is queued before the close, so the client learns why.
			state.peer->CloseConnection(ToGuid(client.guid), true, static_cast<unsigned char>(server.config.updateChannel));
			Drop(world, state, client.guid);
		}
		return;
	}
	case Kind::Ack:
	{
		uint64_t count;
		if (!ReadVarUInt(in, count) || count > MaxListLength)
		{
			++client.stats.rejected;
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			uint32_t index = 0;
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
		if (!ReadVarUInt(in, index) || index >= state.messages.size())
		{
			++client.stats.rejected;
			return;
		}
		const MessageType &type = state.messages[index];
		ReadContext context = State::MakeReadContext(world.c_ptr(), nullptr, server.tick);
		Scratch message(type.value);
		if (type.options.direction != Direction::ClientToServer || !type.value.read(message.Get(), in, context))
		{
			++client.stats.rejected;
			return;
		}
		if (ecs_is_alive(world.c_ptr(), client.entity))
			EmitMessage(world, type, message.Get(), client.entity, world.id<ConnectedClient>());
		return;
	}
	case Kind::OwnerUpdate:
		HandleOwnerUpdate(world, state, client, in);
		return;
	case Kind::Input:
		HandleInput(state, client, in);
		return;
	default:
		++client.stats.rejected;
		return;
	}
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

// -------------------------------------------------------------------------------------------
// Interest and authority, synchronized at the start of each pass
// -------------------------------------------------------------------------------------------

void SyncInterest(flecs::world &world, ServerSide &server)
{
	if (!server.grid)
	{
		server.interestDirty.clear();
		server.observerDirty.clear();
		return;
	}
	InterestGrid &grid = *server.grid;
	flecs::world_t *w = world.c_ptr();
	std::vector<flecs::entity_t> withParent;
	for (flecs::entity_t entity : server.interestDirty)
	{
		auto record = server.entities.find(entity);
		const bool alive = ecs_is_alive(w, entity);
		const Spatial *spatial = alive ? flecs::entity(w, entity).try_get<Spatial>() : nullptr;
		if (record == server.entities.end() || !spatial)
		{
			grid.Remove(entity);
			if (record != server.entities.end() && record->second.spatial)
			{
				record->second.spatial = false;
				server.visibilityDirty.insert(entity);
			}
			continue;
		}
		flecs::entity e(w, entity);
		SpatialScope scope;
		scope.position = spatial->position;
		if (const auto *interest = e.try_get<InterestScope>())
		{
			scope.dimension = interest->dimension;
			scope.category = interest->category;
			scope.range = interest->range;
			scope.priority = interest->priority;
		}
		const bool tracked = grid.Contains(entity) ? grid.SetScope(entity, scope) : grid.Track(entity, scope);
		if (record->second.spatial != tracked)
			server.visibilityDirty.insert(entity);
		record->second.spatial = tracked;
		if (!tracked)
			continue;
		grid.SetAlwaysVisible(entity, e.has<AlwaysRelevant>());
		withParent.push_back(entity);
	}
	// Dependencies once every changed entity is tracked.
	for (flecs::entity_t entity : withParent)
	{
		const flecs::entity_t link = ecs_get_target(w, entity, world.id<RelevantWith>(), 0);
		const flecs::entity_t parent = link && grid.Contains(link) ? link : UNASSIGNED_NETWORK_ID;
		if (grid.GetDependency(entity) != parent)
			grid.SetDependency(entity, parent);
	}
	server.interestDirty.clear();

	for (flecs::entity_t entity : server.observerDirty)
	{
		auto guid = server.clientByEntity.find(entity);
		if (guid == server.clientByEntity.end())
			continue;
		const InterestObserver *observer = ecs_is_alive(w, entity) ? flecs::entity(w, entity).try_get<InterestObserver>() : nullptr;
		if (!observer)
		{
			grid.RemoveObserver(guid->second);
			continue;
		}
		grid.SetObserverRadius(guid->second, observer->position, observer->enterRadius, observer->leaveRadius);
		grid.SetObserverDimension(guid->second, observer->dimension);
		grid.SetObserverLimits(guid->second, observer->visibleLimit, 0);
	}
	server.observerDirty.clear();
}

// \return the entities whose owner or epoch changed.
std::unordered_set<flecs::entity_t> SyncOwners(flecs::world &world, ServerSide &server)
{
	std::unordered_set<flecs::entity_t> changed;
	flecs::world_t *w = world.c_ptr();
	for (flecs::entity_t entity : server.ownerDirty)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end())
			continue;
		flecs::entity_t client = ecs_is_alive(w, entity) ? ecs_get_target(w, entity, world.id<OwnedBy>(), 0) : 0;
		if (client && !server.clientByEntity.count(client))
			client = 0; // not a connected client: the server keeps it
		if (client == record->second.owner)
			continue;
		record->second.owner = client;
		++record->second.epoch;
		record->second.correction = false;
		record->second.lastOwnerSeq = 0;
		changed.insert(entity);
	}
	server.ownerDirty.clear();
	for (flecs::entity_t entity : server.corrections)
		if (server.entities.count(entity))
			changed.insert(entity);
	server.corrections.clear();
	return changed;
}

void Delegate(flecs::world &world, ServerSide &server)
{
	if (!server.grid)
		return;
	flecs::world_t *w = world.c_ptr();
	const uint32_t interval = server.config.delegationInterval ? server.config.delegationInterval : 1;
	// Collected first: electing changes Owner, which must not happen while iterating tables.
	std::vector<flecs::entity_t> delegated;
	ForEachWith(w, world.id<Delegated>(), [&](flecs::entity_t entity)
	            { delegated.push_back(entity); });
	if (delegated.empty())
		return;
	std::unordered_map<flecs::entity_t, uint32_t> load;
	for (flecs::entity_t entity : delegated)
	{
		auto owned = server.entities.find(entity);
		if (owned != server.entities.end() && owned->second.owner)
			load[owned->second.owner] += flecs::entity(w, entity).get<Delegated>().policy.weight;
	}
	for (flecs::entity_t entity : delegated)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end() || !record->second.spatial)
			continue;
		if ((static_cast<uint32_t>(entity) + server.tick) % interval != 0)
			continue;
		SpatialScope scope;
		if (!State::ScopeOf(*server.grid, entity, scope))
			continue;
		const DelegationPolicy &policy = flecs::entity(w, entity).get<Delegated>().policy;
		std::vector<DelegationCandidate> candidates;
		PeerGuid current = UNASSIGNED_PEER_GUID;
		for (auto &[guid, client] : server.clients)
		{
			if (!client.authorized || !ecs_is_alive(w, client.entity))
				continue;
			if (client.entity == record->second.owner)
				current = guid;
			const auto *observer = flecs::entity(w, client.entity).try_get<InterestObserver>();
			if (!observer)
				continue;
			const bool sameWorld = observer->dimension == scope.dimension || observer->dimension == VIRTUAL_WORLD_GLOBAL || scope.dimension == VIRTUAL_WORLD_GLOBAL;
			if (!sameWorld)
				continue;
			DelegationCandidate candidate;
			candidate.guid = guid;
			candidate.position = observer->position;
			candidate.load = load[client.entity];
			if (client.entity == record->second.owner)
				candidate.load -= std::min(candidate.load, policy.weight);
			if (const auto *capacity = flecs::entity(w, client.entity).try_get<SimulationCapacity>())
				candidate.capacity = capacity->maxWeight;
			candidates.push_back(candidate);
		}
		const PeerGuid winner = ElectSimulator(policy, scope.position, current, candidates, {});
		if (winner == current)
			continue;
		flecs::entity e(w, entity);
		if (record->second.owner)
			load[record->second.owner] -= std::min(load[record->second.owner], policy.weight);
		if (winner == UNASSIGNED_PEER_GUID)
			e.remove<OwnedBy>(flecs::Wildcard);
		else
		{
			const flecs::entity_t client = server.clients[winner].entity;
			e.add<OwnedBy>(client);
			load[client] += policy.weight;
		}
	}
}

// -------------------------------------------------------------------------------------------
// The per-client pass
// -------------------------------------------------------------------------------------------

uint32_t MutationMessageBudget(const State &state, const ClientRecord &client)
{
	if (state.server->config.mutationMessageBytes)
		return state.server->config.mutationMessageBytes;
	const int mtu = state.peer->GetMTUSize(client.address);
	const int budget = mtu - MutationHeadroomBytes;
	return budget > static_cast<int>(MinMutationMessageBytes) ? static_cast<uint32_t>(budget) : MinMutationMessageBytes;
}

void WriteValues(BitStream &out, flecs::world_t *world, flecs::entity_t entity, const State &state, uint64_t mask, const WriteContext &context)
{
	WriteVarUInt(out, PopCount(mask));
	BitStream payload;
	for (uint32_t i = 0; i < state.rules.size(); ++i)
	{
		if (!(mask & (uint64_t(1) << i)))
			continue;
		WriteVarUInt(out, i);
		payload.Reset();
		EncodeComponent(world, entity, state.rules[i].value, payload, context);
		WriteFramed(out, payload);
	}
}

// WriteValues, encoded once per pass for each (entity, mask) and appended for every client.
void WriteSharedValues(BitStream &out, flecs::world_t *world, flecs::entity_t entity, State &state, uint64_t mask, const WriteContext &context)
{
	if (!state.server->shareEncodings)
	{
		WriteValues(out, world, entity, state, mask, context);
		return;
	}
	auto &slots = state.server->encoded[entity];
	const Encoded *found = nullptr;
	for (const auto &slot : slots)
		if (slot.first == mask)
			found = &slot.second;
	if (!found)
	{
		BitStream bits;
		WriteValues(bits, world, entity, state, mask, context);
		slots.emplace_back(mask, Encoded::From(bits));
		found = &slots.back().second;
	}
	EncodedReader in(*found);
	out.Write(in, found->bits);
}

float DistanceSquared(SpatialPoint a, SpatialPoint b)
{
	const float dx = a.x - b.x, dy = a.y - b.y;
	return dx * dx + dy * dy;
}

// What changed since the last pass, each sorted by entity (a stable order on the wire).
struct PassContext
{
	// Replicated components added or removed, or the owner changed.
	const std::vector<flecs::entity_t> &structure;
	// Visibility may have changed (also new entities and owner changes).
	const std::vector<flecs::entity_t> &visibility;
	// Values set.
	const std::vector<flecs::entity_t> &values;
	// Every replicated entity, for a client's full scan (null when no client needs one).
	const std::vector<flecs::entity_t> *all;
	const std::unordered_set<flecs::entity_t> &authorityChanged;
};

std::vector<flecs::entity_t> Sorted(const std::unordered_set<flecs::entity_t> &a, const std::unordered_set<flecs::entity_t> &b)
{
	std::vector<flecs::entity_t> out(a.begin(), a.end());
	for (flecs::entity_t entity : b)
		if (!a.count(entity))
			out.push_back(entity);
	std::sort(out.begin(), out.end());
	return out;
}

void ServeClient(flecs::world &world, State &state, ClientRecord &client, const PassContext &pass)
{
	auto &server = *state.server;
	flecs::world_t *w = world.c_ptr();
	const uint32_t tick = server.tick;
	const WriteContext context{w, tick};
	flecs::entity clientEntity(w, client.entity);
	const bool clientAlive = ecs_is_alive(w, client.entity);
	const flecs::id_t visibleTo = ecs_pair(world.id<VisibleTo>(), client.entity);
	const flecs::id_t hiddenFrom = ecs_pair(world.id<HiddenFrom>(), client.entity);
	const InterestObserver *observer = clientAlive ? clientEntity.try_get<InterestObserver>() : nullptr;
	const ClientBudget *budget = clientAlive ? clientEntity.try_get<ClientBudget>() : nullptr;
	const uint32_t spawnBudget = budget && budget->spawnsPerPass ? budget->spawnsPerPass : server.config.spawnsPerPass;
	const uint32_t byteBudget = budget && budget->mutationBytesPerPass ? budget->mutationBytesPerPass : server.config.mutationBytesPerPass;

	// Spatial entities this client's observer sees, diffed against the last pass: what entered or
	// left the view is rechecked.
	std::vector<flecs::entity_t> recheck;
	if (server.grid)
	{
		std::unordered_set<flecs::entity_t> nowInView;
		if (observer)
		{
			std::vector<NetworkID> visibleIds;
			server.grid->GetVisible(client.guid, visibleIds);
			nowInView.reserve(visibleIds.size());
			for (NetworkID id : visibleIds)
			{
				nowInView.insert(static_cast<flecs::entity_t>(id));
				if (!client.inView.count(static_cast<flecs::entity_t>(id)))
					recheck.push_back(static_cast<flecs::entity_t>(id));
			}
		}
		for (flecs::entity_t entity : client.inView)
			if (!nowInView.count(entity))
				recheck.push_back(entity);
		client.inView = std::move(nowInView);
	}
	auto visible = [&](flecs::entity_t entity, const EntityRecord &record)
	{
		if (record.owner == client.entity)
			return true;
		if (clientAlive && ecs_has_id(w, entity, hiddenFrom))
			return false;
		if (clientAlive && ecs_has_id(w, entity, visibleTo))
			return true;
		if (record.spatial && server.grid)
			return client.inView.count(entity) != 0;
		return server.config.visibility == VisibilityPolicy::All;
	};
	auto effectiveMask = [&](const EntityRecord &record)
	{ return record.owner == client.entity ? record.mask : record.mask & ~server.ownerOnlyMask; };

	// --- Update: despawns, spawns, insertions, removals and authority (reliable, ordered) ---
	BitStream despawns;
	uint64_t despawnCount = 0;
	auto forget = [&](flecs::entity_t entity)
	{
		client.pendingSpawns.erase(entity);
		client.unacked.erase(entity);
		if (!client.known.erase(entity))
			return;
		WriteVarUInt(despawns, entity);
		++despawnCount;
	};
	for (flecs::entity_t entity : server.despawned)
	{
		client.inView.erase(entity);
		forget(entity);
	}
	const std::vector<flecs::entity_t> &changedVisibility = client.fullScan ? *pass.all : pass.visibility;
	recheck.insert(recheck.end(), changedVisibility.begin(), changedVisibility.end());
	client.fullScan = false;
	for (flecs::entity_t entity : recheck)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end())
			continue; // despawned above
		if (!visible(entity, record->second))
			forget(entity);
		else if (!client.known.count(entity))
			client.pendingSpawns.insert(entity);
	}

	// Spawns wait for the spawn budget: owned entities first, then the nearest.
	std::vector<flecs::entity_t> spawns(client.pendingSpawns.begin(), client.pendingSpawns.end());
	std::sort(spawns.begin(), spawns.end());
	if (spawnBudget && spawns.size() > spawnBudget)
	{
		auto rank = [&](flecs::entity_t entity)
		{
			const EntityRecord &record = server.entities[entity];
			if (record.owner == client.entity)
				return -1.0f;
			if (observer && record.spatial)
				if (const auto *spatial = flecs::entity(w, entity).try_get<Spatial>())
					return DistanceSquared(spatial->position, observer->position);
			return 0.0f;
		};
		std::stable_sort(spawns.begin(), spawns.end(), [&](flecs::entity_t a, flecs::entity_t b)
		                 { return rank(a) < rank(b); });
		client.stats.deferredSpawns += spawns.size() - spawnBudget;
		spawns.resize(spawnBudget);
	}

	BitStream changes;
	uint64_t changeCount = 0;
	std::unordered_map<flecs::entity_t, uint64_t> insertedNow;
	std::vector<flecs::entity_t> authorityCheck;
	for (flecs::entity_t entity : spawns)
	{
		client.pendingSpawns.erase(entity);
		const EntityRecord &record = server.entities[entity];
		const uint64_t mask = effectiveMask(record);
		changes.Write(true); // spawn
		WriteVarUInt(changes, entity);
		WriteVarUInt(changes, 0); // removals
		WriteSharedValues(changes, w, entity, state, mask, context);
		KnownEntity fresh;
		fresh.mask = mask;
		fresh.ackedTick = tick;
		client.known.emplace(entity, fresh);
		authorityCheck.push_back(entity);
		++changeCount;
		++client.stats.spawns;
	}
	for (flecs::entity_t entity : pass.structure)
	{
		auto known = client.known.find(entity);
		if (known == client.known.end() || insertedNow.count(entity))
			continue;
		client.unacked.insert(entity); // what the client may be sent can change with its mask or owner
		const EntityRecord &record = server.entities[entity];
		const uint64_t mask = effectiveMask(record);
		const uint64_t inserted = mask & ~known->second.mask;
		const uint64_t removed = known->second.mask & ~mask;
		if (!inserted && !removed)
			continue;
		changes.Write(false);
		WriteVarUInt(changes, entity);
		WriteVarUInt(changes, PopCount(removed));
		for (uint32_t i = 0; i < state.rules.size(); ++i)
			if (removed & (uint64_t(1) << i))
				WriteVarUInt(changes, i);
		WriteSharedValues(changes, w, entity, state, inserted, context);
		known->second.mask = mask;
		insertedNow[entity] = inserted;
		++changeCount;
		client.stats.insertions += PopCount(inserted);
		client.stats.removals += PopCount(removed);
	}

	// Authority: tell the client which entities it owns, with the epoch its writes must carry.
	for (flecs::entity_t entity : pass.authorityChanged)
		if (client.known.count(entity))
			authorityCheck.push_back(entity);
	BitStream authority;
	uint64_t authorityCount = 0;
	for (flecs::entity_t entity : authorityCheck)
	{
		auto known = client.known.find(entity);
		if (known == client.known.end())
			continue;
		const EntityRecord &record = server.entities[entity];
		const bool owned = record.owner == client.entity;
		const bool correction = owned && record.correction;
		if (owned == known->second.owned && (!owned || known->second.epochSent == record.epoch) && !correction)
			continue;
		WriteVarUInt(authority, entity);
		authority.Write(record.epoch);
		authority.Write(owned);
		authority.Write(correction);
		if (correction)
			WriteValues(authority, w, entity, state, record.mask & server.ownerWriterMask, context);
		known->second.owned = owned;
		known->second.epochSent = record.epoch;
		++authorityCount;
	}

	bool sentSomething = false;
	if (despawnCount || changeCount || authorityCount)
	{
		BitStream update;
		BeginRecord(update, Kind::Update);
		update.Write(tick);
		WriteVarUInt(update, despawnCount);
		update.Write(despawns);
		WriteVarUInt(update, changeCount);
		update.Write(changes);
		WriteVarUInt(update, authorityCount);
		update.Write(authority);
		SendBits(state, update, Reliability::ReliableOrdered, server.config.updateChannel, client.guid);
		client.lastUpdateTick = tick;
		++client.stats.updateMessages;
		client.stats.updateBytes += update.GetNumberOfBytesUsed();
		client.stats.despawns += despawnCount;
		sentSomething = true;
	}

	// Ordered messages follow the update on its channel; the others go their own way.
	for (auto &message : client.outgoing)
	{
		const char channel = message->channel == Channel::Ordered ? server.config.updateChannel : 0;
		SendBits(state, message->bits, ReliabilityOf(message->channel), channel, client.guid);
	}
	client.outgoing.clear();

	if (!client.ownerAcks.empty())
	{
		BitStream acks;
		BeginRecord(acks, Kind::OwnerAck);
		WriteVarUInt(acks, client.ownerAcks.size());
		for (uint32_t sequence : client.ownerAcks)
			acks.Write(sequence);
		SendBits(state, acks, Reliability::Reliable, 0, client.guid);
		client.ownerAcks.clear();
	}

	// --- Mutations: values changed since the client's last acknowledged tick (unreliable) ---
	const bool bands = server.grid && !server.grid->GetDistanceIntervals().empty();
	struct Candidate
	{
		flecs::entity_t entity;
		uint64_t changed;
		float rank;
	};
	std::vector<Candidate> candidates;
	const uint64_t neverMutated = server.tagMask | server.onceMask;
	for (flecs::entity_t entity : pass.values)
		if (client.known.count(entity))
			client.unacked.insert(entity);
	std::vector<flecs::entity_t> unacked(client.unacked.begin(), client.unacked.end());
	std::sort(unacked.begin(), unacked.end());
	for (flecs::entity_t entity : unacked)
	{
		auto known = client.known.find(entity);
		auto record = server.entities.find(entity);
		if (known == client.known.end() || record == server.entities.end() || !TickNewer(record->second.lastChange, known->second.ackedTick))
		{
			client.unacked.erase(entity); // acknowledged: back when it changes again
			continue;
		}
		uint64_t eligible = known->second.mask & ~neverMutated;
		if (record->second.owner == client.entity)
			eligible &= ~server.ownerWriterMask; // the owner wrote them: no echo
		auto inserted = insertedNow.find(entity);
		if (inserted != insertedNow.end())
			eligible &= ~inserted->second;
		uint64_t changed = 0;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
			if ((eligible & (uint64_t(1) << i)) && TickNewer(record->second.changeTick[i], known->second.ackedTick))
				changed |= uint64_t(1) << i;
		if (!changed)
		{
			// Nothing this client may be sent; a new value, mask or owner brings it back. Values
			// inserted this pass become mutations from the next.
			if (inserted == insertedNow.end())
				client.unacked.erase(entity);
			continue;
		}
		if (bands && record->second.spatial)
		{
			const unsigned interval = server.grid->GetUpdateInterval(client.guid, entity);
			if (interval > 1 && (tick + static_cast<uint32_t>(entity)) % interval != 0)
				continue;
		}
		float priority = 1.0f;
		if (const auto *p = flecs::entity(w, entity).try_get<ReplicationPriority>())
			priority = p->value;
		known->second.accumulated += priority;
		candidates.push_back({entity, changed, known->second.accumulated});
	}
	if (byteBudget)
		std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b)
		                 { return a.rank > b.rank; });

	const uint32_t messageBytes = MutationMessageBudget(state, client);
	BitStream body;
	uint64_t bodyEntities = 0;
	std::vector<flecs::entity_t> bodyList;
	uint64_t usedBytes = 0;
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
		sentSomething = true;
		body.Reset();
		bodyEntities = 0;
		bodyList.clear();
	};
	BitStream entry;
	for (const Candidate &candidate : candidates)
	{
		entry.Reset();
		WriteVarUInt(entry, candidate.entity);
		WriteSharedValues(entry, w, candidate.entity, state, candidate.changed, context);
		const uint64_t entryBytes = BITS_TO_BYTES(entry.GetNumberOfBitsUsed());
		if (byteBudget && usedBytes && usedBytes + entryBytes > byteBudget)
		{
			++client.stats.deferredMutations;
			continue; // keeps its accumulated priority
		}
		if (bodyEntities && BITS_TO_BYTES(body.GetNumberOfBitsUsed()) + entryBytes > messageBytes)
			flush();
		body.Write(entry);
		++bodyEntities;
		bodyList.push_back(candidate.entity);
		usedBytes += entryBytes;
		client.known[candidate.entity].accumulated = 0;
		client.stats.mutations += PopCount(candidate.changed);
	}
	flush();

	if (client.minInputLead != INT32_MAX && tick % InputLeadInterval == 0)
	{
		BitStream lead;
		BeginRecord(lead, Kind::InputLead);
		lead.Write(client.minInputLead);
		SendBits(state, lead, Reliability::Unreliable, 0, client.guid);
		client.minInputLead = INT32_MAX;
	}

	if (!sentSomething && server.config.tickHeartbeat)
	{
		BitStream heartbeat;
		BeginRecord(heartbeat, Kind::Tick);
		heartbeat.Write(tick);
		SendBits(state, heartbeat, Reliability::Unreliable, 0, client.guid);
	}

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
}

// -------------------------------------------------------------------------------------------
// Entry points
// -------------------------------------------------------------------------------------------

void ServerStart(flecs::world &world, const std::shared_ptr<State> &state)
{
	auto &server = *state->server;
	for (uint32_t i = 0; i < state->rules.size(); ++i)
	{
		const uint64_t bit = uint64_t(1) << i;
		const Rule &rule = state->rules[i];
		if (rule.options.audience == Audience::Owner)
			server.ownerOnlyMask |= bit;
		if (rule.options.writer == Writer::Owner)
			server.ownerWriterMask |= bit;
		if (rule.options.once)
			server.onceMask |= bit;
		if (rule.value.empty)
			server.tagMask |= bit;
	}
	world.ensure<ReplicationTick>().value = 0;
	InstallObservers(world, state);
	// Entities tagged before the start are tracked from now.
	ForEachWith(world.c_ptr(), world.id<Replicated>(), [&](flecs::entity_t entity)
	            {
		EntityRecord record;
		record.changeTick.assign(state->rules.size(), 1);
		record.lastChange = 1;
		server.entities[entity] = std::move(record);
		server.interestDirty.insert(entity);
		server.ownerDirty.insert(entity);
		server.structureDirty.insert(entity);
		server.visibilityDirty.insert(entity); });
}

void ServerStop(flecs::world &world, State &state)
{
	auto server = std::move(state.server);
	state.role = Role::None;
	for (flecs::entity_t observer : server->observers)
		if (ecs_is_alive(world.c_ptr(), observer))
			ecs_delete(world.c_ptr(), observer);
	for (auto &[guid, client] : server->clients)
		if (ecs_is_alive(world.c_ptr(), client.entity))
			ecs_delete(world.c_ptr(), client.entity);
}

flecs::entity_t ServerClientEntity(const State &state, PeerGuid guid)
{
	auto found = state.server->clients.find(guid);
	return found == state.server->clients.end() ? 0 : found->second.entity;
}

void ServerHandlePacket(flecs::world &world, State &state, const Packet &packet)
{
	auto &server = *state.server;
	switch (packet.data[0])
	{
	case ID_SESSION_CONFIG_REQUEST:
		if (server.config.acceptSessions)
		{
			state.peer->AcceptSession(packet.guid, nullptr, 0);
			return;
		}
		break;
	case ID_NEW_INCOMING_CONNECTION:
		Accept(world, state, packet);
		break; // also surfaced
	case ID_DISCONNECTION_NOTIFICATION:
	case ID_CONNECTION_LOST:
		Drop(world, state, ToPeerGuid(packet.guid));
		break; // also surfaced, so the game sees why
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
	KeepPacket(world, packet, ServerClientEntity(state, ToPeerGuid(packet.guid)));
}

void ServerAfterReceive(flecs::world &world, State &state)
{
	auto &server = *state.server;
	if (state.inputs.empty())
		return;
	// Each owned entity gets its inputs for the tick the frame simulates; a missing one keeps the
	// previous value.
	const uint32_t simulated = server.tick + 1;
	flecs::world_t *w = world.c_ptr();
	for (auto &[guid, client] : server.clients)
	{
		if (!client.authorized)
			continue;
		ReadContext context = State::MakeReadContext(w, nullptr, simulated);
		std::map<flecs::entity_t, bool> fresh;
		for (auto it = client.inputs.begin(); it != client.inputs.end();)
		{
			const flecs::entity_t entity = it->first.first;
			auto record = server.entities.find(entity);
			if (!ecs_is_alive(w, entity) || record == server.entities.end() || record->second.owner != client.entity)
			{
				it = client.inputs.erase(it);
				continue;
			}
			InputBuffer &buffer = it->second;
			bool arrived = false;
			auto found = buffer.ticks.find(simulated);
			if (found != buffer.ticks.end())
			{
				EncodedReader in(found->second);
				arrived = ApplyComponent(w, entity, state.inputs[it->first.second].value, in, context);
				if (arrived)
					++client.stats.inputs;
				else
					++client.stats.rejected;
			}
			else if (buffer.seen)
				++client.stats.inputsMissed;
			auto entry = fresh.emplace(entity, arrived);
			if (!entry.second)
				entry.first->second = entry.first->second && arrived;
			buffer.ticks.erase(buffer.ticks.begin(), buffer.ticks.upper_bound(simulated));
			++it;
		}
		for (const auto &[entity, allFresh] : fresh)
			flecs::entity(w, entity).set<InputStatus>({simulated, allFresh});
	}
}

void ServerSend(flecs::world &world, State &state)
{
	auto &server = *state.server;
	++server.tick;
	world.ensure<ReplicationTick>().value = server.tick;
	flecs::world_t *w = world.c_ptr();

	SyncInterest(world, server);
	Delegate(world, server);
	// CorrectOwner commands were applied when added (see InstallObservers); the tags go now.
	for (flecs::entity_t entity : CollectWith(w, world.id<CorrectOwner>()))
		flecs::entity(w, entity).remove<CorrectOwner>();
	const std::unordered_set<flecs::entity_t> authorityChanged = SyncOwners(world, server);

	// Component masks of the entities whose replicated components changed.
	for (flecs::entity_t entity : server.structureDirty)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end() || !ecs_is_alive(w, entity))
			continue;
		uint64_t mask = 0;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
			if (ecs_has_id(w, entity, state.rules[i].value.id))
				mask |= uint64_t(1) << i;
		record->second.mask = mask;
	}
	const std::vector<flecs::entity_t> structure = Sorted(server.structureDirty, authorityChanged);
	const std::vector<flecs::entity_t> visibility = Sorted(server.visibilityDirty, authorityChanged);
	const std::vector<flecs::entity_t> values = Sorted(server.valueDirty, {});
	server.structureDirty.clear();
	server.visibilityDirty.clear();
	server.valueDirty.clear();
	std::vector<flecs::entity_t> all;
	bool fullScan = false;
	size_t authorized = 0;
	for (auto &entry : server.clients)
	{
		fullScan = fullScan || (entry.second.authorized && entry.second.fullScan);
		authorized += entry.second.authorized ? 1 : 0;
	}
	server.shareEncodings = authorized > 1;
	if (fullScan)
	{
		all.reserve(server.entities.size());
		for (auto &entry : server.entities)
			all.push_back(entry.first);
		std::sort(all.begin(), all.end());
	}

	if (server.grid && server.config.executor)
	{
		std::vector<PeerGuid> guids;
		for (auto &[guid, client] : server.clients)
			if (client.authorized && ecs_is_alive(w, client.entity) && flecs::entity(w, client.entity).has<InterestObserver>())
				guids.push_back(guid);
		State::RefreshObservers(*server.grid, guids, *server.config.executor);
	}

	const PassContext pass{structure, visibility, values, fullScan ? &all : nullptr, authorityChanged};
	server.encoded.clear();
	for (auto &[guid, client] : server.clients)
	{
		if (client.authorized)
			ServeClient(world, state, client, pass);
		if (ecs_is_alive(w, client.entity))
			flecs::entity(w, client.entity).set(client.stats);
	}
	server.despawned.clear();
	server.encoded.clear();
	for (flecs::entity_t entity : authorityChanged)
	{
		auto record = server.entities.find(entity);
		if (record != server.entities.end())
			record->second.correction = false;
	}
}
}
}
}
