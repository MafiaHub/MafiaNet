// Copyright (c) 2026, MafiaHub. MIT license.
#include "mafianet/interest_grid.h"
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

namespace interest_grid_bench_detail
{
void InterestGridWorkload(benchmark::State &state)
{
	InterestGrid grid;
	grid.Configure({{0, 0}, {1024, 1024}, 16});
	for (NetworkID i = 0; i < 50000; ++i)
	{
		grid.Track(i, {{static_cast<float>(i % 250) * 4, static_cast<float>(i / 250) * 5}});
	}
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
			{
				grid.SetObserverPosition(PeerGuid{i + 1}, {alternate ? 300.f : 700.f, 150});
			}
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
		{
			++side;
		}
		const float cell = sideLength / static_cast<float>(side);
		uint32_t hash = (i + 1) * 2'654'435'761u ^ salt;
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
			const uint32_t hash = (i + 7) * 2'246'822'519u;
			const float speed = vehicle ? 1.0f : 0.15f;
			steps.push_back({(static_cast<float>(hash & 0xff) / 127.5f - 1) * speed, (static_cast<float>((hash >> 8) & 0xff) / 127.5f - 1) * speed});
		}
		// Drivers ride with their vehicle.
		for (unsigned i = 0; i < vehicles; ++i)
		{
			steps[i] = steps[players + i];
		}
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
			{
				s.x = -s.x;
			}
			if (p.y + s.y < 0 || p.y + s.y > world)
			{
				s.y = -s.y;
			}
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
	{
		grid.Track(Crowd::Id(i), {crowd.positions[i]});
	}
	for (unsigned i = 0; i < kCrowdVehicles; ++i)
	{
		grid.SetDependency(Crowd::Id(i), Crowd::Id(kCrowdObservers + i));
	}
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
		{
			grid.SetPosition(Crowd::Id(i), crowd.positions[i]);
		}
		if (state.range(0))
		{
			for (unsigned i = 0; i < kCrowdObservers; ++i)
			{
				grid.SetObserverPosition(Crowd::Observer(i), crowd.positions[i]);
			}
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
		const uint32_t hash = (i + 7) * 2'246'822'519u;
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
			{
				s.x = -s.x;
			}
			if (p.y + s.y < 0 || p.y + s.y > kCrowdWorld)
			{
				s.y = -s.y;
			}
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
} // namespace interest_grid_bench_detail

using namespace interest_grid_bench_detail;
