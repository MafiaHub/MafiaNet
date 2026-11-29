// Copyright (c) 2026, MafiaHub. MIT license.
#include <gtest/gtest.h>
#include "SimulatedNetwork.h"
#include "mafianet/snapshot_replica.h"
#include <algorithm>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace MafiaNet;

namespace
{
// Spreads the iterations over real threads, the way an application's pool would.
class ThreadExecutor final : public RM3SerializeExecutor
{
public:
	void ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context) override
	{
		if (count > 1)
			++parallelRuns;
		std::atomic<unsigned int> next{0};
		std::vector<std::thread> threads;
		// Joined however this returns, so a failed thread start cannot leave a joinable thread behind.
		struct Joiner
		{
			std::vector<std::thread> &threads;
			~Joiner()
			{
				for (std::thread &thread : threads)
					thread.join();
			}
		} joiner{threads};
		for (int t = 0; t < 4; t++)
		{
			threads.emplace_back([&]
			                     {
				for (unsigned int i = next++; i < count; i = next++)
					fn(context, i); });
		}
	}
	unsigned parallelRuns = 0;
};

// What one client applied since the last pass, in order: "+i" when object i was constructed, "i=v" for a state record.
using Log = std::vector<std::string>;

// An object's logical index (its NetworkID is drawn at random), a value that changes, and a variable amount of filler
// so that state budgets cut passes off at different points.
struct Mark
{
	uint32_t index = 0, value = 0;
	uint8_t filler = 0;
	void Write(BitStream &out) const
	{
		out.Write(index);
		out.Write(value);
		out.Write(filler);
		for (uint8_t i = 0; i < filler; ++i)
			out.Write(i);
	}
	bool Read(BitStream &in)
	{
		if (!in.Read(index) || !in.Read(value) || !in.Read(filler))
			return false;
		for (uint8_t i = 0; i < filler; ++i)
		{
			uint8_t byte;
			if (!in.Read(byte))
				return false;
		}
		return true;
	}
};
struct Tracer : SnapshotReplica<Mark>
{
	Log *log = nullptr;
	// The object whose Serialize() throws, once, for the exception tests.
	inline static std::atomic<uint32_t> failing{UINT32_MAX};
	RM3SerializationResult Serialize(SerializeParameters *parameters) override
	{
		uint32_t expected = state.index;
		if (failing.compare_exchange_strong(expected, UINT32_MAX))
			throw std::runtime_error("serialize");
		return SnapshotReplica<Mark>::Serialize(parameters);
	}
	bool DeserializeConstruction(BitStream *in, Connection_RM3 *source) override
	{
		const bool read = SnapshotReplica<Mark>::DeserializeConstruction(in, source);
		if (read && log)
			log->push_back("+" + std::to_string(state.index));
		return read;
	}
	void Deserialize(DeserializeParameters *parameters) override
	{
		SnapshotReplica<Mark>::Deserialize(parameters);
		if (parameters->bitstreamWrittenTo[0] && log)
			log->push_back(std::to_string(state.index) + "=" + std::to_string(state.value));
	}
};
constexpr ReplicaTypeId tracerType{61};

bool Register(ReplicationManager &replication, ReplicationRole role, bool explicitDirty, Log *log)
{
	return replication.SetRole(role) &&
	       replication.RegisterReplica<Tracer>(tracerType, 1, [log]
	                                           {
		                                           auto *tracer = new Tracer;
		                                           tracer->log = log;
		                                           return tracer; }, [](Tracer *tracer)
	                                           { delete tracer; }) &&
	       (!explicitDirty || replication.SetSnapshotPolicy(tracerType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
}

std::string Describe(const ReplicationStatistics &s)
{
	return "desired " + std::to_string(s.desired) + " constructed " + std::to_string(s.constructed) + " deferred " + std::to_string(s.deferred) + " constructionPasses " + std::to_string(s.constructionPasses) +
	       " deferredState " + std::to_string(s.deferredState) + " notDue " + std::to_string(s.notDueState) + " enters " + std::to_string(s.enters) +
	       " leaves " + std::to_string(s.leaves) + " destroys " + std::to_string(s.destroys) + " lifecycleBytes " + std::to_string(s.lifecycleBytes) +
	       " stateBytes " + std::to_string(s.stateBytes);
}

struct Outcome
{
	// One line per pass and client: what the client applied, then the server's statistics for its connection.
	std::vector<std::string> passes;
	InterestStatistics grid;
	// Summed over passes and connections, to show the scenario reaches what it means to test.
	uint64_t deferred = 0, deferredState = 0, notDue = 0, states = 0;
	// Taken after the last pass (these statistics are running totals).
	uint64_t leaves = 0, destroys = 0;
};

// A server with clients joining and leaving, objects moving, changing, entering and leaving every observer's view
// and being destroyed and created, under the production settings (staggered refresh, distance bands, state
// budgets) plus construction budgets, visible and category limits, dependencies, objects referenced without a
// scope and an audience predicate. The same seed gives the same scenario, and GUIDs are fixed, so two runs differ
// only by how the server spreads its work. A sendInterval above 0 is passed to SetSendInterval().
Outcome Run(bool explicitDirty, RM3SerializeExecutor *executor, unsigned sendInterval = 0)
{
	Outcome outcome;
	std::vector<std::unique_ptr<Tracer>> objects;
	std::vector<SpatialPoint> positions;
	std::vector<bool> live;
	std::unordered_map<NetworkID, unsigned> indexOf;
	SimulatedNetwork net(3);
	RakPeer *server = net.AddPeer(32, 32);
	SimulatedNetwork::SetGuid(server, 1);
	auto &host = server->GetReplication();
	EXPECT_TRUE(Register(host, ReplicationRole::Server, explicitDirty, nullptr));
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	host.SetSerializeExecutor(executor);
	if (sendInterval)
		host.SetSendInterval(sendInterval);
	auto &grid = host.GetInterestGrid();
	EXPECT_TRUE(grid.Configure({{0, 0}, {400, 400}, 25}));
	grid.SetObserverRefresh(4, 0.5f);
	EXPECT_TRUE(grid.SetDistanceIntervals({{0.5f, 2}, {0.8f, 3}}));
	EXPECT_TRUE(grid.SetCategoryLimit(2, 3));
	grid.SetAudience([&indexOf](PeerGuid guid, NetworkID id)
	                 {
		const auto it = indexOf.find(id);
		return it == indexOf.end() || (it->second + static_cast<uint64_t>(guid)) % 7 != 0; });

	uint32_t seed = 12345;
	auto next = [&]
	{
		seed = 1664525u * seed + 1013904223u;
		return seed >> 8;
	};
	auto point = [&]
	{ return SpatialPoint{static_cast<float>(next() % 4001) / 10.0f, static_cast<float>(next() % 4001) / 10.0f}; };
	auto nudge = [&](SpatialPoint p)
	{
		p.x = std::clamp(p.x + static_cast<float>(static_cast<int>(next() % 61) - 30) / 10.0f, 0.0f, 400.0f);
		p.y = std::clamp(p.y + static_cast<float>(static_cast<int>(next() % 61) - 30) / 10.0f, 0.0f, 400.0f);
		return p;
	};
	auto create = [&](bool spatial)
	{
		const auto index = static_cast<uint32_t>(objects.size());
		objects.push_back(std::make_unique<Tracer>());
		auto &object = *objects.back();
		object.state.index = index;
		object.state.filler = static_cast<uint8_t>(next() % 40);
		positions.push_back(point());
		SpatialScope scope{positions.back()};
		scope.category = static_cast<uint16_t>(index % 4 == 0 ? 2 : 0);
		scope.priority = static_cast<int>(index % 3);
		EXPECT_TRUE(spatial ? host.Reference(&object, scope) : host.Reference(&object));
		indexOf[object.GetNetworkID()] = index;
		live.push_back(true);
		// Every tenth object rides with the one before it.
		if (spatial && index % 10 == 9 && live[index - 1])
		{
			EXPECT_TRUE(grid.SetDependency(object.GetNetworkID(), objects[index - 1]->GetNetworkID()));
		}
	};
	for (unsigned i = 0; i < 60; ++i)
		create(true);
	create(false);
	create(false);

	struct Client
	{
		RakPeer *peer;
		Log log;
		SpatialPoint position;
		bool configured = false, connected = true;
	};
	std::vector<std::unique_ptr<Client>> clients;
	auto join = [&]
	{
		clients.push_back(std::make_unique<Client>());
		auto &client = *clients.back();
		client.peer = net.AddPeer(1);
		SimulatedNetwork::SetGuid(client.peer, 100 + clients.size());
		client.position = point();
		EXPECT_TRUE(Register(client.peer->GetReplication(), ReplicationRole::Client, explicitDirty, &client.log));
		EXPECT_EQ(net.StartConnect(client.peer, server), CONNECTION_ATTEMPT_STARTED);
	};
	for (unsigned i = 0; i < 10; ++i)
		join();
	// Each client is given its view once its session is active, between passes as a game does.
	auto configure = [&]
	{
		for (auto &client : clients)
		{
			const PeerGuid guid = ToPeerGuid(client->peer->GetMyGUID());
			if (client->configured || !client->connected || host.GetPeerStatus(guid) != ReplicationPeerStatus::Active)
				continue;
			client->configured = true;
			EXPECT_TRUE(grid.SetObserverRadius(guid, client->position, 110, 130));
			grid.SetObserverLimits(guid, 14, 3);
			EXPECT_TRUE(host.SetObserverStateBudget(guid, 90));
		}
	};
	net.Step(500);
	configure();

	constexpr unsigned kPasses = 80;
	for (unsigned pass = 0; pass < kPasses; ++pass)
	{
		for (size_t i = 0; i < objects.size(); ++i)
		{
			if (!live[i])
				continue;
			const unsigned roll = next() % 10;
			if (roll < 5 && grid.Contains(objects[i]->GetNetworkID()))
			{
				positions[i] = roll ? nudge(positions[i]) : point();
				EXPECT_TRUE(grid.SetPosition(objects[i]->GetNetworkID(), positions[i]));
			}
			if (next() % 3 != 0)
			{
				++objects[i]->state.value;
				if (explicitDirty)
				{
					EXPECT_TRUE(host.MarkDirty(*objects[i]));
				}
			}
		}
		for (auto &client : clients)
		{
			if (!client->configured || !client->connected)
				continue;
			client->position = next() % 6 ? nudge(client->position) : point();
			EXPECT_TRUE(grid.SetObserverPosition(ToPeerGuid(client->peer->GetMyGUID()), client->position));
		}
		if (pass % 12 == 5)
		{
			// One object destroyed, a new one created.
			const size_t victim = next() % objects.size();
			if (live[victim])
			{
				live[victim] = false;
				EXPECT_TRUE(host.Destroy(objects[victim].get()));
			}
			create(true);
		}
		if (pass % 15 == 7)
		{
			const size_t leaving = next() % clients.size();
			if (clients[leaving]->connected)
			{
				clients[leaving]->connected = false;
				server->CloseConnection(clients[leaving]->peer->GetMyGUID(), true);
			}
		}
		if (pass % 10 == 3)
			join();

		EXPECT_TRUE(host.Tick(pass + 1));
		net.Step(33);
		configure();

		for (size_t c = 0; c < clients.size(); ++c)
		{
			auto &client = *clients[c];
			const auto stats = host.GetStatistics(ToPeerGuid(client.peer->GetMyGUID()));
			std::string line = "pass " + std::to_string(pass) + " client " + std::to_string(c) + ":";
			for (const auto &entry : client.log)
				line += " " + entry;
			line += " | " + Describe(stats);
			outcome.passes.push_back(line);
			outcome.deferred += stats.deferred;
			outcome.deferredState += stats.deferredState;
			outcome.notDue += stats.notDueState;
			if (pass + 1 == kPasses)
			{
				outcome.leaves += stats.leaves;
				outcome.destroys += stats.destroys;
			}
			outcome.states += client.log.size();
			client.log.clear();
		}
	}
	outcome.grid = grid.GetStatistics();
	host.SetSerializeExecutor(nullptr);
	for (size_t i = 0; i < objects.size(); ++i)
	{
		if (live[i])
			host.Dereference(objects[i].get());
	}
	return outcome;
}

void ExpectSameOutcome(bool explicitDirty, unsigned sendInterval = 0)
{
	const Outcome serial = Run(explicitDirty, nullptr, sendInterval);
	ThreadExecutor executor;
	const Outcome parallel = Run(explicitDirty, &executor, sendInterval);
	EXPECT_GT(executor.parallelRuns, 0u);
	ASSERT_EQ(serial.passes.size(), parallel.passes.size());
	for (size_t i = 0; i < serial.passes.size(); ++i)
		ASSERT_EQ(serial.passes[i], parallel.passes[i]);
	EXPECT_EQ(serial.grid.observersRebuilt, parallel.grid.observersRebuilt);
	EXPECT_EQ(serial.grid.observersDeferred, parallel.grid.observersDeferred);
	EXPECT_EQ(serial.grid.cellsVisited, parallel.grid.cellsVisited);
	EXPECT_EQ(serial.grid.candidatesInspected, parallel.grid.candidatesInspected);
	EXPECT_EQ(serial.grid.categoryCapped, parallel.grid.categoryCapped);
	EXPECT_EQ(serial.grid.dependencyPulls, parallel.grid.dependencyPulls);
	// The scenario reaches every mechanism it is meant to compare.
	EXPECT_GT(serial.states, 1000u);
	EXPECT_GT(serial.deferred, 0u);
	EXPECT_GT(serial.deferredState, 0u);
	EXPECT_GT(serial.notDue, 0u);
	EXPECT_GT(serial.leaves, 0u);
	EXPECT_GT(serial.destroys, 0u);
	EXPECT_GT(serial.grid.observersDeferred, 0u);
	EXPECT_GT(serial.grid.categoryCapped, 0u);
	EXPECT_GT(serial.grid.dependencyPulls, 0u);
}
} // namespace

// The construction pass, the visible sets and the serialize pass of every connection on an executor give each client
// exactly what one thread gives it, pass by pass: the same constructions and state records in the same order, the
// same bytes counted per connection, the same grid statistics.
TEST(ReplicationParallel, ExecutorMatchesOneThreadWithComparedState)
{
	ExpectSameOutcome(false);
}

TEST(ReplicationParallel, ExecutorMatchesOneThreadWithExplicitDirtyMarks)
{
	ExpectSameOutcome(true);
}

// With a send interval, only the connections served that Tick go to the executor, and each still gets what one thread
// gives it.
TEST(ReplicationParallel, ExecutorMatchesOneThreadWithSendIntervalTwo)
{
	ExpectSameOutcome(false, 2);
}

TEST(ReplicationParallel, ExecutorMatchesOneThreadWithSendIntervalTwoAndExplicitDirtyMarks)
{
	ExpectSameOutcome(true, 2);
}

// SetSendInterval(1) is the default: the same scenario sends every client the same, pass by pass.
TEST(ReplicationParallel, SendIntervalOneChangesNothing)
{
	const Outcome unset = ::Run(false, nullptr);
	const Outcome one = ::Run(false, nullptr, 1);
	ASSERT_EQ(unset.passes.size(), one.passes.size());
	for (size_t i = 0; i < unset.passes.size(); ++i)
		ASSERT_EQ(unset.passes[i], one.passes[i]);
	EXPECT_EQ(unset.grid.observersRebuilt, one.grid.observersRebuilt);
}

// With an interval of 2 the same scenario serves about half the visible sets per pass.
TEST(ReplicationParallel, SendIntervalTwoHalvesTheRebuilds)
{
	const Outcome every = ::Run(false, nullptr);
	const Outcome half = ::Run(false, nullptr, 2);
	EXPECT_LT(half.grid.observersRebuilt, every.grid.observersRebuilt * 3 / 4);
	EXPECT_GT(half.states, 500u);
}

namespace
{
// Runs every call like ThreadExecutor, then, once armed, throws: an executor reporting an error of its own after its
// workers are done.
class FailingExecutor final : public RM3SerializeExecutor
{
public:
	void ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context) override
	{
		threads.ParallelFor(count, fn, context);
		if (armed)
		{
			armed = false;
			throw std::runtime_error("executor");
		}
	}
	ThreadExecutor threads;
	bool armed = false;
};

// A server with four scheduled clients and two objects referenced without a scope (every client sees them; the grid
// has no observer to rebuild, so the first ParallelFor of a Tick is the construction pass).
struct SmallServer
{
	SimulatedNetwork net{5};
	RakPeer *server = net.AddPeer(8, 8);
	ReplicationManager &host = server->GetReplication();
	struct Client
	{
		RakPeer *peer = nullptr;
		Log log;
	};
	std::vector<std::unique_ptr<Client>> clients;
	std::vector<std::unique_ptr<Tracer>> objects;
	bool Start(bool explicitDirty, RM3SerializeExecutor &executor)
	{
		if (!Register(host, ReplicationRole::Server, explicitDirty, nullptr))
			return false;
		host.SetTickMode(ReplicationTickMode::Manual);
		host.SetSerializeInterval(0);
		host.SetSerializeExecutor(&executor);
		for (unsigned i = 0; i < 4; ++i)
		{
			clients.push_back(std::make_unique<Client>());
			clients.back()->peer = net.AddPeer(1);
			if (!Register(clients.back()->peer->GetReplication(), ReplicationRole::Client, explicitDirty, &clients.back()->log) || !net.Connect(clients.back()->peer, server))
				return false;
		}
		for (auto &client : clients)
		{
			const PeerGuid guid = ToPeerGuid(client->peer->GetMyGUID());
			if (!net.RunUntil([&]
			                  { return host.GetPeerStatus(guid) == ReplicationPeerStatus::Active; }, 3000) ||
			    !host.SetObserverStateBudget(guid, 1100))
				return false;
		}
		return true;
	}
	void Add()
	{
		objects.push_back(std::make_unique<Tracer>());
		objects.back()->state.index = static_cast<uint32_t>(objects.size() - 1);
		EXPECT_TRUE(host.Reference(objects.back().get()));
	}
	// Whether every client applied this entry since the logs were last cleared.
	bool EveryClientLogged(const std::string &entry) const
	{
		for (const auto &client : clients)
		{
			if (std::find(client->log.begin(), client->log.end(), entry) == client->log.end())
				return false;
		}
		return true;
	}
	bool AnyClientLoggedStateOf(uint32_t index) const
	{
		const std::string prefix = std::to_string(index) + "=";
		for (const auto &client : clients)
		{
			for (const auto &entry : client->log)
			{
				if (entry.compare(0, prefix.size(), prefix) == 0)
					return true;
			}
		}
		return false;
	}
	void ClearLogs()
	{
		for (auto &client : clients)
			client->log.clear();
	}
	~SmallServer()
	{
		host.SetSerializeExecutor(nullptr);
		for (auto &object : objects)
			host.Dereference(object.get());
	}
};
} // namespace

// A Serialize() that throws on a worker ends that Tick with its exception: no client is sent that object's state that
// pass, by the worker that hit it or any other, even when a second Serialize() would have succeeded. The next Tick runs normally and sends it.
TEST(ReplicationParallel, AThrowingSerializeEndsItsTickAndTheNextTickRuns)
{
	ThreadExecutor executor;
	SmallServer s;
	ASSERT_TRUE(s.Start(false, executor));
	s.Add();
	s.Add();
	for (int i = 0; i < 3; ++i)
	{
		s.host.Tick();
		s.net.Step(50);
	}
	ASSERT_TRUE(s.EveryClientLogged("+0"));
	ASSERT_TRUE(s.EveryClientLogged("+1"));
	s.ClearLogs();
	++s.objects[0]->state.value;
	++s.objects[1]->state.value;
	// Only the first call throws: the other workers must not serialize it again for their connections.
	Tracer::failing = 1;
	EXPECT_THROW(s.host.Tick(), std::runtime_error);
	EXPECT_EQ(Tracer::failing.load(), UINT32_MAX);
	s.net.Step(100);
	EXPECT_FALSE(s.AnyClientLoggedStateOf(1));
	s.ClearLogs();
	s.host.Tick();
	s.net.Step(100);
	EXPECT_TRUE(s.EveryClientLogged("1=1"));
}

// An executor that throws once its workers are done still has the construction pass settled: what the connections
// recorded (the objects' observers) is applied, so explicit dirty marks reach every client afterwards.
TEST(ReplicationParallel, AnExecutorErrorStillSettlesTheConstructionPass)
{
	FailingExecutor executor;
	SmallServer s;
	ASSERT_TRUE(s.Start(true, executor));
	s.Add();
	s.Add();
	executor.armed = true;
	EXPECT_THROW(s.host.Tick(), std::runtime_error);
	s.net.Step(100);
	ASSERT_TRUE(s.EveryClientLogged("+0"));
	ASSERT_TRUE(s.EveryClientLogged("+1"));
	s.ClearLogs();
	for (auto &object : s.objects)
	{
		++object->state.value;
		EXPECT_TRUE(s.host.MarkDirty(*object));
	}
	s.host.Tick();
	s.net.Step(100);
	EXPECT_TRUE(s.EveryClientLogged("0=1"));
	EXPECT_TRUE(s.EveryClientLogged("1=1"));
}
