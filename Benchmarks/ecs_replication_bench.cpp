// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication (mafianet/ecs.h) on the simulated network: real connected, authorized clients
// that receive and acknowledge. Each iteration times one server pass (server.progress(): receive
// acks, change tracking, per-client pass, send); the network step and the clients run untimed.
// The server peer counts what replication hands to RakPeer::Send (the same boundary the removed
// ReplicaManager3 benchmarks counted at), and Rig adds the mutations, which go through SendDatagram.
// "send_share" is the part of a pass spent in Send, so without the mutations (with an executor:
// summed over its threads, so it can pass 1).

#include "mafianet/ecs.h"
#include "mafianet/thread_pool_executor.h"
#include "SimulatedNetwork.h"
#include "allocation_counter.h"
#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#include <deque>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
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

// A game's transform and velocity, as plain floats through reflection.
struct Transform
{
	float x = 0, y = 0, z = 0;
	float qx = 0, qy = 0, qz = 0, qw = 1;
};

struct Velocity
{
	float x = 0, y = 0, z = 0;
};

// The same, through a hand-written codec: centimetres in 32 bits, the rotation as smallest-three in
// 32 bits, the velocity in cm/s in 16 bits.
struct QTransform : Transform
{
};

struct QVelocity : Velocity
{
};

// The same described with the library's quantization traits (Flecs ranges + ecs::Quantize at
// 1 cm, the rotation as smallest-three in 10 bits), and once more with ecs::Extrapolate.
struct Rotation
{
	float qx = 0, qy = 0, qz = 0, qw = 1;
};

struct LTransform
{
	float x = 0, y = 0, z = 0;
	Rotation rot;
};

struct LVelocity
{
	float x = 0, y = 0, z = 0;
};

struct XTransform : LTransform
{
};

struct XVelocity : LVelocity
{
};

template <class T>
void SetYaw(T &t, float yaw)
{
	if constexpr (std::is_base_of_v<LTransform, T>)
	{
		t.rot.qz = std::sin(yaw / 2);
		t.rot.qw = std::cos(yaw / 2);
	}
	else
	{
		t.qz = std::sin(yaw / 2);
		t.qw = std::cos(yaw / 2);
	}
}

struct Model
{
	uint32_t id = 0;
};

void WriteQTransform(const QTransform &t, BitStream &out, const ecs::WriteContext &)
{
	for (float v : {t.x, t.y, t.z})
	{
		out.Write(static_cast<int32_t>(std::lround(v * 100)));
	}
	const float q[4] = {t.qx, t.qy, t.qz, t.qw};
	uint32_t largest = 0;
	for (uint32_t i = 1; i < 4; ++i)
	{
		if (std::fabs(q[i]) > std::fabs(q[largest]))
		{
			largest = i;
		}
	}
	const float sign = q[largest] < 0 ? -1.0f : 1.0f;
	uint32_t packed = largest << 30, shift = 20;
	for (uint32_t i = 0; i < 4; ++i)
	{
		if (i == largest)
		{
			continue;
		}
		const float scaled = (q[i] * sign * 0.70710678f + 0.5f) * 1023.0f; // [-1/sqrt2, 1/sqrt2] to 10 bits
		packed |= static_cast<uint32_t>(std::lround(std::fmin(std::fmax(scaled, 0.0f), 1023.0f))) << shift;
		shift -= 10;
	}
	out.Write(packed);
}

bool ReadQTransform(QTransform &t, BitStream &in, ecs::ReadContext &)
{
	int32_t cm[3];
	uint32_t packed;
	if (!in.Read(cm[0]) || !in.Read(cm[1]) || !in.Read(cm[2]) || !in.Read(packed))
	{
		return false;
	}
	t.x = cm[0] / 100.0f;
	t.y = cm[1] / 100.0f;
	t.z = cm[2] / 100.0f;
	float q[4];
	const uint32_t largest = packed >> 30;
	float sum = 0;
	uint32_t shift = 20;
	for (uint32_t i = 0; i < 4; ++i)
	{
		if (i == largest)
		{
			continue;
		}
		q[i] = ((static_cast<float>((packed >> shift) & 1023u) / 1023.0f) - 0.5f) / 0.70710678f;
		sum += q[i] * q[i];
		shift -= 10;
	}
	q[largest] = std::sqrt(std::fmax(0.0f, 1.0f - sum));
	t.qx = q[0];
	t.qy = q[1];
	t.qz = q[2];
	t.qw = q[3];
	return true;
}

void WriteQVelocity(const QVelocity &v, BitStream &out, const ecs::WriteContext &)
{
	for (float c : {v.x, v.y, v.z})
	{
		out.Write(static_cast<int16_t>(std::lround(std::fmin(std::fmax(c * 100, -32767.0f), 32767.0f))));
	}
}

bool ReadQVelocity(QVelocity &v, BitStream &in, ecs::ReadContext &)
{
	int16_t c[3];
	if (!in.Read(c[0]) || !in.Read(c[1]) || !in.Read(c[2]))
	{
		return false;
	}
	v.x = c[0] / 100.0f;
	v.y = c[1] / 100.0f;
	v.z = c[2] / 100.0f;
	return true;
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Counter>().member<uint32_t>("value").add<ecs::Replicate>();
		world.component<Position>().member<float>("x").member<float>("y").member<float>("z").add<ecs::Replicate>();
		world.component<Transform>()
		    .member<float>("x")
		    .member<float>("y")
		    .member<float>("z")
		    .member<float>("qx")
		    .member<float>("qy")
		    .member<float>("qz")
		    .member<float>("qw")
		    .add<ecs::Replicate>();
		world.component<Velocity>().member<float>("x").member<float>("y").member<float>("z").add<ecs::Replicate>();
		world.component<QTransform>().set(ecs::Replicate{}).set(ecs::Codec::Of<QTransform>(&WriteQTransform, &ReadQTransform, "qtransform", 1));
		world.component<QVelocity>().set(ecs::Replicate{}).set(ecs::Codec::Of<QVelocity>(&WriteQVelocity, &ReadQVelocity, "qvelocity", 1));
		world.component<Model>().member<uint32_t>("id").add<ecs::Replicate>();
		world.component<Rotation>().member<float>("qx").member<float>("qy").member<float>("qz").member<float>("qw").set(ecs::SmallestThree{10});
		auto transform = [](auto component)
		{
			return component.template member<float>("x")
			    .range(-8192, 8192)
			    .template member<float>("y")
			    .range(-8192, 8192)
			    .template member<float>("z")
			    .range(-512, 1536)
			    .template member<Rotation>("rot")
			    .set(ecs::Quantize{0.01})
			    .template add<ecs::Replicate>();
		};
		auto velocity = [](auto component)
		{
			return component.template member<float>("x")
			    .range(-64, 64)
			    .template member<float>("y")
			    .range(-64, 64)
			    .template member<float>("z")
			    .range(-64, 64)
			    .set(ecs::Quantize{0.01})
			    .template add<ecs::Replicate>();
		};
		transform(world.component<LTransform>());
		velocity(world.component<LVelocity>());
		transform(world.component<XTransform>()).template add<ecs::Extrapolate>();
		velocity(world.component<XVelocity>()).template add<ecs::Extrapolate>();
	}
};

// Written by the client that owns the entity (its game moves it): the server relays it to the
// others with its origin time.
struct OTransform : LTransform
{
};

// Its own module, so the protocol of the other scenarios is what it was.
struct OwnedProtocol
{
	OwnedProtocol(flecs::world &world)
	{
		world.module<OwnedProtocol>();
		world.import <ecs::Replication>();
		world.component<Model>().member<uint32_t>("id").add<ecs::Replicate>();
		world.component<Rotation>().member<float>("qx").member<float>("qy").member<float>("qz").member<float>("qw").set(ecs::SmallestThree{10});
		world.component<OTransform>()
		    .member<float>("x")
		    .range(-8192, 8192)
		    .member<float>("y")
		    .range(-8192, 8192)
		    .member<float>("z")
		    .range(-512, 1536)
		    .member<Rotation>("rot")
		    .set(ecs::Quantize{0.01})
		    .set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
	}
};

// Presented on the client: not at all, interpolated, and interpolated along a curve with
// extrapolation.
struct NTransform : LTransform
{
};

struct ITransform : LTransform
{
};

struct STransform : LTransform
{
};

// Position lerped, rotation nlerped; any fraction.
template <class T>
T LerpTransform(const T &a, const T &b, float t)
{
	T out;
	out.x = a.x + (b.x - a.x) * t;
	out.y = a.y + (b.y - a.y) * t;
	out.z = a.z + (b.z - a.z) * t;
	const float dot = a.rot.qx * b.rot.qx + a.rot.qy * b.rot.qy + a.rot.qz * b.rot.qz + a.rot.qw * b.rot.qw;
	const float sign = dot < 0 ? -1.0f : 1.0f;
	out.rot.qx = a.rot.qx + (sign * b.rot.qx - a.rot.qx) * t;
	out.rot.qy = a.rot.qy + (sign * b.rot.qy - a.rot.qy) * t;
	out.rot.qz = a.rot.qz + (sign * b.rot.qz - a.rot.qz) * t;
	out.rot.qw = a.rot.qw + (sign * b.rot.qw - a.rot.qw) * t;
	const float length = std::sqrt(out.rot.qx * out.rot.qx + out.rot.qy * out.rot.qy + out.rot.qz * out.rot.qz + out.rot.qw * out.rot.qw);
	if (length > 0)
	{
		out.rot.qx /= length;
		out.rot.qy /= length;
		out.rot.qz /= length;
		out.rot.qw /= length;
	}
	return out;
}

// A string-heavy record (a character's appearance, say): 40 strings past the small-string
// buffer and a version, presented in steps (nothing between two records).
struct Record
{
	uint32_t version = 0;
	std::string parts[40];
};

Record StepRecord(const Record &a, const Record &b, float t)
{
	return t < 0.5f ? a : b;
}

// Its own module, like OwnedProtocol.
struct PresentedProtocol
{
	PresentedProtocol(flecs::world &world)
	{
		world.module<PresentedProtocol>();
		world.import <ecs::Replication>();
		world.component<Rotation>().member<float>("qx").member<float>("qy").member<float>("qz").member<float>("qw").set(ecs::SmallestThree{10});
		auto transform = [](auto component)
		{
			return component.template member<float>("x")
			    .range(-8192, 8192)
			    .template member<float>("y")
			    .range(-8192, 8192)
			    .template member<float>("z")
			    .range(-512, 1536)
			    .template member<Rotation>("rot")
			    .set(ecs::Quantize{0.01})
			    .template add<ecs::Replicate>();
		};
		transform(world.component<NTransform>());
		transform(world.component<ITransform>()).set(ecs::Interpolate::With(&LerpTransform<ITransform>));
		transform(world.component<STransform>()).set(ecs::Interpolate::With(&LerpTransform<STransform>).Smooth().ExtrapolateFor(4));
		world.component<Record>().member<uint32_t>("version").member<std::string>("parts", 40).add<ecs::Replicate>().set(ecs::Interpolate::With(&StepRecord));
	}
};

template <class ProtocolT>
void Import(flecs::world &world)
{
	world.import <ProtocolT>();
}
} // namespace ecs_bench

namespace ecs_replication_bench_detail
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
		sendNanoseconds.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count(), std::memory_order_relaxed);
		messages.fetch_add(1, std::memory_order_relaxed);
		bytes.fetch_add(bits->GetNumberOfBytesUsed(), std::memory_order_relaxed);
		return result;
	}

	void Reset()
	{
		sendNanoseconds = 0;
		messages = bytes = 0;
	}

	double SendSeconds() const { return static_cast<double>(sendNanoseconds.load()) * 1e-9; }

	// With an executor, clients are served on several threads at once.
	std::atomic<int64_t> sendNanoseconds{0};
	std::atomic<uint64_t> messages{0}, bytes{0};
};

struct Rig
{
	// Declared first: the peers outlive the worlds that replicate over them.
	SimulatedNetwork net;
	TimedPeer *serverPeer = nullptr;
	flecs::world server;
	std::vector<std::unique_ptr<flecs::world>> clients;
	// What the server puts on the wire: every datagram it sends (RakNet reliability, datagram and
	// encryption headers included), plus 28 bytes of IPv4 + UDP headers each.
	SystemAddress serverAddress;
	uint64_t wireBytes = 0, wireDatagrams = 0;

	// Imports the protocol into a world.
	void (*import)(flecs::world &) = nullptr;

	explicit Rig(const ecs::ServerConfig &config = {}, unsigned short capacity = 512, void (*importProtocol)(flecs::world &) = &ecs_bench::Import<ecs_bench::Protocol>)
	    : import(importProtocol)
	{
		// Room for every client connected and pending at once: they all connect in the same frame,
		// past the default 32 concurrent handshakes.
		serverPeer = static_cast<TimedPeer *>(net.AddCustomPeer(std::make_unique<TimedPeer>(), capacity * 2u, capacity));
		serverPeer->SetMaximumPendingSessions(512, 0);
		net.SetReceiveEnabled(serverPeer, false);
		serverAddress = net.AddressOf(serverPeer);
		net.SetTap([this](const SystemAddress &from, const SystemAddress &, const char *, int length)
		           {
			if (from == serverAddress)
			{
				wireBytes += static_cast<uint64_t>(length) + 28;
				++wireDatagrams;
			} });
		import(server);
		server.set(ecs::Server{serverPeer, config});
	}

	void AddClients(int count)
	{
		for (int i = 0; i < count; ++i)
		{
			RakPeer *peer = net.AddPeer(1);
			// Not a random one: the server's maps then order the clients the same in every run, which decides
			// who finds an entity's shared encodings taken.
			SimulatedNetwork::SetGuid(peer, clients.size() + 1);
			net.SetReceiveEnabled(peer, false);
			auto world = std::make_unique<flecs::world>();
			import(*world);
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
		{
			client->progress();
		}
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
			{
				*serverSeconds += Seconds(start);
			}
			bool done = true;
			for (auto &client : clients)
			{
				const auto *status = client->try_get<ecs::ClientStatus>();
				done = done && status && status->state == ecs::ClientStatus::State::Authorized && client->count<ecs::Remote>() >= entities;
			}
			if (done)
			{
				return true;
			}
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

	uint64_t ServerTotal(uint64_t ecs::ReplicationStats::*counter)
	{
		uint64_t total = 0;
		server.each([&](const ecs::ConnectedClient &, const ecs::ReplicationStats &stats)
		            { total += stats.*counter; });
		return total;
	}

	uint64_t ServerMutations() { return ServerTotal(&ecs::ReplicationStats::mutations); }

	// What the server sent since ResetTraffic(): the messages its peer saw, and the mutations.
	void ResetTraffic()
	{
		serverPeer->Reset();
		mutationMessagesBefore = ServerTotal(&ecs::ReplicationStats::mutationMessages);
		mutationBytesBefore = ServerTotal(&ecs::ReplicationStats::mutationBytes);
	}

	uint64_t MessagesSent() { return serverPeer->messages + ServerTotal(&ecs::ReplicationStats::mutationMessages) - mutationMessagesBefore; }

	uint64_t BytesSent() { return serverPeer->bytes + ServerTotal(&ecs::ReplicationStats::mutationBytes) - mutationBytesBefore; }

	uint64_t mutationMessagesBefore = 0, mutationBytesBefore = 0;
};

void Report(benchmark::State &state, Rig &rig, double passSeconds)
{
	state.counters["bytes_per_tick"] = benchmark::Counter(static_cast<double>(rig.BytesSent()), benchmark::Counter::kAvgIterations);
	state.counters["messages_per_tick"] = benchmark::Counter(static_cast<double>(rig.MessagesSent()), benchmark::Counter::kAvgIterations);
	state.counters["send_share"] = passSeconds > 0 ? rig.serverPeer->SendSeconds() / passSeconds : 0;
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
	{
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(T{}));
	}
	rig.AddClients(clientCount);
	if (!rig.Settle(count))
	{
		state.SkipWithError("clients never mirrored the world");
		return;
	}
	rig.StepClients();
	rig.server.progress(); // drain the acks of the spawn pass
	rig.ResetTraffic();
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
			{
				value.value = generation;
			}
			else
			{
				value.x = static_cast<float>(generation);
			}
			entities[static_cast<size_t>((static_cast<int64_t>(i) * stride) % count)].set(value);
		}
		rig.server.progress();
		const double elapsed = Seconds(start);
		total += elapsed;
		state.SetIterationTime(elapsed);
	}
	const uint64_t mutations = rig.ServerMutations() - mutationsBefore;
	if (mutations != static_cast<uint64_t>(clientCount) * changed * state.iterations())
	{
		state.SkipWithError("unexpected number of mutations sent");
	}
	state.counters["mutations_per_tick"] = benchmark::Counter(static_cast<double>(mutations), benchmark::Counter::kAvgIterations);
	Report(state, rig, total);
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
		{
			rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Counter{i});
		}
		rig.AddClients(clientCount);
		rig.ResetTraffic();
		double serverSeconds = 0;
		if (!rig.Settle(1000, &serverSeconds))
		{
			state.SkipWithError("clients never mirrored the world");
			return;
		}
		bytes += rig.BytesSent();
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
	{
		++columns;
	}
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
	rig.ResetTraffic();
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
	{
		visible += static_cast<uint64_t>(client->count<ecs::Remote>());
	}
	state.counters["visible_per_client"] = static_cast<double>(visible) / clientCount;
	Report(state, rig, total);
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
	{
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Position{}));
	}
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
		{
			entities[static_cast<size_t>(i)].set(ecs_bench::Position{static_cast<float>(generation), 0, 0});
		}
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

namespace ecs_replication_bench_detail
{
// A game server as it is today: 300 players who all see each other, each with an avatar; 100
// vehicles, 500 static map objects and 200 NPCs, all visible to everyone (no interest grid). Every
// tick every avatar moves (transform and velocity), a third of the vehicles drive and every NPC
// walks; static objects never change. One iteration is one server tick; the clients receive,
// apply and acknowledge untimed (their apply time is a counter). After the ticks, one more player
// joins the full server (its spawn passes are timed separately). Arg: 0 plain floats through
// reflection, 1 the quantized codec.
template <class TransformT, class VelocityT>
void MeasureGameServer(benchmark::State &state)
{
	const int players = static_cast<int>(state.range(0));
	ecs::ServerConfig config;
	config.deltaHistoryTicks = static_cast<uint32_t>(state.range(2));
	// encoding 4: distance bands from each player's avatar (full rate within 50 m).
	const bool bands = state.range(1) >= 4;
	if (bands)
	{
		config.rateBands = {{50, 1}, {150, 2}, {400, 3}, {800, 6}};
	}
	// encoding 5: and entropy-coded messages.
	config.compressMessages = state.range(1) == 5;
	config.componentStats = true; // the bytes of each component (counters below; ~5% of the pass)
	// threads: every client's pass and the value recording on a pool (ServerConfig::executor).
	std::unique_ptr<ThreadPoolExecutor> pool;
	if (state.range(3) > 1)
	{
		pool = std::make_unique<ThreadPoolExecutor>(static_cast<unsigned>(state.range(3)));
		config.executor = pool.get();
	}
	Rig rig(config);
	auto transform = [](float x, float y, float yaw)
	{
		TransformT t;
		t.x = x;
		t.y = y;
		t.z = 10;
		ecs_bench::SetYaw(t, yaw);
		return t;
	};
	auto velocity = [](float x, float y)
	{
		VelocityT v;
		v.x = x;
		v.y = y;
		return v;
	};
	std::vector<flecs::entity> avatars, vehicles, npcs;
	for (int i = 0; i < players; ++i)
	{
		avatars.push_back(rig.server.entity().add<ecs::Replicated>().set(transform(static_cast<float>(i), 0, 0)).set(velocity(0, 0)).set(ecs_bench::Model{1}));
	}
	for (int i = 0; i < 100; ++i)
	{
		vehicles.push_back(rig.server.entity().add<ecs::Replicated>().set(transform(static_cast<float>(i) * 10, 50, 0)).set(velocity(0, 0)).set(ecs_bench::Model{2}));
	}
	for (int i = 0; i < 500; ++i)
	{
		rig.server.entity().add<ecs::Replicated>().set(transform(static_cast<float>(i % 25) * 40, static_cast<float>(i / 25) * 40, 0)).set(ecs_bench::Model{100u + static_cast<uint32_t>(i % 50)});
	}
	for (int i = 0; i < 200; ++i)
	{
		npcs.push_back(rig.server.entity().add<ecs::Replicated>().set(transform(static_cast<float>(i) * 5, 100, 0)).set(ecs_bench::Model{3}));
	}
	const int total = players + 100 + 500 + 200;
	rig.AddClients(players);
	if (!rig.Settle(total))
	{
		state.SkipWithError("clients never mirrored the world");
		return;
	}
	// Each player owns its avatar (and looks from it, for the bands).
	std::vector<flecs::entity> clientEntities;
	rig.server.each([&](flecs::entity e, const ecs::ConnectedClient &)
	                { clientEntities.push_back(e); });
	for (size_t i = 0; i < clientEntities.size() && i < avatars.size(); ++i)
	{
		avatars[i].add<ecs::OwnedBy>(clientEntities[i]);
	}
	auto place = [&](flecs::entity e)
	{
		if (bands)
		{
			const auto &t = e.get<TransformT>();
			e.set(ecs::Spatial{{t.x, t.y}});
		}
	};
	auto look = [&]()
	{
		if (bands)
		{
			for (size_t i = 0; i < clientEntities.size() && i < avatars.size(); ++i)
			{
				const auto &t = avatars[i].get<TransformT>();
				clientEntities[i].set(ecs::InterestObserver{{t.x, t.y}, 100'000, 100'000});
			}
		}
	};
	{
		std::vector<flecs::entity> all;
		rig.server.each([&](flecs::entity e, const TransformT &)
		                { all.push_back(e); });
		for (auto &e : all)
		{
			place(e);
		}
	}
	look();
	for (int i = 0; i < 20; ++i)
	{
		rig.StepClients();
		rig.server.progress();
	}
	rig.ResetTraffic();
	rig.wireBytes = rig.wireDatagrams = 0;

	double serverTotal = 0, clientTotal = 0;
	uint32_t tick = 0;
	// Each component's share of the measured ticks.
	const ecs::ComponentTraffic trafficBefore = rig.server.has<ecs::ComponentTraffic>() ? rig.server.get<ecs::ComponentTraffic>() : ecs::ComponentTraffic{};
	for (auto _ : state)
	{
		++tick;
		rig.net.Step(10);
		const Clock::time_point clientsStart = Clock::now();
		for (auto &client : rig.clients)
		{
			client->progress();
		}
		clientTotal += Seconds(clientsStart);

		const Clock::time_point start = Clock::now();
		const float t = static_cast<float>(tick) * 0.016f;
		for (size_t i = 0; i < avatars.size(); ++i)
		{
			const float a = t + static_cast<float>(i);
			avatars[i].set(transform(static_cast<float>(i) + std::cos(a) * 5, std::sin(a) * 5, a)).set(velocity(-std::sin(a) * 5, std::cos(a) * 5));
			place(avatars[i]);
		}
		for (size_t i = tick % 3; i < vehicles.size(); i += 3)
		{
			const float a = t + static_cast<float>(i);
			vehicles[i].set(transform(static_cast<float>(i) * 10 + t * 20, 50, a)).set(velocity(20, 0));
			place(vehicles[i]);
		}
		for (size_t i = 0; i < npcs.size(); ++i)
		{
			npcs[i].set(transform(static_cast<float>(i) * 5 + std::sin(t + static_cast<float>(i)), 100, t));
			place(npcs[i]);
		}
		if (tick % 10 == 0)
		{
			look();
		}
		rig.server.progress();
		const double elapsed = Seconds(start);
		serverTotal += elapsed;
		state.SetIterationTime(elapsed);
	}
	const double ticks = static_cast<double>(state.iterations());
	rig.net.Step(10); // the last tick's datagrams leave
	const double wirePerClientTick = static_cast<double>(rig.wireBytes) / ticks / players;
	state.counters["wire_bytes_per_client_tick"] = wirePerClientTick;
	state.counters["wire_kbit_s_per_client_30hz"] = wirePerClientTick * 8 * 30 / 1000;
	state.counters["datagrams_per_client_tick"] = static_cast<double>(rig.wireDatagrams) / ticks / players;
	const double bytesPerClientTick = static_cast<double>(rig.BytesSent()) / ticks / players;
	state.counters["bytes_per_client_tick"] = bytesPerClientTick;
	state.counters["kbit_s_per_client_30hz"] = bytesPerClientTick * 8 * 30 / 1000;
	state.counters["client_apply_us"] = clientTotal / ticks / players * 1e6;
	state.counters["send_share"] = serverTotal > 0 ? rig.serverPeer->SendSeconds() / serverTotal : 0;
	// Values per component (the ones sent), and the rest of the messages: ids, masks, baselines,
	// headers (before compression, so not meaningful with encoding 5).
	if (rig.server.has<ecs::ComponentTraffic>())
	{
		double values = 0;
		for (const ecs::ComponentBytes &entry : rig.server.get<ecs::ComponentTraffic>().components)
		{
			const ecs::ComponentBytes *before = trafficBefore.Find(entry.component);
			const uint64_t bits = entry.mutationBits - (before ? before->mutationBits : 0);
			if (!bits)
			{
				continue;
			}
			const double bytes = static_cast<double>(bits) / 8 / ticks / players;
			values += bytes;
			state.counters["bytes_" + std::string(flecs::entity(rig.server, entry.component).name().c_str())] = bytes;
		}
		state.counters["bytes_framing"] = bytesPerClientTick - values;
	}

	// One more player joins the full server.
	rig.ResetTraffic();
	rig.AddClients(1);
	double joinSeconds = 0;
	if (rig.Settle(total, &joinSeconds))
	{
		state.counters["join_server_ms_total"] = joinSeconds * 1e3;
		uint64_t joinBytes = 0;
		rig.server.each([&](flecs::entity e, const ecs::ConnectedClient &, const ecs::ReplicationStats &stats)
		                {
			if (std::find(clientEntities.begin(), clientEntities.end(), e) == clientEntities.end()){
				joinBytes = stats.updateBytes + stats.mutationBytes;
} });
		state.counters["join_bytes"] = static_cast<double>(joinBytes);
	}
}

// encoding: 0 plain floats (reflection), 1 a hand-written quantizing codec, 2 the quantization
// traits, 3 the traits with ecs::Extrapolate, 4 that with distance bands (ServerConfig::rateBands),
// 5 that with entropy-coded messages (ServerConfig::compressMessages). delta: ServerConfig::deltaHistoryTicks (0: every
// mutation against defaults, no acknowledged baselines).
void Ecs_GameServer(benchmark::State &state)
{
	switch (state.range(1))
	{
	case 0:
		MeasureGameServer<ecs_bench::Transform, ecs_bench::Velocity>(state);
		break;
	case 1:
		MeasureGameServer<ecs_bench::QTransform, ecs_bench::QVelocity>(state);
		break;
	case 2:
		MeasureGameServer<ecs_bench::LTransform, ecs_bench::LVelocity>(state);
		break;
	default: // 3, and 4 / 5 with distance bands / compression
		MeasureGameServer<ecs_bench::XTransform, ecs_bench::XVelocity>(state);
		break;
	}
}

BENCHMARK(Ecs_GameServer)
    ->Args({300, 0, 0, 1})
    ->Args({300, 1, 0, 1})
    ->Args({300, 2, 0, 1})
    ->Args({300, 0, 32, 1})
    ->Args({300, 2, 32, 1})
    ->Args({300, 3, 32, 1})
    ->Args({300, 4, 32, 1})
    ->Args({300, 5, 32, 1})
    ->Args({300, 3, 32, 8})
    ->Args({300, 5, 32, 8})
    ->ArgNames({"players", "encoding", "delta", "threads"})
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(200);

// What presenting costs a client: 2,000 remote entities, all moving every tick, their transform
// not presented, interpolated, or interpolated along a curve with extrapolation. The time is the
// client's whole frame (receiving, applying, presenting).
template <class TransformT>
void MeasureClientPresent(benchmark::State &state)
{
	const int count = 2000;
	Rig rig({}, 512, &ecs_bench::Import<ecs_bench::PresentedProtocol>);
	auto transform = [](float x, float y, float yaw)
	{
		TransformT t;
		t.x = x;
		t.y = y;
		t.z = 10;
		ecs_bench::SetYaw(t, yaw);
		return t;
	};
	std::vector<flecs::entity> entities;
	for (int i = 0; i < count; ++i)
	{
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(transform(static_cast<float>(i), 0, 0)));
	}
	rig.AddClients(1);
	if (!rig.Settle(count))
	{
		state.SkipWithError("client never mirrored the world");
		return;
	}
	flecs::world &client = *rig.clients[0];
	uint32_t tick = 0;
	auto move = [&]()
	{
		++tick;
		const float t = static_cast<float>(tick) * 0.016f;
		for (size_t i = 0; i < entities.size(); ++i)
		{
			const float a = t + static_cast<float>(i);
			entities[i].set(transform(static_cast<float>(i) + std::cos(a) * 5, std::sin(a) * 5, a));
		}
		rig.server.progress();
		rig.net.Step(10);
	};
	for (int i = 0; i < 60; ++i)
	{
		move();
		client.progress();
	}
	for (auto _ : state)
	{
		move();
		const Clock::time_point start = Clock::now();
		client.progress();
		state.SetIterationTime(Seconds(start));
	}
	state.counters["presented"] = static_cast<double>(client.count<ecs::Presentation>());
}

// presentation: 0 none, 1 interpolated, 2 a curve with extrapolation.
void Ecs_ClientPresent(benchmark::State &state)
{
	switch (state.range(0))
	{
	case 0:
		MeasureClientPresent<ecs_bench::NTransform>(state);
		break;
	case 1:
		MeasureClientPresent<ecs_bench::ITransform>(state);
		break;
	default:
		MeasureClientPresent<ecs_bench::STransform>(state);
		break;
	}
}

BENCHMARK(Ecs_ClientPresent)->ArgName("presentation")->Arg(0)->Arg(1)->Arg(2)->UseManualTime()->Unit(benchmark::kMicrosecond)->Iterations(300);

// What presenting string-heavy values costs a client: 300 remote entities with an interpolated
// ecs_bench::Record, at rest or with a new version every tick. The time is the client's frame.
void Ecs_ClientPresentRecords(benchmark::State &state)
{
	const int count = 300;
	const bool moving = state.range(0) != 0;
	Rig rig({}, 512, &ecs_bench::Import<ecs_bench::PresentedProtocol>);
	ecs_bench::Record record;
	for (int i = 0; i < 40; ++i)
	{
		record.parts[i] = "appearance-part-" + std::to_string(i) + "-of-a-character";
	}
	std::vector<flecs::entity> entities;
	for (int i = 0; i < count; ++i)
	{
		entities.push_back(rig.server.entity().add<ecs::Replicated>().set(record));
	}
	rig.AddClients(1);
	if (!rig.Settle(count))
	{
		state.SkipWithError("client never mirrored the world");
		return;
	}
	flecs::world &client = *rig.clients[0];
	auto step = [&]()
	{
		if (moving)
		{
			for (flecs::entity entity : entities)
			{
				entity.ensure<ecs_bench::Record>().version += 1;
				entity.modified<ecs_bench::Record>();
			}
		}
		rig.server.progress();
		rig.net.Step(10);
	};
	for (int i = 0; i < 60; ++i)
	{
		step();
		client.progress();
	}
	for (auto _ : state)
	{
		step();
		const Clock::time_point start = Clock::now();
		client.progress();
		state.SetIterationTime(Seconds(start));
	}
	state.counters["presented"] = static_cast<double>(client.count<ecs::Presentation>());
}

BENCHMARK(Ecs_ClientPresentRecords)->ArgName("moving")->Arg(0)->Arg(1)->UseManualTime()->Unit(benchmark::kMicrosecond)->Iterations(300);

// Owner-written state, the way a multiplayer mod replicates: every player's game moves its own
// avatar and writes its transform each tick, and the server relays it to the others with its
// origin time. bands: distance bands from each player's avatar, as in Ecs_GameServer.
void Ecs_OwnedAvatars(benchmark::State &state)
{
	const int players = static_cast<int>(state.range(0));
	const bool bands = state.range(1) != 0;
	ecs::ServerConfig config;
	if (bands)
	{
		config.rateBands = {{50, 1}, {150, 2}, {400, 3}, {800, 6}};
	}
	Rig rig(config, 512, &ecs_bench::Import<ecs_bench::OwnedProtocol>);
	auto transform = [](float x, float y, float yaw)
	{
		ecs_bench::OTransform t;
		t.x = x;
		t.y = y;
		t.z = 10;
		ecs_bench::SetYaw(t, yaw);
		return t;
	};
	// A 20 x 15 grid, 20 m apart.
	auto home = [](size_t i)
	{
		return std::pair<float, float>{static_cast<float>(i % 20) * 20, static_cast<float>(i / 20) * 20};
	};
	std::vector<flecs::entity> avatars;
	for (int i = 0; i < players; ++i)
	{
		const auto [x, y] = home(static_cast<size_t>(i));
		avatars.push_back(rig.server.entity().add<ecs::Replicated>().set(transform(x, y, 0)).set(ecs_bench::Model{1}).set(ecs::Spatial{{x, y}}));
	}
	rig.AddClients(players);
	if (!rig.Settle(players))
	{
		state.SkipWithError("clients never mirrored the world");
		return;
	}
	std::vector<flecs::entity> clientEntities;
	rig.server.each([&](flecs::entity e, const ecs::ConnectedClient &)
	                { clientEntities.push_back(e); });
	// The world of the client behind each server-side client entity.
	std::vector<flecs::world *> worlds(clientEntities.size(), nullptr);
	for (size_t i = 0; i < clientEntities.size(); ++i)
	{
		const PeerGuid guid = clientEntities[i].get<ecs::ConnectedClient>().guid;
		for (auto &client : rig.clients)
		{
			if (ToPeerGuid(client->get<ecs::Client>().peer->GetMyGUID()) == guid)
			{
				worlds[i] = client.get();
			}
		}
		avatars[i].add<ecs::OwnedBy>(clientEntities[i]);
		const auto [x, y] = home(i);
		clientEntities[i].set(ecs::InterestObserver{{x, y}, 100'000, 100'000});
	}
	std::vector<flecs::entity> mirrors(avatars.size());
	uint32_t tick = 0;
	// Every game moves its avatar on a 5 m circle and writes it.
	auto play = [&]()
	{
		++tick;
		const float t = static_cast<float>(tick) * 0.016f;
		for (size_t i = 0; i < avatars.size(); ++i)
		{
			if (!worlds[i])
			{
				continue;
			}
			if (!mirrors[i].is_valid())
			{
				mirrors[i] = flecs::entity(*worlds[i], ecs::FindRemote(*worlds[i], avatars[i]));
			}
			if (!mirrors[i].is_valid() || !mirrors[i].has<ecs::Controlled>())
			{
				continue;
			}
			const auto [x, y] = home(i);
			const float a = t + static_cast<float>(i);
			mirrors[i].set(transform(x + std::cos(a) * 5, y + std::sin(a) * 5, a));
		}
	};
	for (int i = 0; i < 60; ++i)
	{
		play();
		rig.StepClients();
		rig.server.progress();
	}
	rig.ResetTraffic();
	rig.wireBytes = rig.wireDatagrams = 0;
	const uint64_t mutationsBefore = rig.ServerMutations();

	double serverTotal = 0;
	for (auto _ : state)
	{
		play();
		rig.StepClients();
		const Clock::time_point start = Clock::now();
		rig.server.progress();
		const double elapsed = Seconds(start);
		serverTotal += elapsed;
		state.SetIterationTime(elapsed);
	}
	const double ticks = static_cast<double>(state.iterations());
	rig.net.Step(10); // the last tick's datagrams leave
	const double wirePerClientTick = static_cast<double>(rig.wireBytes) / ticks / players;
	const double mutations = static_cast<double>(rig.ServerMutations() - mutationsBefore);
	state.counters["wire_bytes_per_client_tick"] = wirePerClientTick;
	state.counters["wire_kbit_s_per_client_30hz"] = wirePerClientTick * 8 * 30 / 1000;
	state.counters["bytes_per_client_tick"] = static_cast<double>(rig.BytesSent()) / ticks / players;
	state.counters["bytes_per_mutation"] = mutations > 0 ? static_cast<double>(rig.BytesSent()) / mutations : 0;
	state.counters["mutations_per_client_tick"] = mutations / ticks / players;
	state.counters["send_share"] = serverTotal > 0 ? rig.serverPeer->SendSeconds() / serverTotal : 0;
}

BENCHMARK(Ecs_OwnedAvatars)->ArgsProduct({{300}, {0, 1}})->ArgNames({"players", "bands"})->UseManualTime()->Unit(benchmark::kMillisecond)->Iterations(200);

// A city server: \a players clients on an 8 x 8 km map with the interest grid (300 m view),
// 500 vehicles (a third driving), 1,000 static meshes, and short-lived particle effects (10
// spawned and 10 despawned every tick). Players walk 5 m/s, vehicles drive 20 m/s, ticks at 30 Hz.
// hotspot: the percentage of players crowded into a 300 m square (a town square, a race start).
// Positions use the quantization traits with Extrapolate; rate bands slow the far half of the view.
void Ecs_CityServer(benchmark::State &state)
{
	const int players = static_cast<int>(state.range(0));
	const int hotspot = static_cast<int>(state.range(1));
	// tuning: 0 defaults; 1 observers rebuild their visible sets every 4th pass on small moves
	// (InterestGrid::SetObserverRefresh); 2 that, with the rebuilds on 8 threads (executor);
	// 3 that, with proximity tiers (the 32 nearest every tick, the next 64 every 2nd, the rest
	// every 4th); 4 that, ranked by where each player looks (ServerConfig::rankFacing 2).
	const int tuning = static_cast<int>(state.range(2));
	ecs::ServerConfig config;
	config.interest = {{-4096, -4096}, {4096, 4096}, 64};
	config.rateBands = {{150, 2}, {250, 3}};
	if (tuning >= 3)
	{
		config.rankTiers = {{32, 1}, {64, 2}, {0, 4}};
	}
	if (tuning >= 4)
	{
		config.rankFacing = 2;
	}
	std::unique_ptr<ThreadPoolExecutor> pool;
	if (tuning >= 2)
	{
		pool = std::make_unique<ThreadPoolExecutor>(8);
		config.executor = pool.get();
	}
	Rig rig(config, static_cast<unsigned short>(players + 64));
	if (tuning >= 1)
	{
		ecs::GetInterestGrid(rig.server)->SetObserverRefresh(4, 0.5f);
	}
	uint32_t seed = 12345;
	auto random = [&](float lo, float hi)
	{
		seed = seed * 1'664'525u + 1'013'904'223u;
		return lo + (hi - lo) * static_cast<float>(seed >> 8) / 16777216.0f;
	};
	auto place = [](flecs::entity e, float x, float y, float yaw)
	{
		ecs_bench::XTransform t;
		t.x = x;
		t.y = y;
		t.z = 10;
		ecs_bench::SetYaw(t, yaw);
		e.set(t).set(ecs::Spatial{{x, y}});
	};
	// The world before anyone joins.
	std::vector<flecs::entity> vehicles;
	for (int i = 0; i < 500; ++i)
	{
		flecs::entity v = rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{2}).set(ecs_bench::XVelocity{});
		place(v, random(-4000, 4000), random(-4000, 4000), random(0, 6.28f));
		vehicles.push_back(v);
	}
	for (int i = 0; i < 1000; ++i)
	{
		place(rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{100u + static_cast<uint32_t>(i % 50)}), random(-4000, 4000), random(-4000, 4000), 0);
	}

	// Clients connect in batches (the transport takes a few hundred handshakes at once).
	for (int connected = 0; connected < players;)
	{
		const int batch = std::min(250, players - connected);
		rig.AddClients(batch);
		connected += batch;
		bool all = false;
		for (int frame = 0; frame < 3000 && !all; ++frame)
		{
			rig.StepClients();
			rig.server.progress();
			all = true;
			for (size_t c = rig.clients.size() - static_cast<size_t>(batch); c < rig.clients.size() && all; ++c)
			{
				const auto *status = rig.clients[c]->try_get<ecs::ClientStatus>();
				all = status && status->state == ecs::ClientStatus::State::Authorized;
			}
		}
		if (!all)
		{
			int authorized = 0;
			for (auto &c : rig.clients)
			{
				const auto *status = c->try_get<ecs::ClientStatus>();
				authorized += status && status->state == ecs::ClientStatus::State::Authorized;
			}
			std::fprintf(stderr, "connect: %d of %zu authorized, server clients %d\n", authorized, rig.clients.size(), static_cast<int>(rig.server.count<ecs::ConnectedClient>()));
			state.SkipWithError("clients did not connect");
			return;
		}
	}
	// An avatar per player, owned, its client looking from it.
	std::vector<flecs::entity> clientEntities, avatars;
	rig.server.each([&](flecs::entity e, const ecs::ConnectedClient &)
	                { clientEntities.push_back(e); });
	const int crowded = players * hotspot / 100;
	for (size_t i = 0; i < clientEntities.size(); ++i)
	{
		const bool inHotspot = static_cast<int>(i) < crowded;
		const float x = inHotspot ? random(-150, 150) : random(-4000, 4000), y = inHotspot ? random(-150, 150) : random(-4000, 4000);
		flecs::entity a = rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{1}).set(ecs_bench::XVelocity{}).add<ecs::OwnedBy>(clientEntities[i]);
		place(a, x, y, random(0, 6.28f));
		clientEntities[i].set(ecs::InterestObserver{{x, y}, 300, 330});
		avatars.push_back(a);
	}
	std::deque<flecs::entity> effects;
	for (int i = 0; i < 300; ++i)
	{
		flecs::entity fx = rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{9});
		const auto &at = avatars[static_cast<size_t>(i) % avatars.size()].get<ecs_bench::XTransform>();
		place(fx, at.x + random(-20, 20), at.y + random(-20, 20), 0);
		effects.push_back(fx);
	}
	for (int i = 0; i < 100; ++i)
	{
		rig.StepClients();
		rig.server.progress();
	}
	rig.ResetTraffic();
	rig.wireBytes = rig.wireDatagrams = 0;

	double clientTotal = 0, gameTotal = 0, passTotal = 0;
	uint32_t tick = 0;
	for (auto _ : state)
	{
		++tick;
		rig.net.Step(10);
		const Clock::time_point clientsStart = Clock::now();
		for (auto &client : rig.clients)
		{
			client->progress();
		}
		clientTotal += Seconds(clientsStart);

		const Clock::time_point start = Clock::now();
		for (size_t i = 0; i < avatars.size(); ++i)
		{
			const auto t = avatars[i].get<ecs_bench::XTransform>();
			const float heading = static_cast<float>(i) * 0.37f + static_cast<float>(tick) * 0.01f;
			const float x = std::clamp(t.x + std::cos(heading) * 0.167f, -4000.0f, 4000.0f), y = std::clamp(t.y + std::sin(heading) * 0.167f, -4000.0f, 4000.0f);
			place(avatars[i], x, y, heading);
			ecs_bench::XVelocity v;
			v.x = std::cos(heading) * 5;
			v.y = std::sin(heading) * 5;
			avatars[i].set(v);
			if (tick % 10 == 0)
			{
				ecs::InterestObserver observer{{x, y}, 300, 330};
				observer.facing = {std::cos(heading), std::sin(heading)};
				clientEntities[i].set(observer);
			}
		}
		for (size_t i = tick % 3; i < vehicles.size(); i += 3)
		{
			const auto t = vehicles[i].get<ecs_bench::XTransform>();
			const float heading = static_cast<float>(i);
			place(vehicles[i], std::clamp(t.x + std::cos(heading) * 0.667f, -4000.0f, 4000.0f), std::clamp(t.y + std::sin(heading) * 0.667f, -4000.0f, 4000.0f), heading);
		}
		for (int i = 0; i < 10; ++i)
		{
			effects.front().destruct();
			effects.pop_front();
			flecs::entity fx = rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{9});
			const auto &at = avatars[(tick * 10 + static_cast<uint32_t>(i)) % avatars.size()].get<ecs_bench::XTransform>();
			place(fx, at.x + random(-20, 20), at.y + random(-20, 20), 0);
			effects.push_back(fx);
		}
		const Clock::time_point pass = Clock::now();
		gameTotal += std::chrono::duration<double>(pass - start).count();
		rig.server.progress();
		passTotal += Seconds(pass);
		state.SetIterationTime(Seconds(start));
	}
	const double ticks = static_cast<double>(state.iterations());
	state.counters["game_ms"] = gameTotal / ticks * 1e3;
	state.counters["replication_ms"] = passTotal / ticks * 1e3;
	rig.net.Step(10);
	uint64_t visible = 0;
	for (auto &client : rig.clients)
	{
		visible += static_cast<uint64_t>(client->count<ecs::Remote>());
	}
	const double wirePerClientTick = static_cast<double>(rig.wireBytes) / ticks / players;
	state.counters["visible_per_client"] = static_cast<double>(visible) / players;
	state.counters["bytes_per_client_tick"] = static_cast<double>(rig.BytesSent()) / ticks / players;
	state.counters["wire_kbit_s_per_client_30hz"] = wirePerClientTick * 8 * 30 / 1000;
	state.counters["server_mbit_s_30hz"] = static_cast<double>(rig.wireBytes) / ticks * 8 * 30 / 1e6;
	state.counters["client_apply_us"] = clientTotal / ticks / players * 1e6;
}

// Players gathered in one room: \a players clients whose avatars stand in a 20 m square, so every
// player is in every other player's view (layout 0), or the same players spread over an 8 x 8 km
// map (layout 1). Each game moves and writes its own avatar every tick and the server relays it,
// with the interest grid (300 m view) on. threads: the server's executor (0: none). latency: 1
// gives each client its own one-way delay of 10 to 120 ms (5 ms jitter), so clients acknowledge
// different ticks, as players on a public server do; 0 keeps every link at 1 ms. scene: 1 sets
// distance bands inside the room; 2 gives every avatar an object elsewhere that is relevant with it
// and adds landmarks with their own range; 3 leaves half the players standing still and a quarter
// writing every third tick.
// allocs_per_tick and alloc_bytes_per_tick count operator new in server.progress(), on every thread
// (allocation_counter.h), over 20 more ticks after the timed ones; a sanitizer build leaves them out.
void MeasureCrowd(benchmark::State &state, int scene)
{
	const int players = static_cast<int>(state.range(0));
	const bool spread = state.range(1) != 0;
	const unsigned threads = static_cast<unsigned>(state.range(2));
	const bool latency = state.range(3) != 0;
	ecs::ServerConfig config;
	config.interest = {{-4096, -4096}, {4096, 4096}, 64};
	std::unique_ptr<ThreadPoolExecutor> pool;
	if (threads)
	{
		pool = std::make_unique<ThreadPoolExecutor>(threads);
		config.executor = pool.get();
	}
	Rig rig(config, static_cast<unsigned short>(players + 64), &ecs_bench::Import<ecs_bench::OwnedProtocol>);
	for (int connected = 0; connected < players;)
	{
		const int batch = std::min(250, players - connected);
		rig.AddClients(batch);
		connected += batch;
		bool all = false;
		for (int frame = 0; frame < 3000 && !all; ++frame)
		{
			rig.StepClients();
			rig.server.progress();
			all = true;
			for (size_t c = rig.clients.size() - static_cast<size_t>(batch); c < rig.clients.size() && all; ++c)
			{
				const auto *status = rig.clients[c]->try_get<ecs::ClientStatus>();
				all = status && status->state == ecs::ClientStatus::State::Authorized;
			}
		}
		if (!all)
		{
			state.SkipWithError("clients did not connect");
			return;
		}
	}
	uint32_t seed = 12345;
	auto random = [&](float lo, float hi)
	{
		seed = seed * 1'664'525u + 1'013'904'223u;
		return lo + (hi - lo) * static_cast<float>(seed >> 8) / 16777216.0f;
	};
	auto transform = [](float x, float y, float yaw)
	{
		ecs_bench::OTransform t;
		t.x = x;
		t.y = y;
		t.z = 10;
		ecs_bench::SetYaw(t, yaw);
		return t;
	};
	if (latency)
	{
		for (auto &client : rig.clients)
		{
			SimulatedNetwork::LinkRule rule;
			rule.delayMs = 10 + static_cast<uint32_t>(random(0, 110));
			rule.jitterMs = 5;
			rig.net.SetLinkBothWays(static_cast<RakPeer *>(client->get<ecs::Client>().peer), rig.serverPeer, rule);
		}
	}
	std::vector<flecs::entity> clientEntities, avatars;
	rig.server.each([&](flecs::entity e, const ecs::ConnectedClient &)
	                { clientEntities.push_back(e); });
	std::vector<std::pair<float, float>> homes;
	std::vector<flecs::world *> worlds(clientEntities.size(), nullptr);
	for (size_t i = 0; i < clientEntities.size(); ++i)
	{
		const float x = spread ? random(-4000, 4000) : random(-10, 10), y = spread ? random(-4000, 4000) : random(-10, 10);
		homes.push_back({x, y});
		avatars.push_back(rig.server.entity().add<ecs::Replicated>().set(transform(x, y, 0)).set(ecs_bench::Model{1}).set(ecs::Spatial{{x, y}}).add<ecs::OwnedBy>(clientEntities[i]));
		clientEntities[i].set(ecs::InterestObserver{{x, y}, 300, 330});
		const PeerGuid guid = clientEntities[i].get<ecs::ConnectedClient>().guid;
		for (auto &client : rig.clients)
		{
			if (ToPeerGuid(client->get<ecs::Client>().peer->GetMyGUID()) == guid)
			{
				worlds[i] = client.get();
			}
		}
	}
	if (scene == 1)
	{
		ecs::GetInterestGrid(rig.server)->SetDistanceIntervals({{0.02f, 2}, {0.04f, 3}});
	}
	if (scene == 2)
	{
		for (flecs::entity avatar : avatars)
		{
			rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{2}).set(ecs::Spatial{{3000, 3000}}).add<ecs::RelevantWith>(avatar);
		}
		for (int i = 0; i < 20; ++i)
		{
			rig.server.entity().add<ecs::Replicated>().set(ecs_bench::Model{3}).set(ecs::Spatial{{random(-400, 400), random(-400, 400)}}).set(ecs::InterestScope{VIRTUAL_WORLD_DEFAULT, 0, 600});
		}
	}
	std::vector<flecs::entity> mirrors(avatars.size());
	uint32_t tick = 0;
	// Every game walks its avatar on a 1 m circle and writes it; the server game moves the
	// avatar's Spatial to what it received.
	auto play = [&]()
	{
		++tick;
		const float t = static_cast<float>(tick) * 0.033f;
		for (size_t i = 0; i < avatars.size(); ++i)
		{
			if (!worlds[i])
			{
				continue;
			}
			if (!mirrors[i].is_valid())
			{
				mirrors[i] = flecs::entity(*worlds[i], ecs::FindRemote(*worlds[i], avatars[i]));
			}
			if (!mirrors[i].is_valid() || !mirrors[i].has<ecs::Controlled>())
			{
				continue;
			}
			if (scene == 3 && (i % 2 || (i % 4 && tick % 3)))
			{
				continue;
			}
			const float a = t + static_cast<float>(i);
			mirrors[i].set(transform(homes[i].first + std::cos(a), homes[i].second + std::sin(a), a));
		}
	};
	auto follow = [&]()
	{
		for (flecs::entity avatar : avatars)
		{
			const auto &at = avatar.get<ecs_bench::OTransform>();
			avatar.set(ecs::Spatial{{at.x, at.y}});
		}
	};
	for (int i = 0; i < 120; ++i)
	{
		play();
		rig.StepClients();
		follow();
		rig.server.progress();
	}
	rig.ResetTraffic();
	rig.wireBytes = rig.wireDatagrams = 0;
	const uint64_t mutationsBefore = rig.ServerMutations();

	std::vector<double> samples;
	for (auto _ : state)
	{
		play();
		rig.StepClients();
		follow();
		const Clock::time_point start = Clock::now();
		rig.server.progress();
		const double elapsed = Seconds(start);
		samples.push_back(elapsed);
		state.SetIterationTime(elapsed);
	}
	const double ticks = static_cast<double>(state.iterations());
	rig.net.Step(10);
	uint64_t visible = 0;
	for (auto &client : rig.clients)
	{
		visible += static_cast<uint64_t>(client->count<ecs::Remote>());
	}
	std::sort(samples.begin(), samples.end());
	auto percentile = [&](double p)
	{
		return samples[std::min(samples.size() - 1, static_cast<size_t>(p * static_cast<double>(samples.size())))] * 1e3;
	};
	state.counters["p50_ms"] = percentile(0.50);
	state.counters["p95_ms"] = percentile(0.95);
	state.counters["p99_ms"] = percentile(0.99);
	state.counters["max_ms"] = samples.back() * 1e3;
	state.counters["visible_per_client"] = static_cast<double>(visible) / players;
	state.counters["mutations_per_tick"] = static_cast<double>(rig.ServerMutations() - mutationsBefore) / ticks;
	state.counters["messages_per_tick"] = static_cast<double>(rig.MessagesSent()) / ticks;
	state.counters["bytes_per_tick"] = static_cast<double>(rig.BytesSent()) / ticks;
	state.counters["datagrams_per_tick"] = static_cast<double>(rig.wireDatagrams) / ticks;
	state.counters["wire_bytes_per_tick"] = static_cast<double>(rig.wireBytes) / ticks;

	if (!CountsAllocations())
	{
		return;
	}
	constexpr int CountedTicks = 20;
	const AllocationCount before = CountedAllocations();
	for (int i = 0; i < CountedTicks; ++i)
	{
		play();
		rig.StepClients();
		follow();
		CountAllocations(true);
		rig.server.progress();
		CountAllocations(false);
	}
	const AllocationCount after = CountedAllocations();
	state.counters["allocs_per_tick"] = static_cast<double>(after.blocks - before.blocks) / CountedTicks;
	state.counters["alloc_bytes_per_tick"] = static_cast<double>(after.bytes - before.bytes) / CountedTicks;
}

void Ecs_CrowdedRoom(benchmark::State &state)
{
	MeasureCrowd(state, 0);
}

void Ecs_CrowdedRoomScenes(benchmark::State &state)
{
	MeasureCrowd(state, static_cast<int>(state.range(4)));
}
} // namespace ecs_replication_bench_detail

using namespace ecs_replication_bench_detail;

BENCHMARK(Ecs_CityServer)
    ->Args({1000, 0, 0})
    ->Args({1000, 0, 3})
    ->Args({5000, 0, 0})
    ->Args({5000, 0, 1})
    ->Args({5000, 0, 2})
    ->Args({5000, 0, 3})
    ->Args({5000, 10, 0})
    ->Args({5000, 10, 2})
    ->Args({5000, 10, 3})
    ->Args({5000, 20, 2})
    ->Args({5000, 20, 3})
    ->Args({5000, 20, 4})
    ->ArgNames({"players", "hotspot", "tuning"})
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(30);
} // namespace ecs_replication_bench_detail

using namespace ecs_replication_bench_detail;

BENCHMARK(Ecs_CrowdedRoom)
    ->ArgsProduct({{10, 25, 50, 100, 150, 200, 250, 500}, {0, 1}, {0, 8}, {0, 1}})
    ->ArgNames({"players", "spread", "threads", "latency"})
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(200);

BENCHMARK(Ecs_CrowdedRoomScenes)
    ->ArgsProduct({{100, 200}, {0}, {0, 8}, {1}, {1, 2, 3}})
    ->ArgNames({"players", "spread", "threads", "latency", "scene"})
    ->UseManualTime()
    ->Unit(benchmark::kMillisecond)
    ->Iterations(200);
