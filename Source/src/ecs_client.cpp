// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication, client half: applying updates and mutations, authority and owner writes,
// the timeline, inputs, prediction with rollback, and interpolation.

#include "ecs_internal.h"

#include "mafianet/get_time.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"

#include <cstring>
#include <algorithm>
#include <cmath>
#include <optional>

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
// The peak of an entity's lateness is forgotten by this many ticks per value received: a late
// value keeps the entity further back for a few seconds, not for good.
constexpr double LatePeakDecay = 1.0 / 64;

// A tick estimate as the 32-bit wrapping tick it stands for (any finite value, even one a
// hostile server's ticks pushed far out of range; NaN and infinities give 0).
uint32_t WrapTick(double tick)
{
	if (!std::isfinite(tick))
	{
		return 0;
	}
	double wrapped = std::fmod(std::floor(tick), 4294967296.0);
	if (wrapped < 0)
	{
		wrapped += 4294967296.0;
	}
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
	world.modified<ClientStatus>();
}

// Deletes what this client spawned in its prediction (adopted ones are remote entities, deleted
// with them). Deleting runs game observers, which may spawn predictions of their own: each batch is
// taken out of the lists before its entities go, until no prediction is left.
static void DeletePreSpawned(flecs::world_t *w, ClientSide &client)
{
	std::vector<ClientSide::PreSpawn> batch;
	std::vector<flecs::entity_t> repeats;
	while (!client.preSpawned.empty() || !client.preSpawnRepeats.empty())
	{
		batch.clear();
		repeats.clear();
		batch.swap(client.preSpawned);
		repeats.swap(client.preSpawnRepeats);
		for (const ClientSide::PreSpawn &entry : batch)
		{
			if (!entry.adopted && ecs_is_alive(w, entry.entity))
			{
				ecs_delete(w, entry.entity);
			}
		}
		for (flecs::entity_t repeat : repeats)
		{
			if (ecs_is_alive(w, repeat))
			{
				ecs_delete(w, repeat);
			}
		}
	}
}

void ResetSession(flecs::world &world, ClientSide &client)
{
	world.remove<SnapshotApplied>();
	DeletePreSpawned(world.c_ptr(), client);
	for (auto &[serverEntity, remote] : client.remote)
	{
		if (ecs_is_alive(world.c_ptr(), remote.local))
		{
			ecs_delete(world.c_ptr(), remote.local);
		}
	}
	client.remote.clear();
	for (DeferredDespawn &deferred : client.despawning)
	{
		if (ecs_is_alive(world.c_ptr(), deferred.remote.local))
		{
			ecs_delete(world.c_ptr(), deferred.remote.local);
		}
	}
	client.despawning.clear();
	client.orphans.clear();
	DeletePreSpawned(world.c_ptr(), client); // spawned by the observers of the deletions above
	client.interpolationClock = SlewedClock{};
	client.originClock = SlewedClock{};
	client.lastClockMs = 0;
	client.frameTicks = 0;
	world.remove_all<Placeholder>();
	client.buffered.clear();
	client.acks.clear();
	client.outgoing.clear();
	client.ownerPending.clear();
	client.rollbackChecks.clear();
	client.preSpawned.clear();
	client.preSpawnRepeats.clear();
	client.despawnRequests.clear();
	world.remove_all<PredictedDespawnTick>();
	client.despawnsContradicted.clear();
	client.frames.clear();
	client.framesBlended = false;
	client.localHistory.clear();
	client.lastUpdateTick = 0;
	client.receivedUpdate = false;
	client.timelineSamples = 0;
	client.tickMs = 0;
	client.tickSamples.clear();
	client.timelineFrame = client.sampleFrame = client.lateFrame = client.lateFrames = client.frameShift = 0;
	client.leadCorrection = 0;
	client.jitterTicks = 0;
	client.simulationStarted = false;
	world.set(Timeline{});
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
	{
		replicationTick.value = tick;
		world.modified<ReplicationTick>();
	}
	if (client.timelineSamples && !TickNewer(tick, client.lastSampleTick))
	{
		return;
	}
	// The ticks received in one frame are one observation: the newest of them.
	if (!client.tickSamples.empty() && client.sampleFrame == client.timelineFrame)
	{
		client.tickSamples.pop_back();
		for (auto &sample : client.tickSamples)
		{
			sample.first -= client.frameShift;
		}
	}
	client.frameShift = 0;
	const double error = client.tickMs > 0 ? static_cast<double>(tick) - (client.anchorTick + (now - client.anchorMs) / client.tickMs) : 0.0;
	const bool astray = client.timelineSamples > 2 && std::fabs(error) > 4 * ResyncTicks;
	// The server's ticks do not always follow its time: its game hitches and goes on from the
	// tick it was at, or runs the ticks it missed at once. This tick is then off the line of the
	// ticks received before, which say nothing wrong of the rate: they are moved onto the line
	// of this one. A tick ahead cannot be the network's doing; a tick behind is a late datagram
	// until the ticks stay behind.
	bool jumped = false, late = false;
	if (client.tickMs > 0 && client.tickSamples.size() >= SyncSamples)
	{
		const auto &last = client.tickSamples.back();
		const double off = static_cast<double>(static_cast<int32_t>(tick - last.first)) - (now - last.second) / client.tickMs;
		if (off < -ResyncTicks)
		{
			if (client.lateFrames == 0 || client.lateFrame != client.timelineFrame)
			{
				++client.lateFrames;
			}
			client.lateFrame = client.timelineFrame;
			late = true;
		}
		else
		{
			client.lateFrames = 0;
		}
		jumped = off > ResyncTicks || (late && (astray || client.lateFrames >= SyncSamples));
		if (jumped)
		{
			const uint32_t shift = static_cast<uint32_t>(static_cast<int32_t>(std::lround(off)));
			for (auto &sample : client.tickSamples)
			{
				sample.first += shift;
			}
			client.frameShift = shift;
			client.lateFrames = 0;
			late = false;
		}
	}
	else if (astray)
	{
		client.tickSamples.clear();
		jumped = true;
	}
	if (!late)
	{
		client.tickSamples.emplace_back(tick, now);
		client.sampleFrame = client.timelineFrame;
		while (client.tickSamples.size() > 128)
		{
			client.tickSamples.pop_front();
		}
		if (client.tickSamples.size() >= 2)
		{
			const auto &oldest = client.tickSamples.front();
			const double span = static_cast<double>(tick - oldest.first);
			const double measured = (now - oldest.second) / span;
			if (measured > 0)
			{
				client.tickMs = measured;
			}
		}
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
	// A tick that far behind says nothing until it is known which of the two it is.
	if (late)
	{
		return;
	}
	const double predicted = client.anchorTick + (now - client.anchorMs) / client.tickMs;
	const double behind = static_cast<double>(tick) - predicted;
	if (client.timelineSamples <= 2 || jumped || astray)
	{
		client.anchorTick = tick; // first estimate, or the server's tick jumped
		client.jitterTicks = 0;
	}
	else
	{
		client.anchorTick = predicted + behind * (behind > 0 ? 0.5 : 0.05);
		client.jitterTicks = client.jitterTicks * 0.9 + std::fabs(behind) * 0.1;
	}
	client.anchorMs = now;
}

// Ticks behind the server estimate every remote entity is presented at, at least.
double GlobalDelay(const ClientSide &client)
{
	return client.config.interpolationDelayTicks + 2.0 * client.jitterTicks;
}

// The server tick as received here now (Timeline::serverTick, at any moment of the frame).
double EstimatedServerTick(const ClientSide &client)
{
	return client.tickMs > 0 ? client.anchorTick + (NowMs() - client.anchorMs) / client.tickMs : static_cast<double>(client.lastSampleTick);
}

static void UpdateTimelineValues(flecs::world &world, State &state)
{
	auto &client = *state.client;
	auto &timeline = world.ensure<Timeline>();
	++client.timelineFrame;
	timeline.latestServerTick = client.lastSampleTick;
	timeline.tickMs = client.tickMs;
	timeline.synced = client.timelineSamples >= SyncSamples && client.tickMs > 0;
	const double now = NowMs();
	// Ticks elapsed since the last frame: what the slewed clocks advance by.
	client.frameTicks = client.lastClockMs > 0 && client.tickMs > 0 ? std::max(0.0, (now - client.lastClockMs) / client.tickMs) : 0.0;
	client.lastClockMs = now;
	if (!timeline.synced)
	{
		if (!client.simulationStarted)
		{
			timeline.simulationTick = client.lastSampleTick + 1;
		}
		timeline.serverTick = client.lastSampleTick;
		timeline.interpolationTick = client.lastSampleTick;
		timeline.interpolationScale = 1.0;
		return;
	}
	timeline.serverTick = client.anchorTick + (now - client.anchorMs) / client.tickMs;
	int ping = state.peer->GetAveragePing(ToGuid(client.server));
	if (ping < 0)
	{
		ping = 0;
	}
	// The interpolation clock follows the server estimate from its delay behind, and the origin
	// clock follows the server's present (the estimate lags it by the way here): both at a rate
	// close to 1, so that the estimate's corrections never show as steps.
	const double slew = std::clamp(client.config.interpolationSlew, 0.0, 0.5);
	bool snapped = false;
	timeline.interpolationScale = client.interpolationClock.Advance(timeline.serverTick - GlobalDelay(client), client.frameTicks, slew, ResyncTicks, snapped);
	timeline.interpolationTick = client.interpolationClock.value;
	if (snapped)
	{
		++timeline.interpolationResyncs;
		client.presentationRebase = true;
	}
	client.originClock.Advance(timeline.serverTick + ping / (2.0 * client.tickMs), client.frameTicks, slew, ResyncTicks, snapped);
	const double exact = timeline.serverTick + ping / client.tickMs + client.leadCorrection;
	// Input delay: inputs are for that many ticks ahead, so the simulation can be that many ticks
	// less far ahead for them to arrive as early. Never behind what the client receives: a value
	// must find the tick it is for already simulated.
	const double undelayed = std::ceil(exact) + client.config.inputMarginTicks;
	const double floorTick = std::ceil(timeline.serverTick) + 2;
	client.inputDelayApplied = state.delaying ? std::max(0.0, std::min<double>(client.config.inputDelayTicks, undelayed - floorTick)) : 0.0;
	const double target = undelayed - client.inputDelayApplied;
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
	{
		timeline.tickScale = 1.0;
	}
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
	Spawn, // a new entity: every value, live
	Insert, // components the entity did not have
	Mutation, // new values of components the entity has
	Correction // the server's values of owner-written components, adopted by their owner
};

// Ticks of received values kept per component: the server's delta window (its baselines), twice
// (a datagram up to a window late still finds its baseline), and what prediction and
// interpolation look back at.
uint32_t KeepTicks(const ClientSide &client, const Rule &rule)
{
	uint32_t keep = 2 * client.deltaWindow + 2;
	if (rule.predicted || rule.interpolate.apply)
	{
		keep = std::max(keep, client.config.historyCapacity);
	}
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
		{
			break;
		}
		it = before;
	}
	history.insert(it, {tick, std::move(value)});
	const uint32_t newest = history.back().first;
	while (history.size() >= 2 && !TickNewer(history[1].first, newest - keepTicks))
	{
		history.pop_front();
	}
}

// A decoded value: set on the entity unless the mode or the entity's state says otherwise, then
// recorded as received at \a tick (moved into the history).
// Keeps a value to present at its origin time, and what the entity's delay is sized from: how
// late the value is here, one entry per distinct origin time.
// Smallest distance between two values, in ticks, that says which way the newer one was reached
// (for curves and extrapolation). Origin times the server had to push forward are 1/16 tick
// apart: a direction read from them would be 16 times too fast.
constexpr double MinDirectionTicks = 0.25;

// Forgets what an entity presented (it starts again from the values to come). \a placed: its
// next first values are placed (Presentation::snapped); not for an entity the game was moving
// itself, which is where the game left it.
void ResetPresentation(RemoteEntity &remote, bool placed)
{
	remote.present.clear();
	remote.presentState.clear();
	remote.timing = {};
	remote.extraDelay = 0;
	remote.delayStarted = false;
	remote.wasPresented = false;
	remote.placeNext = placed;
}

// The clock entities are presented on was set (the server's tick jumped or wrapped): the times
// of the values kept mean nothing on the new one. Each component keeps its newest value, as one
// reached long ago, and is placed on it; delays are measured afresh.
void RebasePresentation(RemoteEntity &remote, double tick)
{
	for (auto &list : remote.present)
	{
		if (!list.empty())
		{
			PresentSample newest = std::move(list.back());
			newest.origin = tick - 1e9;
			newest.known = newest.origin - 1e9;
			newest.ownerDated = false;
			list.clear();
			list.push_back(std::move(newest));
		}
	}
	remote.presentState.assign(remote.present.size(), PresentState{});
	remote.timing = {};
	remote.extraDelay = 0;
	remote.delayStarted = false;
	remote.wasPresented = false;
	remote.placeNext = true;
}

void RecordPresent(ClientSide &client, RemoteEntity &remote, uint32_t ruleIndex, std::size_t ruleCount, const Lanes &lanes, uint32_t tick, double origin, bool ownerDated,
                   bool live)
{
	// A value dated far past the server's tick, in a message that is not the server's newest, is
	// from another time base (a datagram from before the server's tick wrapped): it would stay
	// ahead of everything for good. The newest message is where the server is, however far.
	const bool timedNow = client.tickMs > 0 && client.timelineSamples >= SyncSamples;
	if (timedNow && !TickNewer(tick, client.lastSampleTick) && origin - EstimatedServerTick(client) > static_cast<double>(std::max<uint32_t>(2, client.config.historyCapacity)))
	{
		return;
	}
	remote.present.resize(ruleCount);
	remote.presentState.resize(ruleCount);
	auto &list = remote.present[ruleIndex];
	PresentState &shown = remote.presentState[ruleIndex];
	if (list.empty() && !shown.hasReached && !remote.placeNext)
	{
		// The first value of an entity the game was moving: steered to, not placed.
		shown.hasReached = true;
		shown.reached = origin - 1e9;
	}
	// What an owner said in messages from before another owner took over is superseded.
	if (ownerDated && shown.handedOff && !TickNewer(tick, shown.handoffTick) && tick != shown.handoffTick)
	{
		return;
	}
	PresentTiming &timing = remote.timing[ownerDated ? 1 : 0];
	if (live && ownerDated && !list.empty() && list.back().ownerDated && origin < list.back().origin && TickNewer(tick, list.back().tick))
	{
		// A newer message whose owner dates it before the last values: another owner, on its own
		// time base (one owner's origin times only go forward). What the last owner said from then
		// on is superseded, and what is shown blends into the new owner's values.
		while (!list.empty() && list.back().ownerDated && list.back().origin >= origin)
		{
			list.pop_back();
		}
		shown.askedByHandoff = true;
		shown.handedOff = true;
		shown.handoffTick = tick;
		++client.stats.presentedHandoffs;
		timing = PresentTiming{};
	}
	else if (!list.empty() && origin > list.back().origin && remote.wasPresented && remote.presented > list.back().origin)
	{
		shown.askedByArrival = true; // it arrives while the entity is shown past its newest value
	}
	auto it = list.end();
	while (it != list.begin() && std::prev(it)->origin > origin)
	{
		--it;
	}
	if (it != list.begin() && std::prev(it)->origin == origin)
	{
		std::prev(it)->lanes = lanes;
		std::prev(it)->tick = tick;
		std::prev(it)->ownerDated = ownerDated;
		std::prev(it)->decoded.reset();
		std::prev(it)->mapped = false;
		std::prev(it)->serial = ++client.presentSerial;
	}
	else
	{
		list.insert(it, PresentSample{origin, tick, remote.wasPresented ? remote.presented : origin - 1e9, lanes, ownerDated, nullptr, false, ++client.presentSerial});
	}
	while (list.size() > std::max<std::size_t>(2, client.config.historyCapacity))
	{
		list.pop_front();
	}
	// Lateness beyond what a delay may cover is not a slow link: it is a value from before a rest
	// (an entity coming into view long after it last moved), or a frame that stalled.
	const bool timed = client.tickMs > 0 && client.timelineSamples >= SyncSamples;
	const double late = timed ? std::max(0.0, EstimatedServerTick(client) - origin) : 0.0;
	const bool measured = late <= client.config.interpolationMaxDelayTicks;
	if (measured)
	{
		timing.latePeak = std::max(timing.latePeak, late);
	}
	if (timing.count && origin <= timing.origins[timing.count - 1])
	{
		return; // the same update's other components, or a value older than one already here
	}
	if (measured)
	{
		timing.latePeak = std::max(late, timing.latePeak - LatePeakDecay);
	}
	timing.Record(origin);
}

// \a origin: when the entry's owner-written values were read by their owner, in ticks (\a dated;
// the message's tick without one); the server's values are dated by the message's tick.
bool UseValue(flecs::world &world, State &state, uint64_t networkId, RemoteEntity &remote, uint32_t ruleIndex, Lanes &&lanes, uint32_t tick, double origin, bool dated,
              ReadContext &context, ApplyMode mode, bool live)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const Rule &rule = state.rules[ruleIndex];
	bool ok = true;
	if (live)
	{
		const flecs::entity_t local = remote.local;
		const bool has = ecs_has_id(w, local, rule.value.id);
		const bool skip = (mode == ApplyMode::Mutation && !has) || // a late mutation never brings back a removed component
		                  (remote.controlled && rule.options.writer == Writer::Owner && mode != ApplyMode::Correction && has); // the owner's own
		if (skip)
		{
		}
		else if ((mode == ApplyMode::Mutation || (mode == ApplyMode::Spawn && has)) && rule.predicted && ecs_has_id(w, local, world.id<Predicted>()))
		{
			client.rollbackChecks.push_back({networkId, tick}); // the prediction keeps its value: checked against it
		}
		else
		{
			Scratch value(rule.value);
			ok = DequantizeValue(rule.value, lanes, value.Get(), context);
			if (ok)
			{
				Applying guard(client, local, rule.value.id);
				SetComponent(w, local, rule.value, value.Get());
			}
			// A value for the tick of a despawn this client predicted, or a later one: the server
			// still had the entity (one that is predicted is told by its rollback check).
			if (ok && mode == ApplyMode::Mutation)
			{
				if (const auto *despawned = flecs::entity(w, local).try_get<PredictedDespawnTick>(); despawned && !TickNewer(despawned->tick, tick))
				{
					client.despawnsContradicted.push_back(local);
				}
			}
		}
	}
	if (ok && mode != ApplyMode::Correction)
	{
		remote.received.resize(state.rules.size());
		if (rule.interpolate.apply && !remote.controlled)
		{
			const bool ownerDated = rule.options.writer == Writer::Owner && dated;
			RecordPresent(client, remote, ruleIndex, state.rules.size(), lanes, tick, ownerDated ? origin : static_cast<double>(tick), ownerDated, live);
		}
		InsertSample(remote.received[ruleIndex], tick, std::move(lanes), KeepTicks(client, rule));
	}
	return ok;
}

// Whether owner-written values have an origin time, and its age at the message's \a tick.
bool ReadOrigin(BitStream &in, uint32_t tick, double &origin, bool &dated)
{
	int64_t age;
	if (!ReadOriginAge(in, age))
	{
		return false;
	}
	dated = age >= 0;
	origin = age < 0 ? static_cast<double>(tick) : static_cast<double>(tick) - static_cast<double>(age) / OriginFraction;
	return true;
}

// Values in full (against each type's defaults): a rule set, then each value. \a remote null:
// parsed and dropped.
bool ApplyInserted(flecs::world &world, State &state, uint64_t networkId, RemoteEntity *remote, BitStream &in, uint32_t tick, ReadContext &context, ApplyMode mode,
                   uint64_t &applied)
{
	const uint32_t ruleCount = static_cast<uint32_t>(state.rules.size());
	uint64_t mask;
	if (!ReadRuleSet(in, mask, ruleCount))
	{
		return false;
	}
	double origin = static_cast<double>(tick);
	bool dated = false;
	if ((mask & state.client->ownerWriterMask) && !ReadOrigin(in, tick, origin, dated))
	{
		return false;
	}
	for (uint32_t i = 0; i < ruleCount; ++i)
	{
		if (!(mask & (uint64_t(1) << i)))
		{
			continue;
		}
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
		{
			return false;
		}
		if (!remote)
		{
			continue;
		}
		if (!UseValue(world, state, networkId, *remote, i, std::move(lanes), tick, origin, dated, context, mode, true))
		{
			return false;
		}
		++applied;
	}
	return true;
}

// The entity references in replicated components that name \a from name \a to instead (a placeholder
// made for an entity before its spawn, replaced by this client's prediction of it), written in
// place: \a changed gets each (entity, component) changed, for the caller to notify (OnSet) once
// its bookkeeping is consistent. References inside blobs (collections, opaque types) are not
// reached.
void RepointReferences(flecs::world &world, State &state, flecs::entity_t from, flecs::entity_t to, std::vector<std::pair<flecs::entity_t, flecs::id_t>> &changed)
{
	flecs::world_t *w = world.c_ptr();
	for (const Rule &rule : state.rules)
	{
		bool references = false;
		for (const Lane &lane : rule.value.lanes)
		{
			references = references || lane.source == LaneSource::EntityRef;
		}
		if (!references)
		{
			continue;
		}
		for (auto &[networkId, remote] : state.client->remote)
		{
			if (!ecs_is_alive(w, remote.local) || !ecs_has_id(w, remote.local, rule.value.id))
			{
				continue;
			}
			auto *bytes = static_cast<unsigned char *>(ecs_get_mut_id(w, remote.local, rule.value.id));
			bool repointed = false;
			for (const Lane &lane : rule.value.lanes)
			{
				if (lane.source == LaneSource::EntityRef)
				{
					ecs_entity_t named;
					std::memcpy(&named, bytes + lane.offset, sizeof named);
					if (named == from)
					{
						std::memcpy(bytes + lane.offset, &to, sizeof to);
						repointed = true;
					}
				}
			}
			if (repointed)
			{
				changed.emplace_back(remote.local, rule.value.id);
			}
		}
	}
}

// The entity this client spawned itself with the PreSpawned key (\a tick, \a salt), not adopted yet:
// it becomes the server's entity \a networkId, and \a predicted takes what it predicted (false:
// none, or the id names an entity the server already spawned). A placeholder made for the id
// (values named it before its spawn) gives way: what named it names the prediction. Nothing of the
// entry is kept across the calls that follow: they run game observers, which may spawn predictions.
bool Adopt(flecs::world &world, State &state, uint64_t networkId, uint32_t generation, uint32_t tick, uint64_t salt, std::vector<LaneHistory> &predicted)
{
	ClientSide &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	for (ClientSide::PreSpawn &entry : client.preSpawned)
	{
		if (entry.adopted || entry.tick != tick || entry.salt != salt || !ecs_is_alive(w, entry.entity))
		{
			continue;
		}
		flecs::entity_t placeholder = 0;
		auto found = client.remote.find(networkId);
		if (found != client.remote.end() && found->second.local && ecs_is_alive(w, found->second.local))
		{
			placeholder = found->second.local;
			if (ecs_has_id(w, placeholder, world.id<Remote>()))
			{
				return false; // spawned already: not a placeholder
			}
		}
		// Done with the entry before the placeholder goes: its deletion runs game observers.
		const flecs::entity_t adopted = entry.entity;
		entry.adopted = true;
		predicted = std::move(entry.predicted);
		entry.predicted.clear();
		std::vector<std::pair<flecs::entity_t, flecs::id_t>> changed;
		if (placeholder)
		{
			// What named an entity that had the index before, and never came, does not name this one.
			if (found->second.generation == generation)
			{
				RepointReferences(world, state, placeholder, adopted, changed);
			}
			ecs_delete(w, placeholder);
		}
		client.remote[networkId].local = adopted;
		client.remote[networkId].generation = generation;
		// The game hears of the references that moved, as of any value replication writes.
		for (const auto &[entity, component] : changed)
		{
			if (ecs_is_alive(w, entity) && ecs_has_id(w, entity, component))
			{
				Applying applying(client, entity, component);
				ecs_modified_id(w, entity, component);
			}
		}
		return true;
	}
	return false;
}

// \a childId no longer waits for \a parentId.
static void ForgetOrphan(ClientSide &client, uint64_t parentId, uint64_t childId)
{
	auto waiting = client.orphans.equal_range(parentId);
	for (auto it = waiting.first; it != waiting.second;)
	{
		it = it->second == childId ? client.orphans.erase(it) : std::next(it);
	}
}

// \a entity is \a of or one of its ancestors. Bounded by \a limit steps.
static bool IsSelfOrAncestor(flecs::world_t *w, flecs::entity_t entity, flecs::entity_t of, size_t limit)
{
	for (flecs::entity_t at = of; at && limit; at = ecs_get_parent(w, at), --limit)
	{
		if (at == entity)
		{
			return true;
		}
	}
	return limit == 0;
}

// Puts the entity of \a childId under its server parent when that one is spawned here; until it
// is, the child has no parent and waits for it (orphans). Returns false, leaving the child without
// a parent, when the parent is the child or below it: Flecs recurses forever on a ChildOf cycle.
// The server's hierarchy has none, but within one update the client reads a child going under its
// own child before it reads that one leaving it (a swap); the caller tries again after the update.
bool AttachParent(flecs::world &world, ClientSide &client, uint64_t childId)
{
	flecs::world_t *w = world.c_ptr();
	auto child = client.remote.find(childId);
	if (child == client.remote.end() || !ecs_is_alive(w, child->second.local))
	{
		return true;
	}
	const flecs::entity_t local = child->second.local;
	bool attached = true;
	if (child->second.hasParent)
	{
		auto parent = client.remote.find(child->second.parent);
		if (parent != client.remote.end() && ecs_is_alive(w, parent->second.local) && ecs_has_id(w, parent->second.local, world.id<Remote>()))
		{
			if (!IsSelfOrAncestor(w, local, parent->second.local, client.remote.size() + 1))
			{
				ecs_add_pair(w, local, EcsChildOf, parent->second.local);
				return true;
			}
			attached = false;
		}
		else
		{
			client.orphans.emplace(child->second.parent, childId);
		}
	}
	if (ecs_has_pair(w, local, EcsChildOf, EcsWildcard))
	{
		ecs_remove_pair(w, local, EcsChildOf, EcsWildcard);
	}
	return attached;
}

// Before the local entity of \a networkId is deleted: the children this client still keeps (they
// are not despawned with it) are taken from under it, since Flecs deletes children with their
// parent, and wait for it to be spawned again. Children despawned too go with it.
// The kept entities are looked for below children that go too (one despawned with its parent and
// lingering under it: Flecs would delete what is under that one as well).
static void CollectKept(flecs::world_t *w, const ClientSide &client, flecs::entity_t local, std::vector<std::pair<flecs::entity_t, uint64_t>> &kept, uint32_t depth = 0)
{
	ecs_iter_t it = ecs_children(w, local);
	while (ecs_children_next(&it))
	{
		for (int32_t i = 0; i < it.count; ++i)
		{
			if (const NetworkId server = ServerIdOf(client, it.entities[i]); server.value)
			{
				kept.emplace_back(it.entities[i], server.Index());
			}
			else if (depth < MaxHierarchyDepth)
			{
				CollectKept(w, client, it.entities[i], kept, depth + 1);
			}
		}
	}
}

void DetachChildren(flecs::world_t *w, ClientSide &client, flecs::entity_t local, uint64_t networkId)
{
	std::vector<std::pair<flecs::entity_t, uint64_t>> kept;
	CollectKept(w, client, local, kept);
	for (const auto &[child, childId] : kept)
	{
		// It waits for its own parent: \a networkId, or the despawned one in between.
		auto remote = client.remote.find(childId);
		const uint64_t parentId = remote != client.remote.end() && remote->second.hasParent ? remote->second.parent : networkId;
		ecs_remove_pair(w, child, EcsChildOf, EcsWildcard);
		ForgetOrphan(client, parentId, childId);
		client.orphans.emplace(parentId, childId);
	}
}

flecs::entity_t Spawn(flecs::world &world, ClientSide &client, uint64_t networkId, uint32_t generation)
{
	// The id is back while its last despawn still waits: that one ends now.
	for (auto it = client.despawning.begin(); it != client.despawning.end();)
	{
		if (it->networkId != networkId)
		{
			++it;
			continue;
		}
		if (ecs_is_alive(world.c_ptr(), it->remote.local))
		{
			DetachChildren(world.c_ptr(), client, it->remote.local, networkId);
			ecs_delete(world.c_ptr(), it->remote.local);
		}
		it = client.despawning.erase(it);
	}
	auto &remote = client.remote[networkId];
	ResetPresentation(remote, true);
	// A placeholder made for an entity that had the index before, and never came: not this one.
	if (remote.local && remote.generation != generation && ecs_is_alive(world.c_ptr(), remote.local))
	{
		ecs_delete(world.c_ptr(), remote.local);
		remote.local = 0;
	}
	if (!remote.local || !ecs_is_alive(world.c_ptr(), remote.local))
	{
		remote.local = world.entity().id();
	}
	remote.generation = generation;
	const flecs::entity_t local = remote.local;
	flecs::entity(world, local).remove<Placeholder>();
	flecs::entity(world, local).set<Remote>({NetworkId::Of(static_cast<uint32_t>(networkId), generation).value});
	// The children that waited for it.
	auto waiting = client.orphans.equal_range(networkId);
	if (waiting.first != waiting.second)
	{
		std::vector<uint64_t> children;
		for (auto it = waiting.first; it != waiting.second; ++it)
		{
			children.push_back(it->second);
		}
		client.orphans.erase(waiting.first, waiting.second);
		for (uint64_t childId : children)
		{
			auto child = client.remote.find(childId);
			if (child != client.remote.end() && child->second.hasParent && child->second.parent == networkId && ecs_is_alive(world.c_ptr(), child->second.local))
			{
				ecs_add_pair(world.c_ptr(), child->second.local, EcsChildOf, local);
			}
		}
	}
	return local;
}

// \a tick: of the update that despawns it. An entity being interpolated is presented in the
// past: it stays (Despawning) until what is presented reaches the despawn.
void Despawn(flecs::world &world, ClientSide &client, uint64_t networkId, uint32_t tick)
{
	auto found = client.remote.find(networkId);
	if (found == client.remote.end())
	{
		return;
	}
	RemoteEntity &remote = found->second;
	if (remote.hasParent)
	{
		ForgetOrphan(client, remote.parent, networkId);
	}
	if (ecs_is_alive(world.c_ptr(), remote.local))
	{
		flecs::entity entity(world, remote.local);
		bool presented = false;
		for (const auto &list : remote.present)
		{
			presented = presented || !list.empty();
		}
		if (presented && world.get<Timeline>().synced && !remote.controlled && !entity.has<Predicted>())
		{
			entity.add<Despawning>();
			DeferredDespawn deferred;
			deferred.networkId = networkId;
			deferred.at = static_cast<double>(tick);
			deferred.remote = std::move(remote);
			client.despawning.push_back(std::move(deferred));
		}
		else
		{
			DetachChildren(world.c_ptr(), client, remote.local, networkId);
			ecs_delete(world.c_ptr(), remote.local);
		}
	}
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
		{
			return false;
		}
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
	{
		return false;
	}
	GapReader ids;
	for (uint64_t i = 0; i < count; ++i)
	{
		uint64_t networkId, epoch;
		bool owned, correction;
		if (!ids.Read(in, networkId) || !ReadVarBits(in, epoch) || epoch > 0xffffffffull || !in.Read(owned) || !in.Read(correction))
		{
			return false;
		}
		auto found = client.remote.find(networkId);
		const bool known = found != client.remote.end() && ecs_is_alive(world.c_ptr(), found->second.local);
		if (!known)
		{
			uint64_t ignored = 0;
			if (correction && !ApplyInserted(world, state, networkId, nullptr, in, tick, context, ApplyMode::Correction, ignored))
			{
				return false;
			}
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
		if (owned != wasControlled)
		{
			ResetPresentation(remote, false); // the game moved it, or will: nothing shown carries over
			entity.remove<Presentation>(); // said how it was shown before
			// Nor does what was presented: it would stay, frozen, on an entity no longer presented
			// that way (what presents it now sets it again).
			for (const Rule &rule : state.rules)
			{
				if (rule.interpolate.withdraw)
				{
					rule.interpolate.withdraw(entity);
				}
			}
		}
		if (owned && !wasControlled)
		{
			entity.add<Controlled>();
			if (client.config.predictControlled)
			{
				entity.add<Predicted>();
			}
		}
		else if (!owned && wasControlled)
		{
			entity.remove<Controlled>();
			if (client.config.predictControlled)
			{
				entity.remove<Predicted>();
			}
		}
		if (correction)
		{
			uint64_t applied = 0;
			if (!ApplyInserted(world, state, networkId, &remote, in, tick, context, ApplyMode::Correction, applied))
			{
				return false;
			}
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
	{
		return false;
	}
	GapReader despawnIds;
	for (uint64_t i = 0; i < despawns; ++i)
	{
		uint64_t networkId;
		if (!despawnIds.Read(in, networkId))
		{
			return false;
		}
		Despawn(world, client, networkId, tick);
	}
	uint64_t changes;
	if (!ReadVarBits(in, changes) || changes > MaxListLength)
	{
		return false;
	}
	ReadContext context = State::MakeReadContext(w, &client, tick);
	GapReader changeIds;
	std::vector<uint64_t> cyclic; // children whose parent was below them when read
	for (uint64_t i = 0; i < changes; ++i)
	{
		uint64_t networkId;
		bool spawn;
		if (!changeIds.Read(in, networkId) || !in.Read(spawn))
		{
			return false;
		}
		uint64_t removed = 0;
		if (!spawn && !ReadRuleSet(in, removed, ruleCount))
		{
			return false;
		}
		bool preSpawned = false, recycled = false;
		uint64_t salt = 0, age = 0, generation = 0;
		if (spawn && (!in.Read(recycled) || (recycled && (!ReadVarBits(in, generation) || generation == 0 || generation > NetworkId::MaxGeneration))))
		{
			return false;
		}
		if (spawn && (!in.Read(preSpawned) || (preSpawned && (!ReadVarBits(in, salt) || !ReadVarBits(in, age) || age > 0xffffffffull))))
		{
			return false;
		}
		// Its parent (a network id): on a spawn, and when it changed.
		bool parentChanged = spawn, hasParent = false;
		uint64_t parent = 0;
		if ((!spawn && !in.Read(parentChanged)) || (parentChanged && (!in.Read(hasParent) || (hasParent && (!ReadVarBits(in, parent) || parent > 0xffffffffull)))))
		{
			return false;
		}
		if (spawn)
		{
			std::vector<LaneHistory> predicted;
			const bool adopted = preSpawned && Adopt(world, state, networkId, static_cast<uint32_t>(generation), tick - static_cast<uint32_t>(age), salt, predicted);
			Spawn(world, client, networkId, static_cast<uint32_t>(generation));
			client.remote[networkId].mutationTick = tick;
			if (adopted)
			{
				// Ours: it goes on being predicted, and the server's values are checked against what
				// was predicted for their tick.
				client.remote[networkId].predicted = std::move(predicted);
				ecs_add_id(w, client.remote[networkId].local, world.id<Predicted>());
			}
			++client.stats.spawns;
		}
		else
		{
			auto found = client.remote.find(networkId);
			if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
			{
				return false;
			}
		}
		if (parentChanged)
		{
			RemoteEntity &child = client.remote[networkId];
			if (child.hasParent) // it may have waited for the parent it had
			{
				ForgetOrphan(client, child.parent, networkId);
			}
			child.hasParent = hasParent;
			child.parent = parent;
			if (!AttachParent(world, client, networkId))
			{
				cyclic.push_back(networkId);
			}
		}
		RemoteEntity &remote = client.remote[networkId];
		for (uint32_t r = 0; r < ruleCount; ++r)
		{
			if (!(removed & (uint64_t(1) << r)))
			{
				continue;
			}
			ecs_remove_id(w, remote.local, state.rules[r].value.id);
			if (r < remote.received.size())
			{
				remote.received[r].clear();
			}
			if (r < remote.present.size())
			{
				remote.present[r].clear();
			}
			if (r < remote.presentState.size())
			{
				remote.presentState[r] = PresentState{};
			}
			++client.stats.removals;
		}
		uint64_t applied = 0;
		if (!ApplyInserted(world, state, networkId, &remote, in, tick, context, spawn ? ApplyMode::Spawn : ApplyMode::Insert, applied))
		{
			return false;
		}
		if (!spawn)
		{
			client.stats.insertions += applied;
		}
	}
	// The whole update read, the server's hierarchy is whole again: a cycle left now is the server's
	// (malformed), and the child stays without a parent.
	for (uint64_t childId : cyclic)
	{
		AttachParent(world, client, childId);
	}
	if (!ApplyAuthority(world, state, in, tick, context))
	{
		return false;
	}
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
	{
		return false;
	}
	ReadContext context = State::MakeReadContext(w, &client, tick);
	// The rule sets the entries name by index.
	uint64_t setCount;
	if (!ReadVarBits(in, setCount) || setCount == 0 || setCount > entities)
	{
		return false;
	}
	std::vector<uint64_t> ruleSets(static_cast<std::size_t>(setCount));
	for (uint64_t &set : ruleSets)
	{
		if (!ReadRuleSet(in, set, ruleCount))
		{
			return false;
		}
	}
	const unsigned setBits = setCount > 1 ? BitsFor(setCount - 1) : 0;
	uint64_t extrapolating = 0;
	for (uint32_t r = 0; r < ruleCount; ++r)
	{
		if (state.rules[r].extrapolate)
		{
			extrapolating |= uint64_t(1) << r;
		}
	}
	GapReader ids;
	uint32_t lastBase = 0, lastPrev = 0;
	for (uint64_t i = 0; i < entities; ++i)
	{
		uint64_t networkId, setIndex = 0;
		bool same;
		if (!ids.Read(in, networkId) || (setBits && !ReadBitsU(in, setIndex, setBits)) || setIndex >= setCount || !in.Read(same))
		{
			return false;
		}
		const uint64_t mask = ruleSets[static_cast<std::size_t>(setIndex)];
		const bool extrapolates = (mask & extrapolating) != 0;
		if (!same)
		{
			uint64_t baseGap, prevGap = 0;
			if (!ReadVarBits(in, baseGap) || baseGap > 0xffffffffull)
			{
				return false;
			}
			lastBase = baseGap ? tick - static_cast<uint32_t>(baseGap) : 0;
			if (baseGap && extrapolates && (!ReadVarBits(in, prevGap) || prevGap > 0xffffffffull))
			{
				return false;
			}
			lastPrev = baseGap && extrapolates && prevGap ? lastBase - static_cast<uint32_t>(prevGap) : 0;
		}
		double origin = static_cast<double>(tick);
		bool dated = false;
		if ((mask & client.ownerWriterMask) && !ReadOrigin(in, tick, origin, dated))
		{
			return false;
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
		{
			for (uint32_t r = 0; r < ruleCount && remote; ++r)
			{
				if (!(mask & (uint64_t(1) << r)) || state.rules[r].value.empty)
				{
					continue;
				}
				const bool hasBase = r < remote->received.size() && SampleAtOrBefore(remote->received[r], base);
				const bool hasPrev = !prev || !state.rules[r].extrapolate || (r < remote->received.size() && SampleAtOrBefore(remote->received[r], prev));
				if (!hasBase || !hasPrev)
				{
					remote = nullptr;
				}
			}
		}
		uint64_t applied = 0;
		for (uint32_t r = 0; r < ruleCount; ++r)
		{
			if (!(mask & (uint64_t(1) << r)) || state.rules[r].value.empty)
			{
				continue;
			}
			const ValueType &type = state.rules[r].value;
			Lanes extrapolated;
			const Lanes *against = remote ? &type.defaults : nullptr;
			if (remote && baseGap)
			{
				against = BaseLanes(*remote, r, base);
				if (!against)
				{
					return false; // a baseline this client never received
				}
				if (prev && state.rules[r].extrapolate)
				{
					const Lanes *older = BaseLanes(*remote, r, prev);
					if (!older)
					{
						return false;
					}
					extrapolated = Extrapolated(type, *older, prev, *against, base, tick);
					against = &extrapolated;
				}
			}
			Lanes lanes;
			if (!ReadDelta(type, in, against, lanes, context))
			{
				return false;
			}
			if (!remote)
			{
				continue;
			}
			if (!UseValue(world, state, networkId, *remote, r, std::move(lanes), tick, origin, dated, context, ApplyMode::Mutation, live))
			{
				return false;
			}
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

static void Reject(State &state, RecordKind kind, flecs::entity_t type = 0)
{
	++state.client->stats.rejected;
	state.Report(state.clientSingleton, state.client->reports, RecordRejected{kind, false, type});
}

// The header after the kind: tick, the update it needs (0: none), the message index.
bool ReadMutationHeader(BitStream &in, uint32_t &tick, uint32_t &required, uint32_t &index)
{
	bool hasRequired;
	uint64_t gap = 0, idx;
	if (!in.Read(tick) || !in.Read(hasRequired) || (hasRequired && (!ReadVarBits(in, gap) || gap > 0xffffffffull)) || !ReadBitsU(in, idx, 16))
	{
		return false;
	}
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
		{
			Reject(state, RecordKind::Mutation);
		}
		it = client.buffered.erase(it);
	}
}

void HandleRecord(flecs::world &world, State &state, const Packet &packet, BitStream &in, Kind kind)
{
	auto &client = *state.client;
	if (ToPeerGuid(packet.guid) != client.server)
	{
		return;
	}
	if (kind != Kind::HelloResult && client.state != ClientStatus::State::Authorized)
	{
		return;
	}
	switch (kind)
	{
	case Kind::HelloResult:
	{
		uint8_t accepted;
		uint64_t serverHash;
		uint32_t window = 0;
		if (!in.Read(accepted) || !in.Read(serverHash) || client.state != ClientStatus::State::Connected)
		{
			return;
		}
		if (accepted && !in.Read(window))
		{
			return;
		}
		client.deltaWindow = std::min<uint32_t>(window, 1024);
		if (!accepted && state.Watches<ProtocolMismatch>())
		{
			state.events.push_back({state.clientSingleton, ProtocolMismatch{serverHash, state.hash}});
		}
		SetStatus(world, client, accepted ? ClientStatus::State::Authorized : ClientStatus::State::Rejected);
		return;
	}
	case Kind::Update:
		if (!ApplyUpdate(world, state, in))
		{
			Reject(state, RecordKind::Update);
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
			Reject(state, RecordKind::Mutation);
			return;
		}
		if (required && (!client.receivedUpdate || TickNewer(required, client.lastUpdateTick)))
		{
			if (client.buffered.size() >= client.config.maxBufferedMutations)
			{
				client.buffered.pop_front();
			}
			BufferedMutation buffered;
			buffered.requiredUpdateTick = required;
			in.SetReadOffset(start);
			Encoded copy;
			if (!ReadEncoded(in, in.GetNumberOfUnreadBits(), copy))
			{
				return;
			}
			buffered.bits = copy.bits;
			buffered.bytes = std::move(copy.bytes);
			client.buffered.push_back(std::move(buffered));
			return;
		}
		if (!ApplyMutation(world, state, in, tick, index))
		{
			Reject(state, RecordKind::Mutation);
		}
		return;
	}
	case Kind::Message:
	{
		uint64_t index;
		if (!ReadVarUInt(in, index) || index >= state.messages.size())
		{
			Reject(state, RecordKind::Message);
			return;
		}
		const MessageType &type = state.messages[index];
		ReadContext context = State::MakeReadContext(world.c_ptr(), &client, client.lastUpdateTick);
		Scratch message(type.value);
		if (type.options.direction != Direction::ServerToClient || !ReadValue(type.value, message.Get(), in, context))
		{
			Reject(state, RecordKind::Message, type.value.id);
			return;
		}
		const flecs::entity_t singleton = world.id<Client>();
		if (ecs_has_id(world.c_ptr(), singleton, singleton))
		{
			EmitMessage(world, type, message.Get(), singleton, singleton);
		}
		return;
	}
	case Kind::OwnerAck:
	{
		uint64_t count;
		if (!ReadVarUInt(in, count) || count > MaxListLength)
		{
			Reject(state, RecordKind::Acknowledgement);
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			uint32_t sequence = 0;
			if (!in.Read(sequence))
			{
				Reject(state, RecordKind::Acknowledgement);
				return;
			}
			auto pending = client.ownerPending.find(sequence);
			if (pending == client.ownerPending.end())
			{
				continue;
			}
			for (uint64_t serverEntity : pending->second.entities)
			{
				auto remote = client.remote.find(serverEntity);
				if (remote != client.remote.end() && TickNewer(pending->second.clock, remote->second.ownerAcked))
				{
					remote->second.ownerAcked = pending->second.clock;
				}
			}
			client.ownerPending.erase(pending);
		}
		return;
	}
	case Kind::Tick:
	{
		uint32_t tick = 0;
		if (in.Read(tick))
		{
			SampleTick(world, client, tick);
		}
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
			Reject(state, RecordKind::Tokens);
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			uint64_t id, size;
			std::string text;
			if (!ReadVarBits(in, id) || !ReadVarUInt(in, size) || size > MaxStringLength || size * 8 > in.GetNumberOfUnreadBits())
			{
				Reject(state, RecordKind::Tokens);
				return;
			}
			text.resize(static_cast<std::size_t>(size));
			if ((size && !in.Read(&text[0], static_cast<unsigned int>(size))) || !client.tokens.Define(id, std::move(text)))
			{
				Reject(state, RecordKind::Tokens);
				return;
			}
		}
		if (!client.receivedUpdate || TickNewer(tick, client.lastUpdateTick))
		{
			client.lastUpdateTick = tick;
		}
		client.receivedUpdate = true;
		DrainBuffered(world, state);
		return;
	}
	case Kind::Snapshot:
		world.add<SnapshotApplied>();
		return;
	case Kind::InputLead:
	{
		// How far ahead the client's inputs arrived at worst lately: steer it to the margin.
		int32_t lead;
		if (!in.Read(lead))
		{
			return;
		}
		// Late inputs are repeated by the server: catch up at once. Early ones only cost latency:
		// ease off slowly, and not at all within a two-tick band, so the tick stays steady.
		const int32_t margin = static_cast<int32_t>(client.config.inputMarginTicks);
		// The part of an input delay the simulation tick could not take makes the inputs early by
		// as much: that is the delay's doing, not a lead to give back.
		if (state.delaying)
		{
			lead -= static_cast<int32_t>(static_cast<double>(client.config.inputDelayTicks) - client.inputDelayApplied);
		}
		if (lead < margin)
		{
			client.leadCorrection += margin - lead;
		}
		else if (lead > margin + 2)
		{
			client.leadCorrection -= 0.5;
		}
		client.leadCorrection = std::max(-64.0, std::min(64.0, client.leadCorrection));
		return;
	}
	default:
		Reject(state, RecordKind::Unknown);
		return;
	}
}

void KeepPacket(flecs::world &world, const Packet &packet)
{
	ReceivedPacket kept;
	kept.guid = ToPeerGuid(packet.guid);
	kept.address = packet.systemAddress;
	kept.data.assign(packet.data, packet.data + packet.length);
	kept.disconnectCause = packet.disconnectCause;
	world.ensure<ReceivedPackets>().packets.push_back(std::move(kept));
	world.modified<ReceivedPackets>();
}

// -------------------------------------------------------------------------------------------
// Prediction and interpolation
// -------------------------------------------------------------------------------------------

// The predicted remote entities, by server id.
std::vector<std::pair<uint64_t, flecs::entity_t>> PredictedEntities(flecs::world &world, ClientSide &client)
{
	std::vector<std::pair<uint64_t, flecs::entity_t>> entities;
	ForEachMatch(world.c_ptr(), client.predictedQuery, [&](const ecs_iter_t &it, int32_t row)
	             {
		const auto *remote = static_cast<const Remote *>(ecs_field_w_size(&it, sizeof(Remote), 1));
		entities.emplace_back(NetworkId{remote[row].networkId}.Index(), it.entities[row]); });
	return entities;
}

// The server ids of the remote entities this client controls (Controlled).
std::vector<uint64_t> ControlledEntities(flecs::world_t *w, const ClientSide &client)
{
	std::vector<uint64_t> entities;
	ForEachMatch(w, client.controlledQuery, [&](const ecs_iter_t &it, int32_t row)
	             {
		const auto *remote = static_cast<const Remote *>(ecs_field_w_size(&it, sizeof(Remote), 1));
		entities.push_back(NetworkId{remote[row].networkId}.Index()); });
	return entities;
}

// Records the Predict components of \a local for \a tick into \a histories.
void RecordPredicted(flecs::world &world, State &state, flecs::entity_t local, std::vector<LaneHistory> &histories, uint32_t tick)
{
	auto &client = *state.client;
	const uint32_t capacity = client.config.maxRollbackTicks + 8;
	const WriteContext context{world.c_ptr(), tick, &client.tokens};
	histories.resize(state.rules.size());
	for (uint32_t i = 0; i < state.rules.size(); ++i)
	{
		if (state.rules[i].predicted && ecs_has_id(world.c_ptr(), local, state.rules[i].value.id))
		{
			Lanes lanes;
			QuantizeValue(state.rules[i].value, ecs_get_id(world.c_ptr(), local, state.rules[i].value.id), lanes, context);
			PushSample(histories[i], tick, std::move(lanes), capacity);
		}
	}
}

// Keeps \a value (null: the component is absent) as of \a tick. Samples from \a tick on are
// replaced (a replay records its ticks again); the storage of what is dropped is reused, so an
// entity that goes on being predicted allocates nothing.
static void KeepLocal(std::vector<ClientSide::LocalSample> &samples, const LocalRule &rule, uint32_t tick, const void *value, uint32_t capacity)
{
	std::unique_ptr<Scratch> storage;
	while (!samples.empty() && static_cast<int32_t>(samples.back().tick - tick) >= 0)
	{
		if (samples.back().value)
		{
			storage = std::move(samples.back().value);
		}
		samples.pop_back();
	}
	// Still absent: the sample that said so stands. (The first one is kept: a component the
	// prediction adds later was absent before.)
	if (!value && !samples.empty() && samples.back().absent)
	{
		return;
	}
	if (samples.size() >= capacity)
	{
		if (!storage)
		{
			storage = std::move(samples.front().value);
		}
		samples.erase(samples.begin());
	}
	if (value)
	{
		if (!storage)
		{
			storage = std::make_unique<Scratch>(rule.value);
		}
		storage->Assign(value);
	}
	samples.push_back({tick, std::move(storage), !value});
}

// Records the PredictLocal components of what is predicted for \a tick: the Predicted entities,
// the entities this client spawned, and the singletons.
static void RecordLocal(flecs::world &world, State &state, const std::vector<std::pair<uint64_t, flecs::entity_t>> &entities, uint32_t tick)
{
	if (state.localRules.empty())
	{
		return;
	}
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const uint32_t capacity = client.config.maxRollbackTicks + 8;
	auto record = [&](flecs::entity_t entity, bool singleton)
	{
		auto kept = client.localHistory.find(entity);
		for (uint32_t i = 0; i < state.localRules.size(); ++i)
		{
			const LocalRule &rule = state.localRules[i];
			if (rule.singleton != singleton || (singleton && rule.value.id != entity))
			{
				continue;
			}
			const void *value = ecs_get_id(w, entity, rule.value.id);
			if (kept == client.localHistory.end())
			{
				kept = client.localHistory.emplace(entity, ClientSide::LocalEntity{}).first;
			}
			kept->second.rules.resize(state.localRules.size());
			KeepLocal(kept->second.rules[i], rule, tick, value, capacity);
		}
		if (kept != client.localHistory.end())
		{
			kept->second.seen = client.localGeneration;
		}
	};
	for (const auto &[serverEntity, local] : entities)
	{
		record(local, false);
	}
	for (const ClientSide::PreSpawn &entry : client.preSpawned)
	{
		if (!entry.adopted && ecs_is_alive(w, entry.entity))
		{
			record(entry.entity, false);
		}
	}
	for (const LocalRule &rule : state.localRules)
	{
		if (rule.singleton)
		{
			record(rule.value.id, true);
		}
	}
}

// A rollback to \a from: the PredictLocal state goes back to what it was then (a value, or the
// component's absence). What was first recorded later is left as it is.
static void RestoreLocal(flecs::world &world, State &state, uint32_t from)
{
	auto &client = *state.client;
	if (client.localHistory.empty())
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();

	// Collected first: setting and removing run game observers.
	struct Restored
	{
		flecs::entity_t entity;
		uint32_t rule;
		const void *value; // null: absent
	};

	std::vector<Restored> restored;
	for (auto &[entity, kept] : client.localHistory)
	{
		for (uint32_t i = 0; i < kept.rules.size(); ++i)
		{
			for (auto sample = kept.rules[i].rbegin(); sample != kept.rules[i].rend(); ++sample)
			{
				if (static_cast<int32_t>(sample->tick - from) <= 0)
				{
					restored.push_back({entity, i, sample->absent ? nullptr : sample->value->Get()});
					break;
				}
			}
		}
	}
	for (const Restored &entry : restored)
	{
		if (!ecs_is_alive(w, entry.entity))
		{
			continue;
		}
		const ValueType &type = state.localRules[entry.rule].value;
		if (entry.value)
		{
			ecs_set_id(w, entry.entity, type.id, static_cast<std::size_t>(type.info->size), entry.value);
		}
		else if (ecs_has_id(w, entry.entity, type.id))
		{
			ecs_remove_id(w, entry.entity, type.id);
		}
	}
}

void RecordPredictions(flecs::world &world, State &state, const std::vector<std::pair<uint64_t, flecs::entity_t>> &entities, uint32_t tick)
{
	auto &client = *state.client;
	for (const auto &[serverEntity, local] : entities)
	{
		RecordPredicted(world, state, local, client.remote[serverEntity].predicted, tick);
	}
	// And the entities this client spawned that the server has not confirmed yet.
	for (ClientSide::PreSpawn &entry : client.preSpawned)
	{
		if (!entry.adopted && ecs_is_alive(world.c_ptr(), entry.entity))
		{
			RecordPredicted(world, state, entry.entity, entry.predicted, tick);
		}
	}
	RecordLocal(world, state, entities, tick);
}

// Deletes what this client spawned itself that the server has not spawned in time, and forgets
// adopted keys once no replay can run their tick again.
void ExpirePreSpawned(flecs::world &world, ClientSide &client)
{
	// Deleting runs game observers, which may spawn predictions: entries are taken out of the
	// lists before their entities go, and the lists are indexed, never iterated, across it.
	flecs::world_t *w = world.c_ptr();
	std::vector<flecs::entity_t> repeats;
	repeats.swap(client.preSpawnRepeats);
	for (flecs::entity_t repeat : repeats)
	{
		if (ecs_is_alive(w, repeat))
		{
			ecs_delete(w, repeat);
		}
	}
	const uint32_t latest = world.get<Timeline>().latestServerTick;
	auto &list = client.preSpawned;
	for (std::size_t i = 0; i < list.size();)
	{
		const ClientSide::PreSpawn &entry = list[i];
		const bool alive = ecs_is_alive(w, entry.entity);
		bool expired;
		if (entry.adopted)
		{
			expired = TickNewer(latest, entry.tick + client.config.predictionTimeoutTicks + client.config.maxRollbackTicks);
		}
		else
		{
			expired = !alive || TickNewer(latest, entry.tick + client.config.predictionTimeoutTicks);
		}
		if (!expired)
		{
			++i;
			continue;
		}
		const flecs::entity_t entity = !entry.adopted && alive ? entry.entity : 0;
		list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
		if (entity)
		{
			ecs_delete(w, entity);
		}
	}
}

// A rollback to \a from: what this client spawned after it is deleted (the replay spawns it
// again), the rest is restored to what it predicted for \a from. Deleting and restoring run game
// observers, which may spawn predictions: the list is indexed, never iterated, across them, and
// what they spawn (after the entries there were) is left alone.
void RewindPreSpawned(flecs::world &world, State &state, uint32_t from)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	ReadContext context = State::MakeReadContext(w, &client, from);
	std::size_t end = client.preSpawned.size();
	for (std::size_t i = 0; i < end;)
	{
		const flecs::entity_t entity = client.preSpawned[i].entity;
		if (client.preSpawned[i].adopted || !ecs_is_alive(w, entity))
		{
			++i;
			continue;
		}
		if (TickNewer(client.preSpawned[i].tick, from))
		{
			client.preSpawned.erase(client.preSpawned.begin() + static_cast<std::ptrdiff_t>(i));
			--end;
			ecs_delete(w, entity);
			continue;
		}
		for (uint32_t r = 0; r < state.rules.size() && r < client.preSpawned[i].predicted.size(); ++r)
		{
			if (state.rules[r].predicted && ecs_has_id(w, entity, state.rules[r].value.id))
			{
				if (const Lanes *value = SampleAtOrBefore(client.preSpawned[i].predicted[r], from))
				{
					Scratch restored(state.rules[r].value);
					if (DequantizeValue(state.rules[r].value, *value, restored.Get(), context))
					{
						SetComponent(w, entity, state.rules[r].value, restored.Get());
					}
				}
			}
		}
		++i;
	}
}

// The local inputs of every controlled entity for \a tick (recorded each frame by Send).
// How many ticks of inputs an entity keeps: what a rollback replays, what a message repeats, and
// the ticks an input delay records ahead.
static uint32_t InputCapacity(const ClientSide &client)
{
	return client.config.maxRollbackTicks + std::max<uint32_t>(client.config.inputRedundancy, 1) + client.config.inputDelayTicks + 8;
}

void RecordInputs(flecs::world &world, State &state, uint32_t tick)
{
	auto &client = *state.client;
	if (state.inputs.empty() || state.delaying)
	{
		return; // with an input delay they were recorded before the simulation (ClientDelayInputs)
	}
	const uint32_t capacity = InputCapacity(client);
	const WriteContext context{world.c_ptr(), tick};
	// Where the others are presented now (InputStatus::viewTick).
	const double viewTick = world.get<Timeline>().interpolationTick;
	for (uint64_t serverEntity : ControlledEntities(world.c_ptr(), client))
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(world.c_ptr(), found->second.local))
		{
			continue;
		}
		RemoteEntity &remote = found->second;
		remote.inputs.resize(state.inputs.size());
		for (uint32_t i = 0; i < state.inputs.size(); ++i)
		{
			if (ecs_has_id(world.c_ptr(), remote.local, state.inputs[i].value.id))
			{
				PushSample(remote.inputs[i], tick, EncodeComponent(world.c_ptr(), remote.local, state.inputs[i].value, context), capacity);
			}
		}
		PushSample(remote.viewTicks, tick, viewTick, capacity);
	}
}

// Sets every controlled entity's input components to their recorded values for \a tick.
void RestoreInputs(flecs::world &world, State &state, uint32_t tick)
{
	auto &client = *state.client;
	ReadContext context = State::MakeReadContext(world.c_ptr(), &client, tick);
	for (uint64_t serverEntity : ControlledEntities(world.c_ptr(), client))
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(world.c_ptr(), found->second.local))
		{
			continue;
		}
		const RemoteEntity &remote = found->second;
		for (uint32_t i = 0; i < remote.inputs.size(); ++i)
		{
			if (const Encoded *input = SampleAtOrBefore(remote.inputs[i], tick))
			{
				EncodedReader in(*input);
				ApplyComponent(world.c_ptr(), remote.local, state.inputs[i].value, in, context);
			}
		}
	}
}

// Sets every controlled entity's input components to the newest input recorded: what the game
// wrote last. With an input delay the components held the simulated tick's input meanwhile, and
// the game reads its own back between frames.
static void RestoreNewestInputs(flecs::world &world, State &state)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	const std::vector<uint64_t> controlled = ControlledEntities(w, client); // observers run below
	for (uint64_t serverEntity : controlled)
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
		{
			continue;
		}
		const flecs::entity_t local = found->second.local;
		for (uint32_t i = 0; i < state.inputs.size(); ++i)
		{
			// Looked up each time: applying a value runs game observers, which may change the map.
			auto remote = client.remote.find(serverEntity);
			if (remote == client.remote.end() || i >= remote->second.inputs.size() || remote->second.inputs[i].empty() || !ecs_is_alive(w, local))
			{
				continue;
			}
			const Encoded newest = remote->second.inputs[i].back().second;
			ReadContext context = State::MakeReadContext(w, &client, remote->second.inputs[i].back().first);
			EncodedReader in(newest);
			ApplyComponent(w, local, state.inputs[i].value, in, context);
		}
	}
}

// The order Flecs' pipeline runs the systems of a phase in: by their whole id.
static int PipelineOrder(flecs::entity_t a, const void *, flecs::entity_t b, const void *)
{
	return (a > b) - (a < b);
}

// The game's SimulatePhase systems, in the order world.progress() runs them.
std::vector<flecs::entity_t> SimulateSystems(flecs::world &world, const State &state)
{
	std::vector<flecs::entity_t> systems;
	const flecs::entity_t delayInputs = state.delaySystem; // the library's own: not the game's
	ForEachMatch(world.c_ptr(), state.client->simulateQuery, [&](const ecs_iter_t &it, int32_t row)
	             {
		if (it.entities[row] != delayInputs){
			systems.push_back(it.entities[row]);
} });
	return systems;
}

// A prediction matches its confirmed value when every quantized lane is within one step: a
// restored (quantized) state simulates to values a rounding away from the server's.
bool Matches(const ValueType &type, const Lanes &predicted, const Lanes &confirmed)
{
	if (predicted.v.size() != confirmed.v.size() || predicted.v.size() != type.lanes.size())
	{
		return false;
	}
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
			{
				return false;
			}
			break;
		}
		case LaneKind::Blob:
			if (a >= predicted.blobs.size() || b >= confirmed.blobs.size() || !(predicted.blobs[a] == confirmed.blobs[b]))
			{
				return false;
			}
			break;
		default:
			if (a != b)
			{
				return false;
			}
			break;
		}
	}
	return true;
}

const Lanes *SampleAt(const std::vector<LaneHistory> &histories, uint32_t rule, uint32_t tick)
{
	if (rule >= histories.size())
	{
		return nullptr;
	}
	for (const auto &sample : histories[rule])
	{
		if (sample.first == tick)
		{
			return &sample.second;
		}
	}
	return nullptr;
}

// A rule of a Predicted entity is presented with corrections: it is predicted and has a lerp.
bool Corrects(const ClientSide &client, const Rule &rule)
{
	return client.config.correctionTicks > 0 && rule.predicted && rule.interpolate.mix && rule.interpolate.present &&
	       !(rule.value.info->hooks.flags & ECS_TYPE_HOOK_COPY_ILLEGAL); // the prediction is copied to be shown
}

// What rule \a ruleIndex of a Predicted entity shows at simulation tick \a tick: the prediction plus
// what is left of the last rollback's error. With the lerp alone: shown = mix(T, T + from - to, k),
// T + from - to = mix(to, mix(T, from, 1/2), 2).
void CorrectedValue(flecs::world_t *w, const ClientSide &client, const RemoteEntity &remote, const Rule &rule, uint32_t ruleIndex, uint32_t tick, Scratch &out)
{
	const void *value = ecs_get_id(w, remote.local, rule.value.id);
	out.Assign(value);
	if (ruleIndex >= remote.corrections.size() || !remote.corrections[ruleIndex].from)
	{
		return;
	}
	const RemoteEntity::Correction &correction = remote.corrections[ruleIndex];
	const double elapsed = static_cast<double>(static_cast<int32_t>(tick - correction.tick));
	const double left = std::min(1.0, 1.0 - elapsed / client.config.correctionTicks);
	if (!(left > 0))
	{
		return;
	}
	Scratch half(rule.value), whole(rule.value);
	rule.interpolate.mix(value, correction.from->Get(), 0.5f, half.Get());
	rule.interpolate.mix(correction.to->Get(), half.Get(), 2.0f, whole.Get());
	rule.interpolate.mix(value, whole.Get(), static_cast<float>(left), out.Get());
}

// A despawn this client predicted did not happen: the entity is back.
static void UndoDespawn(flecs::world &world, flecs::entity_t entity)
{
	flecs::world_t *w = world.c_ptr();
	if (!ecs_is_alive(w, entity))
	{
		return;
	}
	ecs_remove_id(w, entity, world.id<PredictedDespawn>());
	ecs_enable(w, entity, true);
}

// Predicted despawns the server has not done in time are undone; those of entities gone (the
// server's despawn came) are forgotten.
// The entities whose predicted despawn is kept (PredictedDespawnTick), with that tick.
static std::vector<std::pair<flecs::entity_t, uint32_t>> PredictedDespawns(flecs::world &world, const ClientSide &client)
{
	std::vector<std::pair<flecs::entity_t, uint32_t>> despawns;
	ForEachMatch(world.c_ptr(), client.despawnTickQuery, [&](const ecs_iter_t &it, int32_t row)
	             {
		const auto *kept = static_cast<const PredictedDespawnTick *>(ecs_field_w_size(&it, sizeof(PredictedDespawnTick), 0));
		despawns.emplace_back(it.entities[row], kept[row].tick); });
	return despawns;
}

void ExpirePredictedDespawns(flecs::world &world, ClientSide &client)
{
	flecs::world_t *w = world.c_ptr();
	std::vector<flecs::entity_t> undo;
	// Each undone despawn lets its tick go at once: neither a repeat in the list nor the query
	// below sees it again.
	for (flecs::entity_t entity : client.despawnsContradicted)
	{
		if (ecs_is_alive(w, entity) && flecs::entity(w, entity).has<PredictedDespawnTick>())
		{
			flecs::entity(w, entity).remove<PredictedDespawnTick>();
			undo.push_back(entity);
		}
	}
	client.despawnsContradicted.clear();
	const uint32_t latest = world.get<Timeline>().latestServerTick;
	for (const auto &[entity, tick] : PredictedDespawns(world, client))
	{
		if (TickNewer(latest, tick + client.config.predictionTimeoutTicks))
		{
			flecs::entity(w, entity).remove<PredictedDespawnTick>();
			undo.push_back(entity);
		}
	}
	for (flecs::entity_t entity : undo) // runs game observers: once the ticks are let go
	{
		UndoDespawn(world, entity);
	}
}

// Records that \a entity's \a component (0: its despawn) differed at \a tick, once per rollback (its reports are
// the ones from \a first on), with the oldest tick.
static void ReportMisprediction(State &state, std::size_t first, flecs::entity_t entity, flecs::entity_t component, uint32_t tick)
{
	if (!state.Watches<Mispredicted>())
	{
		return;
	}
	for (std::size_t i = first; i < state.events.size(); ++i)
	{
		auto &reported = std::get<Mispredicted>(state.events[i].value);
		if (reported.entity == entity && reported.component == component)
		{
			reported.tick = TickNewer(reported.tick, tick) ? tick : reported.tick;
			return;
		}
	}
	state.Report(state.clientSingleton, state.client->mispredictions, Mispredicted{entity, component, tick, false});
}

void Rollback(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.rollbackChecks.empty())
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();
	auto &timeline = world.ensure<Timeline>();
	// The oldest confirmed tick whose value differs from what was predicted for it.
	bool mismatch = false;
	uint32_t from = 0;
	std::vector<flecs::entity_t> contradicted; // predicted despawns the server's values contradict
	const bool report = state.Watches<Mispredicted>(); // every difference is looked for, not the first of an entity
	const std::size_t firstReport = state.events.size();
	for (const RollbackCheck &check : client.rollbackChecks)
	{
		auto found = client.remote.find(check.networkId);
		if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
		{
			continue;
		}
		const RemoteEntity &remote = found->second;
		// A value for a tick at or after a despawn this client predicted: the server still had it.
		if (const auto *despawned = flecs::entity(w, remote.local).try_get<PredictedDespawnTick>(); despawned && !TickNewer(despawned->tick, check.tick))
		{
			contradicted.push_back(remote.local);
			ReportMisprediction(state, firstReport, remote.local, 0, check.tick);
			if (!mismatch || TickNewer(from, check.tick))
			{
				from = check.tick;
			}
			mismatch = true;
			continue;
		}
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (!state.rules[i].predicted || !ecs_has_id(w, remote.local, state.rules[i].value.id))
			{
				continue;
			}
			// Only what the server sent for that tick is compared: a component that did not change
			// has no value then, which says nothing against the prediction.
			const Lanes *theirs = SampleAt(remote.received, i, check.tick);
			if (!theirs)
			{
				continue;
			}
			const Lanes *mine = SampleAt(remote.predicted, i, check.tick);
			if (!mine || !Matches(state.rules[i].value, *mine, *theirs))
			{
				if (!mismatch || TickNewer(from, check.tick))
				{
					from = check.tick;
				}
				mismatch = true;
				if (!report)
				{
					break;
				}
				ReportMisprediction(state, firstReport, remote.local, state.rules[i].value.id, check.tick);
			}
		}
	}
	client.rollbackChecks.clear();
	if (!mismatch)
	{
		return;
	}
	const auto entities = PredictedEntities(world, client);
	const uint32_t current = timeline.simulationTick;
	const std::vector<flecs::entity_t> systems = SimulateSystems(world, state);
	const bool replay = !systems.empty() && TickNewer(current, from) && current - from <= client.config.maxRollbackTicks;
	for (std::size_t i = firstReport; i < state.events.size(); ++i)
	{
		std::get<Mispredicted>(state.events[i].value).replayed = replay;
	}
	const uint32_t restoreTick = replay ? from : timeline.latestServerTick;
	// Despawns predicted after the restored tick are undone when the ticks are replayed (the replay
	// despawns again what it still despawns), and those the server contradicted in any case.
	std::vector<flecs::entity_t> undo;
	for (const auto &[entity, tick] : PredictedDespawns(world, client))
	{
		if ((replay && TickNewer(tick, from)) || std::find(contradicted.begin(), contradicted.end(), entity) != contradicted.end())
		{
			undo.push_back(entity);
		}
	}
	for (flecs::entity_t entity : undo)
	{
		flecs::entity(w, entity).remove<PredictedDespawnTick>();
	}
	for (flecs::entity_t entity : undo) // game observers run: once the ticks are let go
	{
		UndoDespawn(world, entity);
	}

	// What was shown last frame (simulation tick current - 1), to join from.
	struct Shown
	{
		uint64_t serverEntity;
		uint32_t rule;
		std::shared_ptr<Scratch> value;
	};

	std::vector<Shown> shown;
	for (const auto &[serverEntity, local] : entities)
	{
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (Corrects(client, state.rules[i]) && ecs_has_id(w, local, state.rules[i].value.id))
			{
				auto value = std::make_shared<Scratch>(state.rules[i].value);
				CorrectedValue(w, client, client.remote[serverEntity], state.rules[i], i, current - 1, *value);
				shown.push_back({serverEntity, i, std::move(value)});
			}
		}
	}
	for (const auto &[serverEntity, local] : entities)
	{
		const RemoteEntity &remote = client.remote[serverEntity];
		ReadContext context = State::MakeReadContext(w, &client, restoreTick);
		for (uint32_t i = 0; i < state.rules.size() && i < remote.received.size(); ++i)
		{
			if (state.rules[i].predicted && ecs_has_id(w, local, state.rules[i].value.id))
			{
				if (const Lanes *value = SampleAtOrBefore(remote.received[i], restoreTick))
				{
					Scratch restored(state.rules[i].value);
					if (DequantizeValue(state.rules[i].value, *value, restored.Get(), context))
					{
						SetComponent(w, local, state.rules[i].value, restored.Get());
					}
				}
			}
		}
	}
	if (replay)
	{
		RewindPreSpawned(world, state, from);
		RestoreLocal(world, state, from);

		// Predicted entities the server spawned after the restored tick (a shot adopted since) did
		// not exist in the first ticks replayed: they sit out the replay (disabled) until the tick
		// of their first confirmed value, and start from it.
		struct Unborn
		{
			uint64_t serverEntity;
			flecs::entity_t local;
			uint32_t born;
		};

		std::vector<Unborn> unborn;
		for (const auto &[serverEntity, local] : entities)
		{
			const RemoteEntity &remote = client.remote[serverEntity];
			bool before = false, after = false;
			uint32_t born = 0;
			for (uint32_t i = 0; i < state.rules.size() && i < remote.received.size(); ++i)
			{
				if (state.rules[i].predicted && ecs_has_id(w, local, state.rules[i].value.id) && !remote.received[i].empty())
				{
					if (SampleAtOrBefore(remote.received[i], from))
					{
						before = true;
					}
					else if (!after || TickNewer(born, remote.received[i].front().first))
					{
						born = remote.received[i].front().first;
						after = true;
					}
				}
			}
			if (!before && after && TickNewer(born, from) && TickNewer(current, born) && !ecs_has_id(w, local, EcsDisabled))
			{
				ecs_enable(w, local, false);
				unborn.push_back({serverEntity, local, born});
			}
		}

		// What the game wrote into its input components since the last frame is not recorded yet
		// (a game that sets an input when it changes): the replay puts each tick's input there,
		// and the game's goes back after it.
		struct LiveInput
		{
			uint64_t serverEntity;
			uint32_t input;
			Encoded value;
		};

		std::vector<LiveInput> liveInputs;
		{
			const WriteContext live{w, current};
			for (uint64_t serverEntity : ControlledEntities(world.c_ptr(), client))
			{
				if (auto controlled = client.remote.find(serverEntity); controlled != client.remote.end() && ecs_is_alive(w, controlled->second.local))
				{
					for (uint32_t i = 0; i < state.inputs.size(); ++i)
					{
						if (ecs_has_id(w, controlled->second.local, state.inputs[i].value.id))
						{
							liveInputs.push_back({serverEntity, i, EncodeComponent(w, controlled->second.local, state.inputs[i].value, live)});
						}
					}
				}
			}
		}
		RecordPredictions(world, state, entities, from);
		timeline.rollingBack = true;
		for (uint32_t tick = from + 1; tick != current; ++tick)
		{
			world.ensure<Timeline>().simulationTick = tick;
			RestoreInputs(world, state, tick);
			for (flecs::entity_t system : systems)
			{
				ecs_run(w, system, 0, nullptr);
			}
			for (const Unborn &entry : unborn)
			{
				if (entry.born == tick && ecs_is_alive(w, entry.local))
				{
					// Born now: the server's first value is the state after this tick.
					const RemoteEntity &remote = client.remote[entry.serverEntity];
					ReadContext born = State::MakeReadContext(w, &client, tick);
					for (uint32_t i = 0; i < state.rules.size() && i < remote.received.size(); ++i)
					{
						if (state.rules[i].predicted && ecs_has_id(w, entry.local, state.rules[i].value.id))
						{
							if (const Lanes *value = SampleAt(remote.received, i, tick))
							{
								Scratch restored(state.rules[i].value);
								if (DequantizeValue(state.rules[i].value, *value, restored.Get(), born))
								{
									SetComponent(w, entry.local, state.rules[i].value, restored.Get());
								}
							}
						}
					}
					ecs_enable(w, entry.local, true);
				}
			}
			RecordPredictions(world, state, entities, tick);
		}
		// Still out (its first confirmed tick is not replayed), unless the replay despawned it.
		for (const Unborn &entry : unborn)
		{
			if (ecs_is_alive(w, entry.local) && ecs_has_id(w, entry.local, EcsDisabled) && !ecs_has_id(w, entry.local, world.id<PredictedDespawn>()))
			{
				ecs_enable(w, entry.local, true);
			}
		}
		auto &after = world.ensure<Timeline>();
		after.simulationTick = current;
		after.rollingBack = false;
		++after.rollbacks;
		world.modified<Timeline>(); // once the replay is over: its ticks are not changes of the frame
		for (const LiveInput &live : liveInputs) // the replay left the last replayed tick's
		{
			auto controlled = client.remote.find(live.serverEntity); // again: applying runs game observers
			if (controlled == client.remote.end() || !ecs_is_alive(w, controlled->second.local))
			{
				continue;
			}
			ReadContext read = State::MakeReadContext(w, &client, current);
			EncodedReader in(live.value);
			ApplyComponent(w, controlled->second.local, state.inputs[live.input].value, in, read);
		}
	}
	// The error, from what was shown to the corrected prediction at the same tick.
	for (Shown &entry : shown)
	{
		RemoteEntity &remote = client.remote[entry.serverEntity];
		if (!ecs_is_alive(w, remote.local) || !ecs_has_id(w, remote.local, state.rules[entry.rule].value.id))
		{
			continue;
		}
		auto corrected = std::make_shared<Scratch>(state.rules[entry.rule].value);
		corrected->Assign(ecs_get_id(w, remote.local, state.rules[entry.rule].value.id));
		remote.corrections.resize(state.rules.size());
		remote.corrections[entry.rule] = {std::move(entry.value), std::move(corrected), current - 1};
	}
}

// The value of \a sample (null when it does not decode). Decoded once and kept on the sample,
// unless it names entities (looked up again each time) or is numbers only (cheaper to decode
// again, into \a spare, than to keep).
const void *DecodedSample(flecs::world_t *w, ClientSide &client, const Rule &rule, PresentSample &sample, std::optional<Scratch> &spare)
{
	if (sample.decoded)
	{
		return sample.decoded->Get();
	}
	ReadContext context = State::MakePresentContext(w, &client, sample.tick);
	if (sample.mapped || rule.value.pure)
	{
		spare.emplace(rule.value);
		return DequantizeValue(rule.value, sample.lanes, spare->Get(), context) ? spare->Get() : nullptr;
	}
	const uint64_t lookups = client.presentLookups;
	auto value = std::make_shared<Scratch>(rule.value);
	if (!DequantizeValue(rule.value, sample.lanes, value->Get(), context))
	{
		return nullptr;
	}
	sample.mapped = client.presentLookups != lookups;
	if (sample.mapped)
	{
		// Shown this once: the next use decodes it again.
		spare.emplace(rule.value);
		ReadContext again = State::MakePresentContext(w, &client, sample.tick);
		return DequantizeValue(rule.value, sample.lanes, spare->Get(), again) ? spare->Get() : nullptr;
	}
	sample.decoded = std::move(value);
	return sample.decoded->Get();
}

// Sets Interpolated<T> for the entity's interpolated components. \return the tick presented:
// the interpolation tick, less the entity's own delay (how late its values are here, and
// enough of its update intervals to have two values to interpolate between).
// Whether \a rule says the step from \a older to \a newer is not a motion.
bool JumpBetween(flecs::world_t *w, ClientSide &client, const Rule &rule, PresentSample &older, PresentSample &newer)
{
	if (!rule.interpolate.discontinuous)
	{
		return false;
	}
	std::optional<Scratch> spareFrom, spareTo;
	const void *from = DecodedSample(w, client, rule, older, spareFrom);
	const void *to = from ? DecodedSample(w, client, rule, newer, spareTo) : nullptr;
	return to && rule.interpolate.discontinuous(from, to, static_cast<float>(newer.origin - older.origin));
}

// What sampling a rule's values at a time found.
struct Sampled
{
	double from = 0; // the origin of the value sampled from
	bool jumped = false; // that value was not moved to: a discontinuity from the one before it
	double stale = 0; // ticks past the newest value (0: between two values)
	double ahead = 0; // of which extrapolated
	// The serial of the sample whose own value is presented (it is held: no motion, no
	// extrapolation), when that value cannot decode otherwise later (it names no entity); else 0.
	uint64_t rest = 0;
	bool kept = false; // that is the value \a keep said is shown: nothing was written to out
};

// The value of \a rule at \a time among \a samples (ordered by origin, not empty), into \a out
// (made when empty); a trait without a lerp into a value is applied to the entity instead.
// \a blended: a blend covers the wait for values that arrived late, so each pair is moved along
// from the older value's time. \a keep: the serial of the sample whose own value is shown already
// (0: none); when that is the value, out is left as is. False when a value does not decode.
bool SamplePresent(flecs::world_t *w, ClientSide &client, const Rule &rule, std::deque<PresentSample> &samples, double time, bool blended, std::optional<Scratch> &out,
                   Sampled &info, uint64_t keep = 0)
{
	const Interpolate &trait = rule.interpolate;
	std::size_t at = 0;
	while (at + 1 < samples.size() && samples[at + 1].origin <= time)
	{
		++at;
	}
	PresentSample *a = &samples[at];
	PresentSample *b = at + 1 < samples.size() && time > a->origin ? &samples[at + 1] : nullptr;
	// The value before: only for what looks at the direction a value was reached from.
	const bool directed = trait.discontinuous || (trait.mix && (trait.smooth || trait.extrapolateTicks > 0));
	PresentSample *before = directed && at > 0 ? &samples[at - 1] : nullptr;
	std::optional<Scratch> spareFrom, spareTo, sparePrior;
	const void *from = DecodedSample(w, client, rule, *a, spareFrom);
	if (!from)
	{
		return false;
	}
	const void *to = nullptr;
	if (b && !(to = DecodedSample(w, client, rule, *b, spareTo)))
	{
		return false;
	}
	const void *prior = before ? DecodedSample(w, client, rule, *before, sparePrior) : nullptr;
	if (!prior)
	{
		before = nullptr;
	}
	if (before && a->origin - before->origin < MinDirectionTicks && !trait.discontinuous)
	{
		before = nullptr; // too close to tell a direction
	}
	const double span = b ? b->origin - a->origin : 0;
	const double reach = before ? a->origin - before->origin : 0;
	const bool farEnough = reach >= MinDirectionTicks;
	// Not a motion: the older value stays until the newer one's time, which is then placed.
	const bool jumpAhead = b && trait.discontinuous && trait.discontinuous(from, to, static_cast<float>(span));
	info = Sampled{};
	info.from = a->origin;
	info.jumped = before && trait.discontinuous && trait.discontinuous(prior, from, static_cast<float>(reach));
	info.stale = b ? 0.0 : std::max(0.0, time - a->origin);
	// From the older value's time; or, without a blend, from when the newer one was first known
	// if that was later (the older one was being held: a rest, or values lost).
	double fraction = 0;
	bool held = false;
	if (b && !jumpAhead)
	{
		const double start = blended ? a->origin : std::clamp(b->known, a->origin, b->origin);
		held = start > a->origin;
		fraction = std::clamp(time <= start ? 0.0 : b->origin > start ? (time - start) / (b->origin - start)
		                                                              : 1.0,
		                      0.0, 1.0);
	}
	if (!trait.mix || !trait.present)
	{
		trait.apply(flecs::entity(w, client.presenting), from, b ? to : from, static_cast<float>(fraction));
		return true;
	}
	// Past the newest value: on, the way it was reached, then back to it. At most extrapolateTicks
	// steps of the last one: a value dated a fraction of a tick after the one before it (an owner
	// whose origin times were pushed together) does not set a speed held for whole ticks.
	if (!b && trait.extrapolateTicks > 0 && before && !info.jumped && farEnough && info.stale > 0)
	{
		const double limit = trait.extrapolateTicks * std::min(1.0, reach);
		info.ahead = info.stale <= limit ? info.stale : std::max(0.0, 2.0 * limit - info.stale);
	}
	const bool resting = b ? jumpAhead : !(info.ahead > 0);
	info.rest = resting && (a->decoded || rule.value.pure) ? a->serial : 0;
	if (info.rest && info.rest == keep)
	{
		info.kept = true;
		return true;
	}
	if (!out)
	{
		out.emplace(rule.value);
	}
	if (resting)
	{
		trait.mix(from, from, 0.0f, out->Get());
	}
	else if (b && trait.smooth && before && !info.jumped && !held && farEnough && reach <= 3 * span && span <= 3 * reach)
	{
		// The parabola through the value before, the older and the newer one, by Neville's
		// lerps: it leaves the older value in the direction it was reached from. Only between
		// steps of comparable lengths: past them, it overshoots by the ratio of their speeds.
		Scratch reached(rule.value), between(rule.value);
		trait.mix(prior, from, static_cast<float>((time - before->origin) / reach), reached.Get());
		trait.mix(from, to, static_cast<float>(fraction), between.Get());
		trait.mix(reached.Get(), between.Get(), static_cast<float>((time - before->origin) / (b->origin - before->origin)), out->Get());
	}
	else if (b)
	{
		trait.mix(from, to, static_cast<float>(fraction), out->Get());
	}
	else
	{
		trait.mix(prior, from, static_cast<float>(1.0 + info.ahead / reach), out->Get());
	}
	return true;
}

double Present(flecs::world &world, State &state, RemoteEntity &remote, double interpolationTick)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	double wanted = 0, interval = 0;
	std::size_t values = 0;
	for (const PresentTiming &timing : remote.timing)
	{
		if (timing.count)
		{
			// If even the smallest gap exceeds the delay budget, all gaps are pauses.
			const double pause = client.config.interpolationMaxDelayTicks / std::max(1.0, client.config.interpolationIntervalRatio);
			const double rate = timing.minimumGap > 0 && timing.minimumGap <= pause ? timing.minimumGap : 1.0;
			interval = std::max(interval, rate);
			wanted = std::max(wanted, timing.latePeak + client.config.interpolationIntervalRatio * rate);
			values = std::max(values, timing.count);
		}
	}
	if (values)
	{
		const double target = std::max(0.0, std::min(wanted, client.config.interpolationMaxDelayTicks) - GlobalDelay(client));
		if (!remote.delayStarted)
		{
			remote.extraDelay = target;
			remote.delayStarted = values >= 2;
		}
		else
		{
			const double step = std::clamp(client.config.interpolationSlew, 0.0, 0.5) * client.frameTicks;
			remote.extraDelay += std::clamp(target - remote.extraDelay, -step, step);
		}
	}
	const double tick = interpolationTick - remote.extraDelay;
	flecs::entity entity(w, remote.local);
	client.presenting = remote.local;
	remote.presentState.resize(remote.present.size());
	Presentation summary;
	summary.tick = tick;
	summary.delayTicks = static_cast<float>(remote.extraDelay);
	double freshest = -1;
	bool any = false;
	for (uint32_t i = 0; i < state.rules.size() && i < remote.present.size(); ++i)
	{
		const Rule &rule = state.rules[i];
		const Interpolate &trait = rule.interpolate;
		auto &samples = remote.present[i];
		if (!trait.apply || samples.empty() || !ecs_has_id(w, remote.local, rule.value.id))
		{
			continue;
		}
		PresentState &shown = remote.presentState[i];
		// What is behind the value presented from, but for the one before it (the direction it
		// was reached from), is done with.
		std::size_t at = 0;
		while (at + 1 < samples.size() && samples[at + 1].origin <= tick)
		{
			++at;
		}
		// A discontinuity among the values passed since the last frame (several in a long frame).
		bool crossed = false;
		if (trait.discontinuous && shown.hasReached)
		{
			for (std::size_t j = 1; j <= at && !crossed; ++j)
			{
				crossed = samples[j].origin > shown.reached && JumpBetween(w, client, rule, samples[j - 1], samples[j]);
			}
		}
		for (; at > 1; --at)
		{
			samples.pop_front();
		}
		// Interpolated<T> holds a sample's own value already: when that is still the value, setting
		// it again would change nothing but run every OnSet observer of it (set always emits OnSet).
		// A blend that starts samples again below.
		const uint64_t keep = shown.restingOn && trait.presented && trait.presented(entity) ? shown.restingOn : 0;
		shown.restingOn = 0;
		std::optional<Scratch> out;
		Sampled now;
		if (!SamplePresent(w, client, rule, samples, tick, false, out, now, keep))
		{
			continue;
		}
		bool snapped = false;
		if (!shown.hasReached || shown.reached != now.from)
		{
			snapped = !shown.hasReached || now.jumped || crossed;
			shown.reached = now.from;
			shown.hasReached = true;
		}
		any = true;
		freshest = freshest < 0 ? now.stale : std::min(freshest, now.stale);
		summary.snapped = summary.snapped || snapped;
		if (!trait.mix || !trait.present)
		{
			continue; // a trait written by hand: SamplePresent applied it
		}
		// A blend asked for since the last frame: the distance between what that frame showed and
		// what the values say it should have shown is taken up over the blend.
		if (shown.askedByHandoff || (shown.askedByArrival && trait.extrapolateTicks > 0))
		{
			const void *last = trait.presented ? trait.presented(entity) : nullptr;
			std::optional<Scratch> then;
			Sampled was;
			if (last && remote.wasPresented && !snapped && SamplePresent(w, client, rule, samples, remote.presented, true, then, was))
			{
				if (!shown.from)
				{
					shown.from = std::make_shared<Scratch>(rule.value);
					shown.target = std::make_shared<Scratch>(rule.value);
				}
				if (shown.from->Assign(last) && shown.target->Assign(then->Get()))
				{
					shown.start = remote.presented;
					shown.end = shown.start + std::max({1.0, interval, client.config.interpolationBlendTicks});
					shown.blending = true;
				}
			}
		}
		shown.askedByHandoff = shown.askedByArrival = false;
		if (shown.blending && (snapped || tick >= shown.end || tick < shown.start))
		{
			// Over (or the clock was set back: nothing to carry). The values here were moved along
			// from their own times during the blend, and go on that way.
			shown.blending = false;
			for (PresentSample &sample : samples)
			{
				sample.known = sample.origin - 1e9;
			}
			if (!SamplePresent(w, client, rule, samples, tick, false, out, now))
			{
				continue;
			}
		}
		bool blended = false;
		if (shown.blending)
		{
			// The values follow their path from their own times (no waiting for when they were
			// known: the blend covers that), offset by what is left of the distance:
			// value + (shown - target) * left, by lerps alone.
			Scratch offset(rule.value), target(rule.value);
			const void *shownThen = shown.from ? shown.from->Get() : nullptr;
			const void *targetThen = shown.target ? shown.target->Get() : nullptr;
			if (shownThen && targetThen && SamplePresent(w, client, rule, samples, tick, true, out, now))
			{
				const float left = static_cast<float>(1.0 - std::clamp((tick - shown.start) / (shown.end - shown.start), 0.0, 1.0));
				trait.mix(targetThen, shownThen, 2.0f, offset.Get()); // 2 * shown - target
				trait.mix(targetThen, out->Get(), 2.0f, target.Get()); // 2 * value - target
				trait.mix(target.Get(), offset.Get(), 0.5f, offset.Get()); // value + shown - target
				trait.mix(out->Get(), offset.Get(), left, out->Get());
				summary.blending = true;
				blended = true;
			}
			else
			{
				shown.blending = false; // the values do not decode again: no blend
			}
		}
		summary.extrapolatedTicks = std::max(summary.extrapolatedTicks, static_cast<float>(now.ahead));
		if (!blended)
		{
			shown.restingOn = now.rest;
		}
		if (!now.kept)
		{
			trait.present(entity, out->Get());
		}
	}
	if (any)
	{
		summary.staleTicks = static_cast<float>(std::max(0.0, freshest));
		client.stats.presentedExtrapolated += summary.extrapolatedTicks > 0;
		client.stats.presentedSnaps += summary.snapped;
		entity.set<Presentation>(summary);
	}
	remote.presented = tick;
	remote.wasPresented = true;
	if (any)
	{
		remote.placeNext = true;
	}
	return tick;
}

void InterpolateRemote(flecs::world &world, State &state)
{
	auto &client = *state.client;
	bool any = false;
	for (const Rule &rule : state.rules)
	{
		any = any || rule.interpolate.apply;
	}
	if (!any)
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();
	const Timeline timeline = world.get<Timeline>();
	if (client.presentationRebase)
	{
		client.presentationRebase = false;
		for (auto &[serverEntity, remote] : client.remote)
		{
			RebasePresentation(remote, timeline.interpolationTick);
		}
		// What waited for a time on the old clock goes now.
		for (DeferredDespawn &deferred : client.despawning)
		{
			if (ecs_is_alive(w, deferred.remote.local))
			{
				DetachChildren(w, client, deferred.remote.local, deferred.networkId);
				ecs_delete(w, deferred.remote.local);
			}
		}
		client.despawning.clear();
	}
	for (auto &[serverEntity, remote] : client.remote)
	{
		if (!ecs_is_alive(w, remote.local))
		{
			continue;
		}
		flecs::entity entity(w, remote.local);
		if (entity.has<Controlled>() || entity.has<Predicted>())
		{
			// Presented otherwise meanwhile (corrections, frames): set again once interpolated.
			for (PresentState &shown : remote.presentState)
			{
				shown.restingOn = 0;
			}
			continue;
		}
		Present(world, state, remote, timeline.interpolationTick);
	}
	// Despawned entities stay until what is presented reaches their despawn, or cannot: the
	// despawn is further from the server's tick, either way, than the values kept.
	// Keep presentation and deletion in arrival order. Move each survivor at most once,
	// even when a whole group reaches its despawn on the same frame.
	std::size_t kept = 0;
	for (std::size_t i = 0; i < client.despawning.size(); ++i)
	{
		DeferredDespawn &deferred = client.despawning[i];
		const bool alive = ecs_is_alive(w, deferred.remote.local);
		const bool waiting = alive && timeline.synced && std::fabs(timeline.serverTick - deferred.at) <= static_cast<double>(client.config.historyCapacity) &&
		                     Present(world, state, deferred.remote, timeline.interpolationTick) < deferred.at;
		if (waiting)
		{
			if (kept != i)
			{
				client.despawning[kept] = std::move(deferred);
			}
			++kept;
		}
		else if (alive)
		{
			DetachChildren(w, client, deferred.remote.local, deferred.networkId);
			ecs_delete(w, deferred.remote.local);
		}
	}
	client.despawning.resize(kept);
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
	for (uint64_t serverEntity : ControlledEntities(world.c_ptr(), client))
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
		{
			continue;
		}
		RemoteEntity &remote = found->second;
		if (remote.ownerChange.size() != state.rules.size())
		{
			remote.ownerChange.assign(state.rules.size(), 0);
		}
		uint64_t mask = 0;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (state.rules[i].options.writer == Writer::Owner && remote.ownerChange[i] && TickNewer(remote.ownerChange[i], remote.ownerAcked) &&
			    ecs_has_id(w, remote.local, state.rules[i].value.id))
			{
				mask |= uint64_t(1) << i;
			}
		}
		if (!mask)
		{
			continue;
		}
		WriteNetworkId(entries, NetworkId::Of(static_cast<uint32_t>(serverEntity), remote.generation).value);
		entries.Write(remote.epoch);
		WriteVarUInt(entries, PopCount(mask));
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (!(mask & (uint64_t(1) << i)))
			{
				continue;
			}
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
		{
			it = client.ownerPending.erase(it);
		}
		else
		{
			++it;
		}
	}
	if (!entryCount)
	{
		return;
	}
	const uint32_t sequence = ++client.ownerSeq;
	BitStream message;
	BeginRecord(message, Kind::OwnerUpdate);
	message.Write(sequence);
	// When these values were read, as the server would date it (none before the timeline is known).
	const bool stamped = world.get<Timeline>().synced && client.originClock.started;
	message.Write(stamped);
	if (stamped)
	{
		const double origin = client.originClock.value;
		const double whole = std::floor(origin);
		message.Write(WrapTick(origin));
		WriteBitsU(message, std::min<uint64_t>(OriginFraction - 1, static_cast<uint64_t>(std::max(0.0, (origin - whole) * OriginFraction))), OriginFractionBits);
	}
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
	{
		return;
	}
	// With an input delay the newest input is for that many ticks ahead.
	const uint32_t newest = world.get<Timeline>().simulationTick + (state.delaying ? client.config.inputDelayTicks : 0);
	const uint32_t count = std::max<uint32_t>(1, std::min<uint32_t>(client.config.inputRedundancy, static_cast<uint32_t>(MaxInputsPerMessage)));
	BitStream value;
	for (uint64_t serverEntity : ControlledEntities(world.c_ptr(), client))
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end())
		{
			continue;
		}
		RemoteEntity &remote = found->second;
		for (uint32_t i = 0; i < remote.inputs.size(); ++i)
		{
			auto &history = remote.inputs[i];
			if (history.empty())
			{
				continue; // the game never set this input on this entity
			}
			BitStream message;
			BeginRecord(message, Kind::Input);
			WriteVarUInt(message, i);
			WriteNetworkId(message, NetworkId::Of(static_cast<uint32_t>(serverEntity), remote.generation).value);
			message.Write(newest);
			WriteVarUInt(message, count);
			// Newest first; an input equal to the one after it (the newer tick) is a single bit
			// (lightyear's SameAsPrecedent): held inputs cost almost nothing to repeat.
			const Encoded *newer = nullptr;
			uint64_t newerLag = 0;
			for (uint32_t back = 0; back < count; ++back)
			{
				// A tick without its own input repeats the newest older one (or the oldest kept).
				const Encoded *input = SampleAtOrBefore(history, newest - back);
				if (!input)
				{
					input = &history.front().second;
				}
				const bool same = newer && *newer == *input;
				message.Write(same);
				if (!same)
				{
					value.Reset();
					AppendEncoded(value, *input);
					WriteFramed(message, value);
				}
				newer = input;
				// The view of the input sent (a repeated one keeps its own) as a lag behind this
				// tick: a bit when it is the newer tick's.
				const double *view = SampleAtOrBefore(remote.viewTicks, newest - back);
				if (!view && !remote.viewTicks.empty())
				{
					view = &remote.viewTicks.front().second;
				}
				const double lagTicks = view ? static_cast<double>(newest - back) - *view : 0;
				const uint64_t lag = lagTicks > 0 ? std::min<uint64_t>(static_cast<uint64_t>(lagTicks * OriginFraction + 0.5), MaxOriginAge) : 0;
				const bool sameLag = back > 0 && newerLag == lag;
				message.Write(sameLag);
				if (!sameLag)
				{
					WriteVarBits(message, lag);
				}
				newerLag = lag;
			}
			SendBits(state, message, Reliability::Unreliable, 0, client.server);
			++client.stats.inputs;
		}
	}
}

void InstallObservers(flecs::world &world, const std::shared_ptr<State> &state)
{
	std::weak_ptr<State> weak = state;
	// Every observer is a child of one entity: ClientStop deletes them with it.
	state->client->observerScope = world.entity().id();
	const flecs::entity_t previousScope = ecs_set_scope(world.c_ptr(), state->client->observerScope);
	for (uint32_t ruleIndex = 0; ruleIndex < state->rules.size(); ++ruleIndex)
	{
		const Rule &rule = state->rules[ruleIndex];
		if (rule.options.writer != Writer::Owner)
		{
			continue;
		}
		const flecs::entity_t event = rule.value.empty ? flecs::OnAdd : flecs::OnSet;
		world.observer().with(rule.value.id).event(event).each([weak, ruleIndex](flecs::iter &it, size_t row)
		                                                       {
			auto locked = weak.lock();
			if (!locked || locked->role != Role::Client){
				return;
}
			auto &client = *locked->client;
			const flecs::entity_t entity = it.entity(row).id();
			if (client.applyingEntity == entity && client.applyingComponent == locked->rules[ruleIndex].value.id){
				return;
}
			const NetworkId server = ServerIdOf(client, entity);
			if (!server.value){
				return;
}
			auto remote = client.remote.find(server.Index());
			if (remote == client.remote.end() || !remote->second.controlled){
				return;
}
			if (remote->second.ownerChange.size() != locked->rules.size()){
				remote->second.ownerChange.assign(locked->rules.size(), 0);
}
			remote->second.ownerChange[ruleIndex] = client.ownerClock + 1; });
	}
	// What the game spawns in its prediction, keyed by the tick being simulated: a replay that
	// spawns it again (its key already known) spawns nothing.
	world.observer<const PreSpawned>().event(flecs::OnSet).each([weak](flecs::entity entity, const PreSpawned &preSpawned)
	                                                            {
		auto locked = weak.lock();
		if (!locked || locked->role != Role::Client){
			return;
}
		auto &client = *locked->client;
		if (ServerIdOf(client, entity.id()).value){
			return; // already the server's
}
		flecs::world w = entity.world();
		const auto *timeline = w.try_get<Timeline>();
		const uint32_t tick = timeline ? timeline->simulationTick : 0;
		for (ClientSide::PreSpawn &entry : client.preSpawned)
		{
			if (entry.tick != tick || entry.salt != preSpawned.salt){
				continue;
}
			if (entry.entity == entity.id()){
				return;
}
			if (entry.adopted || ecs_is_alive(w.c_ptr(), entry.entity))
			{
				client.preSpawnRepeats.push_back(entity.id());
				return;
			}
			entry.entity = entity.id();
			entry.predicted.clear();
			return;
		}
		ClientSide::PreSpawn entry;
		entry.entity = entity.id();
		entry.tick = tick;
		entry.salt = preSpawned.salt;
		client.preSpawned.push_back(std::move(entry)); });
	// PredictedDespawn brings Disabled along: the observer must see disabled entities. It only
	// records (the tag is taken at the end of the frame, or of each replayed tick's commands).
	world.observer().with<PredictedDespawn>().event(flecs::OnAdd).query_flags(EcsQueryMatchDisabled).each([weak](flecs::iter &it, size_t row)
	                                                                                                      {
		auto locked = weak.lock();
		if (!locked || locked->role != Role::Client){
			return;
}
		flecs::world w = it.world();
		const auto *timeline = w.try_get<Timeline>();
		locked->client->despawnRequests.emplace_back(it.entity(row).id(), timeline ? timeline->simulationTick : 0u); });
	// Read every frame (disabled entities too: unborn ones during a replay, predicted despawns).
	// The systems a rollback replays: SimulatePhase's, as the pipeline matches and orders them.
	state->client->simulateQuery = MakeQuery(world.query_builder<>("SimulateQuery")
	                                             .with(flecs::System)
	                                             .with<SimulatePhase>()
	                                             .without(flecs::Disabled)
	                                             .up(flecs::ChildOf)
	                                             .order_by(0, &PipelineOrder));
	state->client->controlledQuery = MakeQuery(world.query_builder<>("ControlledQuery").with<Controlled>().with<const Remote>().query_flags(EcsQueryMatchDisabled));
	state->client->despawnTickQuery = MakeQuery(world.query_builder<>("DespawnTickQuery").with<const PredictedDespawnTick>().query_flags(EcsQueryMatchDisabled));
	state->client->predictedQuery = MakeQuery(world.query_builder<>("PredictedQuery").with<Predicted>().with<const Remote>().query_flags(EcsQueryMatchDisabled));
	ecs_set_scope(world.c_ptr(), previousScope);
}
} // namespace ecs_client_detail

using namespace ecs_client_detail;

// -------------------------------------------------------------------------------------------
// Entry points
// -------------------------------------------------------------------------------------------

void ClientStart(flecs::world &world, const std::shared_ptr<State> &state)
{
	world.set(ReplicationTick{0});
	world.set(Timeline{});
	state->client->ownerWriterMask = 0;
	for (uint32_t i = 0; i < state->rules.size(); ++i)
	{
		if (state->rules[i].options.writer == Writer::Owner)
		{
			state->client->ownerWriterMask |= uint64_t(1) << i;
		}
	}
	SetStatus(world, *state->client, ClientStatus::State::Disconnected);
	InstallObservers(world, state);
}

void ClientStop(flecs::world &world, State &state)
{
	auto &client = *state.client;
	ResetSession(world, client);
	if (client.observerScope && ecs_is_alive(world.c_ptr(), client.observerScope))
	{
		ecs_delete(world.c_ptr(), client.observerScope); // and every observer in it
	}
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
		{
			return;
		}
		if (kind & CompressedKind)
		{
			BitStream plain;
			if (!DecompressBits(in, plain))
			{
				Reject(state, RecordKind::Compressed);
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
	{
		KeepPacket(world, packet);
	}
}

void ClientAfterReceive(flecs::world &world, State &state)
{
	if (state.client->state != ClientStatus::State::Authorized)
	{
		return;
	}
	UpdateTimelineValues(world, state); // ClientSend reports the frame's Timeline, once
	Rollback(world, state);
	ExpirePreSpawned(world, *state.client);
	ExpirePredictedDespawns(world, *state.client);
	InterpolateRemote(world, state);
}

// The entities this client spawned itself that the server has not adopted, collected (presenting
// them runs game observers, which may spawn more).
static std::vector<flecs::entity_t> UnadoptedPreSpawns(flecs::world_t *w, const ClientSide &client)
{
	std::vector<flecs::entity_t> entities;
	for (const ClientSide::PreSpawn &entry : client.preSpawned)
	{
		if (!entry.adopted && ecs_is_alive(w, entry.entity))
		{
			entities.push_back(entry.entity);
		}
	}
	return entities;
}

void ClientWithdrawPredicted(flecs::world &world, State &state)
{
	auto &client = *state.client;
	flecs::world_t *w = world.c_ptr();
	for (const auto &[serverEntity, local] : PredictedEntities(world, client))
	{
		client.remote[serverEntity].corrections.clear();
		for (const Rule &rule : state.rules)
		{
			if (rule.predicted && rule.interpolate.withdraw && ecs_has_id(w, local, rule.value.id))
			{
				rule.interpolate.withdraw(flecs::entity(world, local));
			}
		}
	}
	for (flecs::entity_t local : UnadoptedPreSpawns(w, client))
	{
		for (const Rule &rule : state.rules)
		{
			if (rule.predicted && rule.interpolate.withdraw && ecs_is_alive(w, local) && ecs_has_id(w, local, rule.value.id))
			{
				rule.interpolate.withdraw(flecs::entity(world, local));
			}
		}
	}
}

// A Predict component whose prediction is presented as Interpolated<T> (corrections, frames).
static bool Presents(const ClientSide &client, const Rule &rule)
{
	return (client.config.correctionTicks > 0 || client.config.frameInterpolation) && rule.predicted && rule.interpolate.mix && rule.interpolate.present &&
	       !(rule.value.info->hooks.flags & ECS_TYPE_HOOK_COPY_ILLEGAL);
}

void ClientPresentPredicted(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.state != ClientStatus::State::Authorized || !(client.config.correctionTicks > 0 || client.config.frameInterpolation))
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();
	const uint32_t tick = world.get<Timeline>().simulationTick;
	// Frames are blended from what ticks show: the entities this client spawned show their
	// prediction too (with corrections alone they are drawn from T until adopted).
	if (client.config.frameInterpolation)
	{
		for (flecs::entity_t local : UnadoptedPreSpawns(w, client))
		{
			for (uint32_t i = 0; i < state.rules.size(); ++i)
			{
				if (Presents(client, state.rules[i]) && ecs_is_alive(w, local) && ecs_has_id(w, local, state.rules[i].value.id))
				{
					Scratch shown(state.rules[i].value);
					if (shown.Assign(ecs_get_id(w, local, state.rules[i].value.id)))
					{
						state.rules[i].interpolate.present(flecs::entity(world, local), shown.Get());
					}
				}
			}
		}
	}
	for (const auto &[serverEntity, local] : PredictedEntities(world, client))
	{
		RemoteEntity &remote = client.remote[serverEntity];
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			if (Presents(client, state.rules[i]) && ecs_has_id(w, local, state.rules[i].value.id))
			{
				Scratch shown(state.rules[i].value);
				CorrectedValue(w, client, remote, state.rules[i], i, tick, shown);
				state.rules[i].interpolate.present(flecs::entity(world, local), shown.Get());
				// A correction joined in full is let go.
				if (i < remote.corrections.size() && remote.corrections[i].from &&
				    static_cast<int32_t>(tick - remote.corrections[i].tick) >= client.config.correctionTicks)
				{
					remote.corrections[i] = RemoteEntity::Correction{};
				}
			}
		}
	}
}

// Keeps what this tick shows of every presented entity (its Interpolated<T>), beside what the tick
// before showed: PresentFrame blends the two. Storage is reused: nothing is allocated for an
// entity that goes on being shown.
static void SnapshotFrame(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (!client.config.frameInterpolation)
	{
		client.frames.clear();
		return;
	}
	flecs::world_t *w = world.c_ptr();
	const uint32_t generation = ++client.frameGeneration;
	std::size_t shownEntities = 0;
	auto take = [&](flecs::entity_t local)
	{
		if (!ecs_is_alive(w, local))
		{
			return;
		}
		flecs::entity entity(world, local);
		ClientSide::FrameEntity *kept = nullptr;
		for (uint32_t i = 0; i < state.rules.size(); ++i)
		{
			const Rule &rule = state.rules[i];
			if (!rule.interpolate.mix || !rule.interpolate.presented || (rule.value.info->hooks.flags & ECS_TYPE_HOOK_COPY_ILLEGAL))
			{
				continue;
			}
			const void *shown = rule.interpolate.presented(entity);
			if (!shown)
			{
				continue;
			}
			if (!kept)
			{
				kept = &client.frames[local];
				kept->seen = generation;
				++shownEntities;
			}
			ClientSide::FrameSample *sample = nullptr;
			for (ClientSide::FrameSample &candidate : kept->samples)
			{
				if (candidate.rule == i)
				{
					sample = &candidate;
				}
			}
			if (!sample)
			{
				kept->samples.emplace_back();
				sample = &kept->samples.back();
				sample->rule = i;
				sample->previous = std::make_unique<Scratch>(rule.value);
				sample->current = std::make_unique<Scratch>(rule.value);
			}
			// The value before is the last tick's only: one shown again after a tick away starts anew.
			const bool continuous = sample->hasCurrent && sample->seen + 1 == generation;
			std::swap(sample->previous, sample->current);
			sample->current->Assign(shown);
			sample->hasCurrent = true;
			sample->seen = generation;
			sample->blended = false;
			sample->hasPrevious = continuous && !(rule.interpolate.discontinuous && rule.interpolate.discontinuous(sample->previous->Get(), sample->current->Get(), 1.0f));
		}
		// Placed this tick (a first value, a teleport passed within the tick): nothing to come from.
		if (kept)
		{
			if (const Presentation *how = entity.try_get<Presentation>(); how && how->snapped)
			{
				for (ClientSide::FrameSample &sample : kept->samples)
				{
					sample.hasPrevious = false;
				}
			}
		}
	};
	for (const auto &[serverEntity, remote] : client.remote)
	{
		take(remote.local);
	}
	for (const DeferredDespawn &deferred : client.despawning)
	{
		take(deferred.remote.local);
	}
	for (const ClientSide::PreSpawn &entry : client.preSpawned)
	{
		if (!entry.adopted)
		{
			take(entry.entity);
		}
	}
	if (client.frames.size() != shownEntities)
	{
		for (auto it = client.frames.begin(); it != client.frames.end();)
		{
			it = it->second.seen == generation ? std::next(it) : client.frames.erase(it);
		}
	}
}

void ClientPresentFrame(flecs::world &world, State &state, float fraction)
{
	auto &client = *state.client;
	if (client.state != ClientStatus::State::Authorized)
	{
		return; // (without ClientConfig::frameInterpolation nothing is kept to blend)
	}
	if (!std::isfinite(fraction))
	{
		fraction = 1; // the last tick's values
	}
	flecs::world_t *w = world.c_ptr();
	for (auto &[local, kept] : client.frames)
	{
		if (!ecs_is_alive(w, local))
		{
			continue;
		}
		flecs::entity entity(world, local);
		for (ClientSide::FrameSample &sample : kept.samples)
		{
			if (!sample.hasPrevious || !sample.hasCurrent)
			{
				continue;
			}
			const Rule &rule = state.rules[sample.rule];
			// In place: no OnSet between ticks, and nothing allocated per frame.
			void *shown = const_cast<void *>(rule.interpolate.presented(entity));
			if (!shown)
			{
				continue;
			}
			if (fraction >= 1)
			{
				CopyValue(rule.value, shown, sample.current->Get());
			}
			else if (fraction <= 0)
			{
				CopyValue(rule.value, shown, sample.previous->Get());
			}
			else
			{
				rule.interpolate.mix(sample.previous->Get(), sample.current->Get(), fraction, shown);
			}
			sample.blended = true;
			client.framesBlended = true;
		}
	}
}

void ClientRestoreFrame(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (!client.framesBlended)
	{
		return;
	}
	client.framesBlended = false;
	flecs::world_t *w = world.c_ptr();
	for (auto &[local, kept] : client.frames)
	{
		if (!ecs_is_alive(w, local))
		{
			continue;
		}
		flecs::entity entity(world, local);
		for (ClientSide::FrameSample &sample : kept.samples)
		{
			if (!sample.blended)
			{
				continue;
			}
			sample.blended = false;
			if (void *shown = const_cast<void *>(state.rules[sample.rule].interpolate.presented(entity)))
			{
				CopyValue(state.rules[sample.rule].value, shown, sample.current->Get());
			}
		}
	}
}

void ClientDelayInputs(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.state != ClientStatus::State::Authorized || state.inputs.empty())
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();
	const Timeline timeline = world.get<Timeline>();
	const uint32_t tick = timeline.simulationTick, ahead = tick + client.config.inputDelayTicks;
	const uint32_t capacity = InputCapacity(client);
	const WriteContext context{w, ahead};
	const std::vector<uint64_t> controlled = ControlledEntities(w, client); // observers run below
	for (uint64_t serverEntity : controlled)
	{
		auto found = client.remote.find(serverEntity);
		if (found == client.remote.end() || !ecs_is_alive(w, found->second.local))
		{
			continue;
		}
		const flecs::entity_t local = found->second.local;
		found->second.inputs.resize(state.inputs.size());
		// What the game wrote is the input of the tick `ahead`. (The first one also stands for the
		// ticks up to it, on both peers: a tick before the oldest input kept is given that one.)
		for (uint32_t i = 0; i < state.inputs.size(); ++i)
		{
			if (ecs_has_id(w, local, state.inputs[i].value.id))
			{
				PushSample(found->second.inputs[i], ahead, EncodeComponent(w, local, state.inputs[i].value, context), capacity);
			}
		}
		// Where the others are presented now, when the input is made (InputStatus::viewTick).
		PushSample(found->second.viewTicks, ahead, timeline.interpolationTick, capacity);
		// The simulation reads the input of the tick it simulates.
		for (uint32_t i = 0; i < state.inputs.size(); ++i)
		{
			auto remote = client.remote.find(serverEntity); // again: applying runs game observers
			if (remote == client.remote.end() || i >= remote->second.inputs.size() || !ecs_is_alive(w, local))
			{
				break;
			}
			// Before the first delayed input's own tick the oldest one stands, as it does for the
			// server (SendInputs gives a tick before the oldest input kept that one).
			const History &history = remote->second.inputs[i];
			const Encoded *input = SampleAtOrBefore(history, tick);
			if (!input && !history.empty())
			{
				input = &history.front().second;
			}
			if (input)
			{
				const Encoded delayed = *input;
				ReadContext read = State::MakeReadContext(w, &client, tick);
				EncodedReader in(delayed);
				ApplyComponent(w, local, state.inputs[i].value, in, read);
			}
		}
	}
}

void ClientTakeDespawns(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.despawnRequests.empty())
	{
		return;
	}
	flecs::world_t *w = world.c_ptr();
	std::vector<std::pair<flecs::entity_t, uint32_t>> requests;
	requests.swap(client.despawnRequests);
	const bool authorized = client.state == ClientStatus::State::Authorized;
	std::vector<flecs::entity_t> local;
	for (const auto &[entity, tick] : requests)
	{
		if (!ecs_is_alive(w, entity) || !ecs_has_id(w, entity, world.id<PredictedDespawn>()))
		{
			continue; // gone, or undone since
		}
		bool known = authorized && ServerIdOf(client, entity).value;
		for (const ClientSide::PreSpawn &entry : client.preSpawned)
		{
			known = known || (authorized && !entry.adopted && entry.entity == entity);
		}
		if (known)
		{
			flecs::entity(w, entity).set(PredictedDespawnTick{tick}); // kept until the server says
		}
		else
		{
			local.push_back(entity);
		}
	}
	// Deleted last, the client's state left alone from here on: their observers are the game's,
	// and may stop the client.
	for (flecs::entity_t entity : local)
	{
		if (ecs_is_alive(w, entity))
		{
			ecs_enable(w, entity, true); // seen going, like any deletion
			ecs_delete(w, entity);
		}
	}
}

void ClientSend(flecs::world &world, State &state)
{
	auto &client = *state.client;
	if (client.state != ClientStatus::State::Authorized)
	{
		return;
	}
	const uint32_t tick = world.get<Timeline>().simulationTick;
	if (const TimeMS now = GetTimeMS(); now - client.lastAliveMs >= AliveIntervalMs)
	{
		client.lastAliveMs = now;
		BitStream alive;
		BeginRecord(alive, Kind::Alive);
		SendBits(state, alive, Reliability::Unreliable, 0, client.server);
	}
	++client.localGeneration;
	RecordPredictions(world, state, PredictedEntities(world, client), tick);
	// PredictLocal state of what is no longer predicted (or gone) is forgotten.
	for (auto it = client.localHistory.begin(); it != client.localHistory.end();)
	{
		it = it->second.seen == client.localGeneration ? std::next(it) : client.localHistory.erase(it);
	}
	RecordInputs(world, state, tick);
	if (!client.acks.empty())
	{
		BitStream ack;
		BeginRecord(ack, Kind::Ack);
		WriteVarUInt(ack, client.acks.size());
		for (uint32_t index : client.acks)
		{
			WriteBitsU(ack, index, 16);
		}
		SendBits(state, ack, Reliability::Reliable, 0, client.server);
		client.stats.acks += client.acks.size();
		client.acks.clear();
	}
	SendOwnerWrites(world, state);
	SendInputs(world, state);
	if (state.delaying)
	{
		RestoreNewestInputs(world, state); // the simulation read the tick's input: the game's is back
	}
	for (auto &message : client.outgoing)
	{
		const char channel = message->channel == Channel::Ordered ? client.config.updateChannel : 0;
		SendBits(state, message->bits, ReliabilityOf(message->channel), channel, client.server);
	}
	client.outgoing.clear();
	world.ensure<Timeline>().simulationTick = tick + 1;
	world.modified<Timeline>();
	world.set(client.stats);
	SnapshotFrame(world, state);
}
} // namespace detail
} // namespace ecs
} // namespace MafiaNet
