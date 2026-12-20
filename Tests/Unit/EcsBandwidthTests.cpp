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
	uint32_t x = frame * 2654435761u ^ index * 40503u;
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
}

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
			crowd.push_back(server.entity().add<ecs::Replicated>().set(Sample{}));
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
}
using namespace ecs_bandwidth_tests_detail;

TEST_F(EcsBandwidth, BudgetDefersButEveryEntityKeepsUpdating)
{
	auto crowd = Crowd(60);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : crowd)
			if (!Spawned(client, e))
				return false;
		return true; }));
	auto &updates = CountUpdates(client);
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		for (size_t i = 0; i < crowd.size(); ++i)
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		Frame();
	}
	EXPECT_GT(ServerStats(0).deferredMutations, 0u);
	for (auto &e : crowd)
		EXPECT_GE(updates[Mirror(client, e).id()], 10) << "an entity starved";
	// The bytes per pass stay near the budget.
	const auto stats = ServerStats(0);
	EXPECT_LT(stats.mutationBytes / 120, 400u + 200u);
}

TEST_F(EcsBandwidth, HigherPriorityIsSentMoreOften)
{
	auto crowd = Crowd(40);
	for (int i = 0; i < 5; ++i)
		crowd[static_cast<size_t>(i)].set(ecs::ReplicationPriority{8.0f});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : crowd)
			if (!Spawned(client, e))
				return false;
		return true; }));
	auto &updates = CountUpdates(client);
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		for (size_t i = 0; i < crowd.size(); ++i)
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
		Frame();
	}
	int important = 0, ordinary = 0;
	for (size_t i = 0; i < crowd.size(); ++i)
		(i < 5 ? important : ordinary) += updates[Mirror(client, crowd[i]).id()];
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
		for (size_t i = 0; i < crowd.size(); ++i)
			crowd[i].set(Noisy(frame, static_cast<uint32_t>(i)));
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : crowd)
			if (!Spawned(client, e) || Mirror(client, e).get<Sample>().value != 30)
				return false;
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
				e.set(Sample{static_cast<uint32_t>(frame)});
			Frame();
		}
		observer.destruct();
		std::map<flecs::entity_t, int> byServer;
		for (auto &e : entities)
			byServer[e.id()] = (*counts)[Mirror(client, e).id()];
		return byServer;
	}
};
}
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
}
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
			e.set(Sample{frame});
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
}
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
		entities.push_back(server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{0}));
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(*clients[0].world, entities.back()); }));
	Frames(5);
	const auto before = ClientEntity(0).get<ecs::ReplicationStats>();
	const auto trafficBefore = ClientEntity(0).get<ecs::ComponentTraffic>();
	for (uint32_t frame = 1; frame <= 30; ++frame)
	{
		for (auto &e : entities)
			e.set(Level{static_cast<uint8_t>(frame)});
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
		entities.push_back(server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{0}));
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entities.back()); }));
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	for (uint32_t frame = 1; frame <= 120; ++frame)
	{
		if (frame % 10 == 0)
			entities.push_back(server.entity().add<ecs::Replicated>().set(Sample{}).set(Level{0}));
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if (i % 3 != 2)
				entities[i].set(Noisy(frame, static_cast<uint32_t>(i)));
			if (i % 3 != 0)
				entities[i].set(Level{static_cast<uint8_t>(frame + i)});
		}
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if (!Spawned(client, entities[i]))
				return false;
			const flecs::entity mirror = Mirror(client, entities[i]);
			if (mirror.get<Sample>().value != entities[i].get<Sample>().value || mirror.get<Sample>().padding[6] != entities[i].get<Sample>().padding[6])
				return false;
			if (mirror.get<Level>().value != entities[i].get<Level>().value)
				return false;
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
			entities.push_back(server.entity().add<ecs::Replicated>().set(TextOf(0, i)));
		for (std::size_t c = 0; c < Clients; ++c)
			AddClient();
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
				entities[i].set(TextOf(frame, i));
			Frame();
			ExpectWholeValues();
			if (frame >= Settled)
				ExpectOverflow();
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
			for (uint32_t i = 0; i < Entities; ++i)
				if (!Spawned(*client.world, entities[i]) || Mirror(*client.world, entities[i]).get<Text>().frame != frame)
					return false;
		return true;
	}

	// Whatever frame a client is at, the value is that frame's.
	void ExpectWholeValues()
	{
		for (auto &client : clients)
			for (uint32_t i = 0; i < Entities; ++i)
			{
				const Text &shown = Mirror(*client.world, entities[i]).get<Text>();
				EXPECT_EQ(TextOf(shown.frame, i).text, shown.text) << "frame " << shown.frame << " entity " << i;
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
				shared.insert(slot.base);
			for (const auto &[guid, client] : side.clients)
			{
				const uint32_t base = client.known.at(entity).ackedTick;
				EXPECT_LE(side.tick - base, side.config.deltaHistoryTicks) << "too old to be a baseline";
				EXPECT_TRUE(std::any_of(client.pending.begin(), client.pending.end(), [&](const auto &sent)
				                        { return sent.second.tick == side.tick && std::count(sent.second.entities.begin(), sent.second.entities.end(), entity.id()); }));
				baselines.insert(base);
				if (!shared.count(base))
					alone.insert(base);
			}
			EXPECT_EQ(Clients, baselines.size());
			EXPECT_EQ(Clients - Cache::Slots, alone.size());
		}
	}

	std::vector<flecs::entity> entities;
};
}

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
				ASSERT_EQ(i, taken[i]->base);
		}
		ASSERT_EQ(PrivateBodies::KeptBodies, kept.size());
		for (std::size_t i = 0; i < kept.size(); ++i)
			ASSERT_TRUE(i % 2 ? kept[i].bits.bytes.capacity() >= 40 : kept[i].bits.bytes.capacity() <= PrivateBodies::KeptBodyBytes) << i;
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
				e.set(Sample{frame});
			Frame();
		}
		observer.destruct();
		std::vector<int> result;
		for (flecs::entity e : entities)
			result.push_back((*counts)[Mirror(client, e).id()]);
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
			for (flecs::entity e : entities)
				if (!Spawned(client, e))
					return false;
			return true; }));
		Frames(5);
		return client;
	}
};
}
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
