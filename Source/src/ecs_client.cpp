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
namespace ecs_client_detail
{
// Unacknowledged owner writes are forgotten after this long (they are resent anyway).
constexpr TimeMS OwnerPendingTimeoutMs = 5000;
// A simulation tick further than this from its target is snapped to it.
constexpr int32_t ResyncTicks = 8;
// With ClientConfig::stretchTime, a tick is repeated or skipped only past this drift.
constexpr int32_t StretchLimitTicks = 6;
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
	const double exact = timeline.serverTick + ping / client.tickMs + client.leadCorrection;
	const double target = std::ceil(exact) + client.config.inputMarginTicks;
	const uint32_t targetTick = WrapTick(target);
	const int32_t drift = static_cast<int32_t>(targetTick - timeline.simulationTick);
	// Stretching time: the fractional distance to the target (0.5 ticks ahead of the exact
	// target is centred), with a dead band, steers the game's step length within 10%.
	const bool stretch = client.config.stretchTime;
	if (stretch && client.simulationStarted)
	{
		// Ticks behind the centre of the target tick (wrap-safe: the integer drift plus where the
		// exact target falls within its tick).
		const double error = static_cast<double>(drift) + (exact - std::ceil(exact) + 0.5);
		const double behind = std::fabs(error) < 0.5 ? 0.0 : error;
		timeline.tickScale = std::clamp(1.0 - behind * 0.05, 0.9, 1.1);
	}
	else
		timeline.tickScale = 1.0;
	const int32_t limit = stretch ? StretchLimitTicks : 2;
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
	else if (drift >= limit)
	{
		++timeline.simulationTick; // catch up: this frame skips a tick
		++timeline.adjustedTicks;
	}
	else if (drift <= -limit)
	{
		--timeline.simulationTick; // slow down: this frame repeats the last tick
		++timeline.adjustedTicks;
	}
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

// Ticks of received values kept per component: the server's delta window (its baselines), twice
// (a datagram up to a window late still finds its baseline), and what prediction and
// interpolation look back at.
uint32_t KeepTicks(const ClientSide &client, const Rule &rule)
{
	uint32_t keep = 2 * client.deltaWindow + 2;
	if (rule.predicted || rule.interpolate.apply)
		keep = std::max(keep, client.config.historyCapacity);
	return keep;
}

// Inserts a received value in tick order (a late datagram's value goes before newer ones), then
// keeps the ticks within \a keepTicks of the newest plus the newest older one.
template <class T>
void InsertSample(std::deque<std::pair<uint32_t, T>> &history, uint32_t tick, T value, uint32_t keepTicks)
{
	auto it = history.end();
	while (it != history.begin())
	{
		auto before = std::prev(it);
		if (before->first == tick)
		{
			before->second = std::move(value);
			return;
		}
		if (TickNewer(tick, before->first))
			break;
		it = before;
	}
	history.insert(it, {tick, std::move(value)});
	const uint32_t newest = history.back().first;
	while (history.size() >= 2 && !TickNewer(history[1].first, newest - keepTicks))
		history.pop_front();
}

// A decoded value: set on the entity unless the mode or the entity's state says otherwise, then
// recorded as received at \a tick (moved into the history).
bool UseValue(flecs::world &world, State &state, uint64_t networkId, RemoteEntity &remote, uint32_t ruleIndex, Lanes &&lanes, uint32_t tick, ReadContext &context,
              ApplyMode mode, bool live)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const Rule &rule = state.rules[ruleIndex];
	bool ok = true;
	if (live)
	{
		const flecs::entity_t local = remote.local;
		const bool has = ecs_has_id(w, local, rule.value.id);
		const bool skip = (mode == ApplyMode::Mutation && !has) ||                                                             // a late mutation never brings back a removed component
		                  (remote.controlled && rule.options.writer == Writer::Owner && mode != ApplyMode::Correction && has); // the owner's own
		if (skip)
		{
		}
		else if (mode == ApplyMode::Mutation && rule.predicted && ecs_has_id(w, local, world.id<Predicted>()))
			client.rollbackChecks.push_back({networkId, tick}); // the prediction keeps its value: checked against it
		else
		{
			Scratch value(rule.value);
			ok = DequantizeValue(rule.value, lanes, value.Get(), context);
			if (ok)
			{
				Applying guard(client, local, rule.value.id);
				SetComponent(w, local, rule.value, value.Get());
			}
		}
	}
	if (ok && mode != ApplyMode::Correction)
	{
		remote.received.resize(state.rules.size());
		InsertSample(remote.received[ruleIndex], tick, std::move(lanes), KeepTicks(client, rule));
	}
	return ok;
}

// Values in full (against each type's defaults): a rule set, then each value. \a remote null:
// parsed and dropped.
bool ApplyInserted(flecs::world &world, State &state, uint64_t networkId, RemoteEntity *remote, BitStream &in, uint32_t tick, ReadContext &context, ApplyMode mode,
                   uint64_t &applied)
{
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	uint64_t mask;
	if (!ReadRuleSet(in, mask, ruleCount))
		return false;
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if (!(mask & (uint64_t(1) << i)))
			continue;
		const Rule &rule = state.rules[i];
		if (rule.value.empty)
		{
			if (remote)
			{
				ecs_add_id(world.c_ptr(), remote->local, rule.value.id);
				++applied;
			}
			continue;
		}
		Lanes lanes;
		if (!ReadDelta(rule.value, in, remote ? &rule.value.defaults : nullptr, lanes, context))
			return false;
		if (!remote)
			continue;
		if (!UseValue(world, state, networkId, *remote, i, std::move(lanes), tick, context, mode, true))
			return false;
		++applied;
	}
	return true;
}

flecs::entity_t Spawn(flecs::world &world, ClientSide &client, uint64_t networkId)
{
	auto &remote = client.remote[networkId];
	if (!remote.local || !ecs_is_alive(world.c_ptr(), remote.local))
		remote.local = world.entity().id();
	client.serverOf[remote.local] = networkId;
	flecs::entity(world, remote.local).set<Remote>({static_cast<uint32_t>(networkId)});
	return remote.local;
}

void Despawn(flecs::world &world, ClientSide &client, uint64_t networkId)
{
	auto found = client.remote.find(networkId);
	if (found == client.remote.end())
		return;
	client.serverOf.erase(found->second.local);
	client.controlled.erase(networkId);
	if (ecs_is_alive(world.c_ptr(), found->second.local))
		ecs_delete(world.c_ptr(), found->second.local);
	client.remote.erase(found);
	++client.stats.despawns;
}

// Reads ids written ascending as gaps.
struct GapReader
{
	uint64_t previous = 0;
	bool Read(BitStream &in, uint64_t &id)
	{
		uint64_t gap;
		if (!ReadGap(in, gap))
			return false;
		id = previous + gap + 1;
		previous = id;
		return id <= 0xffffffffull;
	}
};

bool ApplyAuthority(flecs::world &world, State &state, BitStream &in, uint32_t tick, ReadContext &context)
{
	auto &client = *state.client;
	uint64_t count;
	if (!ReadVarBits(in, count) || count > MaxListLength)
		return false;
	GapReader ids;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t networkId, epoch;
		bool owned, correction;
		if (!ids.Read(in, networkId) || !ReadVarBits(in, epoch) || epoch > 0xffffffffull || !in.Read(owned) || !in.Read(correction))
			return false;
		auto found = client.remote.find(networkId);
		const bool known = found != client.remote.end() && ecs_is_alive(world.c_ptr(), found->second.local);
		if (!known)
		{
			uint64_t ignored = 0;
			if (correction && !ApplyInserted(world, state, networkId, nullptr, in, tick, context, ApplyMode::Correction, ignored))
				return false;
			continue;
		}
		RemoteEntity &remote = found->second;
		flecs::entity entity(world, remote.local);
		remote.epoch = static_cast<uint32_t>(epoch);
		remote.inputs.clear();
		// A new epoch drops whatever this client wrote under the previous one.
		remote.ownerChange.assign(state.rules.size(), 0);
		remote.ownerAcked = 0;
		// The bookkeeping first: game observers of Controlled may write owner components at once.
		const bool wasControlled = remote.controlled;
		remote.controlled = owned;
		if (owned)
			client.controlled.insert(networkId);
		else
			client.controlled.erase(networkId);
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
			if (!ApplyInserted(world, state, networkId, &remote, in, tick, context, ApplyMode::Correction, applied))
				return false;
		}
	}
	return true;
}

bool ApplyUpdate(flecs::world &world, State &state, BitStream &in)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	uint32_t tick = 0;
	uint64_t despawns;
	if (!in.Read(tick) || !ReadVarBits(in, despawns) || despawns > MaxListLength)
		return false;
	GapReader despawnIds;
	for (uint64_t i = 0; i < despawns; ++i)
	{
		uint64_t networkId;
		if (!despawnIds.Read(in, networkId))
			return false;
		Despawn(world, client, networkId);
	}
	uint64_t changes;
	if (!ReadVarBits(in, changes) || changes > MaxListLength)
		return false;
	ReadContext context = State::MakeReadContext(w, &client, tick);
	GapReader changeIds;
	for (uint64_t i = 0; i < changes; ++i)
	{
		uint64_t networkId;
		bool spawn;
		if (!changeIds.Read(in, networkId) || !in.Read(spawn))
			return false;
		uint64_t removed = 0;
		if (!spawn && !ReadRuleSet(in, removed, ruleCount))
			return false;
		if (spawn)
		{
			Spawn(world, client, networkId);
			client.remote[networkId].mutationTick = tick;
			++client.stats.spawns;
		}
		else
		{
			auto found = client.remote.find(networkId);
			if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
				return false;
		}
		RemoteEntity &remote = client.remote[networkId];
		for (uint32_t r = 0; r < ruleCount; ++r)
		{
			if (!(removed & (uint64_t(1) << r)))
				continue;
			ecs_remove_id(w, remote.local, state.rules[r].value.id);
			if (r < remote.received.size())
				remote.received[r].clear();
			++client.stats.removals;
		}
		uint64_t applied = 0;
		if (!ApplyInserted(world, state, networkId, &remote, in, tick, context, spawn ? ApplyMode::Spawn : ApplyMode::Insert, applied))
			return false;
		if (!spawn)
			client.stats.insertions += applied;
	}
	if (!ApplyAuthority(world, state, in, tick, context))
		return false;
	client.lastUpdateTick = tick;
	client.receivedUpdate = true;
	SampleTick(world, client, tick);
	++client.stats.updateMessages;
	return true;
}

// The baseline value of a rule at \a tick: the newest value received at or before it.
const Lanes *BaseLanes(const RemoteEntity &remote, uint32_t rule, uint32_t tick)
{
	return rule < remote.received.size() ? SampleAtOrBefore(remote.received[rule], tick) : nullptr;
}

// \return false on malformed input.
bool ApplyMutation(flecs::world &world, State &state, BitStream &in, uint32_t tick, uint32_t index)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	uint64_t entities;
	if (!ReadVarBits(in, entities) || entities > MaxListLength)
		return false;
	ReadContext context = State::MakeReadContext(w, &client, tick);
	// The rule sets the entries name by index.
	uint64_t setCount;
	if (!ReadVarBits(in, setCount) || setCount == 0 || setCount > entities)
		return false;
	std::vector<uint64_t> ruleSets(static_cast<std::size_t>(setCount));
	for (uint64_t &set : ruleSets)
		if (!ReadRuleSet(in, set, ruleCount))
			return false;
	const unsigned setBits = setCount > 1 ? BitsFor(setCount - 1) : 0;
	uint64_t extrapolating = 0;
	for (uint32_t r = 0; r < ruleCount; ++r)
		if (state.rules[r].extrapolate)
			extrapolating |= uint64_t(1) << r;
	GapReader ids;
	uint32_t lastBase = 0, lastPrev = 0;
	for (uint64_t i = 0; i < entities; ++i)
	{
		uint64_t networkId, setIndex = 0;
		bool same;
		if (!ids.Read(in, networkId) || (setBits && !ReadBitsU(in, setIndex, setBits)) || setIndex >= setCount || !in.Read(same))
			return false;
		const uint64_t mask = ruleSets[static_cast<std::size_t>(setIndex)];
		const bool extrapolates = (mask & extrapolating) != 0;
		if (!same)
		{
			uint64_t baseGap, prevGap = 0;
			if (!ReadVarBits(in, baseGap) || baseGap > 0xffffffffull)
				return false;
			lastBase = baseGap ? tick - static_cast<uint32_t>(baseGap) : 0;
			if (baseGap && extrapolates && (!ReadVarBits(in, prevGap) || prevGap > 0xffffffffull))
				return false;
			lastPrev = baseGap && extrapolates && prevGap ? lastBase - static_cast<uint32_t>(prevGap) : 0;
		}
		const uint32_t base = lastBase;
		const uint32_t prev = extrapolates ? lastPrev : 0;
		const bool baseGap = base != 0;
		auto found = client.remote.find(networkId);
		RemoteEntity *remote = found != client.remote.end() && ecs_is_alive(w, found->second.local) ? &found->second : nullptr;
		// Despawned since: its values are parsed and dropped. Older than a mutation already
		// applied: recorded (a baseline the server may use) but not applied.
		const bool live = remote && TickNewer(tick, remote->mutationTick);
		// A stale datagram (older than what was applied) whose baseline was already dropped
		// carries nothing this client needs: parsed and dropped too.
		if (remote && !live && baseGap)
			for (uint32_t r = 0; r < ruleCount && remote; ++r)
			{
				if (!(mask & (uint64_t(1) << r)) || state.rules[r].value.empty)
					continue;
				const bool hasBase = r < remote->received.size() && SampleAtOrBefore(remote->received[r], base);
				const bool hasPrev = !prev || !state.rules[r].extrapolate || (r < remote->received.size() && SampleAtOrBefore(remote->received[r], prev));
				if (!hasBase || !hasPrev)
					remote = nullptr;
			}
		uint64_t applied = 0;
		for (uint32_t r = 0; r < ruleCount; ++r)
		{
			if (!(mask & (uint64_t(1) << r)) || state.rules[r].value.empty)
				continue;
			const ValueType &type = state.rules[r].value;
			Lanes extrapolated;
			const Lanes *against = remote ? &type.defaults : nullptr;
			if (remote && baseGap)
			{
				against = BaseLanes(*remote, r, base);
				if (!against)
					return false; // a baseline this client never received
				if (prev && state.rules[r].extrapolate)
				{
					const Lanes *older = BaseLanes(*remote, r, prev);
					if (!older)
						return false;
					extrapolated = Extrapolated(type, *older, prev, *against, base, tick);
					against = &extrapolated;
				}
			}
			Lanes lanes;
			if (!ReadDelta(type, in, against, lanes, context))
				return false;
			if (!remote)
				continue;
			if (!UseValue(world, state, networkId, *remote, r, std::move(lanes), tick, context, ApplyMode::Mutation, live))
				return false;
			++applied;
		}
		if (live)
		{
			remote->mutationTick = tick;
			client.stats.mutations += applied;
		}
	}
	SampleTick(world, client, tick);
	client.acks.push_back(index);
	++client.stats.mutationMessages;
	return true;
}

// The header after the kind: tick, the update it needs (0: none), the message index.
bool ReadMutationHeader(BitStream &in, uint32_t &tick, uint32_t &required, uint32_t &index)
{
	bool hasRequired;
	uint64_t gap = 0, idx;
	if (!in.Read(tick) || !in.Read(hasRequired) || (hasRequired && (!ReadVarBits(in, gap) || gap > 0xffffffffull)) || !ReadBitsU(in, idx, 16))
		return false;
	required = hasRequired ? tick - static_cast<uint32_t>(gap) : 0;
	index = static_cast<uint32_t>(idx);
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
		bool ok = ReadMutationHeader(in, tick, required, index);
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
		uint32_t window = 0;
		if (!in.Read(accepted) || !in.Read(serverHash) || client.state != ClientStatus::State::Connected)
			return;
		if (accepted && !in.Read(window))
			return;
		client.deltaWindow = std::min<uint32_t>(window, 1024);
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
		if (!ReadMutationHeader(in, tick, required, index))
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
			Encoded copy;
			if (!ReadEncoded(in, in.GetNumberOfUnreadBits(), copy))
				return;
			buffered.bits = copy.bits;
			buffered.bytes = std::move(copy.bytes);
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
		Scratch message(type.value);
		if (type.options.direction != Direction::ServerToClient || !ReadValue(type.value, message.Get(), in, context))
		{
			++client.stats.rejected;
			return;
		}
		const flecs::entity_t singleton = world.id<Client>();
		if (ecs_has_id(world.c_ptr(), singleton, singleton))
			EmitMessage(world, type, message.Get(), singleton, singleton);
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
	case Kind::Tokens:
	{
		// Definitions of the token ids the next records use; they come on the update channel,
		// so mutations sent after them wait for them like for an update.
		uint32_t tick;
		uint64_t count;
		if (!in.Read(tick) || !ReadVarBits(in, count) || count > MaxListLength)
		{
			++client.stats.rejected;
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			uint64_t id, size;
			std::string text;
			if (!ReadVarBits(in, id) || !ReadVarUInt(in, size) || size > MaxStringLength || size * 8 > in.GetNumberOfUnreadBits())
			{
				++client.stats.rejected;
				return;
			}
			text.resize(static_cast<std::size_t>(size));
			if ((size && !in.Read(&text[0], static_cast<unsigned int>(size))) || !client.tokens.Define(id, std::move(text)))
			{
				++client.stats.rejected;
				return;
			}
		}
		if (!client.receivedUpdate || TickNewer(tick, client.lastUpdateTick))
			client.lastUpdateTick = tick;
		client.receivedUpdate = true;
		DrainBuffered(world, state);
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

// The predicted remote entities, by server id.
std::vector<std::pair<uint64_t, flecs::entity_t>> PredictedEntities(flecs::world &world, ClientSide &client)
{
	std::vector<std::pair<uint64_t, flecs::entity_t>> entities;
	ForEachWith(world.c_ptr(), world.id<Predicted>(), [&](flecs::entity_t entity)
	            {
		auto server = client.serverOf.find(entity);
		if (server != client.serverOf.end() && flecs::entity(world, entity).has<Remote>())
			entities.emplace_back(server->second, entity); });
	return entities;
}

void RecordPredictions(flecs::world &world, State &state, const std::vector<std::pair<uint64_t, flecs::entity_t>> &entities, uint32_t tick)
{
	auto &client = *state.client;
	const uint32_t capacity = client.config.maxRollbackTicks + 8;
	const WriteContext context{world.c_ptr(), tick, &client.tokens};
	for (const auto &[serverEntity, local] : entities)
	{
		RemoteEntity &remote = client.remote[serverEntity];
		remote.predicted.resize(state.rules.size());
		for (uint32_t i = 0; i < state.rules.size(); ++i)
			if (state.rules[i].predicted && ecs_has_id(world.c_ptr(), local, state.rules[i].value.id))
			{
				Lanes lanes;
				QuantizeValue(state.rules[i].value, ecs_get_id(world.c_ptr(), local, state.rules[i].value.id), lanes, context);
				PushSample(remote.predicted[i], tick, std::move(lanes), capacity);
			}
	}
}

// The local inputs of every controlled entity for \a tick (recorded each frame by Send).
void RecordInputs(flecs::world &world, State &state, uint32_t tick)
{
	auto &client = *state.client;
	if (state.inputs.empty())
		return;
	const uint32_t capacity = client.config.maxRollbackTicks + std::max<uint32_t>(client.config.inputRedundancy, 1) + 8;
	const WriteContext context{world.c_ptr(), tick};
	for (uint64_t serverEntity : client.controlled)
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(world.c_ptr(), found->second.local))
			continue;
		RemoteEntity &remote = found->second;
		remote.inputs.resize(state.inputs.size());
		for (uint32_t i = 0; i < state.inputs.size(); ++i)
			if (ecs_has_id(world.c_ptr(), remote.local, state.inputs[i].value.id))
				PushSample(remote.inputs[i], tick, EncodeComponent(world.c_ptr(), remote.local, state.inputs[i].value, context), capacity);
	}
}

// Sets every controlled entity's input components to their recorded values for \a tick.
void RestoreInputs(flecs::world &world, State &state, uint32_t tick)
{
	auto &client = *state.client;
	ReadContext context = State::MakeReadContext(world.c_ptr(), &client, tick);
	for (uint64_t serverEntity : client.controlled)
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(world.c_ptr(), found->second.local))
			continue;
		const RemoteEntity &remote = found->second;
		for (uint32_t i = 0; i < remote.inputs.size(); ++i)
			if (const Encoded *input = SampleAtOrBefore(remote.inputs[i], tick))
			{
				EncodedReader in(*input);
				ApplyComponent(world.c_ptr(), remote.local, state.inputs[i].value, in, context);
			}
	}
}

// The game's SimulatePhase systems, in declaration order.
std::vector<flecs::entity_t> SimulateSystems(flecs::world &world)
{
	std::vector<flecs::entity_t> systems;
	ForEachWith(world.c_ptr(), world.id<SimulatePhase>(), [&](flecs::entity_t entity)
	            {
		if (ecs_has_id(world.c_ptr(), entity, EcsSystem) && !ecs_has_id(world.c_ptr(), entity, EcsDisabled))
			systems.push_back(entity); });
	std::sort(systems.begin(), systems.end(), [](flecs::entity_t a, flecs::entity_t b)
	          { return static_cast<uint32_t>(a) < static_cast<uint32_t>(b); });
	return systems;
}

// A prediction matches its confirmed value when every quantized lane is within one step: a
// restored (quantized) state simulates to values a rounding away from the server's.
bool Matches(const ValueType &type, const Lanes &predicted, const Lanes &confirmed)
{
	if (predicted.v.size() != confirmed.v.size() || predicted.v.size() != type.lanes.size())
		return false;
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		const uint64_t a = predicted.v[i], b = confirmed.v[i];
		switch (lane.kind)
		{
		case LaneKind::Fixed:
		case LaneKind::Signed:
		{
			const bool quantized = lane.source == LaneSource::QuantF32 || lane.source == LaneSource::QuantF64 || lane.source == LaneSource::ScaledF32 ||
			                       lane.source == LaneSource::ScaledF64 || lane.source == LaneSource::QuatPart;
			const int64_t d = static_cast<int64_t>(a - b);
			if (quantized ? (d > 1 || d < -1) : d != 0)
				return false;
			break;
		}
		case LaneKind::Blob:
			if (a >= predicted.blobs.size() || b >= confirmed.blobs.size() || !(predicted.blobs[a] == confirmed.blobs[b]))
				return false;
			break;
		default:
			if (a != b)
				return false;
			break;
		}
	}
	return true;
}

const Lanes *SampleAt(const std::vector<LaneHistory> &histories, uint32_t rule, uint32_t tick)
{
	if (rule >= histories.size())
		return nullptr;
	for (const auto &sample : histories[rule])
		if (sample.first == tick)
			return &sample.second;
	return nullptr;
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
		auto found = client.remote.find(check.networkId);
		if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
			continue;
		const RemoteEntity &remote = found->second;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (!state.rules[i].predicted || !ecs_has_id(w, remote.local, state.rules[i].value.id))
				continue;
			const Lanes *mine = SampleAt(remote.predicted, i, check.tick);
			const Lanes *theirs = SampleAt(remote.received, i, check.tick);
			if (!mine || !theirs || !Matches(state.rules[i].value, *mine, *theirs))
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
	const auto entities = PredictedEntities(world, client);
	const uint32_t current = timeline.simulationTick;
	const std::vector<flecs::entity_t> systems = SimulateSystems(world);
	const bool replay = !systems.empty() && TickNewer(current, from) && current - from <= client.config.maxRollbackTicks;
	const uint32_t restoreTick = replay ? from : timeline.latestServerTick;
	for (const auto &[serverEntity, local] : entities)
	{
		const RemoteEntity &remote = client.remote[serverEntity];
		ReadContext context = State::MakeReadContext(w, &client, restoreTick);
		for (uint32_t i = 0; i < state.rules.size() && i < remote.received.size(); ++i)
			if (state.rules[i].predicted && ecs_has_id(w, local, state.rules[i].value.id))
				if (const Lanes *value = SampleAtOrBefore(remote.received[i], restoreTick))
				{
					Scratch restored(state.rules[i].value);
					if (DequantizeValue(state.rules[i].value, *value, restored.Get(), context))
						SetComponent(w, local, state.rules[i].value, restored.Get());
				}
	}
	if (!replay)
		return;
	RecordPredictions(world, state, entities, from);
	timeline.rollingBack = true;
	for (uint32_t tick = from + 1; tick != current; ++tick)
	{
		world.ensure<Timeline>().simulationTick = tick;
		RestoreInputs(world, state, tick);
		for (flecs::entity_t system : systems)
			ecs_run(w, system, 0, nullptr);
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
		any = any || rule.interpolate.apply;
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
		for (uint32_t i = 0; i < state.rules.size() && i < remote.received.size(); ++i)
		{
			const Rule &rule = state.rules[i];
			const LaneHistory &samples = remote.received[i];
			if (!rule.interpolate.apply || samples.empty() || !ecs_has_id(w, remote.local, rule.value.id))
				continue;
			const std::pair<uint32_t, Lanes> *a = &samples.front(), *b = &samples.front();
			float fraction = 0;
			if (tick >= static_cast<double>(samples.back().first))
				a = b = &samples.back();
			else if (tick > static_cast<double>(samples.front().first))
			{
				std::size_t upper = 1;
				while (upper < samples.size() && static_cast<double>(samples[upper].first) < tick)
					++upper;
				a = &samples[upper - 1];
				b = &samples[upper];
				const double span = static_cast<double>(b->first - a->first);
				fraction = span > 0 ? static_cast<float>((tick - static_cast<double>(a->first)) / span) : 1.0f;
			}
			Scratch from(rule.value), to(rule.value);
			ReadContext contextA = State::MakeReadContext(w, &client, a->first);
			ReadContext contextB = State::MakeReadContext(w, &client, b->first);
			if (DequantizeValue(rule.value, a->second, from.Get(), contextA) && DequantizeValue(rule.value, b->second, to.Get(), contextB))
				rule.interpolate.apply(entity, from.Get(), to.Get(), fraction);
		}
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
			    ecs_has_id(w, remote.local, state.rules[i].value.id))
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
			EncodeComponent(w, remote.local, state.rules[i].value, payload, context);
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
	AppendStream(message, entries);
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
	BitStream value;
	for (uint64_t serverEntity : client.controlled)
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end())
			continue;
		RemoteEntity &remote = found->second;
		for (uint32_t i = 0; i < remote.inputs.size(); ++i)
		{
			auto &history = remote.inputs[i];
			if (history.empty())
				continue; // the game never set this input on this entity
			BitStream message;
			BeginRecord(message, Kind::Input);
			WriteVarUInt(message, i);
			WriteVarUInt(message, serverEntity);
			message.Write(newest);
			WriteVarUInt(message, count);
			// Newest first; an input equal to the one after it (the newer tick) is a single bit
			// (lightyear's SameAsPrecedent): held inputs cost almost nothing to repeat.
			const Encoded *newer = nullptr;
			for (uint32_t back = 0; back < count; ++back)
			{
				// A tick without its own input repeats the newest older one (or the oldest kept).
				const Encoded *input = SampleAtOrBefore(history, newest - back);
				if (!input)
					input = &history.front().second;
				const bool same = newer && *newer == *input;
				message.Write(same);
				if (!same)
				{
					value.Reset();
					AppendEncoded(value, *input);
					WriteFramed(message, value);
				}
				newer = input;
			}
			SendBits(state, message, Reliability::Unreliable, 0, client.server);
			++client.stats.inputs;
		}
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
		const flecs::entity_t event = rule.value.empty ? flecs::OnAdd : flecs::OnSet;
		auto observer = world.observer().with(rule.value.id).event(event).each([weak, ruleIndex](flecs::iter &it, size_t row)
		                                                                       {
			auto locked = weak.lock();
			if (!locked || locked->role != Role::Client)
				return;
			auto &client = *locked->client;
			const flecs::entity_t entity = it.entity(row).id();
			if (client.applyingEntity == entity && client.applyingComponent == locked->rules[ruleIndex].value.id)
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
using namespace ecs_client_detail;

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
		if (!in.Read(kind))
			return;
		if (kind & CompressedKind)
		{
			BitStream plain;
			if (!DecompressBits(in, plain))
			{
				++client.stats.rejected;
				return;
			}
			HandleRecord(world, state, packet, plain, static_cast<Kind>(kind & ~CompressedKind));
			return;
		}
		HandleRecord(world, state, packet, in, static_cast<Kind>(kind));
		return;
	}
	default:
		break;
	}
	if (!state.tap) // with a shared peer, its poller surfaces the packets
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
	if (const TimeMS now = GetTimeMS(); now - client.lastAliveMs >= AliveIntervalMs)
	{
		client.lastAliveMs = now;
		BitStream alive;
		BeginRecord(alive, Kind::Alive);
		SendBits(state, alive, Reliability::Unreliable, 0, client.server);
	}
	RecordPredictions(world, state, PredictedEntities(world, client), tick);
	RecordInputs(world, state, tick);
	if (!client.acks.empty())
	{
		BitStream ack;
		BeginRecord(ack, Kind::Ack);
		WriteVarUInt(ack, client.acks.size());
		for (uint32_t index : client.acks)
			WriteBitsU(ack, index, 16);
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
	world.set(client.stats);
}
}
}
}
