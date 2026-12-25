/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: ecs::Token strings travel as ids, each client receiving a string once.
 */

#include "EcsFixture.h"

#include <string>
#include <vector>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace token_test
{
struct Look
{
	std::string model;
	uint32_t color = 0;
};

struct PlainLook
{
	std::string model;
	uint32_t color = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Look>().member<std::string>("model").member<uint32_t>("color").add<ecs::Replicate>().add<ecs::Token>();
		world.component<PlainLook>().member<std::string>("model").member<uint32_t>("color").add<ecs::Replicate>();
	}
};

const char *const Models[] = {"models/vehicles/sedan_red_v2.mdl", "models/vehicles/truck_blue_v1.mdl", "models/props/lamp_post_tall.mdl", "models/characters/pedestrian_17.mdl"};
} // namespace token_test

using namespace token_test;

namespace ecs_token_tests_detail
{
class EcsTokens : public EcsNet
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
} // namespace ecs_token_tests_detail

using namespace ecs_token_tests_detail;

TEST_F(EcsTokens, StringsArriveAndEachIsSentOnce)
{
	// Fifty entities share a few model paths: with Token each insertion carries a small id, the
	// path itself goes once per client; without it every insertion carries the whole path.
	std::vector<flecs::entity> tokened, plain;
	for (int i = 0; i < 50; ++i)
	{
		tokened.push_back(server.entity().add<ecs::Replicated>().set(Look{Models[i % 4], static_cast<uint32_t>(i)}));
		plain.push_back(server.entity().add<ecs::Replicated>().set(PlainLook{Models[i % 4], static_cast<uint32_t>(i)}));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, tokened.back()) && Spawned(client, plain.back()); }));
	for (int i = 0; i < 50; ++i)
	{
		EXPECT_EQ(Models[i % 4], Mirror(client, tokened[static_cast<size_t>(i)]).get<Look>().model);
		EXPECT_EQ(static_cast<uint32_t>(i), Mirror(client, tokened[static_cast<size_t>(i)]).get<Look>().color);
		EXPECT_EQ(Models[i % 4], Mirror(client, plain[static_cast<size_t>(i)]).get<PlainLook>().model);
	}
	const ecs::ComponentTraffic traffic = ClientEntity(0).get<ecs::ComponentTraffic>();
	const uint64_t tokenBits = traffic.Find(server.id<Look>())->insertionBits;
	const uint64_t plainBits = traffic.Find(server.id<PlainLook>())->insertionBits;
	EXPECT_LT(tokenBits * 10, plainBits) << tokenBits << " vs " << plainBits;
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
}

TEST_F(EcsTokens, NewStringsInChangesArriveUnderLoss)
{
	// Changes to strings the client has never seen: their definitions go reliably, before the
	// changes that use them, which wait for them like for an update.
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 20; ++i)
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Look{Models[0], 0}));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entities.back()); }));
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 30;
	lossy.reorderPerThousand = 100;
	lossy.reorderDelayMs = 40;
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	for (int frame = 1; frame <= 100; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if ((frame + static_cast<int>(i)) % 7 == 0)
			{
				entities[i].set(Look{"generated/" + std::to_string(frame) + "/" + std::to_string(i), static_cast<uint32_t>(frame)});
			}
		}
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : entities){
			if (Mirror(client, e).get<Look>().model != e.get<Look>().model){
				return false;
}}
		return true; }));
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
}

TEST_F(EcsTokens, EveryClientGetsTheDefinitions)
{
	// The server's table outlives clients: one that connects later still receives the strings.
	flecs::entity e = server.entity().add<ecs::Replicated>().set(Look{Models[1], 1});
	flecs::world &first = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(first, e); }));
	e.set(Look{Models[2], 2});
	Frames(5);
	flecs::world &second = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(second, e) && Mirror(second, e).get<Look>().model == Models[2] && Mirror(first, e).get<Look>().model == Models[2]; }));
	e.set(Look{"", 3}); // the empty string needs no definition
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(second, e).get<Look>().color == 3u; }));
	EXPECT_EQ("", Mirror(second, e).get<Look>().model);
}

TEST_F(EcsTokens, TokenIsForServerWrittenComponentsWithStrings)
{
	struct Named
	{
		std::string name;
	};

	struct Counted
	{
		int32_t count = 0;
	};

	{
		flecs::world world;
		world.import <ecs::Replication>();
		world.component<Named>().member<std::string>("name").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner}).add<ecs::Token>();
		world.set(ecs::Server{net.AddPeer(1)});
		ASSERT_TRUE(world.has<ecs::ProtocolError>());
		EXPECT_NE(std::string::npos, world.get<ecs::ProtocolError>().message.find("Token"));
	}
	{
		flecs::world world;
		world.import <ecs::Replication>();
		world.component<Counted>().member<int32_t>("count").add<ecs::Replicate>().add<ecs::Token>();
		world.set(ecs::Server{net.AddPeer(1)});
		ASSERT_TRUE(world.has<ecs::ProtocolError>());
		EXPECT_NE(std::string::npos, world.get<ecs::ProtocolError>().message.find("std::string"));
	}
}

TEST_F(EcsTokens, StringsNoLongerUsedAreReclaimed)
{
	// Entities keep switching to new strings: the ones no value uses any more are reclaimed and
	// their ids reused, while every client keeps the right strings (reused ids get their new
	// definitions first), under loss and reordering.
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 20; ++i)
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Look{"start/" + std::to_string(i), 0}));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entities.back()); }));
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 30;
	lossy.reorderPerThousand = 100;
	lossy.reorderDelayMs = 40;
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	for (int frame = 1; frame <= 600; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if ((frame + static_cast<int>(i)) % 10 == 0)
			{
				entities[i].set(Look{"frame/" + std::to_string(frame) + "/" + std::to_string(i), static_cast<uint32_t>(frame)});
			}
		}
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (auto &e : entities){
			if (Mirror(client, e).get<Look>().model != e.get<Look>().model){
				return false;
}}
		return true; }));
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
	ASSERT_TRUE(server.has<ecs::TokenStats>());
	const ecs::TokenStats stats = server.get<ecs::TokenStats>();
	EXPECT_LT(stats.live, 400u) << "about 1,200 strings were used in all";
	EXPECT_GT(stats.reused, 500u);
}
