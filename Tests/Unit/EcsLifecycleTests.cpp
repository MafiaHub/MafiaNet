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
