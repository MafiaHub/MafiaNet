// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication, server half: change tracking, interest, authority and delegation, inputs,
// and the per-client replication pass.

#include "ecs_internal.h"

#include "mafianet/get_time.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"
#include "mafianet/statistics.h"

#include <cstring>
#include <algorithm>
#include <iterator>
#include <cmath>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
namespace ecs_server_detail
{
// -------------------------------------------------------------------------------------------
// Observers
// -------------------------------------------------------------------------------------------

// Which entities an observer is called for: those with Replicated is a filter term (it does not
// trigger the observer), so Flecs skips the others instead of calling back for them.
enum class Watch : uint8_t
{
	Any,
	Replicated
};

// An observer of \a id for \a events; \a fn(state, side, entity, event). Created in the observer
// scope (InstallObservers), which ServerStop deletes with them.
template <class Fn>
void Observe(flecs::world &world, flecs::id_t id, std::initializer_list<flecs::entity_t> events, Watch watch, const std::weak_ptr<State> &weak, Fn fn,
             bool yieldExisting = false)
{
	auto builder = world.observer().with(id);
	for (flecs::entity_t event : events)
	{
		builder.event(event);
	}
	if (watch == Watch::Replicated)
	{
		builder.with<Replicated>().filter();
	}
	builder.yield_existing(yieldExisting);
	builder.each([weak, fn](flecs::iter &it, size_t row)
	             {
		auto locked = weak.lock();
		if (!locked || locked->role != Role::Server){
			return;
}
		fn(*locked, *locked->server, it.entity(row).id(), it.event().id()); });
}

// A freed network id is reused only after this many ticks (late datagrams naming it are long gone).
uint32_t NetIdQuarantine(const ServerSide &side)
{
	return std::max<uint32_t>(256, side.config.deltaHistoryTicks * 4);
}

// Ticks from \a now to \a time, both tick times that wrap at 2^32 (\a time with a fraction, possibly
// below zero: a view tick from before the wrap), taken within half the range.
static double TickOffset(double time, uint32_t now)
{
	double offset = std::fmod(time - static_cast<double>(now), 4294967296.0);
	if (offset >= 2147483648.0)
	{
		offset -= 4294967296.0;
	}
	else if (offset < -2147483648.0)
	{
		offset += 4294967296.0;
	}
	return offset;
}

// Keeps the entity's value of LagCompensate rule \a ruleIndex as of \a time (ecs::Rewind), or its
// absence (\a absent: the component is being removed).
void KeepRewind(flecs::world_t *w, const State &s, const ServerSide &side, EntityRecord &record, flecs::entity_t entity, uint32_t ruleIndex, double time, bool owner,
                bool absent = false)
{
	const Rule &rule = s.rules[ruleIndex];
	const void *value = absent ? nullptr : ecs_get_id(w, entity, rule.value.id);
	if (!absent && !value)
	{
		return;
	}
	record.rewind.resize(s.rules.size());
	auto &samples = record.rewind[ruleIndex];
	const uint32_t now = side.tick + 1;
	// Set again for the same time: that sample takes the new value. Otherwise the storage of a
	// sample that left the window is reused: a moving entity allocates nothing in steady state.
	if (samples.empty() || TickOffset(samples.back().time, now) < TickOffset(time, now))
	{
		std::unique_ptr<Scratch> storage;
		const double oldest = -static_cast<double>(rule.rewindTicks);
		if (samples.size() > 1 && TickOffset(samples[1].time, now) <= oldest)
		{
			storage = std::move(samples.front().value);
			samples.erase(samples.begin());
		}
		samples.push_back({time, std::move(storage), owner});
		std::size_t expired = 0;
		while (samples.size() - expired > 1 && TickOffset(samples[expired + 1].time, now) <= oldest)
		{
			++expired;
		}
		samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(expired));
	}
	EntityRecord::RewindSample &sample = samples.back();
	sample.owner = owner;
	sample.absent = absent;
	if (absent)
	{
		return; // its storage is kept for the next value
	}
	if (!sample.value)
	{
		sample.value = std::make_unique<Scratch>(rule.value);
	}
	sample.value->Assign(value);
}

// The parent of \a entity (ChildOf or Flecs' Parent) when it is replicated too, else 0.
static flecs::entity_t ReplicatedParent(flecs::world_t *w, const ServerSide &side, flecs::entity_t entity)
{
	const flecs::entity_t parent = ecs_get_parent(w, entity);
	return parent && side.entities.count(parent) ? parent : 0;
}

// \a entity's parent is \a parent now (0: none): the children lists follow.
static void SetParent(ServerSide &side, EntityRecord &record, flecs::entity_t entity, flecs::entity_t parent)
{
	if (record.parent)
	{
		if (auto siblings = side.children.find(record.parent); siblings != side.children.end())
		{
			auto &list = siblings->second;
			if (auto at = std::find(list.begin(), list.end(), entity); at != list.end())
			{
				*at = list.back();
				list.pop_back();
			}
			if (list.empty())
			{
				side.children.erase(siblings);
			}
		}
	}
	record.parent = parent;
	if (parent)
	{
		side.children[parent].push_back(entity);
	}
}

// The parents of the entities whose hierarchy may have changed, read before the pass: a changed
// one is sent (structure) and decides the entity's visibility (and its children's, which each
// client's pass rechecks with it).
static void SyncParents(flecs::world_t *w, ServerSide &side)
{
	for (flecs::entity_t entity : side.parentDirty)
	{
		auto record = side.entities.find(entity);
		if (record == side.entities.end() || !ecs_is_alive(w, entity))
		{
			continue;
		}
		const flecs::entity_t parent = ReplicatedParent(w, side, entity);
		if (parent == record->second.parent)
		{
			continue;
		}
		SetParent(side, record->second, entity, parent);
		side.structureDirty.insert(entity);
		side.visibilityDirty.insert(entity);
	}
	side.parentDirty.clear();
}

void TrackEntity(flecs::world_t *w, State &s, ServerSide &side, flecs::entity_t entity, uint32_t changeTick)
{
	EntityRecord record;
	record.changeTick.assign(s.rules.size(), changeTick);
	record.lastChange = changeTick;
	record.history.resize(s.rules.size());
	auto reserved = side.reservedNetIds.find(entity);
	if (reserved != side.reservedNetIds.end())
	{
		record.netId = reserved->second.Index();
		record.netGeneration = reserved->second.Generation();
		side.reservedNetIds.erase(reserved);
	}
	else
	{
		const NetworkId id = AllocateNetId(side);
		record.netId = id.Index();
		record.netGeneration = id.Generation();
	}
	side.entityByNetId[record.netId] = entity;
	if (const auto *preSpawned = flecs::entity(w, entity).try_get<PreSpawned>())
	{
		record.preSpawned = true;
		record.preSpawnSalt = preSpawned->salt;
		record.preSpawnTick = side.tick + 1;
	}
	// The NetworkId component is set at the next pass (not from inside an observer).
	side.unnamed.push_back(entity);
	for (uint32_t i = 0; i < s.rules.size(); ++i)
	{
		if (s.rules[i].rewindTicks)
		{
			KeepRewind(w, s, side, record, entity, i, changeTick, false);
		}
	}
	side.entities[entity] = std::move(record);
	// Its parent, and its children's (it may be the parent they were waiting for).
	side.parentDirty.insert(entity);
	ecs_iter_t children = ecs_children(w, entity);
	while (ecs_children_next(&children))
	{
		for (int32_t i = 0; i < children.count; ++i)
		{
			if (side.entities.count(children.entities[i]))
			{
				side.parentDirty.insert(children.entities[i]);
			}
		}
	}
	side.interestDirty.insert(entity);
	side.ownerDirty.insert(entity);
	side.structureDirty.insert(entity);
	side.visibilityDirty.insert(entity);
}

void InstallObservers(flecs::world &world, const std::shared_ptr<State> &state)
{
	auto &server = *state->server;
	std::weak_ptr<State> weak = state;
	flecs::world_t *wptr = world.c_ptr();
	// Every observer is a child of one entity: ServerStop deletes them with it.
	server.observerScope = world.entity().id();
	const flecs::entity_t previousScope = ecs_set_scope(wptr, server.observerScope);

	for (uint32_t ruleIndex = 0; ruleIndex < state->rules.size(); ++ruleIndex)
	{
		const Rule &rule = state->rules[ruleIndex];
		// Additions and removals change the entity's component mask (read at the next pass); an
		// addition starts the component's value history afresh, and its rewind history with the
		// value it is constructed with (add<T>() alone sets nothing). A removal is kept too: the
		// entity had no value from then on (ecs::Rewind). A tag has no value: no OnSet.
		auto onRule = [ruleIndex, wptr](State &s, ServerSide &side, flecs::entity_t entity, flecs::entity_t event)
		{
			auto record = side.entities.find(entity);
			if (record == side.entities.end())
			{
				return;
			}
			const bool rewind = s.rules[ruleIndex].rewindTicks != 0;
			if (event == flecs::OnAdd)
			{
				record->second.addedSincePass |= uint64_t(1) << ruleIndex;
				side.structureDirty.insert(entity);
				if (rewind)
				{
					KeepRewind(wptr, s, side, record->second, entity, ruleIndex, side.tick + 1, false);
				}
				return;
			}
			if (event == flecs::OnRemove)
			{
				side.structureDirty.insert(entity);
				if (rewind)
				{
					KeepRewind(wptr, s, side, record->second, entity, ruleIndex, side.tick + 1, false, true);
				}
				return;
			}
			const uint32_t tick = side.tick + 1;
			if (rewind)
			{
				KeepRewind(wptr, s, side, record->second, entity, ruleIndex, tick, side.applyingOwnerEntity == entity);
			}
			record->second.changeTick[ruleIndex] = tick;
			record->second.lastChange = tick;
			// Written by the server (not by its owner's update): the value is dated by the server.
			if ((side.ownerWriterMask & (uint64_t(1) << ruleIndex)) && side.applyingOwnerEntity != entity)
			{
				record->second.hasOrigin = false;
			}
			side.valueDirty.insert(entity);
		};
		if (rule.value.empty)
		{
			Observe(world, rule.value.id, {flecs::OnAdd, flecs::OnRemove}, Watch::Replicated, weak, onRule);
		}
		else
		{
			Observe(world, rule.value.id, {flecs::OnAdd, flecs::OnRemove, flecs::OnSet}, Watch::Replicated, weak, onRule);
		}
	}
	// Tracking starts when the tag is added; values set before count as changed then. Entities
	// tagged before the start are tracked as the observer is made (their NetworkId is set at the
	// first pass).
	Observe(
	    world, world.id<Replicated>(), {flecs::OnAdd}, Watch::Any, weak, [wptr](State &s, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	    { TrackEntity(wptr, s, side, entity, side.tick + 1); }, true);
	// The NetworkId stays on an entity that stops being Replicated (removing it from an OnRemove
	// observer during a delete is not allowed); without Replicated it names nothing.
	Observe(world, world.id<Replicated>(), {flecs::OnRemove}, Watch::Any, weak, [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	        {
		auto record = side.entities.find(entity);
		if (record != side.entities.end())
		{
			// Out of the hierarchy: its children have no replicated parent any more.
			SetParent(side, record->second, entity, 0);
			if (auto children = side.children.find(entity); children != side.children.end())
			{
				for (flecs::entity_t child : children->second)
				{
					if (auto childRecord = side.entities.find(child); childRecord != side.entities.end()){
						childRecord->second.parent = 0;
}
					side.structureDirty.insert(child);
					side.visibilityDirty.insert(child);
				}
				side.children.erase(children);
			}
			side.parentDirty.erase(entity);
			const uint32_t netId = record->second.netId;
			side.despawned.emplace_back(entity, netId);
			side.entityByNetId.erase(netId);
			FreeNetId(side, record->second.Id());
			side.entities.erase(record);
		}
		side.interestDirty.erase(entity);
		side.ownerDirty.erase(entity);
		side.structureDirty.erase(entity);
		side.valueDirty.erase(entity);
		side.visibilityDirty.erase(entity);
		side.corrections.erase(entity);
		if (side.grid){
			side.grid->Remove(entity);
} });
	// Set after Replicated: the key is the tick being simulated now.
	Observe(world, world.id<PreSpawned>(), {flecs::OnSet}, Watch::Replicated, weak, [wptr](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	        {
		auto record = side.entities.find(entity);
		if (record == side.entities.end()){
			return;
}
		record->second.preSpawned = true;
		record->second.preSpawnSalt = flecs::entity(wptr, entity).get<PreSpawned>().salt;
		record->second.preSpawnTick = side.tick + 1; });
	// VisibleAmong: who shares what changed. On a replicated entity, its components are checked
	// again; on a client's entity, those of every entity the client knows.
	{
		std::vector<flecs::entity_t> relationships;
		for (const Rule &rule : state->rules)
		{
			if (rule.among && std::find(relationships.begin(), relationships.end(), rule.among) == relationships.end())
			{
				relationships.push_back(rule.among);
			}
		}
		auto markAudience = [wptr](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
		{
			if (side.entities.count(entity))
			{
				side.structureDirty.insert(entity);
			}
			if (ClientRecord *client = ConnectionOf(wptr, side, entity))
			{
				client->audienceDirty = true;
			}
		};
		for (flecs::entity_t relationship : relationships)
		{
			Observe(world, ecs_pair(relationship, EcsWildcard), {flecs::OnAdd, flecs::OnRemove}, Watch::Any, weak, markAudience);
		}
	}
	// Hierarchy: read again before the next pass. Flecs' Parent component keeps a ChildOf pair
	// too, so this observer sees it change.
	Observe(world, ecs_pair(EcsChildOf, EcsWildcard), {flecs::OnAdd, flecs::OnRemove}, Watch::Replicated, weak, [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	        {
		if (side.entities.count(entity)){
			side.parentDirty.insert(entity);
} });
	auto markVisibility = [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	{
		if (side.entities.count(entity))
		{
			side.visibilityDirty.insert(entity);
		}
	};
	// VisibleTo and HiddenFrom are DontFragment: no filter term with them.
	for (flecs::id_t id : {ecs_pair(world.id<VisibleTo>(), EcsWildcard), ecs_pair(world.id<HiddenFrom>(), EcsWildcard)})
	{
		Observe(world, id, {flecs::OnAdd, flecs::OnRemove}, Watch::Any, weak, markVisibility);
	}
	Observe(world, world.id<ViewerFilter>(), {flecs::OnSet, flecs::OnRemove}, Watch::Replicated, weak, markVisibility);

	auto markInterest = [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	{
		if (side.grid)
		{
			side.interestDirty.insert(entity);
		}
	};
	for (flecs::id_t id : {world.id<Spatial>(), world.id<InterestScope>()})
	{
		Observe(world, id, {flecs::OnSet, flecs::OnRemove}, Watch::Replicated, weak, markInterest);
	}
	for (flecs::id_t id : {static_cast<flecs::id_t>(world.id<AlwaysRelevant>()), ecs_pair(world.id<RelevantWith>(), EcsWildcard)})
	{
		Observe(world, id, {flecs::OnAdd, flecs::OnRemove}, Watch::Replicated, weak, markInterest);
	}

	// On client entities.
	Observe(world, world.id<InterestObserver>(), {flecs::OnSet, flecs::OnRemove}, Watch::Any, weak, [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	        { side.observerDirty.insert(entity); });

	// A correction starts its epoch at once, so owner writes already in flight are refused.
	Observe(world, world.id<CorrectOwner>(), {flecs::OnAdd}, Watch::Replicated, weak, [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	        {
		auto record = side.entities.find(entity);
		if (record == side.entities.end() || !record->second.owner){
			return;
}
		++record->second.epoch;
		record->second.correction = true;
		record->second.lastOwnerSeq = 0;
		record->second.hasOrigin = record->second.hasOriginFloor = false;
		side.corrections.insert(entity); });
	// Admission: the client's view is checked again in full at its next pass.
	Observe(world, world.id<Admitted>(), {flecs::OnAdd, flecs::OnRemove}, Watch::Any, weak, [wptr](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t event)
	        {
		ClientRecord *client = ConnectionOf(wptr, side, entity);
		if (!client){
			return;
}
		client->admitted = event == flecs::OnAdd;
		client->fullScan = true; });
	Observe(world, ecs_pair(world.id<OwnedBy>(), EcsWildcard), {flecs::OnAdd, flecs::OnRemove}, Watch::Replicated, weak, [](State &, ServerSide &side, flecs::entity_t entity, flecs::entity_t)
	        { side.ownerDirty.insert(entity); });
	// Read every pass (disabled entities too, as the world has them).
	server.delegatedQuery = MakeQuery(world.query_builder<>("DelegatedQuery").with<Delegated>().query_flags(EcsQueryMatchDisabled));
	ecs_set_scope(wptr, previousScope);
}

// -------------------------------------------------------------------------------------------
// Connections
// -------------------------------------------------------------------------------------------

void Drop(flecs::world &world, State &state, PeerGuid guid);

void Accept(flecs::world &world, State &state, const Packet &packet)
{
	auto &server = *state.server;
	const PeerGuid guid = ToPeerGuid(packet.guid);
	if (auto existing = server.clients.find(guid); existing != server.clients.end())
	{
		if (!existing->second.mismatched)
		{
			return;
		}
		Drop(world, state, guid); // back in the frame it was refused in: its event has no entity to go to any more
	}
	flecs::entity entity = world.entity();
	ClientRecord record;
	record.entity = entity.id();
	record.guid = guid;
	record.address = packet.systemAddress;
	record.rakGuid = packet.guid;
	record.lastHeardMs = GetTimeMS();
	record.shard = server.nextShard++ % OfferShards;
	const int index = state.peer->GetIndexFromSystemAddress(packet.systemAddress);
	if (index >= 0)
	{
		record.rakGuid.systemIndex = static_cast<SystemIndex>(index);
		record.address.systemIndex = static_cast<SystemIndex>(index);
	}
	server.clients.emplace(guid, std::move(record));
	// Set once the connection is indexed: observers of ConnectedClient find the entity by guid
	// (FindClient).
	entity.set<ConnectedClient>({guid, packet.systemAddress});
}

// The first tick at or after \a from when an entity with this network id is due at this interval
// (due ticks are staggered by network id).
uint32_t NextDue(uint32_t from, uint32_t netId, uint32_t interval)
{
	if (interval <= 1)
	{
		return from;
	}
	const uint32_t rest = (from + netId) % interval;
	return rest == 0 ? from : from + (interval - rest);
}

// Queues a known entity in the client's send wheel for \a due, unless it is already queued for
// an earlier tick.
void Queue(ClientRecord &client, flecs::entity_t entity, KnownEntity &known, uint32_t due)
{
	if (known.queued && !TickNewer(known.dueTick, due))
	{
		return;
	}
	known.queued = true;
	known.dueTick = due;
	client.wheel[due % ClientRecord::WheelSlots].push_back(entity);
}

// The record of a tracked entity, read without inserting (client passes run in parallel). Every
// entity a client pass looks up is tracked; an empty record stands in otherwise.
const EntityRecord &RecordOf(const ServerSide &server, flecs::entity_t entity)
{
	static const EntityRecord none;
	auto found = server.entities.find(entity);
	return found != server.entities.end() ? found->second : none;
}

void Unknow(EntityRecord &record, ClientRecord &client)
{
	auto &by = record.knownBy;
	for (std::size_t i = 0; i < by.size(); ++i)
	{
		if (by[i].client == &client)
		{
			by[i] = by.back();
			by.pop_back();
			return;
		}
	}
}

// Makes every entity unknown to \a client.
void ForgetKnown(ServerSide &server, ClientRecord &client)
{
	for (const auto &known : client.known)
	{
		auto record = server.entities.find(known.first);
		if (record != server.entities.end())
		{
			Unknow(record->second, client);
		}
	}
}

// Ownership by guid waiting for \a guid's client entity: the connection ended, it never comes.
static void DropPendingOwners(flecs::world &world, PeerGuid guid)
{
	const flecs::id_t pendingId = world.id<OwnerGuid>();
	if (!ecs_count_id(world.c_ptr(), pendingId))
	{
		return;
	}
	for (flecs::entity_t entity : CollectWith(world.c_ptr(), pendingId))
	{
		if (flecs::entity(world, entity).get<OwnerGuid>().guid == guid)
		{
			flecs::entity(world, entity).remove<OwnerGuid>();
		}
	}
}

// Ownership by guid whose connection has its client entity now becomes (OwnedBy, client).
static void ResolvePendingOwners(flecs::world &world, ServerSide &server)
{
	const flecs::id_t pendingId = world.id<OwnerGuid>();
	if (!ecs_count_id(world.c_ptr(), pendingId))
	{
		return;
	}
	for (flecs::entity_t entity : CollectWith(world.c_ptr(), pendingId))
	{
		auto client = server.clients.find(flecs::entity(world, entity).get<OwnerGuid>().guid);
		if (client != server.clients.end() && !client->second.closed && ecs_is_alive(world.c_ptr(), client->second.entity))
		{
			flecs::entity(world, entity).remove<OwnerGuid>().add<OwnedBy>(client->second.entity);
		}
	}
}

void Drop(flecs::world &world, State &state, PeerGuid guid)
{
	auto &server = *state.server;
	// Ownership waiting for the GUID's next connection, already up behind this closure, stays.
	if (state.peer->GetConnectionState(ToGuid(guid)) != IS_CONNECTED)
	{
		DropPendingOwners(world, guid);
	}
	auto found = server.clients.find(guid);
	if (found == server.clients.end())
	{
		return;
	}
	const flecs::entity_t entity = found->second.entity;
	// What the client owned goes back to the server (Flecs removes the (OwnedBy, client) pairs
	// with the client entity), unless it goes with its owner.
	for (flecs::entity_t owned : CollectWith(world.c_ptr(), ecs_pair(world.id<OwnedBy>(), entity)))
	{
		if (flecs::entity(world, owned).has<DespawnWithOwner>())
		{
			ecs_delete(world.c_ptr(), owned);
		}
	}
	if (server.grid)
	{
		server.grid->RemoveObserver(guid);
	}
	ForgetKnown(server, found->second);
	server.observerDirty.erase(entity);
	server.clients.erase(found);
	if (ecs_is_alive(world.c_ptr(), entity))
	{
		ecs_delete(world.c_ptr(), entity);
	}
}

// -------------------------------------------------------------------------------------------
// Records from clients
// -------------------------------------------------------------------------------------------

static void Reject(State &state, ClientRecord &client, RecordKind kind, flecs::entity_t type = 0, bool beforeAuthorization = false)
{
	++client.stats.rejected;
	state.Report(client.entity, client.reports, RecordRejected{kind, beforeAuthorization, type});
}

static void RefuseWrite(State &state, ClientRecord &client, flecs::entity_t entity, flecs::entity_t component, WriteRefusal reason)
{
	++client.stats.ownerWritesRefused;
	state.Report(client.entity, client.reports, OwnerWriteRefused{entity, component, reason});
}

void HandleOwnerUpdate(flecs::world &world, State &state, ClientRecord &client, BitStream &in)
{
	auto &server = *state.server;
	uint32_t sequence = 0;
	uint64_t count, fraction = 0;
	bool stamped = false;
	OriginTime stamp;
	if (!in.Read(sequence) || !in.Read(stamped) || (stamped && (!in.Read(stamp.tick) || !ReadBitsU(in, fraction, OriginFractionBits))) || !ReadVarUInt(in, count) ||
	    count > MaxListLength)
	{
		Reject(state, client, RecordKind::OwnerUpdate);
		return;
	}
	stamp.fraction = static_cast<uint8_t>(fraction);
	// The origin time, within what an honest clock can say: not after the pass that will carry
	// the values, not long before it.
	const OriginTime newest{server.tick + 1, 0};
	bool adjusted = false;
	const int64_t oldest = static_cast<int64_t>(server.config.maxOwnerLagTicks) * OriginFraction;
	if (stamped && (OriginDiff(newest, stamp) < 0 || OriginDiff(newest, stamp) > oldest))
	{
		// After the pass: no later than it. Before the window (or so far off that the wrapping
		// difference says nothing): its oldest.
		const int32_t ticksBehind = static_cast<int32_t>(newest.tick - stamp.tick);
		stamp = ticksBehind > 0 && ticksBehind < 0x40000000 ? OriginAdd(newest, -oldest) : newest;
		adjusted = true;
	}

	// The entity an owner's values are being set on keeps (gets) the update's origin time.
	struct ApplyingOwner
	{
		ServerSide &side;

		~ApplyingOwner() { side.applyingOwnerEntity = 0; }
	} applying{server};

	ReadContext context = State::MakeReadContext(world.c_ptr(), nullptr, server.tick, &server);
	BitStream payload;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t id, values;
		uint32_t epoch = 0;
		if (!ReadNetworkId(in, id) || !in.Read(epoch) || !ReadVarUInt(in, values) || values > state.rules.size())
		{
			Reject(state, client, RecordKind::OwnerUpdate);
			return;
		}
		const flecs::entity_t target = FindReplicated(server, id);
		auto record = server.entities.find(target);
		const bool authorized = target && record != server.entities.end() && record->second.owner == client.entity && record->second.epoch == epoch &&
		                        ecs_is_alive(world.c_ptr(), target);
		// An update older than one already applied (reordered or resent) is superseded, not refused.
		const bool superseded = authorized && record->second.lastOwnerSeq != 0 && !TickNewer(sequence, record->second.lastOwnerSeq);
		bool accepted = authorized && !superseded;
		// Whether the entity is still there and this client's, asked again after any game code ran.
		// The record follows (OwnedBy, client) only at the next frame, so the pair is asked too.
		const auto stillOwned = [&]
		{
			const auto current = server.entities.find(target);
			return current != server.entities.end() && current->second.owner == client.entity && current->second.epoch == epoch &&
			       ecs_is_alive(world.c_ptr(), target) && ecs_get_target(world.c_ptr(), target, world.id<OwnedBy>(), 0) == client.entity;
		};
		server.applyingOwnerEntity = accepted ? target : 0;
		// A value that does not parse ends the update; the values set before it are still dated.
		bool wrote = false, malformed = false;
		flecs::entity_t malformedType = 0;
		// Why values are refused while accepted is false: before any is applied, then once game code ran.
		WriteRefusal refusal = WriteRefusal::OwnershipLost;
		if (!authorized)
		{
			const bool exists = target && record != server.entities.end() && ecs_is_alive(world.c_ptr(), target);
			refusal = !exists ? WriteRefusal::UnknownEntity : record->second.owner != client.entity ? WriteRefusal::NotOwner
			                                                                                        : WriteRefusal::StaleAuthority;
		}
		for (uint64_t v = 0; v < values; ++v)
		{
			uint64_t ruleIndex;
			if (!ReadVarUInt(in, ruleIndex) || ruleIndex >= state.rules.size() || !ReadFramed(in, payload))
			{
				malformed = true;
				break;
			}
			const Rule &rule = state.rules[ruleIndex];
			if (!accepted || rule.options.writer != Writer::Owner)
			{
				if (!superseded)
				{
					RefuseWrite(state, client, target, rule.value.id, accepted ? WriteRefusal::NotOwnerWritten : refusal);
				}
				continue;
			}
			const flecs::entity_t entity = target;
			Scratch value(rule.value);
			if ((!rule.value.empty && !ReadValue(rule.value, value.Get(), payload, context)) || payload.GetNumberOfUnreadBits() != 0)
			{
				malformed = true;
				malformedType = rule.value.id;
				break;
			}
			if (rule.validate.accept && !rule.validate.accept(flecs::entity(world, entity), value.Get(), flecs::entity(world, client.entity)))
			{
				RefuseWrite(state, client, entity, rule.value.id, WriteRefusal::Validation);
				accepted = stillOwned();
				continue;
			}
			// The validation is the game's code too.
			if (!(accepted = stillOwned()))
			{
				RefuseWrite(state, client, entity, rule.value.id, refusal);
				continue;
			}
			SetComponent(world.c_ptr(), entity, rule.value, value.Get());
			++client.stats.ownerWrites;
			wrote = true;
			// The game's observers ran: an entity they deleted or took from its owner gets none of
			// the values that follow (they are still read, the next entity comes after them).
			accepted = stillOwned();
		}
		const bool wasAccepted = authorized && !superseded;
		server.applyingOwnerEntity = 0;
		// The game may have deleted, disowned or corrected the entity in reaction to a value: the
		// update no longer says when its values are from.
		record = wasAccepted ? server.entities.find(target) : server.entities.end();
		const bool kept = record != server.entities.end() && record->second.epoch == epoch && record->second.owner == client.entity;
		if (kept && !malformed)
		{
			record->second.lastOwnerSeq = sequence;
		}
		if (kept && wrote && !stamped)
		{
			record->second.hasOrigin = false; // an owner without a timeline yet: dated by the server
		}
		if (kept && wrote && stamped)
		{
			OriginTime origin = stamp;
			if (record->second.hasOriginFloor && OriginDiff(origin, record->second.originFloor) <= 0)
			{
				// Origin times only go forward (as far as the newest allowed).
				origin = OriginAdd(record->second.originFloor, 1);
				if (OriginDiff(origin, newest) > 0)
				{
					origin = newest;
				}
				adjusted = true;
			}
			record->second.origin = record->second.originFloor = origin;
			record->second.hasOrigin = record->second.hasOriginFloor = true;
		}
		// The values kept for ecs::Rewind go on the owner's time, where the other clients present
		// them (without an origin time, the tick they were set for).
		if (record != server.entities.end())
		{
			for (auto &samples : record->second.rewind)
			{
				if (!samples.empty() && samples.back().owner)
				{
					samples.back().owner = false;
					if (!kept || !wrote || !record->second.hasOrigin)
					{
						continue;
					}
					samples.back().time = static_cast<double>(record->second.origin.tick) + static_cast<double>(record->second.origin.fraction) / OriginFraction;
					const uint32_t now = server.tick + 1;
					while (samples.size() > 1 && TickOffset(samples[samples.size() - 2].time, now) >= TickOffset(samples.back().time, now))
					{
						samples.erase(samples.end() - 2);
					}
				}
			}
		}
		if (malformed)
		{
			Reject(state, client, RecordKind::OwnerUpdate, malformedType);
			if (adjusted)
			{
				++client.stats.originAdjusted;
			}
			return;
		}
	}
	if (adjusted)
	{
		++client.stats.originAdjusted;
	}
	client.ownerAcks.push_back(sequence);
}

void HandleInput(flecs::world &world, State &state, ClientRecord &client, BitStream &in)
{
	auto &server = *state.server;
	uint64_t index, id, count;
	uint32_t newest;
	if (!ReadVarUInt(in, index) || index >= state.inputs.size() || !ReadNetworkId(in, id) || !in.Read(newest) || !ReadVarUInt(in, count) ||
	    count > MaxInputsPerMessage)
	{
		Reject(state, client, RecordKind::Input);
		return;
	}
	// Inputs for an entity the client does not own (any more) are ignored.
	const flecs::entity_t entity = FindReplicated(server, id);
	if (!entity)
	{
		return;
	}
	auto record = server.entities.find(entity);
	if (record == server.entities.end() || record->second.owner != client.entity)
	{
		return;
	}
	const uint32_t first = server.tick + 1; // the tick the next frame simulates
	BitStream payload;
	Encoded current;
	// An input is kept encoded until its tick is simulated, once per tick it is for: one that is not
	// a value of its type is refused here, before anything is kept.
	const ValueType &type = state.inputs[index].value;
	ReadContext context = State::MakeReadContext(world.c_ptr(), nullptr, server.tick, &server);
	// Reads the entries. Without \a buffer they are only checked, each input decoded; with it they are kept.
	auto readEntries = [&](InputBuffer *buffer)
	{
		uint64_t viewLag = 0;
		for (uint64_t i = 0; i < count; ++i)
		{
			// Newest first; "same" repeats the input of the newer tick.
			bool same, sameLag;
			if (!in.Read(same) || (same && i == 0) || (!same && !ReadFramed(in, payload)))
			{
				return false;
			}
			if (!same)
			{
				current = Encoded::From(payload);
				if (!buffer)
				{
					Scratch decoded(type); // a codec reads into a default-constructed value
					if (!ReadValue(type, decoded.Get(), payload, context) || payload.GetNumberOfUnreadBits() != 0)
					{
						return false;
					}
				}
			}
			if (!in.Read(sameLag) || (sameLag && i == 0) || (!sameLag && (!ReadVarBits(in, viewLag) || viewLag > MaxOriginAge)))
			{
				return false;
			}
			if (!buffer)
			{
				continue;
			}
			const uint32_t tick = newest - static_cast<uint32_t>(i);
			if (i == 0)
			{
				buffer->viewLag = static_cast<double>(viewLag) / OriginFraction;
			}
			if (TickNewer(first, tick) || TickNewer(tick, first + server.config.maxInputLeadTicks))
			{
				continue; // too late, or implausibly early
			}
			buffer->ticks.emplace(tick, BufferedInput{current, static_cast<double>(viewLag) / OriginFraction}); // a tick already held keeps its input
		}
		return true;
	};
	// A message is rejected whole: it is read once to check it, then again to keep what it holds.
	const BitSize_t start = in.GetReadOffset();
	if (!readEntries(nullptr))
	{
		Reject(state, client, RecordKind::Input, type.id);
		return;
	}
	in.SetReadOffset(start);
	client.minInputLead = std::min(client.minInputLead, static_cast<int32_t>(newest - first));
	auto &buffer = client.inputs[{entity, static_cast<uint32_t>(index)}];
	readEntries(&buffer);
	buffer.seen = true;
}

// Whether a message \a client sent passes its limit (its ClientMessageLimit, else
// ServerConfig::messageRateLimit). Counts the message either way, and closes the connection when
// it starts a flood under FloodAction::Disconnect.
bool AdmitMessage(flecs::world &world, State &state, ClientRecord &client)
{
	const InboundRateLimit *limit = &state.server->config.messageRateLimit;
	if (ecs_is_alive(world.c_ptr(), client.entity))
	{
		if (const auto *own = flecs::entity(world, client.entity).try_get<ClientMessageLimit>())
		{
			limit = &own->limit;
		}
	}
	if (!limit->enabled())
	{
		return true;
	}
	if (!client.messageLimiter)
	{
		client.messageLimiter = std::make_unique<InboundRateLimiter>();
	}
	const InboundRateLimiter::Verdict verdict = client.messageLimiter->OnMessage(*limit, GetTimeUS());
	if (verdict == InboundRateLimiter::Verdict::Accept)
	{
		return true;
	}
	++client.stats.messagesRateLimited;
	if (verdict != InboundRateLimiter::Verdict::Flood)
	{
		return false;
	}
	++client.stats.messageFloods;
	if (limit->flood_action == FloodAction::Disconnect)
	{
		// The peer reports the close (ID_DISCONNECTION_NOTIFICATION with the reason and
		// DisconnectCause::InboundFlood), which is when the client entity goes: the game, and a
		// session layer sharing the peer, see this client leave once and for this reason.
		client.closingForMessageFlood = true;
		state.peer->CloseConnectionForFlood(client.rakGuid, limit->flood_reason);
	}
	else
	{
		state.Report(client.entity, client.reports, MessageFlood{});
	}
	return false;
}

void HandleRecord(flecs::world &world, State &state, const Packet &packet, BitStream &in, Kind kind)
{
	auto &server = *state.server;
	auto found = server.clients.find(ToPeerGuid(packet.guid));
	if (found == server.clients.end())
	{
		return;
	}
	ClientRecord &client = found->second;
	if (client.mismatched)
	{
		return;
	}
	if (client.closingForMessageFlood)
	{
		// What the client had sent before the peer stopped delivering it.
		if (kind == Kind::Message)
		{
			++client.stats.messagesRateLimited;
		}
		return;
	}
	if (kind != Kind::Hello && !client.authorized)
	{
		Reject(state, client, RecordKindOf(kind), 0, true);
		return;
	}
	client.lastHeardMs = GetTimeMS();
	switch (kind)
	{
	case Kind::Alive:
		return;
	case Kind::Hello:
	{
		uint64_t hash;
		if (!in.Read(hash) || client.authorized)
		{
			return;
		}
		const bool accepted = hash == state.hash;
		BitStream reply;
		BeginRecord(reply, Kind::HelloResult);
		reply.Write(static_cast<uint8_t>(accepted ? 1 : 0));
		reply.Write(state.hash);
		reply.Write(server.config.deltaHistoryTicks);
		SendBits(state, reply, Reliability::ReliableOrdered, server.config.updateChannel, client.rakGuid);
		if (accepted)
		{
			client.authorized = true;
			server.observerDirty.insert(client.entity);
			if (ecs_is_alive(world.c_ptr(), client.entity))
			{
				flecs::entity(world, client.entity).add<AuthorizedClient>();
			}
		}
		else
		{
			// The reply is queued before the close, so the client learns why.
			state.peer->CloseConnection(ToGuid(client.guid), true, static_cast<unsigned char>(server.config.updateChannel));
			if (state.Watches<ProtocolMismatch>())
			{
				state.events.push_back({client.entity, ProtocolMismatch{state.hash, hash}});
			}
			client.mismatched = true;
			server.mismatched.push_back(client.guid);
		}
		return;
	}
	case Kind::Ack:
	{
		uint64_t count;
		if (!ReadVarUInt(in, count) || count > MaxListLength)
		{
			Reject(state, client, RecordKind::Acknowledgement);
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			uint64_t index = 0;
			if (!ReadBitsU(in, index, 16))
			{
				Reject(state, client, RecordKind::Acknowledgement);
				return;
			}
			// Applied by the client's own pass (in parallel with the others'): in a crowd an ack
			// names a hundred entities, and 5,000 clients ack every tick.
			client.acksReceived.push_back(static_cast<uint32_t>(index));
		}
		return;
	}
	case Kind::Message:
	{
		// Before anything of the message is read: one over the limit costs nothing more.
		if (!AdmitMessage(world, state, client))
		{
			return;
		}
		uint64_t index;
		if (!ReadVarUInt(in, index) || index >= state.messages.size())
		{
			Reject(state, client, RecordKind::Message);
			return;
		}
		const MessageType &type = state.messages[index];
		ReadContext context = State::MakeReadContext(world.c_ptr(), nullptr, server.tick, &server);
		Scratch message(type.value);
		if (type.options.direction != Direction::ClientToServer || !ReadValue(type.value, message.Get(), in, context))
		{
			Reject(state, client, RecordKind::Message, type.value.id);
			return;
		}
		if (ecs_is_alive(world.c_ptr(), client.entity))
		{
			EmitMessage(world, type, message.Get(), client.entity, world.id<ConnectedClient>());
		}
		return;
	}
	case Kind::OwnerUpdate:
		HandleOwnerUpdate(world, state, client, in);
		return;
	case Kind::Input:
		HandleInput(world, state, client, in);
		return;
	default:
		Reject(state, client, RecordKind::Unknown);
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
	kept.disconnectCause = packet.disconnectCause;
	world.ensure<ReceivedPackets>().packets.push_back(std::move(kept));
	world.modified<ReceivedPackets>();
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
		{
			server.visibilityDirty.insert(entity);
		}
		record->second.spatial = tracked;
		if (!tracked)
		{
			continue;
		}
		grid.SetAlwaysVisible(entity, e.has<AlwaysRelevant>());
		withParent.push_back(entity);
	}
	// Dependencies once every changed entity is tracked.
	for (flecs::entity_t entity : withParent)
	{
		const flecs::entity_t link = ecs_get_target(w, entity, world.id<RelevantWith>(), 0);
		const flecs::entity_t parent = link && grid.Contains(link) ? link : UNASSIGNED_NETWORK_ID;
		if (grid.GetDependency(entity) != parent)
		{
			grid.SetDependency(entity, parent);
		}
	}
	server.interestDirty.clear();

	for (flecs::entity_t entity : server.observerDirty)
	{
		const ClientRecord *client = ConnectionOf(w, server, entity);
		if (!client)
		{
			continue;
		}
		const PeerGuid guid = client->guid;
		const InterestObserver *observer = ecs_is_alive(w, entity) ? flecs::entity(w, entity).try_get<InterestObserver>() : nullptr;
		if (!observer)
		{
			grid.RemoveObserver(guid);
			continue;
		}
		grid.SetObserverRadius(guid, observer->position, observer->enterRadius, observer->leaveRadius);
		if (observer->camera)
		{
			grid.SetObserverCamera(guid, *observer->camera);
		}
		else
		{
			grid.ClearObserverCamera(guid);
		}
		grid.SetObserverDimension(guid, observer->dimension);
		grid.SetObserverLimits(guid, observer->visibleLimit, 0);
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
		{
			continue;
		}
		flecs::entity_t client = ecs_is_alive(w, entity) ? ecs_get_target(w, entity, world.id<OwnedBy>(), 0) : 0;
		if (client && !ConnectionOf(w, server, client))
		{
			client = 0; // not a connected client: the server keeps it
		}
		if (client == record->second.owner)
		{
			continue;
		}
		record->second.owner = client;
		++record->second.epoch;
		record->second.correction = false;
		record->second.lastOwnerSeq = 0;
		// The new owner's clock starts its own floor; the values keep the previous owner's origin
		// time until it writes (or lose it with their owner).
		record->second.hasOriginFloor = false;
		if (!client)
		{
			record->second.hasOrigin = false;
		}
		changed.insert(entity);
	}
	server.ownerDirty.clear();
	for (flecs::entity_t entity : server.corrections)
	{
		if (server.entities.count(entity))
		{
			changed.insert(entity);
		}
	}
	server.corrections.clear();
	return changed;
}

void Delegate(flecs::world &world, ServerSide &server)
{
	if (!server.grid)
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();
	const uint32_t interval = server.config.delegationInterval ? server.config.delegationInterval : 1;
	const TimeMS now = GetTimeMS();
	// Collected first: electing changes Owner, which must not happen while iterating tables.
	std::vector<flecs::entity_t> delegated;
	ForEachMatch(w, server.delegatedQuery, [&](const ecs_iter_t &it, int32_t row)
	             { delegated.push_back(it.entities[row]); });
	if (delegated.empty())
	{
		return;
	}
	std::unordered_map<flecs::entity_t, uint32_t> load;
	for (flecs::entity_t entity : delegated)
	{
		auto owned = server.entities.find(entity);
		if (owned != server.entities.end() && owned->second.owner)
		{
			load[owned->second.owner] += flecs::entity(w, entity).get<Delegated>().policy.weight;
		}
	}
	for (flecs::entity_t entity : delegated)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end() || !record->second.spatial)
		{
			continue;
		}
		if ((static_cast<uint32_t>(entity) + server.tick) % interval != 0)
		{
			continue;
		}
		SpatialScope scope;
		if (!State::ScopeOf(*server.grid, entity, scope))
		{
			continue;
		}
		const DelegationPolicy &policy = flecs::entity(w, entity).get<Delegated>().policy;
		std::vector<DelegationCandidate> candidates;
		// Clients the server has not heard from for graceMs (their replication loop froze) are
		// passed over, the owner included: its entities go to others or back to the server
		// (FiveM force-migrates an entity whose owner went silent).
		std::vector<PeerGuid> stalled;
		PeerGuid current = UNASSIGNED_PEER_GUID;
		for (auto &[guid, client] : server.clients)
		{
			// The incumbent first: an owner no longer served is no candidate, and loses the entity.
			if (client.entity == record->second.owner)
			{
				current = guid;
			}
			if (!client.Served(server.config) || !ecs_is_alive(w, client.entity))
			{
				continue;
			}
			if (policy.graceMs && now - client.lastHeardMs > policy.graceMs)
			{
				stalled.push_back(guid);
				continue;
			}
			const auto *observer = flecs::entity(w, client.entity).try_get<InterestObserver>();
			if (!observer)
			{
				continue;
			}
			const bool sameWorld = observer->dimension == scope.dimension || observer->dimension == VIRTUAL_WORLD_GLOBAL || scope.dimension == VIRTUAL_WORLD_GLOBAL;
			if (!sameWorld)
			{
				continue;
			}
			DelegationCandidate candidate;
			candidate.guid = guid;
			candidate.position = observer->position;
			candidate.load = load[client.entity];
			if (client.entity == record->second.owner)
			{
				candidate.load -= std::min(candidate.load, policy.weight);
			}
			if (const auto *capacity = flecs::entity(w, client.entity).try_get<SimulationCapacity>())
			{
				candidate.capacity = capacity->maxWeight;
			}
			candidates.push_back(candidate);
		}
		const PeerGuid winner = ElectSimulator(policy, scope.position, current, candidates, stalled);
		if (winner == current)
		{
			continue;
		}
		flecs::entity e(w, entity);
		if (record->second.owner)
		{
			load[record->second.owner] -= std::min(load[record->second.owner], policy.weight);
		}
		if (winner == UNASSIGNED_PEER_GUID)
		{
			e.remove<OwnedBy>(flecs::Wildcard);
		}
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

uint32_t MutationMessageBudget(const State &state, ClientRecord &client)
{
	if (state.server->config.mutationMessageBytes)
	{
		return state.server->config.mutationMessageBytes;
	}
	// The MTU changes rarely (path MTU discovery); RakPeer finds it by a search over every
	// connection, so it is asked every 256 passes per client, staggered.
	const uint32_t tick = state.server->tick;
	if (!client.mutationMessageBytes || !TickNewer(client.mtuCheckedTick, tick))
	{
		const int budget = state.peer->GetMTUSize(client.address) - MutationHeadroomBytes;
		client.mutationMessageBytes = budget > static_cast<int>(MinMutationMessageBytes) ? static_cast<uint32_t>(budget) : MinMutationMessageBytes;
		client.mtuCheckedTick = tick + 256 + static_cast<uint32_t>(client.entity & 0xff); // the next check
	}
	return client.mutationMessageBytes;
}

// The adaptive tier scale (ServerConfig::adaptiveTierScaleMax): additive increase, multiplicative
// decrease on the share of the tiers' full update rate a client gets.
constexpr uint32_t AdaptiveSampleTicks = 16;
constexpr float AdaptiveIncrease = 1.0f / 16; // of the full rate, per calm sample
constexpr float AdaptiveDecrease = 0.25f; // of the share of messages dropped
constexpr float AdaptiveBacklogDecrease = 0.3f; // on a backlog over adaptiveTierQueueBytes (CUBIC's 0.7)
constexpr uint32_t AdaptiveCalmSamples = 64; // calm samples after which a client is not congested
constexpr uint32_t MostMutationStride = 3;

// Back to an uncongested client no sample was taken of: what the transport drops while the scale is
// off, or there are no tiers to scale, is not held against the link when it starts again.
void ResetAdaptiveTierRate(ClientRecord &client)
{
	client.adaptiveRate = 1;
	client.adaptiveCalm = UINT32_MAX;
	client.adaptiveCheckTick = 0;
	client.adaptiveSampled = false;
}

// The share of its tiers' full update rate a client gets, sampled every 16 passes (staggered:
// RakPeer looks the connection up by a search). Mutations live about two passes in the send queue,
// so on a link that cannot carry them they expire long before a backlog grows. The rate drops by a
// part of the share of them that expired (as WebRTC's loss-based congestion control, GCC, does), not
// by a fixed factor, which would leave the link idle, and climbs by a small step each calm sample.
// The two balance where some of them still expire, on purpose: a message dropped unsent costs the
// link nothing, an idle link costs updates.
float AdaptiveTierRate(const State &state, ClientRecord &client)
{
	const ServerConfig &config = state.server->config;
	if (config.adaptiveTierScaleMax <= 1)
	{
		ResetAdaptiveTierRate(client);
		return client.adaptiveRate;
	}
	const float least = 1.0f / static_cast<float>(config.adaptiveTierScaleMax);
	// A maximum lowered by a configuration change applies at once.
	client.adaptiveRate = std::max(client.adaptiveRate, least);
	const uint32_t tick = state.server->tick;
	if (client.adaptiveCheckTick && TickNewer(client.adaptiveCheckTick, tick))
	{
		return client.adaptiveRate;
	}
	const uint32_t stagger = client.adaptiveCheckTick ? 0 : static_cast<uint32_t>(client.entity & 0xf);
	client.adaptiveCheckTick = tick + AdaptiveSampleTicks + stagger;
	if (!client.adaptiveCheckTick)
	{
		client.adaptiveCheckTick = 1;
	}
	// A sample that is not calm breaks the row of calm ones.
	auto notCalm = [&]
	{
		if (client.adaptiveCalm != UINT32_MAX)
		{
			client.adaptiveCalm = 0;
		}
	};
	RakNetStatistics statistics;
	if (!state.peer->GetStatistics(client.address, &statistics))
	{
		notCalm();
		return client.adaptiveRate;
	}
	double queued = 0;
	for (double bytes : statistics.bytesInSendBuffer)
	{
		queued += bytes;
	}
	// The first sample only sets what the next counts from: what expired before the scale was turned
	// on says nothing of the link now. The queue does.
	if (!std::exchange(client.adaptiveSampled, true))
	{
		client.adaptiveExpired = statistics.expiredUnreliableMessages;
		client.adaptiveSent = client.stats.mutationMessages;
	}
	const uint64_t expired = statistics.expiredUnreliableMessages - std::min(client.adaptiveExpired, statistics.expiredUnreliableMessages);
	const uint64_t sent = client.stats.mutationMessages - client.adaptiveSent;
	client.adaptiveExpired = statistics.expiredUnreliableMessages;
	client.adaptiveSent = client.stats.mutationMessages;
	float decrease = 0;
	if (expired)
	{
		decrease = AdaptiveDecrease * static_cast<float>(expired) / static_cast<float>(std::max(sent, expired));
	}
	if (queued > config.adaptiveTierQueueBytes)
	{
		decrease = std::max(decrease, AdaptiveBacklogDecrease);
	}
	if (decrease > 0)
	{
		client.adaptiveRate = std::max(client.adaptiveRate * (1 - decrease), least);
		client.adaptiveCalm = 0;
	}
	else if (queued * 4 <= config.adaptiveTierQueueBytes)
	{
		client.adaptiveRate = std::min(client.adaptiveRate + AdaptiveIncrease, 1.0f);
		if (client.adaptiveCalm != UINT32_MAX && ++client.adaptiveCalm >= AdaptiveCalmSamples)
		{
			client.adaptiveCalm = UINT32_MAX;
		}
	}
	else
	{
		notCalm();
	}
	return client.adaptiveRate;
}

// Passes per mutation message for a client: as many as the nearest tier's interval while its
// connection is congested, so that one datagram carries what would go in several, each with its own
// headers; those bytes carry updates instead. An entity goes at most stride - 1 passes after its
// due tick, with its value then, and as often as before; one that goes every pass still does.
uint32_t MutationStride(const ServerConfig &config, const ClientRecord &client)
{
	if (client.adaptiveCalm == UINT32_MAX)
	{
		return 1;
	}
	return std::min(std::max<uint32_t>(config.rankTiers.front().everyTicks, 1), MostMutationStride);
}

// The factors on the nearest tier's interval and on the others' that bring a view of \a ranked
// entities to \a rate of its tiers' full update rate: the farther tiers are stretched first, up to
// \a most, and the nearest only once they are (all of it, when it holds the whole view).
void TierStretch(const std::vector<RankTier> &tiers, std::size_t ranked, float rate, float most, float &nearest, float &farther)
{
	nearest = farther = 1;
	if (rate >= 1)
	{
		return;
	}
	float nearLoad = 0, farLoad = 0; // updates a pass
	for (std::size_t i = 0; i < tiers.size() && ranked; ++i)
	{
		const std::size_t held = tiers[i].count ? std::min<std::size_t>(tiers[i].count, ranked) : ranked;
		(i == 0 ? nearLoad : farLoad) += static_cast<float>(held) / static_cast<float>(std::max<uint32_t>(tiers[i].everyTicks, 1));
		ranked -= held;
	}
	const float target = rate * (nearLoad + farLoad);
	if (target > nearLoad + farLoad / most)
	{
		farther = std::max(farLoad / (target - nearLoad), 1.0f);
	}
	else
	{
		farther = most;
		const float left = target - farLoad / most;
		nearest = left * most > nearLoad ? std::max(nearLoad / left, 1.0f) : most;
	}
}

// The current quantized value of a rule (recorded at the start of the pass).
const Lanes &Current(const State &state, const EntityRecord &record, uint32_t rule)
{
	const auto &history = record.history[rule];
	return history.empty() ? state.rules[rule].value.defaults : history.back().second;
}

const Lanes *LanesAtOrBefore(const EntityRecord &record, uint32_t rule, uint32_t tick)
{
	const auto &history = record.history[rule];
	for (auto it = history.rbegin(); it != history.rend(); ++it)
	{
		if (static_cast<int32_t>(it->first - tick) <= 0)
		{
			return &it->second;
		}
	}
	return nullptr;
}

// The age of an entity's origin time at \a tick, in origin units (-1: it has none).
int64_t OriginAge(const EntityRecord &record, uint32_t tick)
{
	if (!record.hasOrigin)
	{
		return -1;
	}
	return std::max<int64_t>(0, OriginDiff(OriginTime{tick, 0}, record.origin));
}

// Values in full (against the type's defaults): spawns, insertions, corrections. \a originAge:
// the age of the entity's origin time at the message's tick (-1: none), said when the values
// include owner-written ones.
void WriteInserted(BitStream &out, const State &state, const EntityRecord &record, uint64_t mask, int64_t originAge, ComponentBytes *traffic = nullptr)
{
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	WriteRuleSet(out, mask, ruleCount);
	if (mask & state.server->ownerWriterMask)
	{
		WriteOriginAge(out, originAge);
	}
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if ((mask & (uint64_t(1) << i)) && !state.rules[i].value.empty)
		{
			const BitSize_t before = out.GetNumberOfBitsUsed();
			WriteDelta(state.rules[i].value, Current(state, record, i), state.rules[i].value.defaults, out);
			if (traffic)
			{
				++traffic[i].insertions;
				traffic[i].insertionBits += out.GetNumberOfBitsUsed() - before;
			}
		}
	}
}

// The values of a mutation entry, each against its baseline (\a base, extrapolated from \a prev
// for Extrapolate rules; 0: none). Its id, rule set and baselines are framed per message (they are
// what differs between clients that share these bytes).
void WriteMutationBody(FastBitWriter &out, const State &state, const EntityRecord &record, uint64_t mask, uint32_t tick, uint32_t base, uint32_t prev, uint32_t *ruleBits = nullptr)
{
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if (!(mask & (uint64_t(1) << i)) || state.rules[i].value.empty)
		{
			continue;
		}
		const ValueType &type = state.rules[i].value;
		const uint64_t before = out.Bits();
		const Lanes *baseline = base ? LanesAtOrBefore(record, i, base) : nullptr;
		const Lanes *older = baseline && prev && state.rules[i].extrapolate ? LanesAtOrBefore(record, i, prev) : nullptr;
		if (!baseline)
		{
			WriteDelta(type, Current(state, record, i), type.defaults, out);
		}
		else if (older)
		{
			WriteDelta(type, Current(state, record, i), Extrapolated(type, *older, prev, *baseline, base, tick), out);
		}
		else
		{
			WriteDelta(type, Current(state, record, i), *baseline, out);
		}
		if (ruleBits)
		{
			ruleBits[i] = static_cast<uint32_t>(out.Bits() - before);
		}
	}
}

// The baselines a client's mutation of \a mask can use: its acknowledged tick (and the one
// before, for extrapolated rules) when the client still holds its values, past the entity's floor,
// and recorded for every rule of the mask; 0 for none. An acknowledged tick older than the delta
// window serves values that are not numbers only, where a delta saves more than the tick costs.
void PickBaselines(const State &state, const EntityRecord &record, const KnownEntity &known, uint64_t mask, uint32_t tick, uint32_t &base, uint32_t &prev)
{
	base = prev = 0;
	const uint32_t window = state.server->config.deltaHistoryTicks;
	auto heldSinceIdle = [&](uint32_t candidate)
	{
		if (candidate != known.ackedTick)
		{
			return false;
		}
		const bool idle = !TickNewer(known.sentTick, candidate);
		if (!idle && (candidate != known.burstBase || tick - known.burstStart > window))
		{
			return false;
		}
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if ((mask & (uint64_t(1) << i)) && !state.rules[i].value.pure)
			{
				return true;
			}
		}
		return false;
	};
	auto usable = [&](uint32_t candidate)
	{
		if (!candidate || !window || !TickNewer(tick, candidate) || (tick - candidate > window && !heldSinceIdle(candidate)))
		{
			return false;
		}
		if (known.baseFloor && TickNewer(known.baseFloor, candidate))
		{
			return false;
		}
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if ((mask & (uint64_t(1) << i)) && !state.rules[i].value.empty && !LanesAtOrBefore(record, i, candidate))
			{
				return false;
			}
		}
		return true;
	};
	if (!usable(known.ackedTick))
	{
		return;
	}
	base = known.ackedTick;
	bool extrapolates = false;
	for (uint32_t i = 0; i < state.rules.size(); ++i)
	{
		extrapolates = extrapolates || ((mask & (uint64_t(1) << i)) && state.rules[i].extrapolate);
	}
	if (extrapolates && TickNewer(base, known.prevAckedTick) && usable(known.prevAckedTick))
	{
		prev = known.prevAckedTick;
	}
}

// A mutation body, encoded once per pass for each (entity, mask, baselines) and shared by every
// client that acknowledged the same ticks (kept on the entity's record: no lookup). One that cannot
// be shared is added to privateBodies.
const EntityRecord::EncodedBody &SharedMutationBody(State &state, EntityRecord &record, uint64_t mask, uint32_t tick, uint32_t base, uint32_t prev, PrivateBodies &privateBodies)
{
	const bool countBits = state.server->config.componentStats;
	auto encode = [&](EntityRecord::EncodedBody &out) -> const EntityRecord::EncodedBody &
	{
		thread_local FastBitWriter bits;
		bits.Clear();
		if (countBits)
		{
			out.ruleBits.assign(state.rules.size(), 0);
		}
		WriteMutationBody(bits, state, record, mask, tick, base, prev, countBits ? out.ruleBits.data() : nullptr);
		bits.Into(out.bits);
		return out;
	};
	if (!state.server->shareEncodings)
	{
		return encode(privateBodies.Next());
	}
	auto &cache = *record.encoded;
	auto find = [&](uint64_t published) -> const EntityRecord::EncodedBody *
	{
		if ((published >> 8) != tick)
		{
			return nullptr;
		}
		const unsigned count = static_cast<unsigned>(published & 0xff);
		for (unsigned i = 0; i < count; ++i)
		{
			const auto &body = cache.slots[i];
			if (body.mask == mask && body.base == base && body.prev == prev)
			{
				return &body;
			}
		}
		return nullptr;
	};
	// Slots are only ever added during a pass: once all are taken, a miss stays one.
	auto full = [&](uint64_t published)
	{
		return (published >> 8) == tick && (published & 0xff) >= EntityRecord::EncodeCache::Slots;
	};
	uint64_t published = cache.published.load(std::memory_order_acquire);
	if (const auto *hit = find(published))
	{
		return *hit;
	}
	if (!full(published))
	{
		std::lock_guard<std::mutex> guard(cache.lock);
		published = cache.published.load(std::memory_order_acquire);
		if (const auto *hit = find(published))
		{
			return *hit;
		}
		if (!full(published))
		{
			const unsigned count = (published >> 8) == tick ? static_cast<unsigned>(published & 0xff) : 0;
			auto &slot = cache.slots[count];
			slot.mask = mask;
			slot.base = base;
			slot.prev = prev;
			encode(slot);
			cache.published.store((static_cast<uint64_t>(tick) << 8) | (count + 1), std::memory_order_release);
			return slot;
		}
	}
	// More distinct baselines this pass than slots: this client's own, encoded outside the lock.
	return encode(privateBodies.Next());
}

// The sizes of the bit codes (WriteVarBits, FastBitWriter::Gap, WriteRuleSet), to fill a message
// without writing it twice.
uint64_t TieredBits(uint64_t value, std::initializer_list<unsigned> widths)
{
	uint64_t prefix = 0;
	const unsigned *last = widths.end() - 1;
	for (const unsigned *width = widths.begin(); width != widths.end(); ++width, ++prefix)
	{
		if (width == last || value < (uint64_t(1) << *width))
		{
			return prefix + (width == last ? 0 : 1) + *width;
		}
	}
	return 0;
}

uint64_t VarBitsSize(uint64_t value)
{
	return TieredBits(value, {4, 8, 16, 32, 64});
}

uint64_t GapBits(uint64_t gap)
{
	return TieredBits(gap, {3, 6, 10, 32});
}

uint64_t RuleSetBits(uint64_t mask, uint32_t ruleCount)
{
	const uint64_t listBits = BitsFor(ruleCount) + PopCount(mask) * BitsFor(ruleCount > 0 ? ruleCount - 1 : 0);
	return 1 + (ruleCount <= listBits ? ruleCount : listBits);
}

// Sends a record, entropy-coded when the server compresses messages and that is smaller.
// \return the bytes sent.
// \a lifetimeMs: how long it may wait in the peer's send queue before it is dropped unsent (0: as
// long as it takes).
uint64_t SendRecord(State &state, const BitStream &record, Reliability reliability, char channel, const RakNetGUID &to, TimeMS lifetimeMs = 0)
{
	const BitStream *sent = &record;
	BitStream compressed;
	if (state.server->config.compressMessages && record.GetNumberOfBitsUsed() > 16)
	{
		BeginRecord(compressed, static_cast<Kind>(record.GetData()[1] | CompressedKind));
		CompressBits(record.GetData() + 2, record.GetNumberOfBitsUsed() - 16, compressed);
		if (compressed.GetNumberOfBytesUsed() < record.GetNumberOfBytesUsed())
		{
			sent = &compressed;
		}
	}
	if (lifetimeMs == 0)
	{
		SendBits(state, *sent, reliability, channel, to);
	}
	else if (!state.stopRequested)
	{
		DatagramSendOptions options;
		options.priority = Priority::High;
		options.reliability = reliability;
		options.orderingChannel = channel;
		options.lifetimeMs = lifetimeMs;
		options.splitIfTooLarge = true; // as Send() would
		state.peer->SendDatagram(reinterpret_cast<const char *>(sent->GetData()), static_cast<int>(sent->GetNumberOfBytesUsed()), options, to);
	}
	return sent->GetNumberOfBytesUsed();
}

// The token ids of \a mask's current values the client has no definition of yet (marked known:
// the definitions go reliably, before anything that uses them).
void CollectTokens(const State &state, const EntityRecord &record, uint64_t mask, ClientRecord &client, std::vector<uint32_t> &missing)
{
	for (uint32_t i = 0; i < state.rules.size(); ++i)
	{
		if (!(mask & (uint64_t(1) << i)) || state.rules[i].value.tokenLanes.empty())
		{
			continue;
		}
		const Lanes &lanes = Current(state, record, i);
		for (uint32_t lane : state.rules[i].value.tokenLanes)
		{
			const uint64_t id = lane < lanes.v.size() ? lanes.v[lane] : 0;
			if (id == 0 || id >= MaxTokens)
			{
				continue;
			}
			if (client.tokensKnown.size() <= id)
			{
				client.tokensKnown.resize(static_cast<std::size_t>(id) + 1);
			}
			if (client.tokensKnown[static_cast<std::size_t>(id)])
			{
				continue;
			}
			client.tokensKnown[static_cast<std::size_t>(id)] = true;
			missing.push_back(static_cast<uint32_t>(id));
		}
	}
}

// Sends token definitions on the update channel. Mutations of this pass then require this tick's
// update (the definitions arrive first, like an update).
void SendTokens(State &state, ClientRecord &client, const std::vector<uint32_t> &ids, uint32_t tick)
{
	if (ids.empty())
	{
		return;
	}
	BitStream record;
	BeginRecord(record, Kind::Tokens);
	record.Write(tick);
	WriteVarBits(record, ids.size());
	for (uint32_t id : ids)
	{
		const std::string *text = state.server->tokens.Find(id);
		WriteVarBits(record, id);
		WriteVarUInt(record, text ? text->size() : 0);
		if (text && !text->empty())
		{
			record.Write(text->data(), static_cast<unsigned int>(text->size()));
		}
	}
	client.stats.updateBytes += SendRecord(state, record, Reliability::ReliableOrdered, state.server->config.updateChannel, client.rakGuid);
	client.lastUpdateTick = tick;
}

// The point an observer sees \a p from: its position or its camera, whichever is nearer.
SpatialPoint FocusFor(const InterestObserver &observer, SpatialPoint p);

float DistanceSquared(SpatialPoint a, SpatialPoint b)
{
	const float dx = a.x - b.x, dy = a.y - b.y;
	return dx * dx + dy * dy;
}

SpatialPoint FocusFor(const InterestObserver &observer, SpatialPoint p)
{
	if (observer.camera && DistanceSquared(p, *observer.camera) < DistanceSquared(p, observer.position))
	{
		return *observer.camera;
	}
	return observer.position;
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
	{
		if (!a.count(entity))
		{
			out.push_back(entity);
		}
	}
	std::sort(out.begin(), out.end());
	return out;
}

// Writes ids sorted ascending as gaps (the first from 0).
struct GapWriter
{
	uint32_t previous = 0;

	void Write(BitStream &out, uint32_t id)
	{
		WriteGap(out, id - previous - 1);
		previous = id;
	}
};

// The acknowledgements received since the last pass: each acknowledged entity's baseline moves.
void ApplyAcks(ClientRecord &client)
{
	for (uint32_t index : client.acksReceived)
	{
		auto pending = client.pending.find(index);
		if (pending == client.pending.end())
		{
			continue;
		}
		for (flecs::entity_t entity : pending->second.entities)
		{
			auto known = client.known.find(entity);
			if (known != client.known.end() && TickNewer(pending->second.tick, known->second.ackedTick))
			{
				known->second.prevAckedTick = known->second.ackedTick;
				known->second.ackedTick = pending->second.tick;
			}
		}
		client.pending.erase(pending);
		++client.stats.acks;
	}
	client.acksReceived.clear();
}

void ServeClient(flecs::world &world, State &state, ClientRecord &client, const PassContext &pass)
{
	auto &server = *state.server;
	flecs::world_t *w = world.c_ptr();
	const uint32_t tick = server.tick;
	flecs::entity clientEntity(w, client.entity);
	const bool clientAlive = ecs_is_alive(w, client.entity);
	const flecs::id_t visibleTo = ecs_pair(world.id<VisibleTo>(), client.entity);
	const flecs::id_t hiddenFrom = ecs_pair(world.id<HiddenFrom>(), client.entity);
	const InterestObserver *observer = clientAlive ? clientEntity.try_get<InterestObserver>() : nullptr;
	const ClientBudget *budget = clientAlive ? clientEntity.try_get<ClientBudget>() : nullptr;
	const uint32_t spawnBudget = budget && budget->spawnsPerPass ? budget->spawnsPerPass : server.config.spawnsPerPass;
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());

	// Spatial entities this client's observer sees, diffed against the last pass: what entered or
	// left the view is rechecked.
	std::vector<flecs::entity_t> recheck;
	if (server.grid)
	{
		std::vector<NetworkID> fetched;
		const std::vector<NetworkID> *visibleIds = &fetched;
		if (observer)
		{
			// The executor already rebuilt the visible sets in parallel this pass: read them
			// (GetVisible would count another call and could rebuild again).
			if (server.config.executor)
			{
				const std::vector<NetworkID> *refreshed = State::VisibleOf(*server.grid, client.guid);
				visibleIds = refreshed ? refreshed : &fetched;
			}
			else
			{
				server.grid->GetVisible(client.guid, fetched);
			}
		}
		// A visible set that did not change since the last pass (observers rebuild only every few
		// passes) needs no diff and no new tiers: a fingerprint of its ids tells. A sum of mixed ids,
		// not a hash in order: the grid lists the set by distance under a visible limit, an order
		// that changes whenever anything in view moves, and ranking again on every such pass left
		// rankIntervalTicks and rankMoveDistance nothing to decide.
		uint64_t fingerprint = visibleIds->size();
		for (NetworkID id : *visibleIds)
		{
			uint64_t mixed = id + 0x9e3779b97f4a7c15ull; // splitmix64's finalizer
			mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ull;
			mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebull;
			fingerprint += mixed ^ (mixed >> 31);
		}
		const bool viewChanged = fingerprint != client.viewFingerprint || client.fullScan;
		if (viewChanged)
		{
			client.viewFingerprint = fingerprint;
			// Sorted, then merged with the last view: what is in only one of them is rechecked.
			thread_local std::vector<flecs::entity_t> nowInView;
			nowInView.assign(visibleIds->begin(), visibleIds->end());
			std::sort(nowInView.begin(), nowInView.end());
			if (!client.fullScan)
			{
				std::set_symmetric_difference(nowInView.begin(), nowInView.end(), client.inView.begin(), client.inView.end(), std::back_inserter(recheck));
			}
			client.inView.swap(nowInView);
		}
		// Proximity tiers: the view is ranked by a score (the distance, stretched behind a facing
		// observer and divided by ReplicationPriority; the client's own entities first) and each
		// known entity takes its tier's interval, times the client's tier scale. Again whenever the
		// view changes, entities were spawned since (an entity entering the view is known only once
		// spawned), the observer turned (Unreal Iris's field-of-view prioritizer, an owner boost) or
		// walked rankMoveDistance, the tier scale changed, and every rankIntervalTicks passes.
		// The periodic ranking is what follows the ranked entities' own movement: tracking each
		// entity's distance between rankings would cost a pass over the view every pass anyway, and
		// a ranking is one pass over the view plus an nth_element per tier (O(view)), cheap next to
		// encoding. Its phase differs per client so that a crowd of clients spreads its rankings
		// over the interval instead of ranking on the same pass.
		client.stats.tierScale = 1; // without tiers or an observer
		client.mutationStride = 1;
		if (!server.config.rankTiers.empty() && observer)
		{
			SpatialPoint facing{};
			const float facingLength = std::sqrt(observer->facing.x * observer->facing.x + observer->facing.y * observer->facing.y);
			const bool faces = server.config.rankFacing > 0 && facingLength > 0;
			if (faces)
			{
				facing = {observer->facing.x / facingLength, observer->facing.y / facingLength};
			}
			const bool turned = faces && facing.x * client.tierFacing.x + facing.y * client.tierFacing.y < 0.966f; // 15 degrees
			const SpatialPoint camera = observer->camera ? *observer->camera : observer->position;
			auto movedFrom = [&](const SpatialPoint &from, const SpatialPoint &to)
			{
				const float dx = to.x - from.x, dy = to.y - from.y;
				return dx * dx + dy * dy > server.config.rankMoveDistance * server.config.rankMoveDistance;
			};
			const bool walked = server.config.rankMoveDistance > 0 && (movedFrom(client.tierFocus, observer->position) || movedFrom(client.tierCamera, camera));
			const uint32_t every = server.config.rankIntervalTicks;
			const bool due = every && (tick + static_cast<uint32_t>(client.entity) * 2'654'435'761u) % every == 0;
			const uint32_t scale = std::min<uint32_t>(std::max<uint32_t>(budget ? budget->tierScale : 0, 1), 255);
			const float rate = AdaptiveTierRate(state, client);
			client.stats.tierScale = static_cast<float>(scale) / rate;
			client.mutationStride = MutationStride(server.config, client);
			if (viewChanged || client.tiersStale || turned || walked || due || scale != client.tierScale || rate != client.tierRate || server.config.adaptiveTierScaleMax != client.tierMost)
			{
				client.tiersStale = false;
				client.tierFacing = facing;
				client.tierFocus = observer->position;
				client.tierCamera = camera;
				client.tierScale = scale;
				client.tierRate = rate;
				client.tierMost = server.config.adaptiveTierScaleMax;
				client.tiered = true;
				++client.stats.tierRanks;
				thread_local std::vector<std::pair<float, flecs::entity_t>> ranked;
				ranked.clear();
				ranked.reserve(visibleIds->size());
				const flecs::id_t spatialId = world.id<Spatial>(), priorityId = world.id<ReplicationPriority>();
				for (NetworkID id : *visibleIds)
				{
					const flecs::entity_t entity = static_cast<flecs::entity_t>(id);
					float score = 0;
					if (RecordOf(server, entity).owner == client.entity)
					{
						score = -1;
					}
					else if (const auto *spatial = static_cast<const Spatial *>(ecs_get_id(w, entity, spatialId)))
					{
						const SpatialPoint focus = FocusFor(*observer, spatial->position);
						const float dx = spatial->position.x - focus.x, dy = spatial->position.y - focus.y;
						const float distance = std::sqrt(dx * dx + dy * dy);
						score = distance;
						if (faces && distance > 0)
						{
							score *= 1 + server.config.rankFacing * (1 - (dx * facing.x + dy * facing.y) / distance) / 2;
						}
						if (server.anyPriority)
						{
							if (const auto *priority = static_cast<const ReplicationPriority *>(ecs_get_id(w, entity, priorityId)))
							{
								score /= std::max(priority->value, 0.01f);
							}
						}
					}
					ranked.push_back({score, entity});
				}
				float nearest, farther;
				TierStretch(server.config.rankTiers, ranked.size(), rate, static_cast<float>(server.config.adaptiveTierScaleMax), nearest, farther);
				auto begin = ranked.begin();
				for (const RankTier &tier : server.config.rankTiers)
				{
					const auto end = tier.count && static_cast<std::size_t>(ranked.end() - begin) > tier.count ? begin + tier.count : ranked.end();
					if (end != ranked.end())
					{
						std::nth_element(begin, end, ranked.end());
					}
					const float stretch = static_cast<float>(scale) * (begin == ranked.begin() ? nearest : farther);
					const uint8_t interval = static_cast<uint8_t>(std::min(std::round(static_cast<float>(std::max<uint32_t>(tier.everyTicks, 1)) * stretch), 255.0f));
					for (auto it = begin; it != end; ++it)
					{
						auto known = client.known.find(it->second);
						if (known != client.known.end() && known->second.tierInterval != interval)
						{
							known->second.tierInterval = interval;
							// Moved to a faster tier: due sooner.
							if (known->second.queued)
							{
								Queue(client, known->first, known->second, NextDue(tick, known->second.netId, interval));
							}
						}
					}
					begin = end;
					if (begin == ranked.end())
					{
						break;
					}
				}
			}
		}
		else if (client.tiered)
		{
			// Tiers cleared or the observer gone: every known entity goes every tick again, and
			// the tiers are ranked afresh if they come back.
			client.tiered = false;
			client.tiersStale = true;
			client.tierScale = 1;
			client.tierRate = 1;
			ResetAdaptiveTierRate(client);
			for (auto &[entity, known] : client.known)
			{
				if (known.tierInterval != 1)
				{
					known.tierInterval = 1;
					if (known.queued)
					{
						Queue(client, entity, known, NextDue(tick, known.netId, 1));
					}
				}
			}
		}
	}
	// A child is visible with its parent (lightyear's ReplicateLike): up the hierarchy, an entity
	// the client owns is visible and one hidden from it is not; the root decides the rest.
	// Not admitted yet (ServerConfig::requireAdmission): nothing is.
	const bool served = client.Served(server.config);
	// Hidden from the client by the entity itself: (HiddenFrom, client), or a ViewerFilter that does
	// not admit it.
	const flecs::id_t viewerFilter = world.id<ViewerFilter>();
	const bool anyFilter = ecs_count_id(w, viewerFilter) > 0;
	auto hidden = [&](flecs::entity_t entity)
	{
		if (clientAlive && ecs_has_id(w, entity, hiddenFrom))
		{
			return true;
		}
		if (!anyFilter)
		{
			return false;
		}
		const auto *filter = static_cast<const ViewerFilter *>(ecs_get_id(w, entity, viewerFilter));
		return filter && !filter->Admits(client.guid);
	};
	// Hidden from the client by the entity's own rule or an ancestor's (its owner sees it).
	auto hiddenInLine = [&](flecs::entity_t entity, const EntityRecord &record)
	{
		const EntityRecord *at = &record;
		for (uint32_t depth = 0;; ++depth)
		{
			if (at->owner == client.entity)
			{
				return false;
			}
			if (hidden(entity))
			{
				return true;
			}
			if (!at->parent || depth == MaxHierarchyDepth)
			{
				return false;
			}
			auto parent = server.entities.find(at->parent);
			if (parent == server.entities.end())
			{
				return false;
			}
			entity = at->parent;
			at = &parent->second;
		}
	};
	auto visible = [&](flecs::entity_t entity, const EntityRecord &record)
	{
		if (!served)
		{
			return false;
		}
		const EntityRecord *at = &record;
		for (uint32_t depth = 0;; ++depth)
		{
			if (at->owner == client.entity)
			{
				return true;
			}
			if (hidden(entity))
			{
				return false;
			}
			if (!at->parent || depth == MaxHierarchyDepth)
			{
				break;
			}
			auto parent = server.entities.find(at->parent);
			if (parent == server.entities.end())
			{
				break;
			}
			entity = at->parent;
			at = &parent->second;
		}
		if (clientAlive && ecs_has_id(w, entity, visibleTo))
		{
			return true;
		}
		if (at->spatial && server.grid)
		{
			return std::binary_search(client.inView.begin(), client.inView.end(), entity);
		}
		return server.config.visibility == VisibilityPolicy::All;
	};
	// The parent a client is told about: the network id of the entity's replicated parent.
	auto parentOf = [&](const EntityRecord &record, bool &has, uint32_t &netId)
	{
		auto parent = record.parent ? server.entities.find(record.parent) : server.entities.end();
		has = parent != server.entities.end();
		netId = has ? parent->second.netId : 0;
	};
	// The components of an entity this client gets: all of them when it owns the entity; otherwise
	// none of the owner's alone, and of the VisibleAmong ones those whose relationship gives the
	// entity and the client's entity a target in common.
	auto effectiveMask = [&](flecs::entity_t entity, const EntityRecord &record)
	{
		if (record.owner == client.entity)
		{
			return record.mask;
		}
		uint64_t mask = record.mask & ~server.ownerOnlyMask;
		if (!(mask & server.amongMask))
		{
			return mask;
		}
		for (uint32_t i = 0; i < ruleCount; ++i)
		{
			const uint64_t bit = uint64_t(1) << i;
			if (!(mask & server.amongMask & bit))
			{
				continue;
			}
			const flecs::entity_t relationship = state.rules[i].among;
			bool shared = false;
			if (clientAlive)
			{
				for (int32_t t = 0; !shared; ++t)
				{
					const flecs::entity_t target = ecs_get_target(w, entity, relationship, t);
					if (!target)
					{
						break;
					}
					shared = ecs_has_id(w, client.entity, ecs_pair(relationship, target));
				}
			}
			if (!shared)
			{
				mask &= ~bit;
			}
		}
		return mask;
	};

	// --- Update: despawns, spawns, insertions, removals and authority (reliable, ordered) ---
	std::vector<uint32_t> despawnIds;
	auto forget = [&](flecs::entity_t entity, uint32_t netId)
	{
		client.pendingSpawns.erase(entity);
		client.snapshotPending.erase(entity);
		const auto known = client.known.find(entity);
		if (known == client.known.end())
		{
			return;
		}
		if (state.Watches<LeftView>() && !known->second.paused) // it left when it was paused
		{
			client.viewChanges.emplace_back(entity, false);
		}
		client.known.erase(known);
		client.knownRemoved.push_back(entity);
		despawnIds.push_back(netId);
	};
	for (const auto &[entity, netId] : server.despawned)
	{
		if (auto at = std::lower_bound(client.inView.begin(), client.inView.end(), entity); at != client.inView.end() && *at == entity)
		{
			client.inView.erase(at);
		}
		forget(entity, netId);
	}
	// A full scan already includes every replicated descendant and every live view change.
	// Only incremental passes need to expand the changed roots.
	if (!client.fullScan)
	{
		recheck.insert(recheck.end(), pass.visibility.begin(), pass.visibility.end());
		if (!server.children.empty())
		{
			for (std::size_t i = 0; i < recheck.size(); ++i)
			{
				if (auto children = server.children.find(recheck[i]); children != server.children.end())
				{
					for (flecs::entity_t child : children->second)
					{
						recheck.push_back(child);
					}
				}
			}
		}
	}
	const auto &toCheck = client.fullScan ? *pass.all : recheck;
	client.fullScan = false;
	const flecs::id_t retain = world.id<RetainOnClients>();
	std::vector<flecs::entity_t> resumed; // back in view this pass
	for (flecs::entity_t entity : toCheck)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end())
		{
			continue; // despawned above
		}
		auto known = client.known.find(entity);
		if (!visible(entity, record->second))
		{
			// Retained: kept on the client, paused (HiddenFrom or a ViewerFilter on it or an ancestor
			// still despawns).
			if (served && known != client.known.end() && ecs_has_id(w, entity, retain) && !hiddenInLine(entity, record->second))
			{
				if (state.Watches<LeftView>() && !known->second.paused)
				{
					client.viewChanges.emplace_back(entity, false);
				}
				known->second.paused = true;
			}
			else
			{
				forget(entity, record->second.netId);
			}
		}
		else if (known == client.known.end())
		{
			client.pendingSpawns.insert(entity);
		}
		else if (known->second.paused)
		{
			known->second.paused = false;
			if (state.Watches<EnteredView>())
			{
				client.viewChanges.emplace_back(entity, true);
			}
			Queue(client, entity, known->second, tick); // catch up from what the client holds
			resumed.push_back(entity); // and get what was held back meanwhile
		}
	}
	if (served && !client.snapshotTaken)
	{
		client.snapshotTaken = true;
		client.snapshotPending = client.pendingSpawns;
	}

	// Spawns wait for the spawn budget: owned entities first, then the nearest.
	std::vector<flecs::entity_t> spawns(client.pendingSpawns.begin(), client.pendingSpawns.end());
	std::sort(spawns.begin(), spawns.end());
	if (spawnBudget && spawns.size() > spawnBudget)
	{
		auto rank = [&](flecs::entity_t entity)
		{
			const EntityRecord &record = RecordOf(server, entity);
			if (record.owner == client.entity)
			{
				return -1.0f;
			}
			if (observer && record.spatial)
			{
				if (const auto *spatial = flecs::entity(w, entity).try_get<Spatial>())
				{
					return DistanceSquared(spatial->position, FocusFor(*observer, spatial->position));
				}
			}
			return 0.0f;
		};
		std::stable_sort(spawns.begin(), spawns.end(), [&](flecs::entity_t a, flecs::entity_t b)
		                 { return rank(a) < rank(b); });
		client.stats.deferredSpawns += spawns.size() - spawnBudget;
		spawns.resize(spawnBudget);
	}

	// Changes: (network id, spawn, entity, removed, inserted), written sorted by network id.
	struct Change
	{
		uint32_t netId;
		bool spawn;
		flecs::entity_t entity;
		uint64_t removed, inserted;
		bool parentChanged; // always on a spawn
		bool hasParent;
		uint32_t parentNetId;
	};

	std::vector<Change> changes;
	auto &insertedNow = client.insertedNow;
	insertedNow.clear();
	std::vector<flecs::entity_t> authorityCheck;
	for (flecs::entity_t entity : spawns)
	{
		client.pendingSpawns.erase(entity);
		client.snapshotPending.erase(entity);
		if (!server.entities.count(entity))
		{
			continue;
		}
		client.tiersStale = true;
		const EntityRecord &record = RecordOf(server, entity);
		const uint64_t mask = effectiveMask(entity, record);
		bool hasParent;
		uint32_t parentNetId;
		parentOf(record, hasParent, parentNetId);
		changes.push_back({record.netId, true, entity, 0, mask, true, hasParent, parentNetId});
		KnownEntity fresh;
		fresh.hasParentSent = hasParent;
		fresh.parentSent = parentNetId;
		fresh.mask = mask;
		fresh.ackedTick = tick;
		fresh.sentTick = tick;
		fresh.baseFloor = tick;
		fresh.netId = record.netId;
		client.known.emplace(entity, fresh);
		client.knownAdded.push_back(entity);
		if (state.Watches<EnteredView>())
		{
			client.viewChanges.emplace_back(entity, true);
		}
		authorityCheck.push_back(entity);
		++client.stats.spawns;
	}
	auto checkStructure = [&](flecs::entity_t entity)
	{
		auto known = client.known.find(entity);
		if (known == client.known.end() || insertedNow.count(entity))
		{
			return;
		}
		if (!known->second.paused) // what the client may be sent can change with its mask or owner
		{
			Queue(client, entity, known->second, NextDue(tick, known->second.netId, known->second.tierInterval));
		}
		const EntityRecord &record = RecordOf(server, entity);
		// Out of the client's view but kept by it (paused): nothing new of the entity is sent,
		// only what the client may no longer have is taken away. The rest waits for its return.
		const bool paused = known->second.paused;
		const uint64_t mask = paused ? known->second.mask & effectiveMask(entity, record) : effectiveMask(entity, record);
		const uint64_t inserted = mask & ~known->second.mask;
		const uint64_t removed = known->second.mask & ~mask;
		bool hasParent;
		uint32_t parentNetId;
		parentOf(record, hasParent, parentNetId);
		const bool parentChanged = !paused && (hasParent != known->second.hasParentSent || parentNetId != known->second.parentSent);
		if (!inserted && !removed && !parentChanged)
		{
			return;
		}
		changes.push_back({record.netId, false, entity, removed, inserted, parentChanged, hasParent, parentNetId});
		known->second.hasParentSent = hasParent;
		known->second.parentSent = parentNetId;
		if (!inserted && !removed)
		{
			return;
		}
		known->second.mask = mask;
		// The client holds the inserted values from this tick only: no older baselines.
		if (inserted)
		{
			known->second.baseFloor = tick;
		}
		insertedNow[entity] = inserted;
		client.stats.insertions += PopCount(inserted);
		client.stats.removals += PopCount(removed);
	};
	for (flecs::entity_t entity : pass.structure)
	{
		checkStructure(entity);
	}
	for (flecs::entity_t entity : resumed)
	{
		checkStructure(entity);
	}
	// The client changed sides (a VisibleAmong relationship of its entity): every entity it knows
	// that has such a component is checked. (One handled above with a change is skipped.)
	if (client.audienceDirty)
	{
		client.audienceDirty = false;
		std::vector<flecs::entity_t> audience;
		for (const auto &[entity, known] : client.known)
		{
			if (RecordOf(server, entity).mask & server.amongMask)
			{
				audience.push_back(entity);
			}
		}
		for (flecs::entity_t entity : audience)
		{
			checkStructure(entity);
		}
	}
	std::sort(changes.begin(), changes.end(), [](const Change &a, const Change &b)
	          { return a.netId < b.netId; });

	// Authority: tell the client which entities it owns, with the epoch its writes must carry.
	for (flecs::entity_t entity : pass.authorityChanged)
	{
		if (client.known.count(entity))
		{
			authorityCheck.push_back(entity);
		}
	}

	struct AuthorityEntry
	{
		uint32_t netId;
		flecs::entity_t entity;
		bool owned, correction;
	};

	std::vector<AuthorityEntry> authorities;
	for (flecs::entity_t entity : authorityCheck)
	{
		auto known = client.known.find(entity);
		if (known == client.known.end())
		{
			continue;
		}
		const EntityRecord &record = RecordOf(server, entity);
		const bool owned = record.owner == client.entity;
		const bool correction = owned && record.correction;
		if (owned == known->second.owned && (!owned || known->second.epochSent == record.epoch) && !correction)
		{
			continue;
		}
		// Owner-written values the client wrote itself (or stops writing) are not baselines; its
		// own entities rank first in the tiers.
		if (owned != known->second.owned)
		{
			known->second.baseFloor = tick;
			client.tiersStale = true;
		}
		authorities.push_back({record.netId, entity, owned, correction});
		known->second.owned = owned;
		known->second.epochSent = record.epoch;
	}
	std::sort(authorities.begin(), authorities.end(), [](const AuthorityEntry &a, const AuthorityEntry &b)
	          { return a.netId < b.netId; });
	std::sort(despawnIds.begin(), despawnIds.end());

	bool &sentSomething = client.sentThisPass;
	sentSomething = false;
	if (state.anyTokens)
	{
		std::vector<uint32_t> missing;
		for (const Change &change : changes)
		{
			CollectTokens(state, RecordOf(server, change.entity), change.inserted, client, missing);
		}
		SendTokens(state, client, missing, tick);
	}
	if (!despawnIds.empty() || !changes.empty() || !authorities.empty())
	{
		BitStream update;
		BeginRecord(update, Kind::Update);
		update.Write(tick);
		WriteVarBits(update, despawnIds.size());
		GapWriter despawnGaps;
		for (uint32_t id : despawnIds)
		{
			despawnGaps.Write(update, id);
		}
		WriteVarBits(update, changes.size());
		GapWriter changeGaps;
		for (const Change &change : changes)
		{
			changeGaps.Write(update, change.netId);
			update.Write(change.spawn);
			if (!change.spawn)
			{
				WriteRuleSet(update, change.removed, ruleCount);
			}
			else
			{
				// Its PreSpawned key: the salt, and the tick it was spawned in as an age.
				const EntityRecord &record = RecordOf(server, change.entity);
				// The generation of its id: none for an index never used before.
				update.Write(record.netGeneration != 0);
				if (record.netGeneration)
				{
					WriteVarBits(update, record.netGeneration);
				}
				update.Write(record.preSpawned);
				if (record.preSpawned)
				{
					WriteVarBits(update, record.preSpawnSalt);
					WriteVarBits(update, static_cast<uint32_t>(tick - record.preSpawnTick));
				}
			}
			// Its parent: on a spawn, and when it changed (a bit otherwise).
			if (!change.spawn)
			{
				update.Write(change.parentChanged);
			}
			if (change.parentChanged)
			{
				update.Write(change.hasParent);
				if (change.hasParent)
				{
					WriteVarBits(update, change.parentNetId);
				}
			}
			WriteInserted(update, state, RecordOf(server, change.entity), change.inserted, OriginAge(RecordOf(server, change.entity), tick),
			              client.traffic.empty() ? nullptr : client.traffic.data());
		}
		WriteVarBits(update, authorities.size());
		GapWriter authorityGaps;
		for (const AuthorityEntry &entry : authorities)
		{
			const EntityRecord &record = RecordOf(server, entry.entity);
			authorityGaps.Write(update, entry.netId);
			WriteVarBits(update, record.epoch);
			update.Write(entry.owned);
			update.Write(entry.correction);
			if (entry.correction)
			{
				WriteInserted(update, state, record, record.mask & server.ownerWriterMask, -1, client.traffic.empty() ? nullptr : client.traffic.data());
			}
		}
		client.stats.updateBytes += SendRecord(state, update, Reliability::ReliableOrdered, server.config.updateChannel, client.rakGuid);
		client.lastUpdateTick = tick;
		++client.stats.updateMessages;
		client.stats.despawns += despawnIds.size();
		sentSomething = true;
	}

	// The initial snapshot: once the spawns of the first served pass (all that was visible then, a
	// full scan) have all gone or left the view, however many passes the spawn budget took. After
	// the update, on its channel: the client has applied every spawn when it reads it.
	if (served && client.snapshotTaken && !client.snapshotSent && client.snapshotPending.empty())
	{
		client.snapshotSent = true;
		BitStream snapshot;
		BeginRecord(snapshot, Kind::Snapshot);
		SendRecord(state, snapshot, Reliability::ReliableOrdered, server.config.updateChannel, client.rakGuid);
	}

	// Ordered messages follow the update on its channel; the others go their own way.
	for (auto &message : client.outgoing)
	{
		const char channel = message->channel == Channel::Ordered ? server.config.updateChannel : 0;
		SendBits(state, message->bits, ReliabilityOf(message->channel), channel, client.rakGuid);
	}
	client.outgoing.clear();

	if (!client.ownerAcks.empty())
	{
		BitStream acks;
		BeginRecord(acks, Kind::OwnerAck);
		WriteVarUInt(acks, client.ownerAcks.size());
		for (uint32_t sequence : client.ownerAcks)
		{
			acks.Write(sequence);
		}
		SendBits(state, acks, Reliability::Reliable, 0, client.rakGuid);
		client.ownerAcks.clear();
	}
}

// The mutation half of a client's pass. Touches only this client's state, the server's read-only
// pass data, and the shared encodings (under their lock): passes of different clients may run
// in parallel (ServerConfig::executor).
void ServeMutations(flecs::world &world, State &state, ClientRecord &client)
{
	auto &server = *state.server;
	flecs::world_t *w = world.c_ptr();
	const uint32_t tick = server.tick;
	flecs::entity clientEntity(w, client.entity);
	const bool clientAlive = ecs_is_alive(w, client.entity);
	const InterestObserver *observer = clientAlive ? clientEntity.try_get<InterestObserver>() : nullptr;
	const ClientBudget *budget = clientAlive ? clientEntity.try_get<ClientBudget>() : nullptr;
	const uint32_t byteBudget = budget && budget->mutationBytesPerPass ? budget->mutationBytesPerPass : server.config.mutationBytesPerPass;
	const auto &insertedNow = client.insertedNow;
	bool &sentSomething = client.sentThisPass;
	// Changed values: each entity queued at its next due tick for its tier (once).
	for (flecs::entity_t entity : client.offered)
	{
		auto known = client.known.find(entity);
		if (known != client.known.end() && !known->second.paused)
		{
			Queue(client, entity, known->second, NextDue(tick, known->second.netId, known->second.tierInterval));
		}
	}
	client.offered.clear();

	// --- Mutations: values changed since the client's last acknowledged tick (unreliable) ---
	const bool gridBands = server.grid && !server.grid->GetDistanceIntervals().empty();
	const bool rateBands = !server.config.rateBands.empty() && observer;
	const flecs::id_t spatialId = world.id<Spatial>(), intervalId = world.id<SendInterval>(), priorityId = world.id<ReplicationPriority>();
	// Optional components no entity has are not looked up per entity.
	const bool anyInterval = server.anySendInterval, anyPriority = server.anyPriority;

	struct Candidate
	{
		flecs::entity_t entity;
		EntityRecord *record;
		KnownEntity *known;
		uint64_t changed;
		float rank;
	};

	std::vector<Candidate> candidates;
	// Only the entities due this tick: the wheel's slot for it (entries for another tick are stale
	// or a lap later).
	std::vector<flecs::entity_t> due;
	due.swap(client.wheel[tick % ClientRecord::WheelSlots]);
	candidates.reserve(due.size());
	const uint64_t neverMutated = server.tagMask | server.onceMask;
	// Between two mutation messages of a congested client, what is due waits for the next. Not under
	// a byte budget, which is per pass: the passes that send nothing would lose theirs.
	const uint32_t stride = byteBudget ? 1 : client.mutationStride;
	const bool held = stride > 1 && (tick + static_cast<uint32_t>(client.entity)) % stride != 0;
	for (flecs::entity_t entity : due)
	{
		auto known = client.known.find(entity);
		if (known == client.known.end() || !known->second.queued)
		{
			continue; // forgotten, or already handled through another entry
		}
		if (known->second.dueTick != tick)
		{
			if (known->second.dueTick % ClientRecord::WheelSlots == tick % ClientRecord::WheelSlots)
			{
				client.wheel[tick % ClientRecord::WheelSlots].push_back(entity); // a lap later
			}
			continue;
		}
		known->second.queued = false;
		const bool waited = std::exchange(known->second.held, false);
		auto record = server.entities.find(entity);
		if (record == server.entities.end() || !TickNewer(record->second.lastChange, known->second.ackedTick))
		{
			continue; // acknowledged: queued again when it changes
		}
		if (known->second.paused)
		{
			continue; // out of view: queued again when it comes back
		}
		uint64_t eligible = known->second.mask & ~neverMutated;
		if (record->second.owner == client.entity)
		{
			eligible &= ~server.ownerWriterMask; // the owner wrote them: no echo
		}
		auto inserted = insertedNow.find(entity);
		if (inserted != insertedNow.end())
		{
			eligible &= ~inserted->second;
		}
		uint64_t changed = 0;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if ((eligible & (uint64_t(1) << i)) && TickNewer(record->second.changeTick[i], known->second.ackedTick))
			{
				changed |= uint64_t(1) << i;
			}
		}
		if (!changed)
		{
			// Nothing this client may be sent; a new value, mask or owner queues it again. Values
			// inserted this pass become mutations from the next.
			if (inserted != insertedNow.end())
			{
				Queue(client, entity, known->second, tick + 1);
			}
			continue;
		}
		// Send rate: the slowest of the grid's distance band, the server's rate band, the entity's
		// own interval and its proximity tier; due ticks are staggered by network id.
		uint32_t interval = 1;
		if (gridBands && record->second.spatial)
		{
			interval = std::max<uint32_t>(interval, server.grid->GetUpdateInterval(client.guid, entity));
		}
		if (rateBands)
		{
			if (const auto *spatial = static_cast<const Spatial *>(ecs_get_id(w, entity, spatialId)))
			{
				const float d2 = DistanceSquared(spatial->position, FocusFor(*observer, spatial->position));
				for (const RateBand &band : server.config.rateBands)
				{
					if (d2 >= band.distance * band.distance)
					{
						interval = std::max<uint32_t>(interval, band.everyTicks);
					}
				}
			}
		}
		if (anyInterval)
		{
			if (const auto *own = static_cast<const SendInterval *>(ecs_get_id(w, entity, intervalId)))
			{
				interval = std::max<uint32_t>(interval, own->ticks);
			}
		}
		interval = std::max<uint32_t>(interval, known->second.tierInterval);
		if (interval > 1 && !waited && (tick + record->second.netId) % interval != 0)
		{
			Queue(client, entity, known->second, NextDue(tick, record->second.netId, interval));
			continue;
		}
		// One due more often than messages go is not held: it would go only as often as they do.
		if (held && interval >= stride)
		{
			known->second.held = true;
			Queue(client, entity, known->second, tick + 1);
			continue;
		}
		// Sent (or deferred) now; until acknowledged it goes again at its next due tick.
		Queue(client, entity, known->second, NextDue(tick + 1, record->second.netId, interval));
		float priority = 1.0f;
		if (anyPriority)
		{
			if (const auto *p = static_cast<const ReplicationPriority *>(ecs_get_id(w, entity, priorityId)))
			{
				priority = p->value;
			}
		}
		known->second.accumulated += priority;
		candidates.push_back({entity, &record->second, &known->second, changed, known->second.accumulated});
	}
	// The budget takes the highest accumulated priority first (ties: network id, a stable order).
	if (byteBudget)
	{
		std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b)
		          { return a.rank != b.rank ? a.rank > b.rank : a.record->netId < b.record->netId; });
	}

	// Encode (shared) and select within the byte budget, then pack sorted by network id.
	struct Chosen
	{
		uint32_t netId;
		flecs::entity_t entity;
		const Encoded *body;
		uint64_t mask;
		uint32_t base, prev;
		bool timed; // owner-written values: the entry says whether it has an origin time
		int64_t originAge; // -1: none
	};

	std::vector<Chosen> chosen;
	chosen.reserve(candidates.size());
	PrivateBodies privateBodies; // bodies not shared (a single client, or past the cache's slots)
	uint64_t usedBytes = 0;
	for (const Candidate &candidate : candidates)
	{
		uint32_t base, prev;
		PickBaselines(state, *candidate.record, *candidate.known, candidate.changed, tick, base, prev);
		const EntityRecord::EncodedBody &encoded = SharedMutationBody(state, *candidate.record, candidate.changed, tick, base, prev, privateBodies);
		const Encoded &body = encoded.bits;
		const uint64_t entryBytes = BITS_TO_BYTES(body.bits + 8);
		if (byteBudget && usedBytes && usedBytes + entryBytes > byteBudget)
		{
			++client.stats.deferredMutations;
			continue; // keeps its accumulated priority
		}
		usedBytes += entryBytes;
		const bool timed = (candidate.changed & server.ownerWriterMask) != 0;
		chosen.push_back({candidate.record->netId, candidate.entity, &body, candidate.changed, base, prev, timed, timed ? OriginAge(*candidate.record, tick) : -1});
		candidate.known->accumulated = 0;
		if (!TickNewer(candidate.known->sentTick, candidate.known->ackedTick))
		{
			candidate.known->burstStart = tick;
			candidate.known->burstBase = candidate.known->ackedTick;
		}
		candidate.known->sentTick = tick;
		client.stats.mutations += PopCount(candidate.changed);
		if (!client.traffic.empty())
		{
			for (uint32_t i = 0; i < client.traffic.size(); ++i)
			{
				if (candidate.changed & (uint64_t(1) << i))
				{
					++client.traffic[i].mutations;
					client.traffic[i].mutationBits += encoded.ruleBits[i];
				}
			}
		}
	}
	std::sort(chosen.begin(), chosen.end(), [](const Chosen &a, const Chosen &b)
	          { return a.netId < b.netId; });
	if (state.anyTokens && !chosen.empty())
	{
		std::vector<uint32_t> missing;
		for (const Chosen &entry : chosen)
		{
			CollectTokens(state, RecordOf(server, entry.entity), entry.mask, client, missing);
		}
		SendTokens(state, client, missing, tick);
		sentSomething = sentSomething || !missing.empty();
	}

	const uint32_t messageBytes = MutationMessageBudget(state, client);
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	uint64_t extrapolating = 0;
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if (state.rules[i].extrapolate)
		{
			extrapolating |= uint64_t(1) << i;
		}
	}
	// Messages of at most one datagram. Each carries the rule sets of its entries once (most
	// entities change the same components), and every entry names its set by index; an entry with
	// the previous entry's baselines says so in one bit.
	std::vector<uint64_t> ruleSets;
	thread_local FastBitWriter body;
	std::vector<flecs::entity_t> bodyList;
	for (std::size_t begin = 0; begin < chosen.size();)
	{
		// The entries that fit, counted exactly: header, table, each entry's id gap, baselines and
		// values, and its set index (as wide as the final table needs).
		ruleSets.clear();
		uint64_t fixedBits = 8 + 32 + 1 + 66 + 16 + 2 * 66; // record header, entity and set counts
		uint64_t tableBits = 0;
		std::size_t end = begin;
		{
			uint32_t previousId = 0, lastBase = 0, lastPrev = 0;
			for (; end < chosen.size(); ++end)
			{
				const Chosen &entry = chosen[end];
				const bool known = std::find(ruleSets.begin(), ruleSets.end(), entry.mask) != ruleSets.end();
				const uint64_t sets = ruleSets.size() + (known ? 0 : 1);
				const bool extrapolates = (entry.mask & extrapolating) != 0;
				const uint32_t prev = entry.base && extrapolates ? entry.prev : 0;
				const bool same = entry.base == lastBase && (!extrapolates || prev == lastPrev);
				uint64_t entryBits = GapBits(entry.netId - previousId - 1) + 1 + entry.body->bits;
				if (!same)
				{
					entryBits += VarBitsSize(entry.base ? tick - entry.base : 0) + (entry.base && extrapolates ? VarBitsSize(prev ? entry.base - prev : 0) : 0);
				}
				if (entry.timed)
				{
					entryBits += OriginAgeBits(entry.originAge);
				}
				const uint64_t total = fixedBits + entryBits + tableBits + (known ? 0 : RuleSetBits(entry.mask, ruleCount)) + (end - begin + 1) * (sets > 1 ? BitsFor(sets - 1) : 0);
				if (end > begin && BITS_TO_BYTES(total) > messageBytes)
				{
					break;
				}
				fixedBits += entryBits;
				if (!known)
				{
					ruleSets.push_back(entry.mask);
					tableBits += RuleSetBits(entry.mask, ruleCount);
				}
				previousId = entry.netId;
				if (!same)
				{
					lastBase = entry.base;
					lastPrev = prev;
				}
			}
		}
		const unsigned setBits = ruleSets.size() > 1 ? BitsFor(ruleSets.size() - 1) : 0;
		body.Clear();
		bodyList.clear();
		uint32_t previousId = 0, lastBase = 0, lastPrev = 0;
		for (std::size_t i = begin; i < end; ++i)
		{
			const Chosen &entry = chosen[i];
			body.Gap(entry.netId - previousId - 1);
			previousId = entry.netId;
			if (setBits)
			{
				body.Value(static_cast<uint64_t>(std::find(ruleSets.begin(), ruleSets.end(), entry.mask) - ruleSets.begin()), setBits);
			}
			const bool extrapolates = (entry.mask & extrapolating) != 0;
			const uint32_t prev = entry.base && extrapolates ? entry.prev : 0;
			const bool same = entry.base == lastBase && (!extrapolates || prev == lastPrev);
			body.Bit(same);
			if (!same)
			{
				WriteVarBits(body, entry.base ? tick - entry.base : 0);
				if (entry.base && extrapolates)
				{
					WriteVarBits(body, prev ? entry.base - prev : 0);
				}
				lastBase = entry.base;
				lastPrev = prev;
			}
			if (entry.timed)
			{
				WriteOriginAge(body, entry.originAge);
			}
			body.Append(*entry.body);
			bodyList.push_back(entry.entity);
		}
		const uint32_t index = client.nextMutationIndex++ & 0xffff;
		BitStream message;
		BeginRecord(message, Kind::Mutation);
		message.Write(tick);
		const bool required = client.lastUpdateTick != 0;
		message.Write(required);
		if (required)
		{
			WriteVarBits(message, tick - client.lastUpdateTick);
		}
		WriteBitsU(message, index, 16);
		WriteVarBits(message, end - begin);
		WriteVarBits(message, ruleSets.size());
		for (uint64_t set : ruleSets)
		{
			WriteRuleSet(message, set, ruleCount);
		}
		body.Into(message);
		// Worthless once the next pass is queued: it sends again every value not acknowledged (as
		// replicon and lightyear build mutations when they can leave, never from a queue). One pass
		// late, it is dropped unsent instead of holding the newer values back behind it.
		client.stats.mutationBytes += SendRecord(state, message, Reliability::Unreliable, 0, client.rakGuid, 2 * server.passMs);
		PendingMutation pending;
		pending.tick = tick;
		pending.sentAt = GetTimeMS();
		pending.entities = std::move(bodyList);
		bodyList = {};
		client.pending[index] = std::move(pending);
		++client.stats.mutationMessages;
		sentSomething = true;
		begin = end;
	}

	if (client.minInputLead != INT32_MAX && tick % InputLeadInterval == 0)
	{
		BitStream lead;
		BeginRecord(lead, Kind::InputLead);
		lead.Write(client.minInputLead);
		SendBits(state, lead, Reliability::Unreliable, 0, client.rakGuid);
		client.minInputLead = INT32_MAX;
	}

	if (!sentSomething && !held && server.config.tickHeartbeat)
	{
		BitStream heartbeat;
		BeginRecord(heartbeat, Kind::Tick);
		heartbeat.Write(tick);
		SendBits(state, heartbeat, Reliability::Unreliable, 0, client.rakGuid);
	}

	// Bound the bookkeeping of mutation messages that were never acknowledged (and the 16-bit
	// index space).
	const TimeMS now = GetTimeMS();
	for (auto it = client.pending.begin(); it != client.pending.end();)
	{
		if (now - it->second.sentAt > server.config.mutationTimeoutMs || static_cast<uint16_t>(client.nextMutationIndex - it->first) > 0x8000)
		{
			it = client.pending.erase(it);
		}
		else
		{
			++it;
		}
	}
}
} // namespace ecs_server_detail

using namespace ecs_server_detail;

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
		{
			server.ownerOnlyMask |= bit;
		}
		if (rule.options.writer == Writer::Owner)
		{
			server.ownerWriterMask |= bit;
		}
		if (rule.options.once)
		{
			server.onceMask |= bit;
		}
		if (rule.value.empty)
		{
			server.tagMask |= bit;
		}
		if (rule.among)
		{
			server.amongMask |= bit;
		}
	}
	world.set(ReplicationTick{0});
	InstallObservers(world, state);
}

void ServerStop(flecs::world &world, State &state)
{
	auto server = std::move(state.server);
	state.role = Role::None;
	world.remove_all<NetworkId>();
	// Ownership waiting for a connection: replication ends every connection here.
	world.remove_all<OwnerGuid>();
	if (server->observerScope && ecs_is_alive(world.c_ptr(), server->observerScope))
	{
		ecs_delete(world.c_ptr(), server->observerScope); // and every observer in it
	}
	for (auto &[guid, client] : server->clients)
	{
		if (ecs_is_alive(world.c_ptr(), client.entity))
		{
			ecs_delete(world.c_ptr(), client.entity);
		}
	}
}

NetworkId AllocateNetId(ServerSide &side)
{
	if (!side.freedNetIds.empty() && !TickNewer(side.freedNetIds.front().tick, side.tick))
	{
		const NetworkId id = NetworkId::Of(side.freedNetIds.front().index, side.freedNetIds.front().generation);
		side.freedNetIds.pop_front();
		return id;
	}
	return NetworkId::Of(side.nextNetId++, 0);
}

void FreeNetId(ServerSide &side, NetworkId id)
{
	// An id is never given twice: an index out of generations is not given again.
	if (id.Generation() < NetworkId::MaxGeneration)
	{
		side.freedNetIds.push_back({side.tick + NetIdQuarantine(side), id.Index(), id.Generation() + 1});
	}
}

flecs::entity_t FindReplicated(const ServerSide &side, uint64_t id)
{
	if (!NetworkId::Valid(id))
	{
		return 0;
	}
	const NetworkId wanted{id};
	auto byIndex = side.entityByNetId.find(wanted.Index());
	if (byIndex == side.entityByNetId.end())
	{
		return 0;
	}
	auto record = side.entities.find(byIndex->second);
	return record != side.entities.end() && record->second.netGeneration == wanted.Generation() ? byIndex->second : 0;
}

void ServerConnectionClosing(flecs::world &world, State &state, PeerGuid guid)
{
	auto &server = *state.server;
	auto found = server.clients.find(guid);
	if (found == server.clients.end())
	{
		return;
	}
	// Back to a connected client that was never authorized, which is not served and whose records are
	// refused: nothing more is sent to its GUID, which a new connection may take before the closure
	// comes. The entity, what it owns and its last statistics stay until Drop. Its message limiter
	// and flood mark go now: nothing of this connection is handled any more (the tap keeps what the
	// GUID sends next behind the closure), and the GUID's next connection is a new record.
	ClientRecord &client = found->second;
	ForgetKnown(server, client);
	ClientRecord closed;
	closed.entity = client.entity;
	closed.guid = client.guid;
	closed.rakGuid = client.rakGuid;
	closed.address = client.address;
	closed.shard = client.shard;
	closed.lastHeardMs = client.lastHeardMs;
	closed.stats = client.stats;
	closed.traffic = std::move(client.traffic);
	closed.closed = true;
	client = std::move(closed);
	if (ecs_is_alive(world.c_ptr(), client.entity))
	{
		flecs::entity(world, client.entity).remove<AuthorizedClient>();
	}
}

// Copies a value of \a type (a constructed destination).
bool RewindValue(flecs::world &world, flecs::entity_t entity, flecs::entity_t component, double tick, void *out)
{
	auto state = FindState(world);
	if (!state || state->role != Role::Server || !out)
	{
		return false;
	}
	auto ruleIndex = state->ruleByComponent.find(component);
	if (ruleIndex == state->ruleByComponent.end())
	{
		return false;
	}
	const Rule &rule = state->rules[ruleIndex->second];
	const ServerSide &server = *state->server;
	auto record = server.entities.find(entity);
	if (!rule.rewindTicks || record == server.entities.end() || !std::isfinite(tick))
	{
		return false;
	}
	const uint32_t now = server.tick + 1;
	const double wanted = TickOffset(tick, now);
	if (-wanted > rule.rewindTicks)
	{
		return false; // further back than kept: a client may not ask for any past it likes
	}
	if (ruleIndex->second >= record->second.rewind.size())
	{
		return false;
	}
	const auto &samples = record->second.rewind[ruleIndex->second];
	// The newest value at or before the tick, and the one after it.
	std::size_t at = samples.size();
	for (std::size_t i = samples.size(); i-- > 0;)
	{
		if (TickOffset(samples[i].time, now) <= wanted)
		{
			at = i;
			break;
		}
	}
	if (at == samples.size() || samples[at].absent)
	{
		return false; // before the entity had it, or it had none then
	}
	const EntityRecord::RewindSample &before = samples[at];
	if (at + 1 < samples.size() && !samples[at + 1].absent && rule.interpolate.mix)
	{
		const EntityRecord::RewindSample &after = samples[at + 1];
		const double from = TickOffset(before.time, now);
		const double fraction = (wanted - from) / (TickOffset(after.time, now) - from);
		rule.interpolate.mix(before.value->Get(), after.value->Get(), static_cast<float>(fraction), out);
	}
	else
	{
		CopyValue(rule.value, out, before.value->Get());
	}
	return true;
}

bool ServerClientClosed(const State &state, PeerGuid guid)
{
	auto found = state.server->clients.find(guid);
	return found != state.server->clients.end() && found->second.closed;
}

ClientRecord *ConnectionOf(flecs::world_t *world, ServerSide &side, flecs::entity_t entity)
{
	if (!entity)
	{
		return nullptr;
	}
	if (ecs_is_alive(world, entity))
	{
		const auto *connected = flecs::entity(world, entity).try_get<ConnectedClient>();
		auto found = connected ? side.clients.find(connected->guid) : side.clients.end();
		return found != side.clients.end() && found->second.entity == entity ? &found->second : nullptr;
	}
	// Deleted by the game before replication handled the end of its connection: nothing to read.
	for (auto &entry : side.clients)
	{
		if (entry.second.entity == entity)
		{
			return &entry.second;
		}
	}
	return nullptr;
}

flecs::entity_t ServerClientEntity(const State &state, PeerGuid guid)
{
	auto found = state.server->clients.find(guid);
	return found == state.server->clients.end() ? 0 : found->second.entity;
}

void DropMismatched(flecs::world &world, State &state)
{
	// The observers of the events and of each deletion may have stopped the server.
	while (state.Running() && state.server && !state.server->mismatched.empty())
	{
		const PeerGuid guid = state.server->mismatched.back();
		state.server->mismatched.pop_back();
		auto found = state.server->clients.find(guid);
		if (found != state.server->clients.end() && found->second.mismatched) // else a new connection of the GUID
		{
			Drop(world, state, guid);
		}
	}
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
	{
		const PeerGuid guid = ToPeerGuid(packet.guid);
		auto found = server.clients.find(guid);
		if (found == server.clients.end() || !found->second.mismatched) // else its event is still to be emitted
		{
			Drop(world, state, guid);
		}
		break; // also surfaced, so the game sees why
	}
	case ID_ECS_REPLICATION:
	{
		BitStream in(packet.data, packet.length, false);
		in.IgnoreBytes(1);
		uint8_t kind;
		if (in.Read(kind))
		{
			HandleRecord(world, state, packet, in, static_cast<Kind>(kind));
		}
		return;
	}
	default:
		break;
	}
	if (!state.tap) // with a shared peer, its poller surfaces the packets
	{
		KeepPacket(world, packet, ServerClientEntity(state, ToPeerGuid(packet.guid)));
	}
}

void ServerAfterReceive(flecs::world &world, State &state)
{
	auto &server = *state.server;
	if (state.inputs.empty())
	{
		return;
	}
	// Each owned entity gets its inputs for the tick the frame simulates; a missing one keeps the
	// previous value.
	const uint32_t simulated = server.tick + 1;
	flecs::world_t *w = world.c_ptr();
	for (auto &[guid, client] : server.clients)
	{
		if (!client.authorized)
		{
			continue;
		}
		ReadContext context = State::MakeReadContext(w, nullptr, simulated, &server);

		// Per entity: whether all its inputs arrived, and the view of its status. The inputs that
		// arrived were all made at this tick, with one view: it is the status's. Without any, the
		// newest view of those kept. Never the order the input types were registered in.
		struct Status
		{
			bool allFresh = true;
			bool anyFresh = false;
			double view = 0;
			bool hasView = false;
		};

		std::map<flecs::entity_t, Status> statuses;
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
				EncodedReader in(found->second.value);
				arrived = ApplyComponent(w, entity, state.inputs[it->first.second].value, in, context);
				if (arrived)
				{
					++client.stats.inputs;
				}
				else
				{
					Reject(state, client, RecordKind::Input, state.inputs[it->first.second].value.id);
				}
			}
			else if (buffer.seen)
			{
				++client.stats.inputsMissed;
			}
			// A missed input keeps the previous one, and the view it was made with.
			if (arrived)
			{
				buffer.appliedView = static_cast<double>(simulated) - found->second.viewLag;
				buffer.hasAppliedView = true;
			}
			const double view = buffer.hasAppliedView ? buffer.appliedView : static_cast<double>(simulated) - buffer.viewLag;
			Status &status = statuses[entity];
			status.allFresh = status.allFresh && arrived;
			if (arrived && !status.anyFresh)
			{
				status.anyFresh = true;
				status.view = view;
				status.hasView = true;
			}
			else if (!status.anyFresh && (!status.hasView || TickOffset(view, simulated) > TickOffset(status.view, simulated)))
			{
				status.view = view;
				status.hasView = true;
			}
			buffer.ticks.erase(buffer.ticks.begin(), buffer.ticks.upper_bound(simulated));
			++it;
		}
		for (const auto &[entity, status] : statuses)
		{
			flecs::entity(w, entity).set<InputStatus>({simulated, status.allFresh, status.view});
		}
	}
}

void DeleteDespawned(flecs::world &world)
{
	flecs::world_t *w = world.c_ptr();
	const flecs::id_t tag = world.id<PredictedDespawn>();
	if (!ecs_count_id(w, tag))
	{
		return;
	}
	for (flecs::entity_t entity : CollectWith(w, tag))
	{
		if (ecs_is_alive(w, entity))
		{
			// Enabled first: observers (replication's own, which despawn it) do not see a disabled
			// entity go.
			ecs_enable(w, entity, true);
			ecs_delete(w, entity);
		}
	}
}

void ServerSend(flecs::world &world, State &state)
{
	auto &server = *state.server;
	++server.tick;
	world.set(ReplicationTick{server.tick});
	const TimeMS passStart = GetTimeMS();
	server.passMs = server.lastPassMs ? passStart - server.lastPassMs : 0;
	server.lastPassMs = passStart;
	flecs::world_t *w = world.c_ptr();

	SyncInterest(world, server);
	Delegate(world, server);
	// CorrectOwner commands were applied when added (see InstallObservers); the tags go now.
	world.remove_all<CorrectOwner>();
	ResolvePendingOwners(world, server);
	const std::unordered_set<flecs::entity_t> authorityChanged = SyncOwners(world, server);

	// Reserved ids of entities that died before they were replicated go back.
	for (auto it = server.reservedNetIds.begin(); it != server.reservedNetIds.end();)
	{
		if (ecs_is_alive(w, it->first))
		{
			++it;
		}
		else
		{
			FreeNetId(server, it->second);
			it = server.reservedNetIds.erase(it);
		}
	}
	// Newly replicated entities get their NetworkId component. Indexed: setting it runs game observers,
	// which may replicate more entities (and grow the list).
	for (std::size_t i = 0; i < server.unnamed.size(); ++i)
	{
		const flecs::entity_t entity = server.unnamed[i];
		auto found = server.entities.find(entity);
		if (found != server.entities.end() && ecs_is_alive(w, entity))
		{
			flecs::entity(w, entity).set<NetworkId>(found->second.Id());
		}
	}
	server.unnamed.clear();
	SyncParents(w, server);
	// Component masks of the entities whose replicated components changed.
	for (flecs::entity_t entity : server.structureDirty)
	{
		auto record = server.entities.find(entity);
		if (record == server.entities.end() || !ecs_is_alive(w, entity))
		{
			continue;
		}
		uint64_t mask = 0;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (ecs_has_id(w, entity, state.rules[i].value.id))
			{
				mask |= uint64_t(1) << i;
			}
		}
		record->second.mask = mask;
	}
	// The quantized values of what changed (or was added) this pass, recorded once: they are what
	// every client is sent, and the baselines of the next passes.
	{
		const WriteContext context{w, server.tick, &server.tokens};
		const uint32_t window = server.config.deltaHistoryTicks;
		// pure: the rules whose values may be quantized on several threads at once (numbers
		// only), else the others. The second call, serial, ends the entity's pass.
		auto recordValues = [&state, &server, w, &context, window](flecs::entity_t entity, bool pure)
		{
			auto found = server.entities.find(entity);
			if (found == server.entities.end() || !ecs_is_alive(w, entity))
			{
				return;
			}
			EntityRecord &record = found->second;
			for (uint32_t i = 0; i < state.rules.size(); ++i)
			{
				if (state.rules[i].value.pure != pure)
				{
					continue;
				}
				const uint64_t bit = uint64_t(1) << i;
				auto &history = record.history[i];
				if (!(record.mask & bit) || state.rules[i].value.empty)
				{
					if (!history.empty())
					{
						history.clear();
					}
					continue;
				}
				if (record.addedSincePass & bit)
				{
					history.clear();
				}
				if (!history.empty() && record.changeTick[i] != server.tick)
				{
					continue;
				}
				const void *value = ecs_get_id(w, entity, state.rules[i].value.id);
				if (!value)
				{
					continue;
				}
				if (!history.empty() && history.back().first == server.tick)
				{
					QuantizeValue(state.rules[i].value, value, history.back().second, context);
					continue;
				}
				// Ticks within the window, plus the newest older one (any baseline in the window
				// finds its value at or before it). An entry that falls out is reused (its buffers).
				std::pair<uint32_t, Lanes> entry;
				while (history.size() >= 2 && (!window || !TickNewer(history[1].first, server.tick - window)))
				{
					entry = std::move(history.front());
					history.pop_front();
				}
				entry.first = server.tick;
				QuantizeValue(state.rules[i].value, value, entry.second, context);
				history.push_back(std::move(entry));
			}
			if (!pure)
			{
				record.addedSincePass = 0;
			}
		};
		server.tokens.tick = server.tick;
		std::vector<flecs::entity_t> dirty(server.structureDirty.begin(), server.structureDirty.end());
		for (flecs::entity_t entity : server.valueDirty)
		{
			if (!server.structureDirty.count(entity))
			{
				dirty.push_back(entity);
			}
		}
		// Numbers on the executor's threads (each entity's own record; chunks of entities), then
		// the rest in order.
		static constexpr unsigned Chunk = 128; // static: the captureless job reads it (MSVC)
		if (server.config.executor && dirty.size() > Chunk)
		{
			struct Job
			{
				decltype(recordValues) *record;
				const std::vector<flecs::entity_t> *dirty;
			} job{&recordValues, &dirty};

			server.config.executor->ParallelFor(static_cast<unsigned int>((dirty.size() + Chunk - 1) / Chunk), [](void *context, unsigned int index)
			                                    {
				auto &j = *static_cast<Job *>(context);
				const std::size_t end = std::min<std::size_t>(j.dirty->size(), (index + 1) * std::size_t(Chunk));
				for (std::size_t i = index * std::size_t(Chunk); i < end; ++i){
					(*j.record)((*j.dirty)[i], true);
} }, &job);
		}
		else
		{
			for (flecs::entity_t entity : dirty)
			{
				recordValues(entity, true);
			}
		}
		for (flecs::entity_t entity : dirty)
		{
			recordValues(entity, false);
		}
	}
	// Token strings no recorded value uses any more are reclaimed now and then; the clients forget
	// ids given to new strings, so those get their new definitions.
	if (state.anyTokens)
	{
		if (server.tick % TokenSweepInterval == 0)
		{
			const uint32_t window = server.config.deltaHistoryTicks;
			server.tokens.Sweep(server.tick, std::max<uint32_t>(4 * window, TokenSweepInterval), [&](auto &&mark)
			                    {
				for (const auto &[entity, record] : server.entities){
					for (uint32_t i = 0; i < state.rules.size() && i < record.history.size(); ++i)
					{
						if (state.rules[i].value.tokenLanes.empty()){
							continue;
}
						for (const auto &[tick, lanes] : record.history[i]){
							for (uint32_t lane : state.rules[i].value.tokenLanes){
								if (lane < lanes.v.size()){
									mark(lanes.v[lane]);
}}}
					}
} });
			world.set(TokenStats{server.tokens.Live(), server.tokens.reuses});
		}
		for (uint32_t id : server.tokens.reused)
		{
			for (auto &[guid, client] : server.clients)
			{
				if (id < client.tokensKnown.size())
				{
					client.tokensKnown[id] = false;
				}
			}
		}
		server.tokens.reused.clear();
	}
	const std::vector<flecs::entity_t> structure = Sorted(server.structureDirty, authorityChanged);
	const std::vector<flecs::entity_t> visibility = Sorted(server.visibilityDirty, authorityChanged);
	const std::vector<flecs::entity_t> values = Sorted(server.valueDirty, {});
	// A changed value is offered to the clients that know the entity, and only to them (queued
	// here; each client's pass, possibly on another thread, takes its queue). With an executor,
	// one job per shard of clients: each reads every changed entity's knowers, in order, and
	// writes only to its own clients.
	{
		std::vector<std::pair<flecs::entity_t, const EntityRecord *>> offers;
		offers.reserve(values.size());
		size_t pairs = 0;
		for (flecs::entity_t entity : values)
		{
			auto record = server.entities.find(entity);
			if (record != server.entities.end() && !record->second.knownBy.empty())
			{
				offers.emplace_back(entity, &record->second);
				pairs += record->second.knownBy.size();
			}
		}

		struct OfferJob
		{
			const std::vector<std::pair<flecs::entity_t, const EntityRecord *>> *offers;
			uint32_t shards;
		} job{&offers, 1};

		auto offer = [](void *context, unsigned int shard)
		{
			const auto &j = *static_cast<OfferJob *>(context);
			for (const auto &[entity, record] : *j.offers)
			{
				for (const EntityRecord::Knower &knower : record->knownBy)
				{
					if (j.shards == 1 || knower.shard == shard)
					{
						knower.client->offered.push_back(entity);
					}
				}
			}
		};
		if (server.config.executor && pairs > 4096)
		{
			job.shards = OfferShards;
			server.config.executor->ParallelFor(OfferShards, offer, &job);
		}
		else
		{
			offer(&job, 0);
		}
	}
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
	server.anySendInterval = ecs_count_id(w, world.id<SendInterval>()) > 0;
	server.anyPriority = ecs_count_id(w, world.id<ReplicationPriority>()) > 0;
	if (fullScan)
	{
		all.reserve(server.entities.size());
		for (auto &entry : server.entities)
		{
			all.push_back(entry.first);
		}
		std::sort(all.begin(), all.end());
	}

	if (server.grid && server.config.executor)
	{
		std::vector<PeerGuid> guids;
		for (auto &[guid, client] : server.clients)
		{
			if (client.authorized && ecs_is_alive(w, client.entity) && flecs::entity(w, client.entity).has<InterestObserver>())
			{
				guids.push_back(guid);
			}
		}
		State::RefreshObservers(*server.grid, guids, *server.config.executor);
	}

	const PassContext pass{structure, visibility, values, fullScan ? &all : nullptr, authorityChanged};
	std::vector<ClientRecord *> serving;
	for (auto &[guid, client] : server.clients)
	{
		if (client.authorized)
		{
			serving.push_back(&client);
			if (server.config.componentStats && client.traffic.size() != state.rules.size())
			{
				client.traffic.resize(state.rules.size());
				for (uint32_t i = 0; i < state.rules.size(); ++i)
				{
					client.traffic[i].component = state.rules[i].value.id;
				}
			}
		}
	}

	// Each client's pass (its update, then its mutations) on the executor's threads when there is
	// one (and more than one client): a pass reads the shared records and the world and writes only
	// its client's state (the Replication Graph and the sharded replicon fork plan per connection
	// the same way).
	struct Job
	{
		flecs::world *world;
		State *state;
		const PassContext *pass;
		std::vector<ClientRecord *> *clients;
	} job{&world, &state, &pass, &serving};

	auto serve = [](void *context, unsigned int index)
	{
		auto &j = *static_cast<Job *>(context);
		ClientRecord &client = *(*j.clients)[index];
		ApplyAcks(client);
		ServeClient(*j.world, *j.state, client, *j.pass);
		ServeMutations(*j.world, *j.state, client);
	};
	if (server.config.executor && serving.size() > 1)
	{
		server.config.executor->ParallelFor(static_cast<unsigned int>(serving.size()), serve, &job);
	}
	else
	{
		for (unsigned int i = 0; i < serving.size(); ++i)
		{
			serve(&job, i);
		}
	}
	// Then the records learn which clients know them (offers of the next passes).
	for (ClientRecord *client : serving)
	{
		for (flecs::entity_t entity : client->knownRemoved)
		{
			auto record = server.entities.find(entity);
			if (record != server.entities.end())
			{
				Unknow(record->second, *client);
			}
		}
		for (flecs::entity_t entity : client->knownAdded)
		{
			auto record = server.entities.find(entity);
			if (record != server.entities.end())
			{
				record->second.knownBy.push_back({client, client->shard});
			}
		}
		client->knownRemoved.clear();
		client->knownAdded.clear();
		for (const auto &[entity, entered] : client->viewChanges)
		{
			state.events.push_back({client->entity, entered ? EventValue(EnteredView{entity}) : EventValue(LeftView{entity})});
		}
		client->viewChanges.clear();
	}
	for (auto &[guid, client] : server.clients)
	{
		if (ecs_is_alive(w, client.entity))
		{
			flecs::entity(w, client.entity).set(client.stats);
		}
	}
	if (server.config.componentStats)
	{
		// Per client, and summed over the clients connected now.
		ComponentTraffic total;
		total.components.resize(state.rules.size());
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			total.components[i].component = state.rules[i].value.id;
		}
		for (auto &[guid, client] : server.clients)
		{
			if (client.traffic.size() != total.components.size())
			{
				continue;
			}
			for (uint32_t i = 0; i < client.traffic.size(); ++i)
			{
				total.components[i].mutations += client.traffic[i].mutations;
				total.components[i].mutationBits += client.traffic[i].mutationBits;
				total.components[i].insertions += client.traffic[i].insertions;
				total.components[i].insertionBits += client.traffic[i].insertionBits;
			}
			if (ecs_is_alive(w, client.entity))
			{
				flecs::entity(w, client.entity).set(ComponentTraffic{client.traffic});
			}
		}
		world.set(std::move(total));
	}
	server.despawned.clear();
	for (flecs::entity_t entity : authorityChanged)
	{
		auto record = server.entities.find(entity);
		if (record != server.entities.end())
		{
			record->second.correction = false;
		}
	}
}
} // namespace detail
} // namespace ecs
} // namespace MafiaNet
