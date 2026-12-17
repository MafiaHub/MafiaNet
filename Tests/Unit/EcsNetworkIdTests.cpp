/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  The network id as the id both peers share: ecs::GetNetworkId and ecs::FindByNetworkId answer the
 *  same on the server (its replicated entity) and on a client (its mirror).
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_network_id_tests_detail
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

class NetworkIds : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }
};
}
using namespace ecs_network_id_tests_detail;

TEST_F(NetworkIds, TheServerKnowsAnEntitysIdFromTheMomentItIsReplicated)
{
	StartServer();
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	const ecs::NetworkId id = ecs::GetNetworkId(server, entity);
	ASSERT_NE(0u, id.value); // before the pass that sets the NetworkId component
	EXPECT_EQ(entity.id(), ecs::FindByNetworkId(server, id));
	Frame();
	EXPECT_EQ(id.value, entity.get<ecs::NetworkId>().value);
	entity.remove<ecs::Replicated>();
	EXPECT_EQ(0u, ecs::GetNetworkId(server, entity).value);
	EXPECT_EQ(0u, ecs::FindByNetworkId(server, id));
}

TEST_F(NetworkIds, AClientAnswersWithItsMirror)
{
	StartServer();
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	const ecs::NetworkId id = ecs::GetNetworkId(server, entity);
	const flecs::entity mirror = Mirror(client, entity);
	EXPECT_EQ(id.value, ecs::GetNetworkId(client, mirror).value);
	EXPECT_EQ(mirror.id(), ecs::FindByNetworkId(client, id));
	EXPECT_EQ(0u, ecs::GetNetworkId(client, client.entity()).value); // a local entity has none
}

TEST_F(NetworkIds, NothingOutsideARunningRole)
{
	flecs::world world;
	world.import <Protocol>();
	flecs::entity entity = world.entity().add<ecs::Replicated>();
	EXPECT_EQ(0u, ecs::GetNetworkId(world, entity).value);
	EXPECT_EQ(0u, ecs::FindByNetworkId(world, ecs::NetworkId{1}));
}
