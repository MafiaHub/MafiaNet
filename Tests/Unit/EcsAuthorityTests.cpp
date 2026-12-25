/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: authority ((OwnedBy, client) / Controlled), owner-written components replicated
 *  upstream with validation and epochs, owner-only audience, corrections, and delegated simulation.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace authority_test
{
struct Health
{
	int32_t value = 0;
};

// Written by the owning client.
struct Steer
{
	int32_t value = 0;
};

// Only the owner receives it.
struct Wallet
{
	int32_t coins = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Health>().member<int32_t>("value").add<ecs::Replicate>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
		world.component<Wallet>().member<int32_t>("coins").set(ecs::Replicate{ecs::Audience::Owner, ecs::Writer::Server});
	}
};
} // namespace authority_test

using namespace authority_test;

namespace ecs_authority_tests_detail
{
class EcsAuthority : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUpServer(flecs::world &world) override
	{
		// Steering is clamped to [-100, 100]: anything else is refused.
		world.component<Steer>().set(ecs::Validate::With<Steer>([](flecs::entity, const Steer &proposed, flecs::entity)
		                                                        { return proposed.value >= -100 && proposed.value <= 100; }));
	}

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.interest = {{0, 0}, {1000, 1000}, 50};
		config.delegationInterval = 1;
		StartServer(config);
	}

	// Two authorized clients and a car both see.
	flecs::entity Car()
	{
		return server.entity().add<ecs::Replicated>().set(Health{100}).set(Steer{0}).set(Wallet{3});
	}

	static bool Controls(flecs::world &client, flecs::entity serverEntity)
	{
		return Spawned(client, serverEntity) && Mirror(client, serverEntity).has<ecs::Controlled>();
	}
};
} // namespace ecs_authority_tests_detail

using namespace ecs_authority_tests_detail;

TEST_F(EcsAuthority, OwnerGetsControlledAndTransfersMoveIt)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car) && Spawned(b, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	EXPECT_FALSE(Controls(b, car));
	car.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(b, car) && !Controls(a, car); }));
	car.remove<ecs::OwnedBy>(flecs::Wildcard);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Controls(b, car); }));
}

TEST_F(EcsAuthority, OwnerWritesReachTheServerAndOtherClients)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car) && Spawned(b, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));

	Mirror(a, car).set(Steer{42});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 42 && Mirror(b, car).get<Steer>().value == 42; }));
	EXPECT_EQ(42, Mirror(a, car).get<Steer>().value);
	EXPECT_GT(ServerStats(0).ownerWrites, 0u);
}

TEST_F(EcsAuthority, ServerWritesToOwnerComponentsAreNotEchoedToTheOwner)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	Mirror(a, car).set(Steer{7});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 7; }));
	car.set(Steer{-5}); // not a correction: the owner keeps authority
	Frames(30);
	EXPECT_EQ(7, Mirror(a, car).get<Steer>().value);
}

TEST_F(EcsAuthority, ValidationRefusesOwnerWrites)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	Mirror(a, car).set(Steer{500});
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerStats(0).ownerWritesRefused > 0; }));
	EXPECT_EQ(0, car.get<Steer>().value);
	Mirror(a, car).set(Steer{50});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 50; }));
}

TEST_F(EcsAuthority, OnlyOwnerComponentsAreWritableUpstream)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car) && Spawned(b, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	Mirror(a, car).set(Health{1}); // server-written: never sent upstream
	Mirror(b, car).set(Steer{99}); // not the owner
	Frames(40);
	EXPECT_EQ(100, car.get<Health>().value);
	EXPECT_EQ(0, car.get<Steer>().value);
}

TEST_F(EcsAuthority, StaleOwnerCannotWriteAfterTransfer)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car) && Spawned(b, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(b, car) && !Controls(a, car); }));
	Mirror(a, car).set(Steer{-77});
	Mirror(b, car).set(Steer{33});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 33; }));
	Frames(20);
	EXPECT_EQ(33, car.get<Steer>().value);
}

TEST_F(EcsAuthority, OwnerOnlyComponentsReachOnlyTheOwner)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car) && Spawned(b, car); }));
	EXPECT_FALSE(Mirror(a, car).has<Wallet>());
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, car).has<Wallet>(); }));
	EXPECT_EQ(3, Mirror(a, car).get<Wallet>().coins);
	EXPECT_FALSE(Mirror(b, car).has<Wallet>());
	car.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(b, car).has<Wallet>() && !Mirror(a, car).has<Wallet>(); }));
}

TEST_F(EcsAuthority, OneChangeEncodesPerClientComponents)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car) && Spawned(b, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car) && Mirror(a, car).has<Wallet>(); }));

	// One pass, three components: the owner is sent Health and Wallet (Steer is its own write),
	// the other client Health and Steer (Wallet is the owner's only). Encodings are shared per
	// pass, so each must still get its own set.
	car.set(Health{50}).set(Steer{7}).set(Wallet{9});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, car).get<Health>().value == 50 && Mirror(b, car).get<Health>().value == 50; }));
	Frames(10);
	EXPECT_EQ(9, Mirror(a, car).get<Wallet>().coins);
	EXPECT_EQ(7, Mirror(b, car).get<Steer>().value);
	EXPECT_FALSE(Mirror(b, car).has<Wallet>());
	EXPECT_NE(7, Mirror(a, car).get<Steer>().value);
}

TEST_F(EcsAuthority, ReorderedOwnerWritesAreSupersededNotRefused)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	SimulatedNetwork::LinkRule reordering;
	reordering.delayMs = 20;
	reordering.jitterMs = 30;
	reordering.reorderPerThousand = 300;
	reordering.reorderDelayMs = 40;
	net.SetLinkBothWays(clients[0].peer, serverPeer, reordering);
	// Every write is valid; older updates overtaken by newer ones must not count as refusals.
	for (int i = 1; i <= 200; ++i)
	{
		Mirror(a, car).set(Steer{i % 100});
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 0; }));
	EXPECT_GT(ServerStats(0).ownerWrites, 0u);
	EXPECT_EQ(0u, ServerStats(0).ownerWritesRefused);
}

TEST_F(EcsAuthority, CorrectionOverridesTheOwner)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	Mirror(a, car).set(Steer{10});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 10; }));
	car.set(Steer{-90});
	car.add<ecs::CorrectOwner>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, car).get<Steer>().value == -90; }));
	// The owner keeps control and writes from the corrected state.
	EXPECT_TRUE(Controls(a, car));
	Mirror(a, car).set(Steer{-80});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == -80; }));
}

TEST_F(EcsAuthority, DisconnectReturnsOwnershipToTheServer)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return !car.has<ecs::OwnedBy>(flecs::Wildcard); }));
	EXPECT_TRUE(car.is_alive());
}

TEST_F(EcsAuthority, DelegationElectsTheNearestObserverAndMigrates)
{
	flecs::entity car = Car();
	car.set(ecs::Spatial{{100, 100}});
	ecs::Delegated delegated;
	delegated.policy.acquireRange = 150;
	delegated.policy.releaseRange = 200;
	car.set(delegated);
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	ClientEntity(0).set(ecs::InterestObserver{{110, 100}, 300, 350});
	ClientEntity(1).set(ecs::InterestObserver{{800, 800}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	EXPECT_EQ(ClientEntity(0), car.target<ecs::OwnedBy>());

	ClientEntity(0).set(ecs::InterestObserver{{700, 700}, 300, 350});
	ClientEntity(1).set(ecs::InterestObserver{{100, 105}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(b, car) && !Controls(a, car); }));

	ClientEntity(1).set(ecs::InterestObserver{{900, 900}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return !car.has<ecs::OwnedBy>(flecs::Wildcard); }));
}

TEST_F(EcsAuthority, AStalledSimulatorLosesItsEntities)
{
	// A client whose replication loop froze (connected, but sending nothing) keeps nothing it
	// simulates past graceMs: the entity goes to the next nearest client, and the frozen one is
	// elected again only once it is heard from.
	flecs::entity car = Car();
	car.set(ecs::Spatial{{100, 100}});
	ecs::Delegated delegated;
	delegated.policy.acquireRange = 150;
	delegated.policy.releaseRange = 200;
	delegated.policy.graceMs = 1000;
	car.set(delegated);
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	ClientEntity(0).set(ecs::InterestObserver{{105, 100}, 300, 350});
	ClientEntity(1).set(ecs::InterestObserver{{140, 100}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));

	// a freezes: the network and the others go on.
	bool movedToB = false;
	for (uint32_t ms = 0; ms < 4000 && !movedToB; ms += frameMs)
	{
		net.Step(frameMs);
		server.progress();
		b.progress();
		movedToB = car.target<ecs::OwnedBy>() == ClientEntity(1);
	}
	ASSERT_TRUE(movedToB);
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(b, car); }));

	// a runs again (and is nearer): it may win it back.
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car) && !Controls(b, car); }, 10000));
}

TEST_F(EcsAuthority, AStalledSoleSimulatorHandsTheEntityBack)
{
	flecs::entity car = Car();
	car.set(ecs::Spatial{{100, 100}});
	ecs::Delegated delegated;
	delegated.policy.graceMs = 1000;
	car.set(delegated);
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(a); }));
	ClientEntity(0).set(ecs::InterestObserver{{100, 100}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.has<ecs::OwnedBy>(flecs::Wildcard); }));
	bool back = false;
	for (uint32_t ms = 0; ms < 4000 && !back; ms += frameMs)
	{
		net.Step(frameMs);
		server.progress();
		back = !car.has<ecs::OwnedBy>(flecs::Wildcard);
	}
	EXPECT_TRUE(back) << "the server takes back what a frozen client simulated";
}

TEST_F(EcsAuthority, CapacityLimitsDelegation)
{
	flecs::entity car = Car();
	car.set(ecs::Spatial{{100, 100}});
	car.set(ecs::Delegated{});
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(a); }));
	ClientEntity(0).set(ecs::SimulationCapacity{1}).set(ecs::InterestObserver{{100, 100}, 300, 350});
	ASSERT_TRUE(RunUntil([&]
	                     { return car.has<ecs::OwnedBy>(flecs::Wildcard); }));
	flecs::entity truck = Car();
	truck.set(ecs::Spatial{{105, 100}}).set(ecs::Delegated{});
	Frames(60);
	EXPECT_FALSE(truck.has<ecs::OwnedBy>(flecs::Wildcard));
}

// A game observer reacting to a replication write (here: gaining control) may write owner
// components; only replication's own write is kept from going upstream.
TEST_F(EcsAuthority, OwnerWritesMadeInReactionToReplicationAreSent)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient({}, [](flecs::world &world)
	                            { world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                                            { it.entity(row).set(Steer{11}); }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return car.get<Steer>().value == 11; }));
}

TEST_F(EcsAuthority, CorrectOwnerIsACommand)
{
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, car); }));
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, car); }));
	car.add<ecs::CorrectOwner>();
	Frame();
	EXPECT_FALSE(car.has<ecs::CorrectOwner>());
}

TEST_F(EcsAuthority, DespawnWithOwnerGoesWithTheClient)
{
	flecs::entity avatar = Car();
	flecs::entity car = Car();
	flecs::world &a = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(a, avatar) && Spawned(a, car); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0)).add<ecs::DespawnWithOwner>();
	car.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Controls(a, avatar) && Controls(a, car); }));
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return !avatar.is_alive(); }));
	EXPECT_TRUE(car.is_alive());
	EXPECT_FALSE(car.has<ecs::OwnedBy>(flecs::Wildcard));
}
