// Copyright (c) 2026, MafiaHub. MIT license.
#include "mafianet/interest_grid.h"
#include "mafianet/replication_manager.h"
#include "mafianet/snapshot_replica.h"
#include "SimulatedNetwork.h"
#include <benchmark/benchmark.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace MafiaNet;

namespace
{
void InterestGridWorkload(benchmark::State &state)
{
	InterestGrid grid;
	grid.Configure({{0, 0}, {1024, 1024}, 16});
	for (NetworkID i = 0; i < 50000; ++i)
		grid.Track(i, {{static_cast<float>(i % 250) * 4, static_cast<float>(i / 250) * 5}});
	std::vector<NetworkID> visible;
	for (unsigned i = 0; i < 20; ++i)
	{
		auto guid = PeerGuid{i + 1};
		grid.SetObserverRadius(guid, {150.0f + i * 15, 150}, 36, 42);
		grid.SetObserverLimits(guid, 100, 16);
		grid.GetVisible(guid, visible);
	}
	const auto before = grid.GetStatistics();
	bool alternate = false;
	for (auto _ : state)
	{
		alternate = !alternate;
		switch (state.range(0))
		{
		case 1:
			grid.SetPosition(49999, {alternate ? 991.f : 992.f, 991});
			break;
		case 2:
			grid.SetPosition(8000, {alternate ? 151.f : 152.f, 150});
			break;
		case 3:
			for (unsigned i = 0; i < 20; ++i)
				grid.SetObserverPosition(PeerGuid{i + 1}, {alternate ? 300.f : 700.f, 150});
			break;
		}
		for (unsigned i = 0; i < 20; ++i)
		{
			grid.GetVisible(PeerGuid{i + 1}, visible);
			benchmark::DoNotOptimize(visible);
		}
	}
	const auto after = grid.GetStatistics();
	state.counters["candidates/tick"] = double(after.candidatesInspected - before.candidatesInspected) / state.iterations();
	state.counters["rebuilds/tick"] = double(after.observersRebuilt - before.observersRebuilt) / state.iterations();
}
BENCHMARK(InterestGridWorkload)->ArgName("motion")->DenseRange(0, 3);

// Categories, entity ranges, look-ahead and dependencies all enabled.
void InterestGridParityFeatures(benchmark::State &state)
{
	InterestGrid grid;
	grid.Configure({{0, 0}, {1024, 1024}, 16});
	for (NetworkID i = 0; i < 50000; ++i)
	{
		SpatialScope scope{{static_cast<float>(i % 250) * 4, static_cast<float>(i / 250) * 5}};
		scope.category = static_cast<uint16_t>(1 + i % 4);
		scope.range = i % 10 == 0 ? 60.0f : 0.0f;
		grid.Track(i + 1, scope);
	}
	grid.SetCategoryLimit(1, 40);
	grid.SetCategoryLimit(2, 40);
	grid.SetCategoryUsesEntityRange(3, true);
	grid.SetLookaheadSeconds(1);
	// Children far away follow parents inside the observers' area.
	for (NetworkID i = 0; i < 250; ++i)
	{
		grid.SetDependency(40001 + i, 7501 + i);
	}
	grid.SetAlwaysVisible(100, true);
	std::vector<NetworkID> visible;
	for (unsigned i = 0; i < 20; ++i)
	{
		auto guid = PeerGuid{i + 1};
		grid.SetObserverRadius(guid, {150.0f + i * 15, 150}, 36, 42);
		grid.SetObserverVelocity(guid, {20, 10});
		grid.SetObserverLimits(guid, 100, 16);
		grid.GetVisible(guid, visible);
	}
	const auto before = grid.GetStatistics();
	bool alternate = false;
	for (auto _ : state)
	{
		alternate = !alternate;
		for (unsigned i = 0; i < 20; ++i)
		{
			grid.SetObserverPosition(PeerGuid{i + 1}, {alternate ? 300.f : 700.f, 150});
		}
		for (unsigned i = 0; i < 20; ++i)
		{
			grid.GetVisible(PeerGuid{i + 1}, visible);
			benchmark::DoNotOptimize(visible);
		}
	}
	const auto after = grid.GetStatistics();
	state.counters["candidates/tick"] = double(after.candidatesInspected - before.candidatesInspected) / state.iterations();
	state.counters["rebuilds/tick"] = double(after.observersRebuilt - before.observersRebuilt) / state.iterations();
	state.counters["depPulls/tick"] = double(after.dependencyPulls - before.dependencyPulls) / state.iterations();
}
BENCHMARK(InterestGridParityFeatures);

// A crowd moving every tick: 800 radius observers on 800 avatars and 200 vehicles in a 4,000 x 4,000 world, 25% of
// the avatars being drivers, dependency children of their vehicle. Every replica moves, then every observer is
// evaluated, as a 30 Hz server tick does. The arg sets whether observers follow their avatar (1, every observer is
// rebuilt every tick) or stay put (0, only the observers a move can affect are rebuilt).
constexpr unsigned kCrowdObservers = 800;
constexpr unsigned kCrowdVehicles = 200;
constexpr float kCrowdWorld = 4000;

struct Crowd
{
	unsigned players = kCrowdObservers, vehicles = kCrowdVehicles;
	float world = kCrowdWorld;
	std::vector<SpatialPoint> positions, steps;
	// Spreads index i of count over a square world on a jittered lattice, deterministic.
	static SpatialPoint Spread(unsigned i, unsigned count, uint32_t salt, float sideLength = kCrowdWorld)
	{
		unsigned side = 1;
		while (side * side < count)
			++side;
		const float cell = sideLength / static_cast<float>(side);
		uint32_t hash = (i + 1) * 2654435761u ^ salt;
		hash ^= hash >> 15;
		const float jx = static_cast<float>(hash & 0xff) / 255.0f, jy = static_cast<float>((hash >> 8) & 0xff) / 255.0f;
		return {(static_cast<float>(i % side) + jx) * cell, (static_cast<float>(i / side) + jy) * cell};
	}
	// Replica ids: avatars 1..800, vehicles 801..1000; avatar i (i <= 200) drives vehicle 800 + i. Other player counts
	// keep a vehicle for every fourth player, on a world of the given side.
	explicit Crowd(unsigned playerCount = kCrowdObservers, float worldSide = kCrowdWorld)
	    : players(playerCount), vehicles(playerCount / 4), world(worldSide)
	{
		for (unsigned i = 0; i < players + vehicles; ++i)
		{
			const bool vehicle = i >= players;
			const unsigned driver = i - players;
			positions.push_back(vehicle ? positions[driver] : Spread(i, players, 0x5eed, world));
			const uint32_t hash = (i + 7) * 2246822519u;
			const float speed = vehicle ? 1.0f : 0.15f;
			steps.push_back({(static_cast<float>(hash & 0xff) / 127.5f - 1) * speed, (static_cast<float>((hash >> 8) & 0xff) / 127.5f - 1) * speed});
		}
		// Drivers ride with their vehicle.
		for (unsigned i = 0; i < vehicles; ++i)
			steps[i] = steps[players + i];
	}
	static NetworkID Id(unsigned i) { return i + 1; }
	static PeerGuid Observer(unsigned i) { return PeerGuid{i + 1}; }
	void Step()
	{
		for (size_t i = 0; i < positions.size(); ++i)
		{
			auto &p = positions[i];
			auto &s = steps[i];
			if (p.x + s.x < 0 || p.x + s.x > world)
				s.x = -s.x;
			if (p.y + s.y < 0 || p.y + s.y > world)
				s.y = -s.y;
			p.x += s.x;
			p.y += s.y;
		}
	}
};

void InterestGridCrowdWithDrivers(benchmark::State &state)
{
	InterestGrid grid;
	grid.Configure({{0, 0}, {kCrowdWorld, kCrowdWorld}, 50});
	Crowd crowd;
	for (unsigned i = 0; i < crowd.positions.size(); ++i)
		grid.Track(Crowd::Id(i), {crowd.positions[i]});
	for (unsigned i = 0; i < kCrowdVehicles; ++i)
		grid.SetDependency(Crowd::Id(i), Crowd::Id(kCrowdObservers + i));
	std::vector<NetworkID> visible;
	for (unsigned i = 0; i < kCrowdObservers; ++i)
	{
		grid.SetObserverRadius(Crowd::Observer(i), crowd.positions[i], 200, 250);
		grid.GetVisible(Crowd::Observer(i), visible);
	}
	const auto before = grid.GetStatistics();
	for (auto _ : state)
	{
		crowd.Step();
		for (unsigned i = 0; i < crowd.positions.size(); ++i)
			grid.SetPosition(Crowd::Id(i), crowd.positions[i]);
		if (state.range(0))
		{
			for (unsigned i = 0; i < kCrowdObservers; ++i)
				grid.SetObserverPosition(Crowd::Observer(i), crowd.positions[i]);
		}
		for (unsigned i = 0; i < kCrowdObservers; ++i)
		{
			grid.GetVisible(Crowd::Observer(i), visible);
			benchmark::DoNotOptimize(visible);
		}
	}
	const auto after = grid.GetStatistics();
	state.counters["rebuilds/tick"] = double(after.observersRebuilt - before.observersRebuilt) / state.iterations();
	state.counters["depPulls/tick"] = double(after.dependencyPulls - before.dependencyPulls) / state.iterations();
}
BENCHMARK(InterestGridCrowdWithDrivers)->ArgName("observers")->DenseRange(0, 1)->Unit(benchmark::kMicrosecond);

// Observers report their position and velocity every tick, as a server does for each player, moving a little (0.15
// units a tick in 50-unit cells, so most stay in their cell and keep their cell set). Objects stand still at the
// observers' start positions. The first arg is the observer count; the second picks whether the tick then evaluates
// every observer (1) or only applies the updates (0). Look-ahead is off, so the velocity cannot change any result.
void InterestGridObserverUpdates(benchmark::State &state)
{
	const auto count = static_cast<unsigned>(state.range(0));
	InterestGrid grid;
	grid.Configure({{0, 0}, {kCrowdWorld, kCrowdWorld}, 50});
	std::vector<SpatialPoint> positions, steps;
	for (unsigned i = 0; i < count; ++i)
	{
		positions.push_back(Crowd::Spread(i, count, 0x0b5e));
		const uint32_t hash = (i + 7) * 2246822519u;
		steps.push_back({(static_cast<float>(hash & 0xff) / 127.5f - 1) * 0.15f, (static_cast<float>((hash >> 8) & 0xff) / 127.5f - 1) * 0.15f});
		grid.Track(Crowd::Id(i), {positions[i]});
	}
	std::vector<NetworkID> visible;
	for (unsigned i = 0; i < count; ++i)
	{
		grid.SetObserverRadius(Crowd::Observer(i), positions[i], 200, 250);
		grid.GetVisible(Crowd::Observer(i), visible);
	}
	const auto before = grid.GetStatistics();
	for (auto _ : state)
	{
		for (unsigned i = 0; i < count; ++i)
		{
			auto &p = positions[i];
			auto &s = steps[i];
			if (p.x + s.x < 0 || p.x + s.x > kCrowdWorld)
				s.x = -s.x;
			if (p.y + s.y < 0 || p.y + s.y > kCrowdWorld)
				s.y = -s.y;
			p.x += s.x;
			p.y += s.y;
			grid.SetObserverPosition(Crowd::Observer(i), p);
			grid.SetObserverVelocity(Crowd::Observer(i), {s.x * 30, s.y * 30});
		}
		if (state.range(1))
		{
			for (unsigned i = 0; i < count; ++i)
			{
				grid.GetVisible(Crowd::Observer(i), visible);
				benchmark::DoNotOptimize(visible);
			}
		}
	}
	const auto after = grid.GetStatistics();
	state.counters["rebuilds/tick"] = double(after.observersRebuilt - before.observersRebuilt) / state.iterations();
}
BENCHMARK(InterestGridObserverUpdates)->ArgNames({"observers", "evaluate"})->ArgsProduct({{800, 1500}, {0, 1}})->Unit(benchmark::kMicrosecond);

struct CrowdState
{
	uint8_t value = 0;
	void Write(BitStream &out) const { out.Write(value); }
	bool Read(BitStream &in) { return in.Read(value); }
};
// State records applied by the clients, counting what the server actually sent.
uint64_t crowdStatesReceived = 0;
// An owner report: where the client moved its avatar.
struct CrowdMove
{
	SpatialPoint position;
	void Write(BitStream &out) const
	{
		out.Write(position.x);
		out.Write(position.y);
	}
	bool Read(BitStream &in) { return in.Read(position.x) && in.Read(position.y); }
};
// What the server's accept callback took, applied after the receive pass as a game's tick does.
std::vector<std::pair<NetworkID, SpatialPoint>> crowdAcceptedMoves;
struct CrowdReplica : SnapshotReplica<CrowdState>
{
	void Deserialize(DeserializeParameters *parameters) override
	{
		if (parameters->bitstreamWrittenTo[0])
			++crowdStatesReceived;
		SnapshotReplica<CrowdState>::Deserialize(parameters);
	}
	bool AcceptMove(PeerGuid, const CrowdMove &move)
	{
		crowdAcceptedMoves.emplace_back(GetNetworkID(), move.position);
		return true;
	}
};
constexpr ReplicaTypeId kCrowdType{78};

struct CrowdTickOptions
{
	unsigned players = kCrowdObservers;
	float world = kCrowdWorld;
	// Reference(replica) then GetInterestGrid().Track() instead of Reference(replica, scope).
	bool track = false;
	// Every replica's state changes every tick, so each visible replica has state to send to each observer.
	bool changing = false;
	// InterestGrid::SetObserverRefresh(4, 0.5).
	bool refresh = false;
	// InterestGrid::SetDistanceIntervals({{0.5, 2}, {0.8, 3}}).
	bool bands = false;
	// SetObserverStateBudget(observer, budget) on every observer when above 0, which turns the scheduler on.
	uint32_t budget = 0;
	// ChangeDetection::Explicit with replaceable snapshots on both ends, and MarkDirty() on every changed replica.
	bool explicitDirty = false;
	// Threads of the SetSerializeExecutor() pool, the calling thread included; 0 sets no executor.
	unsigned threads = 0;
	// SetSendInterval(): each connection served on one Tick() in this many.
	unsigned sendInterval = 1;
	// Every player holds authority over its avatar and reports its move each tick: the server receives the reports
	// (the accept callback records them), then moves the avatars and their observers from what it accepted.
	bool ownerReports = false;
};

// A persistent pool for SetSerializeExecutor(): threads - 1 workers plus the calling thread take indices from a shared
// counter, as an application's job system would. One thread runs every index inline.
class PoolExecutor final : public RM3SerializeExecutor
{
public:
	explicit PoolExecutor(unsigned threads)
	{
		try
		{
			for (unsigned i = 1; i < threads; ++i)
				workers.emplace_back([this]
				                     { Work(); });
		}
		catch (...)
		{
			Stop();
			throw;
		}
	}
	~PoolExecutor() override { Stop(); }
	PoolExecutor(const PoolExecutor &) = delete;
	PoolExecutor &operator=(const PoolExecutor &) = delete;
	void ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context) override
	{
		if (workers.empty() || count < 2)
		{
			for (unsigned int i = 0; i < count; ++i)
				fn(context, i);
			return;
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			job = {fn, context, count};
			next = 0;
			busy = static_cast<unsigned>(workers.size());
			++generation;
		}
		wake.notify_all();
		Run();
		std::unique_lock<std::mutex> lock(mutex);
		done.wait(lock, [this]
		          { return busy == 0; });
	}

private:
	// Stops and joins the workers started so far.
	void Stop()
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		wake.notify_all();
		for (auto &worker : workers)
			worker.join();
		workers.clear();
	}
	struct Job
	{
		void (*fn)(void *, unsigned int) = nullptr;
		void *context = nullptr;
		unsigned int count = 0;
	};
	void Run()
	{
		for (unsigned int i = next++; i < job.count; i = next++)
			job.fn(job.context, i);
	}
	void Work()
	{
		uint64_t seen = 0;
		for (;;)
		{
			{
				std::unique_lock<std::mutex> lock(mutex);
				wake.wait(lock, [&]
				          { return stopping || generation != seen; });
				if (stopping)
					return;
				seen = generation;
			}
			Run();
			std::lock_guard<std::mutex> lock(mutex);
			if (--busy == 0)
				done.notify_one();
		}
	}
	std::vector<std::thread> workers;
	std::mutex mutex;
	std::condition_variable wake, done;
	Job job;
	std::atomic<unsigned int> next{0};
	unsigned busy = 0;
	uint64_t generation = 0;
	bool stopping = false;
};

bool RegisterCrowd(ReplicationManager &replication, ReplicationRole role, bool explicitDirty, bool ownerReports = false)
{
	return replication.SetRole(role) && replication.RegisterReplica<CrowdReplica>(kCrowdType, 1) &&
	       (!explicitDirty || replication.SetSnapshotPolicy(kCrowdType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable)) &&
	       (!ownerReports || replication.RegisterOwnerUpdate<CrowdReplica, CrowdMove>(1, &CrowdReplica::AcceptMove));
}

// The crowd behind a server Tick on the simulated network, one Active client per player, each observing at its
// avatar. Ticks are 33 ms of virtual time apart; the network steps between ticks, untimed.
void RunCrowdServerTick(benchmark::State &state, const CrowdTickOptions &options)
{
	Crowd crowd(options.players, options.world);
	const unsigned players = crowd.players;
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(players, players);
	auto &host = server->GetReplication();
	if (!RegisterCrowd(host, ReplicationRole::Server, options.explicitDirty, options.ownerReports))
	{
		state.SkipWithError("server setup failed");
		return;
	}
	std::vector<RakPeer *> clients;
	std::vector<PeerGuid> guids;
	constexpr unsigned kBatch = 16;
	for (unsigned first = 0; first < players; first += kBatch)
	{
		for (unsigned i = first; i < first + kBatch && i < players; ++i)
		{
			RakPeer *client = net.AddPeer(1);
			if (!RegisterCrowd(client->GetReplication(), ReplicationRole::Client, options.explicitDirty, options.ownerReports) || net.StartConnect(client, server) != CONNECTION_ATTEMPT_STARTED)
			{
				state.SkipWithError("client setup failed");
				return;
			}
			clients.push_back(client);
			guids.push_back(ToPeerGuid(client->GetMyGUID()));
		}
		const bool active = net.RunUntil([&]
		                                 {
			for (unsigned i = first; i < guids.size(); ++i)
				if (host.GetPeerStatus(guids[i]) != ReplicationPeerStatus::Active)
					return false;
			return true; }, 10000, 5);
		if (!active)
		{
			state.SkipWithError("clients did not become active");
			return;
		}
	}
	InterestGrid &grid = host.GetInterestGrid();
	grid.Configure({{0, 0}, {crowd.world, crowd.world}, 50});
	if (options.refresh)
		grid.SetObserverRefresh(4, 0.5f);
	if (options.bands && !grid.SetDistanceIntervals({{0.5f, 2}, {0.8f, 3}}))
	{
		state.SkipWithError("bands rejected");
		return;
	}
	for (unsigned i = 0; i < players; ++i)
		grid.SetObserverRadius(guids[i], crowd.positions[i], 200, 250);
	std::vector<std::unique_ptr<CrowdReplica>> replicas;
	std::vector<NetworkID> ids;
	for (unsigned i = 0; i < crowd.positions.size(); ++i)
	{
		replicas.push_back(std::make_unique<CrowdReplica>());
		const bool referenced = !options.track ? host.Reference(replicas.back().get(), SpatialScope{crowd.positions[i]}) : host.Reference(replicas.back().get()) && grid.Track(replicas.back()->GetNetworkID(), {crowd.positions[i]});
		if (!referenced)
		{
			state.SkipWithError("replica setup failed");
			return;
		}
		ids.push_back(replicas.back()->GetNetworkID());
	}
	for (unsigned i = 0; i < crowd.vehicles; ++i)
		grid.SetDependency(ids[i], ids[players + i]);
	if (options.budget)
	{
		for (auto guid : guids)
		{
			if (!host.SetObserverStateBudget(guid, options.budget))
			{
				state.SkipWithError("budget rejected");
				return;
			}
		}
	}
	std::unique_ptr<PoolExecutor> executor;
	if (options.threads)
	{
		executor = std::make_unique<PoolExecutor>(options.threads);
		host.SetSerializeExecutor(executor.get());
	}
	host.SetSendInterval(options.sendInterval);
	net.Step(3000);
	host.SetTickMode(ReplicationTickMode::Manual);
	if (options.ownerReports)
	{
		// A rate limit as a game sets one (FrameworkV2's flood cap), above the tick rate so nothing is dropped.
		if (!host.SetOwnerUpdateRateLimit(kCrowdType, 120))
		{
			state.SkipWithError("rate limit rejected");
			return;
		}
		for (unsigned i = 0; i < players; ++i)
		{
			if (!host.SetAuthority(*replicas[i], guids[i]))
			{
				state.SkipWithError("authority rejected");
				return;
			}
		}
		const bool granted = net.RunUntil([&]
		                                  {
			host.Tick();
			for (unsigned i = 0; i < players; ++i)
			{
				auto *copy = clients[i]->GetReplication().FindReplica(ids[i]);
				if (!copy || !clients[i]->GetReplication().HasLocalAuthority(*copy))
					return false;
			}
			return true; }, 10000, 33);
		if (!granted)
		{
			state.SkipWithError("authority not granted");
			return;
		}
		// The server's receive pass is timed: the simulated network delivers to it, but only the loop below reads it.
		net.SetReceiveEnabled(server, false);
	}
	const auto gridBefore = grid.GetStatistics();
	const auto hostBefore = host.GetStatistics();
	const auto receivedBefore = crowdStatesReceived;
	uint64_t notDue = 0, budgetDeferred = 0, accepted = 0, rejected = 0;
	// With owner reports, each player observes where the server last accepted its avatar.
	std::vector<SpatialPoint> observed(crowd.positions.begin(), crowd.positions.begin() + players);
	std::unordered_map<NetworkID, unsigned> avatarOf;
	for (unsigned i = 0; i < players; ++i)
		avatarOf.emplace(ids[i], i);
	std::chrono::steady_clock::duration moving{}, ticking{}, receiving{};
	// Each Tick()'s duration, for the percentiles: with a send interval the ticks differ by which connections they serve.
	// With owner reports, each frame's too: receive pass, moves and Tick(), the serial work of a server tick.
	std::vector<double> tickTimes, frameTimes;
	tickTimes.reserve(static_cast<size_t>(state.max_iterations));
	frameTimes.reserve(static_cast<size_t>(state.max_iterations));
	for (auto _ : state)
	{
		const auto frameStart = std::chrono::steady_clock::now();
		if (options.ownerReports)
		{
			crowdAcceptedMoves.clear();
			for (Packet *packet = server->Receive(); packet; packet = server->Receive())
				server->DeallocatePacket(packet);
			receiving += std::chrono::steady_clock::now() - frameStart;
			accepted += crowdAcceptedMoves.size();
		}
		else
			crowd.Step();
		// The object-move path (SetPosition, which dirties or marks stale the observers a move can affect), timed apart.
		const auto movesStart = std::chrono::steady_clock::now();
		if (options.ownerReports)
		{
			// The avatars where their owners reported them, the vehicles where the server drives them.
			for (const auto &[id, position] : crowdAcceptedMoves)
			{
				grid.SetPosition(id, position);
				observed[avatarOf.at(id)] = position;
			}
			for (unsigned i = players; i < crowd.positions.size(); ++i)
				grid.SetPosition(ids[i], crowd.positions[i]);
		}
		else
		{
			for (unsigned i = 0; i < crowd.positions.size(); ++i)
				grid.SetPosition(ids[i], crowd.positions[i]);
		}
		moving += std::chrono::steady_clock::now() - movesStart;
		for (unsigned i = 0; i < players; ++i)
			grid.SetObserverPosition(guids[i], options.ownerReports ? observed[i] : crowd.positions[i]);
		if (options.changing)
		{
			for (auto &replica : replicas)
			{
				++replica->state.value;
				if (options.explicitDirty)
					host.MarkDirty(*replica);
			}
		}
		const auto tickStart = std::chrono::steady_clock::now();
		host.Tick();
		const auto tickEnd = std::chrono::steady_clock::now();
		const auto tickTime = tickEnd - tickStart;
		ticking += tickTime;
		tickTimes.push_back(std::chrono::duration<double, std::micro>(tickTime).count());
		frameTimes.push_back(std::chrono::duration<double, std::micro>(tickEnd - frameStart).count());
		state.PauseTiming();
		const auto pass = host.GetStatistics();
		notDue += pass.notDueState;
		budgetDeferred += pass.deferredState;
		if (options.ownerReports)
		{
			// Each client moves its avatar and reports it, to arrive before the next frame's receive pass.
			crowd.Step();
			for (unsigned i = 0; i < players; ++i)
			{
				auto *copy = clients[i]->GetReplication().FindReplica(ids[i]);
				if (!copy || !clients[i]->GetReplication().SendOwnerUpdate(*copy, CrowdMove{crowd.positions[i]}))
					++rejected;
			}
		}
		net.Step(33);
		state.ResumeTiming();
	}
	const auto gridAfter = grid.GetStatistics();
	const auto hostAfter = host.GetStatistics();
	const double ticks = static_cast<double>(state.iterations());
	state.counters["rebuilds/tick"] = static_cast<double>(gridAfter.observersRebuilt - gridBefore.observersRebuilt) / ticks;
	state.counters["deferred/tick"] = static_cast<double>(gridAfter.observersDeferred - gridBefore.observersDeferred) / ticks;
	state.counters["states/tick"] = static_cast<double>(crowdStatesReceived - receivedBefore) / ticks;
	state.counters["stateKB/tick"] = static_cast<double>(hostAfter.stateBytes - hostBefore.stateBytes) / 1024.0 / ticks;
	state.counters["notDue/tick"] = static_cast<double>(notDue) / ticks;
	state.counters["deferredState/tick"] = static_cast<double>(budgetDeferred) / ticks;
	state.counters["movesUs/tick"] = std::chrono::duration<double, std::micro>(moving).count() / ticks;
	state.counters["tickUs/tick"] = std::chrono::duration<double, std::micro>(ticking).count() / ticks;
	const auto percentile = [](std::vector<double> &times, double fraction)
	{
		std::sort(times.begin(), times.end());
		return times[std::min(times.size() - 1, static_cast<size_t>(fraction * static_cast<double>(times.size())))];
	};
	if (!tickTimes.empty())
	{
		state.counters["tickP50Us"] = percentile(tickTimes, 0.5);
		state.counters["tickP99Us"] = percentile(tickTimes, 0.99);
	}
	if (options.ownerReports && !frameTimes.empty())
	{
		state.counters["receiveUs/tick"] = std::chrono::duration<double, std::micro>(receiving).count() / ticks;
		state.counters["accepted/tick"] = static_cast<double>(accepted) / ticks;
		// Reports the clients could not send (expected 0): those avatars and observers stay where last accepted.
		state.counters["unsent/tick"] = static_cast<double>(rejected) / ticks;
		state.counters["frameP50Us"] = percentile(frameTimes, 0.5);
		state.counters["frameP99Us"] = percentile(frameTimes, 0.99);
		net.SetReceiveEnabled(server, true);
	}
	for (auto &replica : replicas)
		host.Dereference(replica.get());
	host.SetSerializeExecutor(nullptr);
}

// 800 players on the 4,000 x 4,000 world, state unchanged. The arg picks how replicas enter the grid: 0
// Reference(replica, scope); 1 Reference(replica) then GetInterestGrid().Track(), the path that keeps the replica on the
// runtime's list of ordinary replicas.
void InterestGridCrowdServerTick(benchmark::State &state)
{
	CrowdTickOptions options;
	options.track = state.range(0) != 0;
	RunCrowdServerTick(state, options);
}
BENCHMARK(InterestGridCrowdServerTick)->ArgName("track")->DenseRange(0, 1)->Unit(benchmark::kMicrosecond)->Iterations(200);

// Every replica's state changes every tick. players 800 or 1,500 on the 4,000 x 4,000 world (dense 0), or 300 on a
// 400 x 400 square where most players see most of the others (dense 1). mode 0: defaults, no scheduling; 1: a state
// budget of 1,100 bytes per observer and pass (a game server's usual setting, which keeps the scheduler on); 2: budget and
// SetObserverRefresh(4, 0.5); 3: budget and SetDistanceIntervals({{0.5, 2}, {0.8, 3}}); 4: budget, refresh and bands.
void InterestGridCrowdServerTickChanging(benchmark::State &state)
{
	CrowdTickOptions options;
	options.players = static_cast<unsigned>(state.range(0));
	options.world = state.range(1) ? 400.0f : kCrowdWorld;
	options.changing = true;
	const auto mode = state.range(2);
	options.budget = mode ? 1100 : 0;
	options.refresh = mode == 2 || mode == 4;
	options.bands = mode == 3 || mode == 4;
	RunCrowdServerTick(state, options);
}
BENCHMARK(InterestGridCrowdServerTickChanging)->ArgNames({"players", "dense", "mode"})->ArgsProduct({{800, 1500}, {0}, {0, 1, 2, 3, 4}})->ArgsProduct({{300}, {1}, {0, 1, 2, 3, 4}})->Unit(benchmark::kMicrosecond)->Iterations(200);

// The production configuration (state budget 1,100, SetObserverRefresh(4, 0.5), bands {{0.5, 2}, {0.8, 3}}, every
// replica changing) served through a SetSerializeExecutor() pool of 1, 2, 4 or 8 threads. players 800 or 1,500 on the
// 4,000 x 4,000 world (dense 0), or 300 on the 400 x 400 square (dense 1); explicit 1 uses ChangeDetection::Explicit
// and MarkDirty() on every replica each tick, as a game that knows what changed does. interval is SetSendInterval():
// 2 serves each connection on every other tick, half of them each tick (budget, refresh and bands unscaled).
void InterestGridCrowdServerTickParallel(benchmark::State &state)
{
	CrowdTickOptions options;
	options.players = static_cast<unsigned>(state.range(0));
	options.world = state.range(1) ? 400.0f : kCrowdWorld;
	options.changing = true;
	options.budget = 1100;
	options.refresh = true;
	options.bands = true;
	options.explicitDirty = state.range(2) != 0;
	options.threads = static_cast<unsigned>(state.range(3));
	options.sendInterval = static_cast<unsigned>(state.range(4));
	RunCrowdServerTick(state, options);
}
BENCHMARK(InterestGridCrowdServerTickParallel)->ArgNames({"players", "dense", "explicit", "threads", "interval"})->ArgsProduct({{800, 1500}, {0}, {0, 1}, {1, 2, 4, 8}, {1, 2}})->ArgsProduct({{300}, {1}, {0, 1}, {1, 2, 4, 8}, {1, 2}})->Unit(benchmark::kMicrosecond)->Iterations(200)->UseRealTime();

// InterestGridCrowdServerTickParallel's production configuration with send interval 2, where every player also holds
// authority over its avatar and reports its move every tick, as a game server with client-driven movement does: the
// server's receive pass (owner reports through the accept callback), the moves it applies (SetPosition on what it
// accepted, SetObserverPosition) and Tick() make the frame, whose p50 and p99 are frameP50Us and frameP99Us.
void InterestGridCrowdServerTickOwners(benchmark::State &state)
{
	CrowdTickOptions options;
	options.players = static_cast<unsigned>(state.range(0));
	options.world = state.range(1) ? 400.0f : kCrowdWorld;
	options.changing = true;
	options.budget = 1100;
	options.refresh = true;
	options.bands = true;
	options.explicitDirty = state.range(2) != 0;
	options.threads = static_cast<unsigned>(state.range(3));
	options.sendInterval = 2;
	options.ownerReports = true;
	RunCrowdServerTick(state, options);
}
BENCHMARK(InterestGridCrowdServerTickOwners)->ArgNames({"players", "dense", "explicit", "threads"})->ArgsProduct({{800, 1500}, {0}, {0, 1}, {1, 4}})->ArgsProduct({{300}, {1}, {0, 1}, {1, 4}})->Unit(benchmark::kMicrosecond)->Iterations(200)->UseRealTime();
}
