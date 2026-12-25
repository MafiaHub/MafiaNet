/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  What the server decided each client sees: ecs::IsVisibleTo, ecs::VisibleEntities and
 *  ecs::VisibleClients answer from the last pass (spawned and not paused on that client).
 */

#include "EcsFixture.h"

#include <algorithm>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_visible_set_tests_detail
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

class VisibleSet : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void Connect(int count, ecs::ServerConfig config = {})
	{
		StartServer(config);
		for (int i = 0; i < count; ++i)
		{
			AddClient();
		}
		ASSERT_TRUE(RunUntil([&]
		                     { return AllAuthorized(); }));
		Frame();
	}

	std::vector<flecs::entity_t> Clients(flecs::entity entity)
	{
		std::vector<flecs::entity_t> out;
		ecs::VisibleClients(server, entity, out);
		std::sort(out.begin(), out.end());
		return out;
	}

	std::vector<flecs::entity_t> Entities(size_t client)
	{
		std::vector<flecs::entity_t> out;
		ecs::VisibleEntities(server, ClientEntity(client), out);
		std::sort(out.begin(), out.end());
		return out;
	}
};
} // namespace ecs_visible_set_tests_detail

using namespace ecs_visible_set_tests_detail;

TEST_F(VisibleSet, FollowsWhatThePassSent)
{
	Connect(2);
	flecs::entity a = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::entity b = server.entity().add<ecs::Replicated>().set(Health{2}).add<ecs::HiddenFrom>(ClientEntity(1));
	EXPECT_FALSE(ecs::IsVisibleTo(server, a, ClientEntity(0))); // not before the pass
	Frame();
	EXPECT_TRUE(ecs::IsVisibleTo(server, a, ClientEntity(0)));
	EXPECT_TRUE(ecs::IsVisibleTo(server, b, ClientEntity(0)));
	EXPECT_FALSE(ecs::IsVisibleTo(server, b, ClientEntity(1)));
	std::vector<flecs::entity_t> both{ClientEntity(0).id(), ClientEntity(1).id()};
	std::sort(both.begin(), both.end());
	EXPECT_EQ(both, Clients(a));
	EXPECT_EQ(std::vector<flecs::entity_t>{ClientEntity(0).id()}, Clients(b));
	std::vector<flecs::entity_t> ab{a.id(), b.id()};
	std::sort(ab.begin(), ab.end());
	EXPECT_EQ(ab, Entities(0));
	EXPECT_EQ(std::vector<flecs::entity_t>{a.id()}, Entities(1));

	a.add<ecs::HiddenFrom>(ClientEntity(0));
	Frame();
	EXPECT_FALSE(ecs::IsVisibleTo(server, a, ClientEntity(0)));
	EXPECT_EQ(std::vector<flecs::entity_t>{ClientEntity(1).id()}, Clients(a));
}

TEST_F(VisibleSet, ARetainedEntityOutOfViewIsNotVisible)
{
	ecs::ServerConfig config;
	config.visibility = ecs::VisibilityPolicy::Whitelist;
	Connect(1, config);
	flecs::entity entity = server.entity().add<ecs::Replicated>().add<ecs::RetainOnClients>().set(Health{1}).add<ecs::VisibleTo>(ClientEntity(0));
	Frame();
	ASSERT_TRUE(ecs::IsVisibleTo(server, entity, ClientEntity(0)));
	entity.remove<ecs::VisibleTo>(ClientEntity(0));
	Frame();
	EXPECT_FALSE(ecs::IsVisibleTo(server, entity, ClientEntity(0))); // paused on the client
	EXPECT_TRUE(Clients(entity).empty());
	EXPECT_TRUE(Entities(0).empty());
}

TEST_F(VisibleSet, NothingForWhatIsNotAClientOrNotReplicated)
{
	Connect(1);
	flecs::entity local = server.entity().set(Health{1});
	Frame();
	EXPECT_FALSE(ecs::IsVisibleTo(server, local, ClientEntity(0)));
	EXPECT_FALSE(ecs::IsVisibleTo(server, local, local));
	EXPECT_TRUE(Clients(local).empty());
	std::vector<flecs::entity_t> out{1, 2};
	ecs::VisibleEntities(server, local, out);
	EXPECT_TRUE(out.empty()); // cleared
}
