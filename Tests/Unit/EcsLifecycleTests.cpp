/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication's hold on the peer: removing the role releases it at once, so the peer may be
 *  destroyed before the world (run under ASan to see a use after free).
 */

#include "mafianet/ecs.h"
#include "mafianet/peer_interface.h"

#include <gtest/gtest.h>
#include <memory>

using namespace MafiaNet;

namespace ecs_lifecycle_tests_detail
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
} // namespace ecs_lifecycle_tests_detail

using namespace ecs_lifecycle_tests_detail;

TEST(EcsLifecycle, ServerRemovalReleasesThePeerBeforeTheWorldGoes)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	auto world = std::make_unique<flecs::world>();
	world->import <Protocol>();
	ecs::ServerConfig config;
	config.sharedPeer = true; // replication attaches a plugin to the peer
	world->set(ecs::Server{peer, config});
	world->progress();
	ASSERT_FALSE(world->has<ecs::ProtocolError>());
	world->remove<ecs::Server>();
	RakPeerInterface::DestroyInstance(peer);
	world->progress();
	world.reset();
}

TEST(EcsLifecycle, ClientRemovalReleasesThePeerBeforeTheWorldGoes)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	auto world = std::make_unique<flecs::world>();
	world->import <Protocol>();
	ecs::ClientConfig config;
	config.sharedPeer = true;
	world->set(ecs::Client{peer, config});
	world->progress();
	ASSERT_FALSE(world->has<ecs::ProtocolError>());
	world->remove<ecs::Client>();
	RakPeerInterface::DestroyInstance(peer);
	world.reset();
}

TEST(EcsLifecycle, RemovingTheRoleStopsReplicationAtOnce)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	flecs::world world;
	world.import <Protocol>();
	world.set(ecs::Server{peer});
	world.progress();
	flecs::entity entity = world.entity().add<ecs::Replicated>().set(Health{1});
	world.progress();
	ASSERT_TRUE(entity.has<ecs::NetworkId>());
	world.remove<ecs::Server>();
	EXPECT_FALSE(entity.has<ecs::NetworkId>()); // stopped by the removal, not by the next frame
	RakPeerInterface::DestroyInstance(peer);
}

TEST(EcsLifecycle, EntitiesReplicatedBeforeTheServerStartsAreTracked)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	flecs::world world;
	world.import <Protocol>();
	flecs::entity entity = world.entity().add<ecs::Replicated>().set(Health{1});
	world.set(ecs::Server{peer});
	EXPECT_NE(0u, ecs::GetNetworkId(world, entity).value);
	world.progress();
	EXPECT_TRUE(entity.has<ecs::NetworkId>());
	world.remove<ecs::Server>();
	RakPeerInterface::DestroyInstance(peer);
}

static int32_t CountObservers(flecs::world &world)
{
	return world.query_builder().with(flecs::Observer).build().count();
}

TEST(EcsLifecycle, StoppingTheServerDeletesItsObservers)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	flecs::world world;
	world.import <Protocol>();
	const int32_t before = CountObservers(world);
	world.set(ecs::Server{peer});
	ASSERT_GT(CountObservers(world), before);
	world.remove<ecs::Server>();
	EXPECT_EQ(before, CountObservers(world));
	RakPeerInterface::DestroyInstance(peer);
}

TEST(EcsLifecycle, StoppingTheClientDeletesItsObservers)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	flecs::world world;
	world.import <Protocol>();
	const int32_t before = CountObservers(world);
	world.set(ecs::Client{peer});
	ASSERT_GT(CountObservers(world), before);
	world.remove<ecs::Client>();
	EXPECT_EQ(before, CountObservers(world));
	RakPeerInterface::DestroyInstance(peer);
}

// As tracked as an enabled one: the start takes every entity that has Replicated.
TEST(EcsLifecycle, ADisabledEntityReplicatedBeforeTheServerStartsIsTracked)
{
	RakPeerInterface *peer = RakPeerInterface::GetInstance();
	flecs::world world;
	world.import <Protocol>();
	flecs::entity entity = world.entity().add<ecs::Replicated>().set(Health{1});
	entity.disable();
	world.set(ecs::Server{peer});
	EXPECT_NE(0u, ecs::GetNetworkId(world, entity).value);
	world.remove<ecs::Server>();
	RakPeerInterface::DestroyInstance(peer);
}
