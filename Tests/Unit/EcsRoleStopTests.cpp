/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication stopped by a game observer that runs while replication applies what it
 *  received: the role's state outlives the call that triggered the observer (run under ASan).
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_role_stop_tests_detail
{
struct Health
{
	int32_t value = 0;
};

struct Steer
{
	int32_t value = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Health>().member<int32_t>("value").add<ecs::Replicate>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
	}
};

class EcsRoleStop : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }
};
} // namespace ecs_role_stop_tests_detail

using namespace ecs_role_stop_tests_detail;

TEST_F(EcsRoleStop, AClientStoppedWhileAValueIsAppliedOutlivesThePacket)
{
	StartServer();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
	client.observer<const Health>().event(flecs::OnSet).each([](flecs::entity e, const Health &)
	                                                         { e.world().remove<ecs::Client>(); });
	server.entity().add<ecs::Replicated>().set(Health{1});
	server.entity().add<ecs::Replicated>().set(Health{2});
	Frames(30);
	EXPECT_FALSE(client.has<ecs::Client>());
	EXPECT_EQ(0, client.count<ecs::Remote>());
}

TEST_F(EcsRoleStop, AServerStoppedWhileAnOwnerWriteIsAppliedOutlivesThePacket)
{
	StartServer();
	flecs::entity car = server.entity().add<ecs::Replicated>().set(Health{1}).set(Steer{0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, car).has<ecs::Controlled>(); }));
	server.observer<const Steer>().event(flecs::OnSet).each([](flecs::entity e, const Steer &steer)
	                                                        {
		if (steer.value != 0){
			e.world().remove<ecs::Server>();
} });
	Mirror(client, car).set(Steer{5});
	Frames(30);
	EXPECT_FALSE(server.has<ecs::Server>());
	EXPECT_FALSE(car.has<ecs::NetworkId>());
}
