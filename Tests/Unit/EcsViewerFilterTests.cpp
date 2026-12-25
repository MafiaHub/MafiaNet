/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ecs::ViewerFilter: a rule on an entity naming which connections may see it (only these, all
 *  but these), evaluated by replication for every client, those that connect later included.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_viewer_filter_tests_detail
{
struct Health
{
	float value = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Health>().member<float>("value").add<ecs::Replicate>();
	}
};

class ViewerFilters : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void Connect(int count)
	{
		StartServer();
		for (int i = 0; i < count; ++i)
		{
			AddClient();
		}
		ASSERT_TRUE(RunUntil([&]
		                     { return AllAuthorized(); }));
	}

	PeerGuid Guid(size_t client) { return ToPeerGuid(clients[client].peer->GetMyGUID()); }

	flecs::world &World(size_t client) { return *clients[client].world; }
};
} // namespace ecs_viewer_filter_tests_detail

using namespace ecs_viewer_filter_tests_detail;

TEST_F(ViewerFilters, AdmitsOnlyTheClientsItNames)
{
	Connect(2);
	flecs::entity only = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::ViewerFilter::Only({Guid(0)}));
	flecs::entity except = server.entity().add<ecs::Replicated>().set(Health{2}).set(ecs::ViewerFilter::AllExcept({Guid(0)}));
	flecs::entity open = server.entity().add<ecs::Replicated>().set(Health{3});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(0), only) && Spawned(World(1), except) && Spawned(World(0), open) && Spawned(World(1), open); }));
	Frames(10);
	EXPECT_FALSE(Spawned(World(1), only));
	EXPECT_FALSE(Spawned(World(0), except));
}

TEST_F(ViewerFilters, FollowsChangesAndRemoval)
{
	Connect(2);
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::ViewerFilter::Only({Guid(0)}));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(0), entity); }));
	const flecs::entity_t mirror = ecs::FindRemote(World(0), entity);
	entity.set(ecs::ViewerFilter::Only({Guid(1)}));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(1), entity) && !World(0).is_alive(mirror); }));
	entity.remove<ecs::ViewerFilter>();
	EXPECT_TRUE(RunUntil([&]
	                     { return Spawned(World(0), entity) && Spawned(World(1), entity); }));
}

TEST_F(ViewerFilters, AppliesToClientsThatConnectLater)
{
	Connect(1);
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::ViewerFilter::Only({Guid(0)}));
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && Spawned(World(0), entity); }));
	Frames(20);
	EXPECT_FALSE(Spawned(World(1), entity));
}

TEST_F(ViewerFilters, TheOwnerSeesAndChildrenFollow)
{
	Connect(2);
	flecs::entity parent = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::ViewerFilter::AllExcept({Guid(0), Guid(1)}));
	flecs::entity child = server.entity().add<ecs::Replicated>().set(Health{2}).child_of(parent);
	parent.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(1), parent) && Spawned(World(1), child); }));
	Frames(10);
	EXPECT_FALSE(Spawned(World(0), parent));
	EXPECT_FALSE(Spawned(World(0), child));
}

TEST_F(ViewerFilters, DespawnsARetainedEntity)
{
	Connect(1);
	flecs::entity entity = server.entity().add<ecs::Replicated>().add<ecs::RetainOnClients>().set(Health{1});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(0), entity); }));
	const flecs::entity_t mirror = ecs::FindRemote(World(0), entity);
	entity.set(ecs::ViewerFilter::AllExcept({Guid(0)}));
	EXPECT_TRUE(RunUntil([&]
	                     { return !World(0).is_alive(mirror); }));
}

TEST_F(ViewerFilters, DespawnsARetainedChildOfAnEntityItHides)
{
	Connect(1);
	flecs::entity parent = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::entity child = server.entity().add<ecs::Replicated>().add<ecs::RetainOnClients>().set(Health{2}).child_of(parent);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(0), parent) && Spawned(World(0), child); }));
	const flecs::entity_t mirror = ecs::FindRemote(World(0), child);
	parent.set(ecs::ViewerFilter::AllExcept({Guid(0)}));
	EXPECT_TRUE(RunUntil([&]
	                     { return !World(0).is_alive(mirror); }));
}

TEST_F(ViewerFilters, DespawnsARetainedChildOfAnEntityHiddenFromTheClient)
{
	Connect(1);
	flecs::entity parent = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::entity child = server.entity().add<ecs::Replicated>().add<ecs::RetainOnClients>().set(Health{2}).child_of(parent);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(World(0), parent) && Spawned(World(0), child); }));
	const flecs::entity_t mirror = ecs::FindRemote(World(0), child);
	parent.add<ecs::HiddenFrom>(ClientEntity(0));
	EXPECT_TRUE(RunUntil([&]
	                     { return !World(0).is_alive(mirror); }));
}

TEST(ViewerFilter, Admits)
{
	const PeerGuid a{1}, b{2};
	EXPECT_TRUE(ecs::ViewerFilter{}.Admits(a));
	EXPECT_TRUE(ecs::ViewerFilter::Only({a}).Admits(a));
	EXPECT_FALSE(ecs::ViewerFilter::Only({a}).Admits(b));
	EXPECT_FALSE(ecs::ViewerFilter::Only({}).Admits(a));
	EXPECT_FALSE(ecs::ViewerFilter::AllExcept({a}).Admits(a));
	EXPECT_TRUE(ecs::ViewerFilter::AllExcept({a}).Admits(b));
}
