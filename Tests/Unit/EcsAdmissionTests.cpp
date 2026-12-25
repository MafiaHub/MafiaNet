/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ServerConfig::requireAdmission: nothing replicates to an authorized client until the game adds
 *  ecs::Admitted to its entity, and everything despawns on it when the tag goes.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_admission_tests_detail
{
struct Health
{
	float value = 0;
};

struct Announce
{
	uint32_t code = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Health>().member<float>("value").add<ecs::Replicate>();
		world.component<Announce>().member<uint32_t>("code").set(ecs::Message{ecs::Direction::ServerToClient});
	}
};

class Admission : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void Connect(ecs::ServerConfig config)
	{
		StartServer(config);
		AddClient();
		ASSERT_TRUE(RunUntil([&]
		                     { return AllAuthorized() && ClientEntity(0).is_valid(); }));
	}
};
} // namespace ecs_admission_tests_detail

using namespace ecs_admission_tests_detail;

TEST_F(Admission, AdmissionRechecksExistingSpatialHierarchies)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	Connect(config);
	auto viewer = ClientEntity(0);
	viewer.set(ecs::InterestObserver{{100, 100}, 100, 120});
	auto root = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::Spatial{{100, 100}});
	auto child = server.entity().add<ecs::Replicated>().set(Health{2}).child_of(root);
	auto leaf = server.entity().add<ecs::Replicated>().set(Health{3}).child_of(child);
	auto &client = *clients[0].world;
	Frames(5);
	ASSERT_FALSE(Spawned(client, leaf));
	viewer.add<ecs::Admitted>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, root) && Spawned(client, child) && Spawned(client, leaf); }));
	viewer.remove<ecs::Admitted>();
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, root) && !Spawned(client, child) && !Spawned(client, leaf); }));
	root.set(ecs::Spatial{{900, 900}});
	viewer.add<ecs::Admitted>();
	Frames(10);
	EXPECT_FALSE(Spawned(client, leaf));
	root.set(ecs::Spatial{{100, 100}});
	EXPECT_TRUE(RunUntil([&]
	                     { return Spawned(client, leaf); }));
}

TEST_F(Admission, NothingReachesAClientBeforeItIsAdmitted)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	Connect(config);
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::entity owned = server.entity().add<ecs::Replicated>().set(Health{2}).add<ecs::OwnedBy>(ClientEntity(0));
	flecs::entity hinted = server.entity().add<ecs::Replicated>().set(Health{3}).add<ecs::VisibleTo>(ClientEntity(0));
	Frames(30);
	flecs::world &client = *clients[0].world;
	EXPECT_FALSE(Spawned(client, entity));
	EXPECT_FALSE(Spawned(client, owned));
	EXPECT_FALSE(Spawned(client, hinted));
	EXPECT_EQ(0u, ServerStats(0).spawns);

	ClientEntity(0).add<ecs::Admitted>();
	EXPECT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity) && Spawned(client, owned) && Spawned(client, hinted); }));
}

TEST_F(Admission, RemovingAdmittedDespawnsEverything)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	Connect(config);
	ClientEntity(0).add<ecs::Admitted>();
	flecs::entity entity = server.entity().add<ecs::Replicated>().add<ecs::RetainOnClients>().set(Health{1});
	flecs::world &client = *clients[0].world;
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	const flecs::entity_t mirror = ecs::FindRemote(client, entity);
	ClientEntity(0).remove<ecs::Admitted>();
	EXPECT_TRUE(RunUntil([&]
	                     { return !client.is_alive(mirror); }));
}

TEST_F(Admission, BroadcastsSkipClientsNotAdmitted)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	Connect(config);
	std::vector<uint32_t> received;
	clients[0].world->observer<const ecs::Client>().event<Announce>().each([&](flecs::iter &it, size_t, const ecs::Client &)
	                                                                       { received.push_back(it.param<Announce>()->code); });
	ASSERT_TRUE(ecs::SendToClients(server, Announce{1}));
	ASSERT_TRUE(ecs::SendToClients(server, Announce{2}, ecs::ToClients::Only(ClientEntity(0))));
	Frames(20);
	EXPECT_EQ(std::vector<uint32_t>{2}, received); // a direct message reaches it: the game's login flow
	ClientEntity(0).add<ecs::Admitted>();
	ASSERT_TRUE(ecs::SendToClients(server, Announce{3}));
	Frames(20);
	EXPECT_EQ((std::vector<uint32_t>{2, 3}), received);
}

TEST_F(Admission, DelegationPassesOverClientsNotAdmitted)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	config.delegationInterval = 1;
	Connect(config);
	flecs::entity car = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::Spatial{{100, 100}});
	ecs::Delegated delegated;
	delegated.policy.acquireRange = 150;
	delegated.policy.releaseRange = 200;
	car.set(delegated);
	ClientEntity(0).set(ecs::InterestObserver{{110, 100}, 300, 350});
	Frames(30);
	EXPECT_FALSE(car.has<ecs::OwnedBy>(flecs::Wildcard));
	ClientEntity(0).add<ecs::Admitted>();
	EXPECT_TRUE(RunUntil([&]
	                     { return car.has<ecs::OwnedBy>(ClientEntity(0)); }));
}

TEST_F(Admission, DelegationTakesAnEntityFromAnOwnerNoLongerAdmitted)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	config.delegationInterval = 1;
	Connect(config);
	ClientEntity(0).add<ecs::Admitted>();
	flecs::entity car = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::Spatial{{100, 100}});
	ecs::Delegated delegated;
	delegated.policy.acquireRange = 150;
	delegated.policy.releaseRange = 200;
	car.set(delegated);
	ClientEntity(0).set(ecs::InterestObserver{{110, 100}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.has<ecs::OwnedBy>(ClientEntity(0)); }));
	ClientEntity(0).remove<ecs::Admitted>();
	EXPECT_TRUE(RunUntil([&]
	                     { return !car.has<ecs::OwnedBy>(flecs::Wildcard); }));
}

TEST_F(Admission, TurningItOffWhileRunningReplicatesToEveryone)
{
	ecs::ServerConfig config;
	config.requireAdmission = true;
	Connect(config);
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	Frames(20);
	ASSERT_FALSE(Spawned(*clients[0].world, entity));
	config.requireAdmission = false;
	server.set(ecs::Server{serverPeer, config});
	EXPECT_TRUE(RunUntil([&]
	                     { return Spawned(*clients[0].world, entity); }));
}

TEST_F(Admission, OffByDefault)
{
	Connect({});
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	EXPECT_TRUE(RunUntil([&]
	                     { return Spawned(*clients[0].world, entity); }));
}
