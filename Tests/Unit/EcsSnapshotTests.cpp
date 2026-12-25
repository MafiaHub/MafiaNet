/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ecs::SnapshotApplied: the client singleton added once the entities the server saw visible to it
 *  when replication started have all been spawned, whatever the spawn budget.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_snapshot_tests_detail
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

class Snapshot : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	static int32_t RemoteCount(flecs::world &world) { return world.count<ecs::Remote>(); }
};
} // namespace ecs_snapshot_tests_detail

using namespace ecs_snapshot_tests_detail;

TEST_F(Snapshot, AddedOnceEveryInitialSpawnIsApplied)
{
	ecs::ServerConfig config;
	config.spawnsPerPass = 3; // the snapshot takes several passes
	StartServer(config);
	for (int i = 0; i < 20; ++i)
	{
		server.entity().add<ecs::Replicated>().set(Health{static_cast<float>(i)});
	}
	Frame();
	flecs::world &client = AddClient();
	int added = 0;
	int32_t remotesWhenAdded = -1;
	client.observer().with<ecs::SnapshotApplied>().event(flecs::OnAdd).each([&](flecs::iter &it, size_t)
	                                                                        {
		++added;
		remotesWhenAdded = it.world().count<ecs::Remote>(); });
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
	EXPECT_EQ(1, added);
	EXPECT_EQ(20, remotesWhenAdded);
	server.entity().add<ecs::Replicated>().set(Health{99});
	Frames(30);
	EXPECT_EQ(21, RemoteCount(client));
	EXPECT_EQ(1, added);
}

TEST_F(Snapshot, LaterSpawnsDoNotHoldItBack)
{
	ecs::ServerConfig config;
	config.spawnsPerPass = 1;
	StartServer(config);
	for (int i = 0; i < 5; ++i)
	{
		server.entity().add<ecs::Replicated>().set(Health{static_cast<float>(i)});
	}
	Frame();
	flecs::world &client = AddClient();
	// A new entity every frame keeps the spawn queue from ever emptying.
	EXPECT_TRUE(RunUntil([&]
	                     {
		server.entity().add<ecs::Replicated>().set(Health{-1});
		return client.has<ecs::SnapshotApplied>(); }));
	EXPECT_GE(RemoteCount(client), 5);
}

TEST_F(Snapshot, AnInitialEntityHiddenBeforeItsSpawnIsNotWaitedFor)
{
	ecs::ServerConfig config;
	config.spawnsPerPass = 1;
	StartServer(config);
	std::vector<flecs::entity> initial;
	for (int i = 0; i < 5; ++i)
	{
		initial.push_back(server.entity().add<ecs::Replicated>().set(Health{static_cast<float>(i)}));
	}
	Frame();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return ClientEntity(0).is_valid() && RemoteCount(client) >= 1; }));
	for (flecs::entity entity : initial)
	{
		if (!Spawned(client, entity))
		{
			entity.add<ecs::HiddenFrom>(ClientEntity(0));
		}
	}
	EXPECT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
}

TEST_F(Snapshot, AnEmptyWorldIsASnapshotToo)
{
	StartServer();
	flecs::world &client = AddClient();
	EXPECT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
}

TEST_F(Snapshot, WaitsForAdmission)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	StartServer(config);
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && ClientEntity(0).is_valid(); }));
	Frames(20);
	EXPECT_FALSE(client.has<ecs::SnapshotApplied>());
	ClientEntity(0).add<ecs::Admitted>();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
	EXPECT_TRUE(Spawned(client, entity));
}

TEST_F(Snapshot, GoesWithTheSession)
{
	StartServer();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
	client.remove<ecs::Client>();
	EXPECT_FALSE(client.has<ecs::SnapshotApplied>());
}

TEST_F(Snapshot, AnObserverOfItsRemovalMayStopTheClientOnDisconnect)
{
	StartServer();
	server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>() && RemoteCount(client) == 1; }));
	client.observer().with<ecs::SnapshotApplied>().event(flecs::OnRemove).each([](flecs::iter &it, size_t)
	                                                                           { it.world().remove<ecs::Client>(); });
	serverPeer->CloseConnection(clients[0].peer->GetMyGUID(), true);
	Frames(30);
	EXPECT_FALSE(client.has<ecs::Client>());
	EXPECT_FALSE(client.has<ecs::SnapshotApplied>());
	EXPECT_EQ(0, RemoteCount(client));
}

TEST_F(Snapshot, AnObserverOfARemoteDeletionMayStopTheClientOnDisconnect)
{
	StartServer();
	server.entity().add<ecs::Replicated>().set(Health{1});
	server.entity().add<ecs::Replicated>().set(Health{2});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>() && RemoteCount(client) == 2; }));
	client.observer<const Health>().event(flecs::OnRemove).each([](flecs::entity e, const Health &)
	                                                            { e.world().remove<ecs::Client>(); });
	serverPeer->CloseConnection(clients[0].peer->GetMyGUID(), true);
	Frames(30);
	EXPECT_FALSE(client.has<ecs::Client>());
	EXPECT_EQ(0, RemoteCount(client));
}
