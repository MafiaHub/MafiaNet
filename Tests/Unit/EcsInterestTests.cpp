/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: interest management (Spatial, InterestObserver, scopes, dependencies,
 *  visibility relationships) and the spawn budget.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace interest_test
{
struct Tag
{
	int32_t value = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Tag>().member<int32_t>("value").add<ecs::Replicate>();
	}
};
} // namespace interest_test

using namespace interest_test;

namespace ecs_interest_tests_detail
{
class EcsInterest : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.interest = {{0, 0}, {1000, 1000}, 50};
		StartServer(config);
	}

	flecs::entity At(float x, float y, int value = 0)
	{
		return server.entity().add<ecs::Replicated>().set(Tag{value}).set(ecs::Spatial{{x, y}});
	}

	void Observe(size_t client, float x, float y, VirtualWorldId dimension = VIRTUAL_WORLD_DEFAULT)
	{
		ecs::InterestObserver observer;
		observer.position = {x, y};
		observer.enterRadius = 100;
		observer.leaveRadius = 120;
		observer.dimension = dimension;
		ClientEntity(client).set(observer);
	}
};
} // namespace ecs_interest_tests_detail

using namespace ecs_interest_tests_detail;

TEST_F(EcsInterest, ObserverSeesOnlyEntitiesInRange)
{
	flecs::entity nearby = At(100, 100);
	flecs::entity distant = At(900, 900);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 110, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, nearby); }));
	Frames(20);
	EXPECT_FALSE(Spawned(client, distant));
}

TEST_F(EcsInterest, MovingTheObserverStreamsEntitiesInAndOut)
{
	flecs::entity a = At(100, 100);
	flecs::entity b = At(900, 900);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, a); }));
	Observe(0, 900, 905);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, b) && !Spawned(client, a); }));
}

TEST_F(EcsInterest, MovingAnEntityStreamsItOutAndBackIn)
{
	flecs::entity entity = At(100, 100, 1);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	entity.set(ecs::Spatial{{600, 600}});
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, entity); }));
	entity.set(Tag{2}).set(ecs::Spatial{{120, 100}});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	EXPECT_EQ(2, Mirror(client, entity).get<Tag>().value);
}

TEST_F(EcsInterest, AClientEntityTheGameDeletesLeavesTheGrid)
{
	flecs::entity nearby = At(100, 100);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 110, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, nearby); }));
	const PeerGuid guid = ToPeerGuid(clients[0].peer->GetMyGUID());
	std::vector<NetworkID> visible;
	ecs::GetInterestGrid(server)->GetVisible(guid, visible);
	ASSERT_FALSE(visible.empty());
	ClientEntity(0).destruct();
	Frames(2);
	ecs::GetInterestGrid(server)->GetVisible(guid, visible);
	EXPECT_TRUE(visible.empty());
}

TEST_F(EcsInterest, AnEntityWithACopyOfAConnectionIsNotItsClient)
{
	flecs::entity nearby = At(100, 100);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 110, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, nearby); }));
	flecs::entity copy = server.entity().set(ClientEntity(0).get<ecs::ConnectedClient>());
	EXPECT_TRUE(ecs::IsVisibleTo(server, nearby, ClientEntity(0)));
	EXPECT_FALSE(ecs::IsVisibleTo(server, nearby, copy));
}

TEST_F(EcsInterest, WithoutAnObserverOnlyNonSpatialEntitiesArrive)
{
	flecs::entity spatial = At(100, 100);
	flecs::entity global = server.entity().add<ecs::Replicated>().set(Tag{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, global); }));
	Frames(20);
	EXPECT_FALSE(Spawned(client, spatial));
}

TEST_F(EcsInterest, GainingOrLosingSpatialReevaluatesVisibility)
{
	// No observer: a non-spatial entity is visible, a spatial one is not.
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Tag{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	entity.set(ecs::Spatial{{100, 100}});
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(client, entity).is_valid(); }));
	entity.remove<ecs::Spatial>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
}

TEST_F(EcsInterest, DimensionsSeparateObservers)
{
	flecs::entity inside = At(100, 100);
	inside.set(ecs::InterestScope{7});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	Frames(30);
	EXPECT_FALSE(Spawned(client, inside));
	Observe(0, 100, 100, 7);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, inside); }));
}

TEST_F(EcsInterest, AlwaysRelevantIgnoresDistance)
{
	flecs::entity beacon = At(950, 950);
	beacon.add<ecs::AlwaysRelevant>();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 50, 50);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, beacon); }));
}

TEST_F(EcsInterest, RelevantWithFollowsTheParent)
{
	flecs::entity car = At(100, 100);
	flecs::entity passenger = At(900, 900);
	passenger.add<ecs::RelevantWith>(car);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car) && Spawned(client, passenger); }));
	passenger.remove<ecs::RelevantWith>(flecs::Wildcard);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, passenger); }));
}

TEST_F(EcsInterest, OverridesBeatInterest)
{
	flecs::entity nearby = At(100, 100);
	flecs::entity distant = At(900, 900);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	nearby.add<ecs::HiddenFrom>(ClientEntity(0));
	distant.add<ecs::VisibleTo>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, distant); }));
	Frames(20);
	EXPECT_FALSE(Spawned(client, nearby));
}

TEST_F(EcsInterest, SpawnBudgetSpreadsSpawnsNearestFirst)
{
	std::vector<flecs::entity> crowd;
	for (int i = 0; i < 10; ++i)
	{
		crowd.push_back(At(100.0f + static_cast<float>(i) * 5.0f, 100));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	ClientEntity(0).set(ecs::ClientBudget{2, 0});
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, crowd[0]); }));
	EXPECT_TRUE(Spawned(client, crowd[1]));
	EXPECT_FALSE(Spawned(client, crowd[9]));
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &entity : crowd){
			if (!Spawned(client, entity)){
				return false;
}}
		return true; }));
	EXPECT_GT(ServerStats(0).deferredSpawns, 0u);
}

TEST_F(EcsInterest, DistanceBandsSlowFarUpdates)
{
	flecs::entity nearby = At(100, 100);
	flecs::entity distant = At(180, 100);
	ASSERT_TRUE(ecs::GetInterestGrid(server)->SetDistanceIntervals({{0.5f, 4}}));
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, nearby) && Spawned(client, distant); }));
	int nearUpdates = 0, farUpdates = 0;
	client.observer<Tag>().event(flecs::OnSet).each([&](flecs::entity e, Tag &)
	                                                {
		if (e == Mirror(client, nearby)){
			++nearUpdates;
}
		if (e == Mirror(client, distant)){
			++farUpdates;
} });
	for (int i = 1; i <= 80; ++i)
	{
		nearby.set(Tag{i});
		distant.set(Tag{i});
		Frame();
	}
	EXPECT_GT(nearUpdates, 2 * farUpdates);
	EXPECT_GT(farUpdates, 0);
}

TEST_F(EcsInterest, RetainedEntitiesPauseOutOfViewAndResume)
{
	flecs::entity entity = At(100, 100, 1).add<ecs::RetainOnClients>();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	const flecs::entity_t mirror = Mirror(client, entity).id();

	// Out of view: kept, and no longer updated.
	Observe(0, 900, 900);
	Frames(30);
	entity.set(Tag{2});
	Frames(30);
	ASSERT_TRUE(Spawned(client, entity));
	EXPECT_EQ(1, Mirror(client, entity).get<Tag>().value);

	// Back in view: the same entity catches up, without a new spawn.
	const uint64_t spawns = ClientStats(client).spawns;
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).get<Tag>().value == 2; }));
	EXPECT_EQ(mirror, Mirror(client, entity).id());
	EXPECT_EQ(spawns, ClientStats(client).spawns);
}

TEST_F(EcsInterest, HidingStillDespawnsARetainedEntity)
{
	flecs::entity entity = At(100, 100).add<ecs::RetainOnClients>();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Observe(0, 100, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	entity.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(client, entity).is_valid(); }));
}

namespace ecs_interest_tests_detail
{
// A real thread pool for ServerConfig::executor (TSan checks the parallel mutation passes).
class TestPool final : public ParallelExecutor
{
public:
	void ParallelFor(unsigned int count, void (*fn)(void *, unsigned int), void *context) override
	{
		std::atomic<unsigned> next{0};
		auto work = [&]
		{
			for (unsigned i = next.fetch_add(1); i < count; i = next.fetch_add(1))
			{
				fn(context, i);
			}
		};
		std::vector<std::thread> threads;
		for (int t = 0; t < 3; ++t)
		{
			threads.emplace_back(work);
		}
		work();
		for (auto &t : threads)
		{
			t.join();
		}
	}
};

class EcsParallel : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	flecs::entity At(float x, float y, int value)
	{
		return server.entity().add<ecs::Replicated>().set(Tag{value}).set(ecs::Spatial{{x, y}});
	}

	void Observe(size_t client, float x, float y)
	{
		ClientEntity(client).set(ecs::InterestObserver{{x, y}, 120, 150});
	}

	TestPool pool;
};
} // namespace ecs_interest_tests_detail

using namespace ecs_interest_tests_detail;

TEST_F(EcsParallel, MutationPassesOnTheExecutorConverge)
{
	// Several clients share most entities, so their passes share encodings across threads.
	ecs::ServerConfig config;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	config.executor = &pool;
	StartServer(config);
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 60; ++i)
	{
		entities.push_back(At(100 + static_cast<float>(i % 10) * 10, 100 + static_cast<float>(i / 10) * 10, i));
	}
	for (int c = 0; c < 6; ++c)
	{
		AddClient();
	}
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	for (size_t c = 0; c < clients.size(); ++c)
	{
		Observe(c, 130 + static_cast<float>(c), 120);
	}
	for (int frame = 1; frame <= 60; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			entities[i].set(Tag{frame * 100 + static_cast<int>(i)});
		}
		Frame();
	}
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &client : clients){
			for (size_t i = 0; i < entities.size(); ++i){
				if (!Spawned(*client.world, entities[i]) || Mirror(*client.world, entities[i]).get<Tag>().value != 6000 + static_cast<int>(i)){
					return false;
}}}
		return true; }));
}

TEST_F(EcsParallel, ClientPassesOnTheExecutorFollowChurnAndViews)
{
	// Each client's whole pass (views, spawns, despawns, updates) runs on the executor; the
	// records learn who knows them afterwards. Entities come and go and observers move, so every
	// client sees spawns, despawns and re-spawns, and the values still converge.
	ecs::ServerConfig config;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	config.executor = &pool;
	config.rankTiers = {{8, 1}, {0, 2}};
	StartServer(config);
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 60; ++i)
	{
		entities.push_back(At(100 + static_cast<float>(i % 10) * 20, 100 + static_cast<float>(i / 10) * 20, i));
	}
	for (int c = 0; c < 6; ++c)
	{
		AddClient();
	}
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	for (int frame = 1; frame <= 90; ++frame)
	{
		for (size_t c = 0; c < clients.size(); ++c)
		{
			Observe(c, 100 + static_cast<float>((frame * 3 + static_cast<int>(c) * 40) % 200), 150);
		}
		if (frame % 10 == 0)
		{
			// Replace a few entities: despawns everywhere, spawns where visible.
			for (int k = 0; k < 3; ++k)
			{
				const size_t index = static_cast<size_t>((frame / 10 * 7 + k * 13) % static_cast<int>(entities.size()));
				const auto position = entities[index].get<ecs::Spatial>().position;
				entities[index].destruct();
				entities[index] = At(position.x, position.y, 0);
			}
		}
		for (size_t i = 0; i < entities.size(); ++i)
		{
			entities[i].set(Tag{frame * 100 + static_cast<int>(i)});
		}
		Frame();
	}
	for (size_t c = 0; c < clients.size(); ++c)
	{
		Observe(c, 200, 150);
	}
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &client : clients){
			for (size_t i = 0; i < entities.size(); ++i)
			{
				const auto position = entities[i].get<ecs::Spatial>().position;
				const float dx = position.x - 200, dy = position.y - 150;
				const bool inView = dx * dx + dy * dy <= 120.0f * 120.0f;
				if (inView != Spawned(*client.world, entities[i])){
					return false;
}
				if (inView && Mirror(*client.world, entities[i]).get<Tag>().value != 9000 + static_cast<int>(i)){
					return false;
}
			}
}
		return true; }));
}

TEST_F(EcsParallel, ManyChangedValuesAreRecordedOnTheExecutor)
{
	// More changed entities than one chunk: their values are quantized on the executor's threads;
	// and more (entity, client) pairs than one job: they are offered by shards of clients.
	ecs::ServerConfig config;
	config.executor = &pool;
	StartServer(config);
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 800; ++i)
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Tag{i}));
	}
	for (int c = 0; c < 7; ++c)
	{
		AddClient();
	}
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	for (int frame = 1; frame <= 20; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			entities[i].set(Tag{frame * 1000 + static_cast<int>(i)});
		}
		Frame();
	}
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &client : clients){
			for (size_t i = 0; i < entities.size(); ++i){
				if (!Spawned(*client.world, entities[i]) || Mirror(*client.world, entities[i]).get<Tag>().value != 20000 + static_cast<int>(i)){
					return false;
}}}
		return true; }));
}

TEST_F(EcsInterest, ACameraSeesWhatTheBodyCannot)
{
	// A spectator or drone camera far from the player's avatar: what is around either replicates,
	// and rates are measured from the nearer of the two.
	flecs::entity closeBy = At(110, 100, 1);
	flecs::entity distant = At(700, 700, 2);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	ecs::InterestObserver observer{{100, 100}, 100, 120};
	ClientEntity(0).set(observer);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, closeBy); }));
	EXPECT_FALSE(Spawned(client, distant));
	observer.camera = SpatialPoint{690, 700};
	ClientEntity(0).set(observer);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, distant) && Spawned(client, closeBy); }));
	observer.camera.reset();
	ClientEntity(0).set(observer);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, distant); }));
	EXPECT_TRUE(Spawned(client, closeBy));
}
