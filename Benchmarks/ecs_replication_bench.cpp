// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication (mafianet/ecs.h) on the simulated network: real connected, authorized clients
// that receive and acknowledge. Each iteration times one server pass (server.progress(): receive
// acks, change tracking, per-client pass, send); the network step and the clients run untimed.
// The server peer counts what replication hands to RakPeer::Send (the same boundary the removed
// ReplicaManager3 benchmarks counted at) and times that call, so "send_share" is the part of a
// pass spent enqueueing into the transport rather than replicating.

#include "mafianet/ecs.h"
#include "SimulatedNetwork.h"
#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <vector>

using namespace MafiaNet;

namespace ecs_bench
{
struct Counter
{
	uint32_t value = 0;
};

struct Position
{
	float x = 0, y = 0, z = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Counter>().member<uint32_t>("value").add<ecs::Replicate>();
		world.component<Position>().member<float>("x").member<float>("y").member<float>("z").add<ecs::Replicate>();
	}
};
}

namespace
{
using Clock = std::chrono::steady_clock;

double Seconds(Clock::time_point start)
{
	return std::chrono::duration<double>(Clock::now() - start).count();
}

class TimedPeer : public RakPeer
{
public:
	using RakPeer::Send;
	uint32_t Send(const BitStream *bits, Priority priority, Reliability reliability, char channel, const AddressOrGUID to, bool broadcast, uint32_t receipt) override
	{
		const Clock::time_point start = Clock::now();
		const uint32_t result = RakPeer::Send(bits, priority, reliability, channel, to, broadcast, receipt);
		sendSeconds += Seconds(start);
		++messages;
		bytes += bits->GetNumberOfBytesUsed();
		return result;
	}
	void Reset()
	{
		sendSeconds = 0;
		messages = bytes = 0;
	}
	double sendSeconds = 0;
	uint64_t messages = 0, bytes = 0;
};

struct Rig
{
	// Declared first: the peers outlive the worlds that replicate over them.
	SimulatedNetwork net;
	TimedPeer *serverPeer = nullptr;
	flecs::world server;
	std::vector<std::unique_ptr<flecs::world>> clients;

	explicit Rig(const ecs::ServerConfig &config = {})
	{
		// Room for every client connected and pending at once: they all connect in the same frame,
		// past the default 32 concurrent handshakes.
		serverPeer = static_cast<TimedPeer *>(net.AddCustomPeer(std::make_unique<TimedPeer>(), 512, 256));
		serverPeer->SetMaximumPendingSessions(256, 0);
		net.SetReceiveEnabled(serverPeer, false);
		server.import <ecs_bench::Protocol>();
		server.set(ecs::Server{serverPeer, config});
	}

	void AddClients(int count)
	{
		for (int i = 0; i < count; ++i)
		{
			RakPeer *peer = net.AddPeer(1);
			net.SetReceiveEnabled(peer, false);
			auto world = std::make_unique<flecs::world>();
			world->import <ecs_bench::Protocol>();
			world->set(ecs::Client{peer});
			net.StartConnect(peer, serverPeer);
			clients.push_back(std::move(world));
		}
	}

	// The untimed half of a frame: the network moves, the clients apply and acknowledge.
	void StepClients()
	{
		net.Step(10);
		for (auto &client : clients)
			client->progress();
	}

	// Frames until every client mirrors at least \a entities entities; the server time spent.
	bool Settle(int entities, double *serverSeconds = nullptr, int maxFrames = 20000)
	{
		for (int frame = 0; frame < maxFrames; ++frame)
		{
			StepClients();
			const Clock::time_point start = Clock::now();
			server.progress();
			if (serverSeconds)
				*serverSeconds += Seconds(start);
			bool done = true;
			for (auto &client : clients)
			{
				const auto *status = client->try_get<ecs::ClientStatus>();
				done = done && status && status->state == ecs::ClientStatus::State::Authorized && client->count<ecs::Remote>() >= entities;
			}
			if (done)
				return true;
		}
		int authorized = 0;
		int64_t fewest = INT64_MAX;
		for (auto &client : clients)
		{
			const auto *status = client->try_get<ecs::ClientStatus>();
			authorized += status && status->state == ecs::ClientStatus::State::Authorized;
			fewest = std::min<int64_t>(fewest, client->count<ecs::Remote>());
		}
		std::fprintf(stderr, "settle: %d/%zu authorized, fewest mirrored %lld of %d, server clients %lld\n", authorized, clients.size(), static_cast<long long>(fewest), entities,
		             static_cast<long long>(server.count<ecs::ConnectedClient>()));
		return false;
	}

	uint64_t ServerMutations()
	{
		uint64_t total = 0;
		server.each([&](const ecs::ConnectedClient &, const ecs::ReplicationStats &stats)
		            { total += stats.mutations; });
		return total;
	}
};

void Report(benchmark::State &state, const TimedPeer &peer, double passSeconds)
{
	state.counters["bytes_per_tick"] = benchmark::Counter(static_cast<double>(peer.bytes), benchmark::Counter::kAvgIterations);
	state.counters["messages_per_tick"] = benchmark::Counter(static_cast<double>(peer.messages), benchmark::Counter::kAvgIterations);
	state.counters["send_share"] = passSeconds > 0 ? peer.sendSeconds / passSeconds : 0;
}

// The steady state: \a count replicated entities known to every client, \a changed of them
// written (set<T>(), so change tracking is in the measurement) before each timed pass.
template <class T>
void MeasureSteadyState(benchmark::State &state, int count, int stride = 1)
{
	const int clientCount = static_cast<int>(state.range(0));
	const int changed = static_cast<int>(state.range(1));
	Rig rig;
	std::vector<flecs::entity> entities;
	entities.reserve(count);
	for (int i = 0; i < count; ++i)
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(T{}));
	rig.AddClients(clientCount);
	if (!rig.Settle(count))
	{
		state.SkipWithError("clients never mirrored the world");
		return;
	}
	rig.StepClients();
	rig.server.progress(); // drain the acks of the spawn pass
	rig.serverPeer->Reset();
	const uint64_t mutationsBefore = rig.ServerMutations();
	double total = 0;
	uint32_t generation = 0;
	for (auto _ : state)
	{
		rig.StepClients();
		++generation;
		const Clock::time_point start = Clock::now();
		for (int i = 0; i < changed; ++i)
		{
			T value{};
			if constexpr (sizeof(T) == sizeof(ecs_bench::Counter))
				value.value = generation;
			else
				value.x = static_cast<float>(generation);
			entities[static_cast<size_t>((static_cast<int64_t>(i) * stride) % count)].set(value);
		}
		rig.server.progress();
		const double elapsed = Seconds(start);
		total += elapsed;
		state.SetIterationTime(elapsed);
	}
	const uint64_t mutations = rig.ServerMutations() - mutationsBefore;
	if (mutations != static_cast<uint64_t>(clientCount) * changed * state.iterations())
		state.SkipWithError("unexpected number of mutations sent");
	state.counters["mutations_per_tick"] = benchmark::Counter(static_cast<double>(mutations), benchmark::Counter::kAvgIterations);
	Report(state, *rig.serverPeer, total);
}

// Same shape as the removed ReplicaManager3_ServerTick: 100 entities with one uint32.
void Ecs_ServerTick(benchmark::State &state)
{
	MeasureSteadyState<ecs_bench::Counter>(state, 100);
}
BENCHMARK(Ecs_ServerTick)->ArgsProduct({{1, 8, 100, 200}, {0, 1, 100}})->ArgNames({"clients", "changed_of_100"})->UseManualTime()->Unit(benchmark::kMicrosecond);

// Same shape as the removed ReplicaManager3_LargeWorld: 50000 entities with three floats.
void Ecs_LargeWorld(benchmark::State &state)
{
	MeasureSteadyState<ecs_bench::Position>(state, 50000);
}
BENCHMARK(Ecs_LargeWorld)->ArgsProduct({{1, 20, 100, 200}, {0, 500, 50000}})->ArgNames({"clients", "changed_of_50000"})->UseManualTime()->Unit(benchmark::kMillisecond)->Iterations(20);

// Changed entities scattered over the world (7919 is coprime to 50000).
void Ecs_ScatteredChanges(benchmark::State &state)
{
	MeasureSteadyState<ecs_bench::Position>(state, 50000, 7919);
}
BENCHMARK(Ecs_ScatteredChanges)->Args({1, 500})->Args({20, 500})->ArgNames({"clients", "changed_of_50000"})->UseManualTime()->Unit(benchmark::kMillisecond)->Iterations(20);

// A client joining a world of 1000 entities: server time and bytes until every client mirrors
// all of them (handshake and spawn passes included).
void Ecs_Join1000(benchmark::State &state)
{
	const int clientCount = static_cast<int>(state.range(0));
	uint64_t bytes = 0;
	for (auto _ : state)
	{
		Rig rig;
		for (uint32_t i = 0; i < 1000; ++i)
			rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Counter{i});
		rig.AddClients(clientCount);
		rig.serverPeer->Reset();
		double serverSeconds = 0;
		if (!rig.Settle(1000, &serverSeconds))
		{
			state.SkipWithError("clients never mirrored the world");
			return;
		}
		bytes += rig.serverPeer->bytes;
		state.SetIterationTime(serverSeconds);
	}
	state.counters["bytes_per_join"] = benchmark::Counter(static_cast<double>(bytes), benchmark::Counter::kAvgIterations);
}
BENCHMARK(Ecs_Join1000)->ArgName("clients")->Arg(1)->Arg(8)->Arg(100)->Arg(200)->UseManualTime()->Unit(benchmark::kMicrosecond)->Iterations(8);

// Interest management: 50000 entities on a 10 km square, N clients each seeing a 500 m radius
// (about 400 entities), the observers spread evenly. Every entity moves (Position and Spatial set) before each pass.
void Ecs_InterestWorld(benchmark::State &state)
{
	const int clientCount = static_cast<int>(state.range(0));
	const int changed = static_cast<int>(state.range(1));
	ecs::ServerConfig config;
	config.interest = {{0, 0}, {10000, 10000}, 250};
	Rig rig(config);
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 50000; ++i)
	{
		const float x = static_cast<float>(i % 250) * 40, y = static_cast<float>(i / 250) * 50;
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Position{x, y, 0}).set(ecs::Spatial{{x, y}}));
	}
	rig.AddClients(clientCount);
	// Wait for the connections, then place an observer per client.
	if (!rig.Settle(0))
	{
		state.SkipWithError("clients never connected");
		return;
	}
	// Observers on a square lattice over the map (5 x 4 at 2 km for 20 clients).
	int columns = 1;
	while (columns * columns < clientCount)
		++columns;
	const float spacing = 10000.0f / static_cast<float>(columns);
	int index = 0;
	rig.server.each([&](flecs::entity client, const ecs::ConnectedClient &)
	                {
		const float x = spacing / 2 + static_cast<float>(index % columns) * spacing, y = spacing / 2 + static_cast<float>(index / columns) * spacing;
		client.set(ecs::InterestObserver{{x, y}, 500, 550});
		++index; });
	for (int frame = 0; frame < 200; ++frame)
	{
		rig.StepClients();
		rig.server.progress();
	}
	rig.serverPeer->Reset();
	double total = 0;
	float offset = 0;
	for (auto _ : state)
	{
		rig.StepClients();
		offset = offset > 0 ? 0.0f : 1.0f;
		const Clock::time_point start = Clock::now();
		for (int i = 0; i < changed; ++i)
		{
			const ecs_bench::Position &p = entities[static_cast<size_t>(i)].get<ecs_bench::Position>();
			const ecs_bench::Position moved{p.x + (offset > 0 ? 1.0f : -1.0f), p.y, 0};
			entities[static_cast<size_t>(i)].set(moved).set(ecs::Spatial{{moved.x, moved.y}});
		}
		rig.server.progress();
		const double elapsed = Seconds(start);
		total += elapsed;
		state.SetIterationTime(elapsed);
	}
	uint64_t visible = 0;
	for (auto &client : rig.clients)
		visible += static_cast<uint64_t>(client->count<ecs::Remote>());
	state.counters["visible_per_client"] = static_cast<double>(visible) / clientCount;
	Report(state, *rig.serverPeer, total);
}
BENCHMARK(Ecs_InterestWorld)->ArgsProduct({{1, 20, 100, 200}, {500, 50000}})->ArgNames({"clients", "changed_of_50000"})->UseManualTime()->Unit(benchmark::kMillisecond)->Iterations(20);

// The client side: one client applying \a changed mutations of a 50000-entity world per frame
// (client.progress(): receive, decode, set, acknowledge).
void Ecs_ClientApply(benchmark::State &state)
{
	const int changed = static_cast<int>(state.range(0));
	Rig rig;
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 50000; ++i)
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Position{}));
	rig.AddClients(1);
	if (!rig.Settle(50000))
	{
		state.SkipWithError("client never mirrored the world");
		return;
	}
	flecs::world &client = *rig.clients[0];
	const uint64_t before = client.get<ecs::ReplicationStats>().mutations;
	uint32_t generation = 0;
	for (auto _ : state)
	{
		++generation;
		for (int i = 0; i < changed; ++i)
			entities[static_cast<size_t>(i)].set(ecs_bench::Position{static_cast<float>(generation), 0, 0});
		rig.server.progress();
		rig.net.Step(10);
		const Clock::time_point start = Clock::now();
		client.progress();
		state.SetIterationTime(Seconds(start));
	}
	const uint64_t applied = client.get<ecs::ReplicationStats>().mutations - before;
	state.counters["applied_per_tick"] = benchmark::Counter(static_cast<double>(applied), benchmark::Counter::kAvgIterations);
}
BENCHMARK(Ecs_ClientApply)->ArgName("changed_of_50000")->Arg(500)->Arg(50000)->UseManualTime()->Unit(benchmark::kMillisecond)->Iterations(20);
}
