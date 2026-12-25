/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: per-client mutation byte budgets with accumulated priority.
 */

#include "EcsFixture.h"
#include "mafianet/thread_pool_executor.h"
#include "../../Source/src/ecs_internal.h"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace bandwidth_test
{
struct Sample
{
	uint32_t value = 0;
	uint32_t padding[7] = {};
};

// A sample whose every field changes unpredictably, so delta encoding cannot shrink it: about 36
// bytes on the wire, whatever the encoding does with steady values.
Sample Noisy(uint32_t frame, uint32_t index)
{
	Sample sample;
	sample.value = frame;
	uint32_t x = frame * 2'654'435'761u ^ index * 40503u;
	for (uint32_t &p : sample.padding)
	{
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		p = x;
	}
	return sample;
}

struct Level
{
	uint8_t value = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Sample>().member<uint32_t>("value").member<uint32_t>("padding", 7).add<ecs::Replicate>();
		world.component<Level>().member<uint8_t>("value").add<ecs::Replicate>();
	}
};
} // namespace bandwidth_test

using namespace bandwidth_test;

namespace ecs_bandwidth_tests_detail
{
class EcsBandwidth : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.mutationBytesPerPass = 400; // about ten entities a pass
		StartServer(config);
	}

	std::vector<flecs::entity> Crowd(int count)
	{
		std::vector<flecs::entity> crowd;
		for (int i = 0; i < count; ++i)
		{
			crowd.push_back(server.entity().add<ecs::Replicated>().set(Sample{}));
		}
		return crowd;
	}

	// Counts value changes per mirror on \a client.
	std::map<flecs::entity_t, int> &CountUpdates(flecs::world &client)
	{
		counts = std::make_unique<std::map<flecs::entity_t, int>>();
		auto *target = counts.get();
		client.observer<Sample>().event(flecs::OnSet).each([target](flecs::entity e, Sample &)
		                                                   { ++(*target)[e.id()]; });
		return *counts;
	}

	std::unique_ptr<std::map<flecs::entity_t, int>> counts;
};
} // namespace ecs_bandwidth_tests_detail

using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsBandwidth, BudgetDefersButEveryEntityKeepsUpdating)
{
	auto crowd = Crowd(60);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : crowd){
			if (!Spawned(client, e)){
				return false;
}}
		return true; }));
	auto &updates = CountUpdates(client);
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		}
		Frame();
	}
	EXPECT_GT(ServerStats(0).deferredMutations, 0u);
	for (auto &e : crowd)
	{
		EXPECT_GE(updates[Mirror(client, e).id()], 10) << "an entity starved";
	}
	// The bytes per pass stay near the budget.
	const auto stats = ServerStats(0);
	EXPECT_LT(stats.mutationBytes / 120, 400u + 200u);
}

TEST_F(EcsBandwidth, HigherPriorityIsSentMoreOften)
{
	auto crowd = Crowd(40);
	for (int i = 0; i < 5; ++i)
	{
		crowd[static_cast<size_t>(i)].set(ecs::ReplicationPriority{8.0f});
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : crowd){
			if (!Spawned(client, e)){
				return false;
}}
		return true; }));
	auto &updates = CountUpdates(client);
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		}
		Frame();
	}
	int important = 0, ordinary = 0;
	for (size_t i = 0; i < crowd.size(); ++i)
	{
		(i < 5 ? important : ordinary) += updates[Mirror(client, crowd[i]).id()];
	}
	const double perImportant = important / 5.0, perOrdinary = ordinary / 35.0;
	EXPECT_GT(perImportant, 2.0 * perOrdinary);
}

TEST_F(EcsBandwidth, ConvergesOnceChangesStop)
{
	auto crowd = Crowd(60);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, crowd.back()); }));
	for (uint32_t frame = 1; frame <= 30; ++frame)
	{
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		}
	}
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : crowd){
			if (!Spawned(client, e) || Mirror(client, e).get<Sample>().value != 30){
				return false;
}}
		return true; }));
}

namespace ecs_bandwidth_tests_detail
{
class EcsRates : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.rateBands = {{100, 2}, {300, 5}};
		StartServer(config);
	}

	flecs::entity At(float x)
	{
		return server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{x, 0}});
	}

	// Value changes per mirror while every entity changes every frame for \a frames frames.
	std::map<flecs::entity_t, int> Run(flecs::world &client, const std::vector<flecs::entity> &entities, int frames)
	{
		auto counts = std::make_shared<std::map<flecs::entity_t, int>>();
		auto observer = client.observer<Sample>().event(flecs::OnSet).each([counts](flecs::entity e, Sample &)
		                                                                   { ++(*counts)[e.id()]; });
		for (int frame = 1; frame <= frames; ++frame)
		{
			for (auto &e : entities)
			{
				e.set(Sample{static_cast<uint32_t>(frame)});
			}
			Frame();
		}
		observer.destruct();
		std::map<flecs::entity_t, int> byServer;
		for (auto &e : entities)
		{
			byServer[e.id()] = (*counts)[Mirror(client, e).id()];
		}
		return byServer;
	}
};
} // namespace ecs_bandwidth_tests_detail

using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsRates, FarEntitiesChangeLessOften)
{
	flecs::entity closeBy = At(10), middle = At(150), distant = At(600);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, closeBy) && Spawned(client, middle) && Spawned(client, distant); }));
	ClientEntity(0).set(ecs::InterestObserver{{0, 0}, 1000, 1100});
	Frames(5);
	auto counts = Run(client, {closeBy, middle, distant}, 100);
	EXPECT_GE(counts[closeBy.id()], 90);
	EXPECT_NEAR(50, counts[middle.id()], 6);
	EXPECT_NEAR(20, counts[distant.id()], 4);
	// The newest value arrives once changes stop.
	Frames(10);
	EXPECT_EQ(100u, Mirror(client, distant).get<Sample>().value);
}

TEST_F(EcsRates, WithoutAnObserverEveryTickGoes)
{
	flecs::entity distant = At(600);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, distant); }));
	auto counts = Run(client, {distant}, 50);
	EXPECT_GE(counts[distant.id()], 45);
}

TEST_F(EcsRates, SendIntervalCapsAnEntity)
{
	flecs::entity capped = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::SendInterval{4});
	flecs::entity free = server.entity().add<ecs::Replicated>().set(Sample{});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, capped) && Spawned(client, free); }));
	auto counts = Run(client, {capped, free}, 100);
	EXPECT_NEAR(25, counts[capped.id()], 4);
	EXPECT_GE(counts[free.id()], 90);
}

namespace ecs_bandwidth_tests_detail
{
class EcsTiers : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.interest = {{0, 0}, {1000, 1000}, 50};
		config.rankTiers = {{1, 1}, {1, 3}, {0, 6}}; // the nearest every tick, the next every 3rd, the rest every 6th
		StartServer(config);
	}
};
} // namespace ecs_bandwidth_tests_detail

using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsTiers, ProximityRanksSetTheRates)
{
	// Ranks, not distances: all three stand within a few metres, as in a crowd.
	flecs::entity first = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{101, 100}});
	flecs::entity second = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{103, 100}});
	flecs::entity third = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{105, 100}});
	flecs::entity fourth = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{107, 100}});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	ClientEntity(0).set(ecs::InterestObserver{{100, 100}, 200, 220});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, first) && Spawned(client, second) && Spawned(client, third) && Spawned(client, fourth); }));
	Frames(5);
	auto counts = std::make_shared<std::map<flecs::entity_t, int>>();
	auto observer = client.observer<Sample>().event(flecs::OnSet).each([counts](flecs::entity e, Sample &)
	                                                                   { ++(*counts)[e.id()]; });
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		for (flecs::entity e : {first, second, third, fourth})
		{
			e.set(Sample{frame});
		}
		Frame();
	}
	observer.destruct();
	EXPECT_GE((*counts)[Mirror(client, first).id()], 110);
	EXPECT_NEAR(40, (*counts)[Mirror(client, second).id()], 4);
	EXPECT_NEAR(20, (*counts)[Mirror(client, third).id()], 3);
	EXPECT_NEAR(20, (*counts)[Mirror(client, fourth).id()], 3);
	// The newest value still arrives.
	Frames(10);
	EXPECT_EQ(120u, Mirror(client, fourth).get<Sample>().value);
}

TEST_F(EcsTiers, IntervalsLongerThanTheWheelStillSend)
{
	// The send wheel has 64 slots: an entity due in 100 ticks waits a lap in its slot.
	flecs::entity slow = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::SendInterval{100});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client) && Spawned(client, slow); }));
	auto counts = std::make_shared<int>(0);
	auto observer = client.observer<Sample>().event(flecs::OnSet).each([counts](flecs::entity, Sample &)
	                                                                   { ++*counts; });
	for (uint32_t frame = 1; frame <= 300; ++frame)
	{
		slow.set(Sample{frame});
		Frame();
	}
	observer.destruct();
	EXPECT_GE(*counts, 2);
	EXPECT_LE(*counts, 4);
	Frames(110);
	EXPECT_EQ(300u, Mirror(client, slow).get<Sample>().value);
}

namespace ecs_bandwidth_tests_detail
{
class EcsTraffic : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.componentStats = true;
		StartServer(config);
	}
};
} // namespace ecs_bandwidth_tests_detail

using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsTraffic, CountsEachComponentsValuesAndBits)
{
	flecs::entity a = server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{1});
	flecs::entity b = server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{2});
	flecs::world &first = AddClient();
	flecs::world &second = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(first, a) && Spawned(first, b) && Spawned(second, a) && Spawned(second, b); }));
	for (uint32_t frame = 1; frame <= 20; ++frame)
	{
		a.set(Noisy(frame, 0)); // only Sample changes
		Frame();
	}
	const flecs::entity_t sample = server.id<Sample>(), level = server.id<Level>();
	uint64_t sampleBits = 0, sampleMutations = 0;
	for (size_t c = 0; c < 2; ++c)
	{
		const ecs::ComponentTraffic traffic = ClientEntity(c).get<ecs::ComponentTraffic>();
		const ecs::ComponentBytes *s = traffic.Find(sample);
		const ecs::ComponentBytes *l = traffic.Find(level);
		ASSERT_NE(nullptr, s);
		ASSERT_NE(nullptr, l);
		// Spawned with both components (2 entities each), then 20 changes of one Sample.
		EXPECT_EQ(2u, s->insertions);
		EXPECT_EQ(2u, l->insertions);
		EXPECT_GT(l->insertionBits, 0u);
		EXPECT_EQ(20u, s->mutations);
		EXPECT_EQ(0u, l->mutations);
		// Noisy samples: about 36 bytes of values each, all counted, within the messages sent.
		EXPECT_GT(s->mutationBits, 20u * 250u);
		const ecs::ReplicationStats stats = ClientEntity(c).get<ecs::ReplicationStats>();
		EXPECT_LT(s->mutationBits, stats.mutationBytes * 8);
		sampleBits += s->mutationBits;
		sampleMutations += s->mutations;
	}
	// The singleton sums the clients.
	const auto &total = server.get<ecs::ComponentTraffic>();
	ASSERT_NE(nullptr, total.Find(sample));
	EXPECT_EQ(sampleMutations, total.Find(sample)->mutations);
	EXPECT_EQ(sampleBits, total.Find(sample)->mutationBits);
	EXPECT_EQ(nullptr, total.Find(server.id<ecs::Replicated>()));
}

TEST_F(EcsBandwidth, ComponentTrafficIsOffByDefault)
{
	server.entity().add<ecs::Replicated>().set(Sample{});
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(*clients[0].world); }));
	Frames(5);
	EXPECT_FALSE(ClientEntity(0).has<ecs::ComponentTraffic>());
	EXPECT_FALSE(server.has<ecs::ComponentTraffic>());
}

TEST_F(EcsTraffic, FramingAroundTheValuesStaysSmall)
{
	// Forty entities change one small component every tick: what is not values (ids, rule sets,
	// baselines, headers) is a few bits per entity (the rule set and the baselines are shared by
	// the message's entries).
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 40; ++i)
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{0}));
	}
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(*clients[0].world, entities.back()); }));
	Frames(5);
	const auto before = ClientEntity(0).get<ecs::ReplicationStats>();
	const auto trafficBefore = ClientEntity(0).get<ecs::ComponentTraffic>();
	for (uint32_t frame = 1; frame <= 30; ++frame)
	{
		for (auto &e : entities)
		{
			e.set(Level{static_cast<uint8_t>(frame)});
		}
		Frame();
	}
	const auto after = ClientEntity(0).get<ecs::ReplicationStats>();
	const ecs::ComponentTraffic traffic = ClientEntity(0).get<ecs::ComponentTraffic>();
	const uint64_t entries = traffic.Find(server.id<Level>())->mutations - trafficBefore.Find(server.id<Level>())->mutations;
	const uint64_t valueBits = traffic.Find(server.id<Level>())->mutationBits - trafficBefore.Find(server.id<Level>())->mutationBits;
	const uint64_t messageBits = (after.mutationBytes - before.mutationBytes) * 8;
	ASSERT_EQ(30u * 40u, entries);
	EXPECT_LE(static_cast<double>(messageBits - valueBits) / static_cast<double>(entries), 9.0);
}

TEST_F(EcsTraffic, MixedRuleSetsAndBaselinesConverge)
{
	// Entries of one message change different components, against different baselines (new
	// entities have none, others an acknowledged one; losses vary them): every value lands.
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 30;
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 30; ++i)
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{0}));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entities.back()); }));
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		if (frame % 10 == 0)
		{
			entities.push_back(server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{0}));
		}
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if (i % 3 != 2)
			{
				entities[i].set(Noisy(frame, static_cast<uint32_t>(i)));
			}
			if (i % 3 != 0)
			{
				entities[i].set(Level{static_cast<uint8_t>(frame + i)});
			}
		}
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if (!Spawned(client, entities[i])){
				return false;
}
			const flecs::entity mirror = Mirror(client, entities[i]);
			if (mirror.get<Sample>().value != entities[i].get<Sample>().value || mirror.get<Sample>().padding[6] != entities[i].get<Sample>().padding[6]){
				return false;
}
			if (mirror.get<Level>().value != entities[i].get<Level>().value){
				return false;
}
		}
		return true; }));
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
}

namespace ecs_bandwidth_tests_detail
{
// A value that names the frame it was written in, with a text whose length changes from frame to
// frame: a few bytes, or more than the server keeps of a buffer between passes.
struct Text
{
	uint32_t frame = 0;
	std::string text;
};

Text TextOf(uint32_t frame, uint32_t index)
{
	const std::size_t length = (frame + index) % 11 == 0 ? ecs::detail::PrivateBodies::KeptBodyBytes + 100 : (frame * 7 + index) % 40;
	return {frame, std::string(length, static_cast<char>('a' + (frame + index) % 26))};
}

struct TextProtocol
{
	TextProtocol(flecs::world &world)
	{
		world.module<TextProtocol>();
		world.import <ecs::Replication>();
		world.component<Text>().member<uint32_t>("frame").member<std::string>("text").add<ecs::Replicate>();
	}
};

// More clients than an entity has shared encodings, a tick apart in round trip: each acknowledges
// another tick, so every pass needs a baseline per client and encodes the rest for one client each.
class OverflowRun : public EcsNet
{
public:
	using Cache = ecs::detail::EntityRecord::EncodeCache;
	static constexpr std::size_t Clients = Cache::Slots + 4;
	static constexpr uint32_t Entities = 12;

	void TestBody() override {}

	// The mutation bytes each client was sent.
	std::vector<uint64_t> Go(ParallelExecutor *executor)
	{
		ecs::ServerConfig config;
		config.componentStats = true;
		config.executor = executor;
		StartServer(config);
		for (uint32_t i = 0; i < Entities; ++i)
		{
			entities.push_back(server.entity().add<ecs::Replicated>().set(TextOf(0, i)));
		}
		for (std::size_t c = 0; c < Clients; ++c)
		{
			AddClient();
		}
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirrored(0); }));
		for (uint32_t c = 0; c < Clients; ++c)
		{
			SimulatedNetwork::LinkRule down, up;
			down.delayMs = frameMs * (c / 2 + 1);
			up.delayMs = frameMs * ((c + 1) / 2 + 1);
			net.SetLink(serverPeer, clients[c].peer, down);
			net.SetLink(clients[c].peer, serverPeer, up);
		}
		constexpr uint32_t Settled = 40, Last = 120;
		for (uint32_t frame = 1; frame <= Last; ++frame)
		{
			for (uint32_t i = 0; i < Entities; ++i)
			{
				entities[i].set(TextOf(frame, i));
			}
			Frame();
			ExpectWholeValues();
			if (frame >= Settled)
			{
				ExpectOverflow();
			}
		}
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirrored(Last); }));
		std::vector<uint64_t> bytes;
		for (std::size_t c = 0; c < Clients; ++c)
		{
			EXPECT_EQ(0u, ClientStats(*clients[c].world).rejected);
			EXPECT_GT(ClientEntity(c).get<ecs::ComponentTraffic>().Find(server.id<Text>())->mutationBits, 0u);
			bytes.push_back(ServerStats(c).mutationBytes);
		}
		return bytes;
	}

protected:
	void Register(flecs::world &world) override { world.import <TextProtocol>(); }

private:
	bool Mirrored(uint32_t frame)
	{
		for (auto &client : clients)
		{
			for (uint32_t i = 0; i < Entities; ++i)
			{
				if (!Spawned(*client.world, entities[i]) || Mirror(*client.world, entities[i]).get<Text>().frame != frame)
				{
					return false;
				}
			}
		}
		return true;
	}

	// Whatever frame a client is at, the value is that frame's.
	void ExpectWholeValues()
	{
		for (auto &client : clients)
		{
			for (uint32_t i = 0; i < Entities; ++i)
			{
				const Text shown = Mirror(*client.world, entities[i]).get<Text>(); // a copy: GCC takes a reference here for one to a temporary
				EXPECT_EQ(TextOf(shown.frame, i).text, shown.text) << "frame " << shown.frame << " entity " << i;
			}
		}
	}

	// The pass just run found every slot taken and served clients whose baseline is in none of them.
	void ExpectOverflow()
	{
		const ecs::detail::ServerSide &side = *ecs::detail::FindState(server)->server;
		for (const flecs::entity &entity : entities)
		{
			const Cache &cache = *side.entities.at(entity).encoded;
			EXPECT_EQ((static_cast<uint64_t>(side.tick) << 8) | Cache::Slots, cache.published.load());
			std::set<uint32_t> baselines, shared, alone;
			for (const auto &slot : cache.slots)
			{
				shared.insert(slot.base);
			}
			for (const auto &[guid, client] : side.clients)
			{
				const uint32_t base = client.known.at(entity).ackedTick;
				EXPECT_LE(side.tick - base, side.config.deltaHistoryTicks) << "too old to be a baseline";
				EXPECT_TRUE(std::any_of(client.pending.begin(), client.pending.end(), [&](const auto &sent)
				                        { return sent.second.tick == side.tick && std::count(sent.second.entities.begin(), sent.second.entities.end(), entity.id()); }));
				baselines.insert(base);
				if (!shared.count(base))
				{
					alone.insert(base);
				}
			}
			EXPECT_EQ(Clients, baselines.size());
			EXPECT_EQ(Clients - Cache::Slots, alone.size());
		}
	}

	std::vector<flecs::entity> entities;
};
} // namespace ecs_bandwidth_tests_detail

TEST(EcsEncodeCache, MoreBaselinesThanSharedEncodingsConverge)
{
	OverflowRun().Go(nullptr);
}

TEST(EcsEncodeCache, MoreBaselinesThanSharedEncodingsSendTheSameOnAnExecutor)
{
	// Which clients get the slots is a race; what each is sent is not.
	const std::vector<uint64_t> serial = OverflowRun().Go(nullptr);
	ThreadPoolExecutor executor(4);
	EXPECT_EQ(serial, OverflowRun().Go(&executor));
}

TEST(EcsEncodeCache, PrivateBodiesKeepBoundedStorageBetweenPasses)
{
	using ecs::detail::PrivateBodies;
	const auto &kept = PrivateBodies::Storage();
	for (int pass = 0; pass < 2; ++pass)
	{
		{
			PrivateBodies bodies;
			std::vector<ecs::detail::EntityRecord::EncodedBody *> taken;
			for (std::size_t i = 0; i < PrivateBodies::KeptBodies + 50; ++i)
			{
				taken.push_back(&bodies.Next());
				taken.back()->base = static_cast<uint32_t>(i);
				taken.back()->bits.bytes.resize(i % 2 ? 40 : PrivateBodies::KeptBodyBytes + 1);
			}
			for (std::size_t i = 0; i < taken.size(); ++i)
			{
				ASSERT_EQ(i, taken[i]->base);
			}
		}
		ASSERT_EQ(PrivateBodies::KeptBodies, kept.size());
		for (std::size_t i = 0; i < kept.size(); ++i)
		{
			ASSERT_TRUE(i % 2 ? kept[i].bits.bytes.capacity() >= 40 : kept[i].bits.bytes.capacity() <= PrivateBodies::KeptBodyBytes) << i;
		}
	}
	// A small pass uses what is there.
	const auto *first = &kept.front();
	PrivateBodies bodies;
	EXPECT_EQ(first, &bodies.Next());
	EXPECT_EQ(PrivateBodies::KeptBodies, kept.size());
}

namespace ecs_bandwidth_tests_detail
{
// One entity every tick, the rest every 6th, ranked by score.
class EcsScoredTiers : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.interest = {{0, 0}, {1000, 1000}, 50};
		config.rankTiers = {{1, 1}, {0, 6}};
		config.rankFacing = 3;
		StartServer(config);
	}

	flecs::entity At(float x, float y)
	{
		return server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{x, y}});
	}

	// Updates the client receives of each entity over 60 frames of changes.
	std::vector<int> Received(flecs::world &client, const std::vector<flecs::entity> &entities)
	{
		auto counts = std::make_shared<std::map<flecs::entity_t, int>>();
		auto observer = client.observer<Sample>().event(flecs::OnSet).each([counts](flecs::entity e, Sample &)
		                                                                   { ++(*counts)[e.id()]; });
		for (uint32_t frame = 1; frame <= 60; ++frame)
		{
			for (flecs::entity e : entities)
			{
				e.set(Sample{frame});
			}
			Frame();
		}
		observer.destruct();
		std::vector<int> result;
		for (flecs::entity e : entities)
		{
			result.push_back((*counts)[Mirror(client, e).id()]);
		}
		return result;
	}

	flecs::world &Connect(const std::vector<flecs::entity> &entities, SpatialPoint facing)
	{
		flecs::world &client = AddClient();
		EXPECT_TRUE(RunUntil([&]
		                     { return Authorized(client); }));
		ecs::InterestObserver observer{{100, 100}, 200, 220};
		observer.facing = facing;
		ClientEntity(0).set(observer);
		EXPECT_TRUE(RunUntil([&]
		                     {
			for (flecs::entity e : entities){
				if (!Spawned(client, e)){
					return false;
}}
			return true; }));
		Frames(5);
		return client;
	}
};
} // namespace ecs_bandwidth_tests_detail

using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsScoredTiers, WhatTheClientFacesRanksFirst)
{
	// Behind is nearer (5 m) than ahead (10 m), but the observer faces ahead: straight behind
	// counts 1 + 3 times as far.
	flecs::entity behind = At(95, 100);
	flecs::entity ahead = At(110, 100);
	flecs::world &client = Connect({behind, ahead}, {1, 0});
	const std::vector<int> counts = Received(client, {behind, ahead});
	EXPECT_GE(counts[1], 55);
	EXPECT_NEAR(10, counts[0], 2);
}

TEST_F(EcsScoredTiers, WithoutFacingTheNearestRanksFirst)
{
	flecs::entity behind = At(95, 100);
	flecs::entity ahead = At(110, 100);
	flecs::world &client = Connect({behind, ahead}, {0, 0});
	const std::vector<int> counts = Received(client, {behind, ahead});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);
}

TEST_F(EcsScoredTiers, OwnedAndPrioritizedEntitiesRankFirst)
{
	flecs::entity nearest = At(101, 100);
	flecs::entity owned = At(150, 100);
	flecs::world &client = Connect({nearest, owned}, {0, 0});
	owned.add<ecs::OwnedBy>(ClientEntity(0));
	Frames(5);
	std::vector<int> counts = Received(client, {nearest, owned});
	EXPECT_GE(counts[1], 55) << "the client's own entity is in the first tier";
	EXPECT_NEAR(10, counts[0], 2);

	// A priority of 1,000 makes a 150 m entity rank as if 0.15 m away (nearer than 1 m).
	owned.remove<ecs::OwnedBy>(ClientEntity(0));
	flecs::entity important = At(250, 100).set(ecs::ReplicationPriority{1000});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, important); }));
	Frames(5);
	counts = Received(client, {nearest, important});
	EXPECT_GE(counts[1], 55);
	EXPECT_NEAR(10, counts[0], 2);
}

namespace ecs_bandwidth_tests_detail
{
// The nearest entity every tick, the rest every 6th; each test picks the refresh settings.
class EcsRankRefresh : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void Start(ecs::ServerConfig config)
	{
		config.interest = {{0, 0}, {1000, 1000}, 50};
		config.rankTiers = {{1, 1}, {0, 6}};
		StartServer(config);
	}

	flecs::entity At(float x, float y)
	{
		return server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::Spatial{{x, y}});
	}

	flecs::world &Connect(const std::vector<flecs::entity> &entities)
	{
		flecs::world &client = AddClient();
		EXPECT_TRUE(RunUntil([&]
		                     { return Authorized(client); }));
		ClientEntity(0).set(ecs::InterestObserver{{100, 100}, 200, 220});
		EXPECT_TRUE(RunUntil([&]
		                     {
			for (flecs::entity e : entities){
				if (!Spawned(client, e)){
					return false;
}}
			return true; }));
		Frames(5);
		return client;
	}

	// Updates the client receives of each entity over 60 frames of changes.
	std::vector<int> Received(flecs::world &client, const std::vector<flecs::entity> &entities)
	{
		auto counts = std::make_shared<std::map<flecs::entity_t, int>>();
		auto observer = client.observer<Sample>().event(flecs::OnSet).each([counts](flecs::entity e, Sample &)
		                                                                   { ++(*counts)[e.id()]; });
		for (uint32_t frame = 1; frame <= 60; ++frame)
		{
			for (flecs::entity e : entities)
			{
				e.set(Sample{frame});
			}
			Frame();
		}
		observer.destruct();
		std::vector<int> result;
		for (flecs::entity e : entities)
		{
			result.push_back((*counts)[Mirror(client, e).id()]);
		}
		return result;
	}

	// Moves \a entity to (x, y) without changing what the observer sees.
	void Walk(flecs::entity entity, float x, float y) { entity.set(ecs::Spatial{{x, y}}); }
};
} // namespace ecs_bandwidth_tests_detail

using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsRankRefresh, WithoutRefreshAnApproachingEntityKeepsItsTier)
{
	// The defaults rank only when the view changes: the 40 m entity walking to 1 m of a still
	// observer stays in the slow tier, as before.
	Start({});
	flecs::entity closest = At(110, 100);
	flecs::entity walker = At(140, 100);
	flecs::world &client = Connect({closest, walker});
	const uint64_t ranks = ServerStats(0).tierRanks;
	EXPECT_GE(ranks, 1u);
	Walk(walker, 101, 100);
	Frames(30);
	const std::vector<int> counts = Received(client, {closest, walker});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);
	EXPECT_FLOAT_EQ(1.0f, ServerStats(0).tierScale);
	EXPECT_EQ(ranks, ServerStats(0).tierRanks);
}

TEST_F(EcsRankRefresh, AViewInANewOrderIsNotAChangedView)
{
	// The observer walks past the nearer entity in small steps: the grid lists the same two
	// entities in a new order (by distance, under a visible limit), which is not a change of view,
	// so without rankIntervalTicks or rankMoveDistance nothing ranks them again.
	Start({});
	flecs::entity closest = At(110, 100);
	flecs::entity farther = At(140, 100);
	flecs::world &client = Connect({closest, farther});
	ecs::InterestObserver observer{{100, 100}, 200, 220};
	observer.visibleLimit = 10;
	ClientEntity(0).set(observer);
	Frames(3);
	const uint64_t ranks = ServerStats(0).tierRanks;
	for (float x = 101; x <= 135; x += 1)
	{
		observer.position = {x, 100};
		ClientEntity(0).set(observer);
		Frame();
	}
	EXPECT_EQ(ranks, ServerStats(0).tierRanks);
	const std::vector<int> counts = Received(client, {closest, farther});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);
}

TEST_F(EcsRankRefresh, AnApproachingEntityTakesTheNearTierWithinTheInterval)
{
	ecs::ServerConfig config;
	config.rankIntervalTicks = 10;
	Start(config);
	flecs::entity closest = At(110, 100);
	flecs::entity walker = At(140, 100);
	flecs::world &client = Connect({closest, walker});
	std::vector<int> counts = Received(client, {closest, walker});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);
	const uint64_t ranks = ServerStats(0).tierRanks;
	Walk(walker, 101, 100);
	Frames(10); // one interval
	counts = Received(client, {closest, walker});
	EXPECT_GE(counts[1], 55);
	EXPECT_NEAR(10, counts[0], 2);
	EXPECT_NEAR(7.0, static_cast<double>(ServerStats(0).tierRanks - ranks), 1.0); // 70 ticks, every 10
}

TEST_F(EcsRankRefresh, AWalkingObserverRanksAgain)
{
	ecs::ServerConfig config;
	config.rankMoveDistance = 5;
	Start(config);
	flecs::entity closest = At(110, 100);
	flecs::entity farther = At(140, 100);
	flecs::world &client = Connect({closest, farther});
	std::vector<int> counts = Received(client, {closest, farther});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);

	// Over the distance, the nearer entity stays the 110 m one: ranked again, same tiers.
	const uint64_t ranks = ServerStats(0).tierRanks;
	ecs::InterestObserver observer{{124, 100}, 200, 220};
	ClientEntity(0).set(observer);
	Frames(3);
	EXPECT_EQ(ranks + 1, ServerStats(0).tierRanks);
	counts = Received(client, {closest, farther});
	EXPECT_GE(counts[0], 55);

	// Under the distance: no new ranking, though the 140 m entity is now the nearer, by 2 m.
	observer.position = {126, 100};
	ClientEntity(0).set(observer);
	Frames(3);
	counts = Received(client, {closest, farther});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);
	EXPECT_EQ(ranks + 1, ServerStats(0).tierRanks);

	observer.position = {139, 100};
	ClientEntity(0).set(observer);
	Frames(3);
	counts = Received(client, {closest, farther});
	EXPECT_GE(counts[1], 55);
	EXPECT_EQ(ranks + 2, ServerStats(0).tierRanks);
	EXPECT_NEAR(10, counts[0], 2);
}

TEST_F(EcsRankRefresh, TierScaleStretchesTheIntervalsUntilReset)
{
	Start({});
	flecs::entity closest = At(110, 100);
	flecs::entity farther = At(140, 100);
	flecs::world &client = Connect({closest, farther});
	ClientEntity(0).set(ecs::ClientBudget{0, 0, 2});
	Frames(3);
	std::vector<int> counts = Received(client, {closest, farther});
	EXPECT_NEAR(30, counts[0], 2);
	EXPECT_NEAR(5, counts[1], 2);
	EXPECT_FLOAT_EQ(2.0f, ServerStats(0).tierScale);

	ClientEntity(0).set(ecs::ClientBudget{0, 0, 100}); // 6 x 100 is capped at 255 ticks
	Frames(3);
	EXPECT_FLOAT_EQ(100.0f, ServerStats(0).tierScale);
	counts = Received(client, {closest, farther});
	EXPECT_LE(counts[1], 1);

	ClientEntity(0).remove<ecs::ClientBudget>();
	Frames(3);
	EXPECT_FLOAT_EQ(1.0f, ServerStats(0).tierScale);
	Frames(260); // the 255-tick slot comes round
	counts = Received(client, {closest, farther});
	EXPECT_GE(counts[0], 55);
	EXPECT_NEAR(10, counts[1], 2);

	// Without an observer there are no tiers: the factor shown is 1 again, and an entity kept
	// visible by VisibleTo goes every tick, not at the interval its tier left.
	ClientEntity(0).set(ecs::ClientBudget{0, 0, 2});
	farther.add<ecs::VisibleTo>(ClientEntity(0));
	Frames(3);
	EXPECT_FLOAT_EQ(2.0f, ServerStats(0).tierScale);
	ClientEntity(0).remove<ecs::InterestObserver>();
	Frames(3);
	EXPECT_FLOAT_EQ(1.0f, ServerStats(0).tierScale);
	ASSERT_TRUE(Spawned(client, farther));
	EXPECT_GE(Received(client, {farther})[0], 55);
}

TEST_F(EcsRankRefresh, ClearingTheTiersSendsEveryTickAgain)
{
	ecs::ServerConfig config;
	Start(config);
	flecs::entity closest = At(110, 100);
	flecs::entity farther = At(140, 100);
	flecs::world &client = Connect({closest, farther});
	std::vector<int> counts = Received(client, {closest, farther});
	EXPECT_NEAR(10, counts[1], 2);
	// Live, without tiers: the entity the slow tier held goes every tick, not every 6th.
	config.interest = {{0, 0}, {1000, 1000}, 50};
	config.rankTiers.clear();
	server.set(ecs::Server{serverPeer, config});
	Frames(3);
	counts = Received(client, {closest, farther});
	EXPECT_GE(counts[0], 55);
	EXPECT_GE(counts[1], 55);
}

// Mutations live two passes in the send queue, so on a link that cannot carry them the queue
// stays far under adaptiveTierQueueBytes and they expire instead: that is congestion too.
TEST_F(EcsRankRefresh, AdaptiveScaleBacksOffWhenMutationsExpire)
{
	ecs::ServerConfig config;
	config.adaptiveTierScaleMax = 8; // adaptiveTierQueueBytes as by default, 16 KiB
	Start(config);
	serverPeer->SetPerConnectionOutgoingBandwidthLimit(16000); // 2 KB/s
	std::vector<flecs::entity> crowd;
	for (int i = 0; i < 40; ++i)
	{
		crowd.push_back(At(100.0f + static_cast<float>(i), 120));
	}
	Connect(crowd);
	float highest = 0;
	for (uint32_t frame = 1; frame <= 300; ++frame)
	{
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		}
		Frame();
		highest = std::max(highest, ServerStats(0).tierScale);
	}
	RakNetStatistics stats;
	ASSERT_TRUE(serverPeer->GetStatistics(net.AddressOf(clients[0].peer), &stats));
	double queued = 0;
	for (double bytes : stats.bytesInSendBuffer)
	{
		queued += bytes;
	}
	EXPECT_LT(queued, 16384.0);
	EXPECT_GT(stats.expiredUnreliableMessages, 0u);
	EXPECT_GE(highest, 4.0f);
	// Changes stop: nothing expires, and the scale steps back.
	EXPECT_TRUE(RunUntil([&]
	                     { return ServerStats(0).tierScale == 1; }, 20000));
}

TEST_F(EcsRankRefresh, AdaptiveScaleBacksOffACongestedClientAndRecovers)
{
	ecs::ServerConfig config;
	config.adaptiveTierScaleMax = 8;
	config.adaptiveTierQueueBytes = 1024;
	Start(config);
	serverPeer->SetPerConnectionOutgoingBandwidthLimit(16000); // 2 KB/s
	std::vector<flecs::entity> crowd;
	for (int i = 0; i < 40; ++i)
	{
		crowd.push_back(At(100.0f + static_cast<float>(i), 120));
	}
	Connect(crowd);
	uint32_t frame = 0;
	auto churn = [&]
	{
		++frame;
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		}
	};
	// The scale grows while the queue stays over the threshold, never past the maximum.
	float highest = 0;
	for (int i = 0; i < 300; ++i)
	{
		churn();
		Frame();
		highest = std::max(highest, ServerStats(0).tierScale);
	}
	EXPECT_GE(highest, 4.0f);
	EXPECT_LE(highest, 8.0f);
	// A maximum lowered live applies on the next pass, not at the next sample.
	if (ServerStats(0).tierScale > 2)
	{
		ecs::ServerConfig lowered = server.get<ecs::Server>().config;
		lowered.adaptiveTierScaleMax = 2;
		server.set(ecs::Server{serverPeer, lowered});
		churn();
		Frame();
		EXPECT_LE(ServerStats(0).tierScale, 2.0f);
		lowered.adaptiveTierScaleMax = 8;
		server.set(ecs::Server{serverPeer, lowered});
	}
	else
	{
		ADD_FAILURE() << "the scale was " << ServerStats(0).tierScale << " when the maximum was lowered";
	}
	// Changes stop: the queue drains and the scale steps back.
	EXPECT_TRUE(RunUntil([&]
	                     { return ServerStats(0).tierScale == 1; }, 20000));
}

namespace ecs_bandwidth_tests_detail
{
// 40 entities changing every tick (4 in the near tier, 36 in the far one) for a client whose link
// carries a part of them.
class EcsAdaptiveTiers : public EcsRankRefresh
{
protected:
	struct Outcome
	{
		double nearby = 0, distant = 0; // updates received a frame, per entity
		double expiredShare = 0; // of the mutation messages sent
		double messages = 0; // mutation messages sent a frame
		float lowest = 0, highest = 0; // the tier scale

		double Total() const { return nearby * 4 + distant * 36; }
	};

	void StartCrowd(uint32_t nearTicks, uint32_t farTicks, int linkBitsPerSecond)
	{
		config.interest = {{0, 0}, {1000, 1000}, 50};
		config.rankTiers = {{4, nearTicks}, {0, farTicks}};
		StartServer(config);
		for (int i = 0; i < 40; ++i)
		{
			crowd.push_back(At(101.0f + static_cast<float>(i), 100));
		}
		client = &Connect(crowd);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(linkBitsPerSecond);
	}

	void SetAdaptive(uint32_t most)
	{
		config.adaptiveTierScaleMax = most;
		server.set(ecs::Server{serverPeer, config});
	}

	void Churn()
	{
		++frame;
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		}
		Frame();
	}

	uint64_t Expired()
	{
		RakNetStatistics stats;
		EXPECT_TRUE(serverPeer->GetStatistics(net.AddressOf(clients[0].peer), &stats));
		return stats.expiredUnreliableMessages;
	}

	// What the client gets over 600 frames of changes, after as many to settle.
	Outcome Measure()
	{
		constexpr int frames = 600;
		for (int i = 0; i < frames; ++i)
		{
			Churn();
		}
		auto counts = std::make_shared<std::map<flecs::entity_t, int>>();
		auto observer = client->observer<Sample>().event(flecs::OnSet).each([counts](flecs::entity e, Sample &)
		                                                                    { ++(*counts)[e.id()]; });
		Outcome outcome;
		const uint64_t expired = Expired(), sent = ServerStats(0).mutationMessages;
		outcome.lowest = outcome.highest = ServerStats(0).tierScale;
		for (int i = 0; i < frames; ++i)
		{
			Churn();
			outcome.lowest = std::min(outcome.lowest, ServerStats(0).tierScale);
			outcome.highest = std::max(outcome.highest, ServerStats(0).tierScale);
		}
		observer.destruct();
		const double messages = static_cast<double>(ServerStats(0).mutationMessages - sent);
		outcome.expiredShare = static_cast<double>(Expired() - expired) / messages;
		outcome.messages = messages / frames;
		for (size_t i = 0; i < crowd.size(); ++i)
		{
			(i < 4 ? outcome.nearby : outcome.distant) += (*counts)[Mirror(*client, crowd[i]).id()] / (i < 4 ? 4.0 : 36.0) / frames;
		}
		return outcome;
	}

	ecs::ServerConfig config;
	std::vector<flecs::entity> crowd;
	flecs::world *client = nullptr;
	uint32_t frame = 0;
};
} // namespace ecs_bandwidth_tests_detail

// On links that carry about three quarters and half of the updates, the adaptive scale loses few
// messages, delivers about as many updates as sending everything and losing the rest does, keeps
// the near tier's rate, and holds steady instead of swinging between too much and too little.
TEST_F(EcsAdaptiveTiers, SettlesAtWhatTheLinkCarriesFarTierFirst)
{
	StartCrowd(1, 3, 400'000);
	for (const int link : {400'000, 250'000})
	{
		SCOPED_TRACE(link);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(link);
		SetAdaptive(1);
		const Outcome fixed = Measure();
		EXPECT_GT(fixed.expiredShare, 0.2);
		EXPECT_FLOAT_EQ(1.0f, fixed.highest);
		SetAdaptive(4);
		const Outcome adaptive = Measure();
		EXPECT_LT(adaptive.expiredShare, 0.1);
		EXPECT_GT(adaptive.Total(), 0.93 * fixed.Total());
		EXPECT_GT(adaptive.nearby, 0.9);
		EXPECT_GT(adaptive.nearby, 1.2 * fixed.nearby);
		EXPECT_LT(adaptive.distant, 0.3);
		EXPECT_GT(adaptive.lowest, 1.0f);
		EXPECT_LT(adaptive.highest, 1.5f * adaptive.lowest);
	}
	// The link opens: every tier is back at its interval within a few seconds.
	serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
	const Outcome open = Measure();
	EXPECT_FLOAT_EQ(1.0f, open.highest);
	EXPECT_EQ(0.0, open.expiredShare);
	EXPECT_GT(open.nearby, 0.98);
	EXPECT_NEAR(1.0 / 3, open.distant, 0.01);
}

// The bytes per pass are a client's own limit: a pass that sent nothing would lose its share.
TEST_F(EcsAdaptiveTiers, AByteBudgetIsSpentEveryPass)
{
	config.mutationBytesPerPass = 300;
	StartCrowd(2, 4, 100'000);
	SetAdaptive(4);
	const Outcome congested = Measure();
	EXPECT_GT(congested.highest, 1.0f);
	EXPECT_GT(congested.messages, 0.9);
}

// An entity that is not ranked goes every pass, a congested client's too.
TEST_F(EcsAdaptiveTiers, AnUnrankedEntityStillGoesEveryPass)
{
	StartCrowd(2, 4, 220'000);
	SetAdaptive(4);
	flecs::entity unranked = server.entity().add<ecs::Replicated>().set(Sample{});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(*client, unranked); }));
	Measure();
	serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
	Frames(5);
	EXPECT_GE(Received(*client, {unranked})[0], 58);
}

// Nor does one due more often than the messages of a congested client go: it keeps its own interval.
TEST_F(EcsAdaptiveTiers, AnEntityDueMoreOftenThanMessagesGoKeepsItsInterval)
{
	StartCrowd(3, 12, 60000);
	SetAdaptive(4);
	flecs::entity unranked = server.entity().add<ecs::Replicated>().set(Sample{}).set(ecs::SendInterval{2});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(*client, unranked); }));
	for (int i = 0; i < 300; ++i)
	{
		Churn();
	}
	EXPECT_GT(ServerStats(0).tierScale, 1.0f);
	// The link opens, and messages still go only every third pass for a while.
	serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
	Frames(5);
	EXPECT_GE(Received(*client, {unranked})[0], 29);
}

// What expired before the adaptive scale was turned on, or while it was off, is not held against the
// link: a client whose link carries everything by then stays at its tiers' full rate.
TEST_F(EcsAdaptiveTiers, TurningItOnForgetsWhatExpiredBefore)
{
	StartCrowd(1, 3, 100'000);
	for (int round = 0; round < 2; ++round)
	{
		SCOPED_TRACE(round);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(100'000);
		const uint64_t before = Expired();
		for (int i = 0; i < 200; ++i)
		{
			Churn();
		}
		EXPECT_GT(Expired(), before);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
		for (int i = 0; i < 100; ++i)
		{
			Churn();
		}
		const uint64_t settled = Expired();
		SetAdaptive(4);
		for (int i = 0; i < 100; ++i)
		{
			Churn();
			ASSERT_FLOAT_EQ(1.0f, ServerStats(0).tierScale) << "frame " << i;
		}
		EXPECT_EQ(settled, Expired());
		SetAdaptive(1);
		Churn();
	}
}

// Nor is what expired while there were no tiers to scale, whether they were cleared or the observer went, and the
// back-off from before does not last over the gap.
TEST_F(EcsAdaptiveTiers, TiersComingBackStartFromNow)
{
	StartCrowd(1, 3, 100'000);
	flecs::entity owner = ClientEntity(0);
	// Known without the observer too.
	for (flecs::entity e : crowd)
	{
		e.add<ecs::VisibleTo>(owner);
	}
	const ecs::InterestObserver observer = owner.get<ecs::InterestObserver>();
	for (const bool clearTiers : {true, false})
	{
		SCOPED_TRACE(clearTiers ? "tiers cleared" : "observer removed");
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(100'000);
		SetAdaptive(4);
		for (int i = 0; i < 200; ++i)
		{
			Churn();
		}
		ASSERT_GT(ServerStats(0).tierScale, 1.5f);

		const auto tiers = config.rankTiers;
		if (clearTiers)
		{
			config.rankTiers.clear();
			SetAdaptive(4);
		}
		else
		{
			owner.remove<ecs::InterestObserver>();
		}
		const uint64_t before = Expired();
		for (int i = 0; i < 200; ++i)
		{
			Churn();
		}
		EXPECT_GT(Expired(), before);
		EXPECT_FLOAT_EQ(1.0f, ServerStats(0).tierScale);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
		for (int i = 0; i < 100; ++i)
		{
			Churn();
		}
		const uint64_t settled = Expired();

		if (clearTiers)
		{
			config.rankTiers = tiers;
			SetAdaptive(4);
		}
		else
		{
			owner.set(observer);
		}
		const uint64_t ranks = ServerStats(0).tierRanks;
		for (int i = 0; i < 100; ++i)
		{
			Churn();
			ASSERT_FLOAT_EQ(1.0f, ServerStats(0).tierScale) << "frame " << i;
		}
		EXPECT_GT(ServerStats(0).tierRanks, ranks);
		EXPECT_EQ(settled, Expired());
	}
}

// An entity whose due tick came between two messages goes with the next even if messages go every
// pass again by then, instead of waiting out another interval.
TEST_F(EcsAdaptiveTiers, AHeldEntityGoesWhenTheMessagesStopBeingHeld)
{
	StartCrowd(3, 12, 60000);
	for (int phase = 0; phase < 3; ++phase)
	{
		SCOPED_TRACE(phase);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(60000);
		SetAdaptive(4);
		for (int i = 0; i < 200; ++i)
		{
			Churn();
		}
		EXPECT_GT(ServerStats(0).tierScale, 1.0f);
		serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
		for (int i = 0; i < 400 + phase; ++i)
		{
			Churn();
		}
		EXPECT_FLOAT_EQ(1.0f, ServerStats(0).tierScale);
		std::map<flecs::entity_t, uint32_t> last;
		for (const flecs::entity &entity : crowd)
		{
			last[Mirror(*client, entity).id()] = frame;
		}
		ASSERT_EQ(crowd.size(), last.size());
		uint32_t longest = 0;
		auto observer = client->observer<Sample>().event(flecs::OnSet).each([&](flecs::entity e, Sample &)
		                                                                    {
			auto it = last.find(e.id());
			if (it == last.end()){
				return;
}
			longest = std::max(longest, frame - it->second);
			it->second = frame; });
		for (int i = 0; i < 24; ++i)
		{
			Churn();
		}
		SetAdaptive(1);
		for (int i = 0; i < 48; ++i)
		{
			Churn();
		}
		observer.destruct();
		// The time since the last update too: one that stopped going would not lengthen a gap above.
		for (const auto &entry : last)
		{
			longest = std::max(longest, frame - entry.second);
		}
		EXPECT_LE(longest, 14u);
	}
}

// A new maximum stretches the tiers anew at once, whatever the rate does.
TEST_F(EcsAdaptiveTiers, AChangedMaximumRanksAgain)
{
	StartCrowd(1, 3, 0);
	SetAdaptive(4);
	Frames(3);
	const uint64_t ranks = ServerStats(0).tierRanks;
	Frames(3);
	EXPECT_EQ(ranks, ServerStats(0).tierRanks);
	SetAdaptive(8);
	Frames(3);
	EXPECT_EQ(ranks + 1, ServerStats(0).tierRanks);
}

// Once the far tier is stretched all the way, the near one gives way too.
TEST_F(EcsAdaptiveTiers, TheNearTierGivesWayLast)
{
	StartCrowd(1, 3, 60000);
	SetAdaptive(4);
	const Outcome outcome = Measure();
	EXPECT_GT(outcome.highest, 3.0f);
	EXPECT_LE(outcome.highest, 4.0f);
	EXPECT_LT(outcome.nearby, 0.6);
	EXPECT_LT(outcome.distant, 0.1);
}

// A congested client whose nearest tier goes every 2nd tick gets one mutation message in two
// passes, not two half as full, at the same rates; and one a pass again once it stayed calm.
TEST_F(EcsAdaptiveTiers, ACongestedClientGetsItsUpdatesInFewerMessages)
{
	StartCrowd(2, 4, 220'000);
	SetAdaptive(4);
	const Outcome congested = Measure();
	EXPECT_LT(congested.messages, 0.55);
	EXPECT_GT(congested.nearby, 0.42); // some expire
	serverPeer->SetPerConnectionOutgoingBandwidthLimit(0);
	Outcome open = Measure();
	EXPECT_NEAR(0.5, open.nearby, 0.01);
	EXPECT_NEAR(0.25, open.distant, 0.01);
	open = Measure();
	EXPECT_GT(open.messages, 0.95);
	EXPECT_NEAR(0.5, open.nearby, 0.01);
	EXPECT_NEAR(0.25, open.distant, 0.01);
}
