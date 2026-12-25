/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: component audiences. A component with the VisibleAmong trait goes only to the
 *  clients that share a target of the named relationship with the entity (a team's health bars),
 *  and to the entity's owner; the others see the entity without it.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace audience_test
{
struct Position
{
	float x = 0;
};

// For the team only.
struct Health
{
	int32_t points = 0;
};

// The relationship that says who is on which team: (Team, red) on soldiers and on client entities.
struct Team
{
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Team>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>();
		world.component<Health>().member<int32_t>("points").add<ecs::Replicate>().add<ecs::VisibleAmong>(world.id<Team>());
	}
};
} // namespace audience_test

using namespace audience_test;

namespace ecs_audience_tests_detail
{
class EcsAudience : public EcsNet
{
protected:
	flecs::entity red, blue;
	flecs::entity soldier; // on the red team

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	// Two clients: the first on the red team, the second on the blue one.
	void Start()
	{
		StartServer();
		red = server.entity();
		blue = server.entity();
		soldier = server.entity().add<ecs::Replicated>().set(Position{}).set(Health{100}).add<Team>(red);
		AddClient();
		AddClient();
		ASSERT_TRUE(RunUntil([&]
		                     { return AllAuthorized(); }));
		ClientEntity(0).add<Team>(red);
		ClientEntity(1).add<Team>(blue);
		ASSERT_TRUE(RunUntil([&]
		                     { return Spawned(Red(), soldier) && Spawned(Blue(), soldier) && Sees(Red(), soldier); }));
		Frames(3);
	}

	flecs::world &Red() { return *clients[0].world; }

	flecs::world &Blue() { return *clients[1].world; }

	static bool Sees(flecs::world &client, flecs::entity entity)
	{
		return Spawned(client, entity) && Mirror(client, entity).has<Health>();
	}

	static int32_t Points(flecs::world &client, flecs::entity entity) { return Mirror(client, entity).get<Health>().points; }
};
} // namespace ecs_audience_tests_detail

using namespace ecs_audience_tests_detail;

TEST_F(EcsAudience, TheTeamGetsTheComponentAndTheOthersDoNot)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	EXPECT_TRUE(Sees(Red(), soldier));
	EXPECT_EQ(100, Points(Red(), soldier));
	ASSERT_TRUE(Spawned(Blue(), soldier)) << "the entity itself is for everyone";
	EXPECT_TRUE(Mirror(Blue(), soldier).has<Position>());
	EXPECT_FALSE(Sees(Blue(), soldier));
}

TEST_F(EcsAudience, ValuesGoToTheTeamOnly)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	soldier.set(Health{60});
	ASSERT_TRUE(RunUntil([&]
	                     { return Points(Red(), soldier) == 60; }));
	Frames(5);
	EXPECT_FALSE(Sees(Blue(), soldier));
	// The other values of the entity still go to everyone.
	soldier.set(Position{5});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(Blue(), soldier).get<Position>().x == 5; }));
	EXPECT_FALSE(Sees(Blue(), soldier));
}

TEST_F(EcsAudience, AClientThatJoinsTheTeamGetsTheCurrentValueAndLosesItWhenItLeaves)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	soldier.set(Health{60});
	Frames(5);
	ClientEntity(1).add<Team>(red);
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Blue(), soldier); }));
	EXPECT_EQ(60, Points(Blue(), soldier));
	soldier.set(Health{40});
	ASSERT_TRUE(RunUntil([&]
	                     { return Points(Blue(), soldier) == 40; }));
	ClientEntity(1).remove<Team>(red);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Sees(Blue(), soldier); }));
	EXPECT_TRUE(Spawned(Blue(), soldier));
	EXPECT_TRUE(Sees(Red(), soldier));
}

TEST_F(EcsAudience, AnEntityThatChangesTeamsChangesItsAudience)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	soldier.remove<Team>(red).add<Team>(blue);
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Blue(), soldier) && !Sees(Red(), soldier); }));
	EXPECT_EQ(100, Points(Blue(), soldier));
	EXPECT_TRUE(Spawned(Red(), soldier));
}

TEST_F(EcsAudience, AnEntityOnTwoTeamsIsSeenByBoth)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	soldier.add<Team>(blue);
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Blue(), soldier); }));
	EXPECT_TRUE(Sees(Red(), soldier));
}

TEST_F(EcsAudience, AnEntityOnNoTeamIsSeenByNoOneButItsOwner)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	flecs::entity loner = server.entity().add<ecs::Replicated>().set(Position{}).set(Health{7});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(Red(), loner) && Spawned(Blue(), loner); }));
	Frames(3);
	EXPECT_FALSE(Sees(Red(), loner));
	EXPECT_FALSE(Sees(Blue(), loner));
	loner.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Blue(), loner); }));
	EXPECT_EQ(7, Points(Blue(), loner));
	EXPECT_FALSE(Sees(Red(), loner));
}

TEST_F(EcsAudience, TheOwnerKeepsItsOwnWhateverItsTeam)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	soldier.add<ecs::OwnedBy>(ClientEntity(1)); // a red soldier owned by the blue client
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Blue(), soldier); }));
	soldier.remove<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Sees(Blue(), soldier); }));
}

TEST_F(EcsAudience, ATeamThatIsDeletedTakesItsAudienceWithIt)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	red.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return !Sees(Red(), soldier); }));
	EXPECT_TRUE(Spawned(Red(), soldier));
}

TEST_F(EcsAudience, AnEntitySpawnedLaterHasItsAudienceFromTheStart)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	flecs::entity medic = server.entity().add<ecs::Replicated>().set(Position{}).set(Health{80}).add<Team>(blue);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(Red(), medic) && Sees(Blue(), medic); }));
	Frames(3);
	EXPECT_FALSE(Sees(Red(), medic));
	EXPECT_EQ(80, Points(Blue(), medic));
}

TEST_F(EcsAudience, AClientThatConnectsLaterGetsWhatItsTeamSees)
{
	ASSERT_NO_FATAL_FAILURE(Start());
	flecs::world &late = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && Spawned(late, soldier); }));
	Frames(3);
	EXPECT_FALSE(Sees(late, soldier)) << "on no team yet";
	ClientEntity(2).add<Team>(red);
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(late, soldier); }));
}

namespace ecs_audience_tests_detail
{
// A whitelist server with one client and a red soldier the client keeps while it is out of view
// (RetainOnClients): shown with VisibleTo, hidden (paused, still on the client) without.
class EcsAudienceRetained : public EcsAudience
{
protected:
	void StartRetained()
	{
		ecs::ServerConfig config;
		config.visibility = ecs::VisibilityPolicy::Whitelist;
		StartServer(config);
		red = server.entity();
		soldier = server.entity().add<ecs::Replicated>().add<ecs::RetainOnClients>().set(Health{100}).add<Team>(red);
		AddClient();
		ASSERT_TRUE(RunUntil([&]
		                     { return AllAuthorized(); }));
		Show();
		ASSERT_TRUE(RunUntil([&]
		                     { return Spawned(Red(), soldier); }));
	}

	void Show() { soldier.add<ecs::VisibleTo>(ClientEntity(0)); }

	void Hide()
	{
		soldier.remove<ecs::VisibleTo>(ClientEntity(0));
		Frames(5);
		ASSERT_TRUE(Spawned(Red(), soldier)) << "not kept by the client";
	}
};
} // namespace ecs_audience_tests_detail

TEST_F(EcsAudienceRetained, AnEntityOutOfViewGetsNoComponentForANewAudience)
{
	ASSERT_NO_FATAL_FAILURE(StartRetained());
	ASSERT_FALSE(Sees(Red(), soldier));
	ASSERT_NO_FATAL_FAILURE(Hide());
	ClientEntity(0).add<Team>(red);
	Frames(10);
	EXPECT_FALSE(Sees(Red(), soldier)) << "a component of an entity the client may not see was sent";
	Show();
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Red(), soldier); }));
	EXPECT_EQ(100, Points(Red(), soldier));
}

TEST_F(EcsAudienceRetained, AnEntityOutOfViewGetsNoComponentAddedMeanwhile)
{
	ASSERT_NO_FATAL_FAILURE(StartRetained());
	ASSERT_NO_FATAL_FAILURE(Hide());
	soldier.set(Position{9});
	Frames(10);
	EXPECT_FALSE(Mirror(Red(), soldier).has<Position>()) << "a component of an entity the client may not see was sent";
	Show();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(Red(), soldier).has<Position>(); }));
	EXPECT_EQ(9, Mirror(Red(), soldier).get<Position>().x);
}

TEST_F(EcsAudienceRetained, AnEntityOutOfViewStillLosesAComponentItsClientMayNoLongerHave)
{
	ASSERT_NO_FATAL_FAILURE(StartRetained());
	ClientEntity(0).add<Team>(red);
	ASSERT_TRUE(RunUntil([&]
	                     { return Sees(Red(), soldier); }));
	ASSERT_NO_FATAL_FAILURE(Hide());
	ClientEntity(0).remove<Team>(red);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Sees(Red(), soldier); }));
	EXPECT_TRUE(Spawned(Red(), soldier));
}

namespace audience_test
{
struct Wallet
{
	int32_t coins = 0;
};
} // namespace audience_test

TEST(EcsAudienceProtocol, AnOwnerOnlyComponentHasNoOtherAudience)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(4, 4);
	flecs::world world;
	world.import <ecs::Replication>();
	world.component<Team>();
	world.component<Wallet>().member<int32_t>("coins").set(ecs::Replicate{ecs::Audience::Owner, ecs::Writer::Server}).add<ecs::VisibleAmong>(world.id<Team>());
	world.set(ecs::Server{peer, {}});
	EXPECT_TRUE(world.has<ecs::ProtocolError>());
}
