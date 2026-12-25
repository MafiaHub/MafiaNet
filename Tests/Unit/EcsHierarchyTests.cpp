/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: hierarchies. A replicated entity's replicated parent (ChildOf, or Flecs'
 *  Parent) is its parent on the clients, and a child is visible to a client when its parent is.
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace hierarchy_test
{
struct Position
{
	float x = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>().set(ecs::Interpolate::With(&Lerp));
	}
};
} // namespace hierarchy_test

using namespace hierarchy_test;

namespace ecs_hierarchy_tests_detail
{
class EcsHierarchy : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	flecs::world &Start()
	{
		StartServer();
		flecs::world &client = AddClient();
		EXPECT_TRUE(RunUntil([&]
		                     { return AllAuthorized(); }));
		return client;
	}

	flecs::entity Replicated() { return server.entity().add<ecs::Replicated>().set(Position{}); }

	// The client's parent of \a child's mirror (0: none).
	static flecs::entity_t ParentOf(flecs::world &client, flecs::entity child)
	{
		flecs::entity mirror = Mirror(client, child);
		return mirror.is_valid() && mirror.is_alive() ? ecs_get_parent(client.c_ptr(), mirror.id()) : 0;
	}

	// Both are spawned on the client, \a child under \a parent.
	static bool Under(flecs::world &client, flecs::entity child, flecs::entity parent)
	{
		return Spawned(client, child) && Spawned(client, parent) && ParentOf(client, child) == Mirror(client, parent).id();
	}
};
} // namespace ecs_hierarchy_tests_detail

using namespace ecs_hierarchy_tests_detail;

TEST_F(EcsHierarchy, AChildIsSpawnedUnderItsParent)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car) && Spawned(client, wheel); }));
	EXPECT_TRUE(Under(client, wheel, car));
	EXPECT_EQ(0u, ParentOf(client, car));
}

TEST_F(EcsHierarchy, AChildSpawnedBeforeItsParentIsAttachedWhenItArrives)
{
	// The child has the lower network id: the client reads its spawn first.
	flecs::world &client = Start();
	flecs::entity wheel = Replicated();
	flecs::entity car = Replicated();
	wheel.child_of(car);
	Frame();
	ASSERT_LT(wheel.get<ecs::NetworkId>().value, car.get<ecs::NetworkId>().value);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car) && Spawned(client, wheel); }));
	EXPECT_TRUE(Under(client, wheel, car));
}

TEST_F(EcsHierarchy, AReparentedChildMovesToItsNewParent)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated(), truck = Replicated();
	flecs::entity driver = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, car) && Spawned(client, truck); }));
	driver.child_of(truck);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, truck); }));
	EXPECT_FALSE(Mirror(client, driver).has(flecs::ChildOf, Mirror(client, car)));
}

TEST_F(EcsHierarchy, ParentAndChildSwappedInOnePassSwapOnTheClient)
{
	// The new child has the lower network id: the client reads it going under the other before it
	// reads the other leaving it, which would make a ChildOf cycle Flecs recurses on forever.
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity driver = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, car); }));
	ASSERT_LT(car.get<ecs::NetworkId>().value, driver.get<ecs::NetworkId>().value);
	driver.remove(flecs::ChildOf, car);
	car.child_of(driver);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, car, driver); }));
	EXPECT_EQ(0u, ParentOf(client, driver));
}

TEST_F(EcsHierarchy, AChildLeftByItsParentHasNone)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity driver = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, car); }));
	driver.remove(flecs::ChildOf, car);
	ASSERT_TRUE(RunUntil([&]
	                     { return ParentOf(client, driver) == 0; }));
	EXPECT_TRUE(Spawned(client, driver));
}

TEST_F(EcsHierarchy, AParentThatIsNotReplicatedIsNotSent)
{
	flecs::world &client = Start();
	flecs::entity scene = server.entity();
	flecs::entity prop = Replicated().child_of(scene);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, prop); }));
	Frames(3);
	EXPECT_EQ(0u, ParentOf(client, prop));
}

TEST_F(EcsHierarchy, AParentReplicatedLaterGetsItsChildren)
{
	flecs::world &client = Start();
	flecs::entity car = server.entity().set(Position{});
	flecs::entity wheel = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, wheel); }));
	car.add<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car) && ParentOf(client, wheel) == Mirror(client, car).id(); }));
}

TEST_F(EcsHierarchy, AParentThatStopsBeingReplicatedLeavesItsChildrenWithNone)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, wheel, car); }));
	car.remove<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, car); }));
	Frames(3);
	EXPECT_TRUE(Spawned(client, wheel)) << "the wheel is still replicated";
	EXPECT_EQ(0u, ParentOf(client, wheel));
}

TEST_F(EcsHierarchy, AChildIsVisibleOnlyWithItsParent)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	flecs::entity bolt = Replicated().child_of(wheel);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, bolt); }));
	car.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, car); }));
	Frames(3);
	EXPECT_FALSE(Spawned(client, wheel));
	EXPECT_FALSE(Spawned(client, bolt)) << "a grandchild follows too";
	car.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, bolt); }));
	EXPECT_EQ(Mirror(client, car).id(), ParentOf(client, wheel));
	EXPECT_EQ(Mirror(client, wheel).id(), ParentOf(client, bolt));
}

TEST_F(EcsHierarchy, AChildHiddenItselfStaysHidden)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	wheel.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car); }));
	Frames(3);
	EXPECT_FALSE(Spawned(client, wheel));
}

TEST_F(EcsHierarchy, AChildMovedUnderAHiddenParentLeaves)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated(), hidden = Replicated();
	hidden.add<ecs::HiddenFrom>(ClientEntity(0));
	flecs::entity driver = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, driver); }));
	driver.child_of(hidden);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, driver); }));
	driver.child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, driver) && ParentOf(client, driver) == Mirror(client, car).id(); }));
}

TEST_F(EcsHierarchy, DeletingTheParentDespawnsTheFamily)
{
	// Interpolated entities linger until what is presented reaches their despawn: the parent's
	// deletion must not leave the client holding a child Flecs deleted under it.
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	server.system("Move").kind<ecs::SimulatePhase>().run([&](flecs::iter &)
	                                                     {
		if (car.is_alive()){
			car.set(Position{car.get<Position>().x + 1});
}
		if (wheel.is_alive()){
			wheel.set(Position{wheel.get<Position>().x + 1});
} });
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, wheel) && Mirror(client, wheel).has<ecs::Interpolated<Position>>(); }));
	const flecs::entity_t carMirror = Mirror(client, car).id(), wheelMirror = Mirror(client, wheel).id();
	car.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(carMirror) && !client.is_alive(wheelMirror); }));
	Frames(20);
	EXPECT_EQ(2u, ClientStats(client).despawns) << "each despawned once";
}

TEST_F(EcsHierarchy, AChildItsClientOwnsOutlivesItsParentLeavingView)
{
	// A client's own entity is always visible to it: when its parent leaves the view, the client
	// keeps the child (with no parent) and puts it back under the parent when that comes back.
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity driver = Replicated().child_of(car);
	driver.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, car); }));
	const flecs::entity_t driverMirror = Mirror(client, driver).id();
	car.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, car); }));
	Frames(20);
	ASSERT_TRUE(client.is_alive(driverMirror)) << "deleted with its parent";
	EXPECT_EQ(driverMirror, Mirror(client, driver).id());
	EXPECT_EQ(0u, ParentOf(client, driver));
	car.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car); }));
	EXPECT_EQ(Mirror(client, car).id(), ParentOf(client, driver));
}

TEST_F(EcsHierarchy, FlecsParentIsAParentToo)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated();
	const EcsParent parent{car.id()};
	ecs_set_id(server.c_ptr(), wheel.id(), ecs_id(EcsParent), sizeof parent, &parent);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car) && ParentOf(client, wheel) == Mirror(client, car).id(); }));
	ecs_remove(server.c_ptr(), wheel.id(), EcsParent);
	ASSERT_TRUE(RunUntil([&]
	                     { return ParentOf(client, wheel) == 0; }));
}

TEST_F(EcsHierarchy, ANewClientGetsTheHierarchy)
{
	StartServer();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	Frames(5);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, wheel) && Spawned(client, car); }));
	EXPECT_EQ(Mirror(client, car).id(), ParentOf(client, wheel));
}

TEST_F(EcsHierarchy, AChildDespawnedWhileItWaitsForItsParentIsForgotten)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity driver = Replicated().child_of(car);
	driver.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, car); }));
	car.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, car); }));
	Frames(20); // the car lingers while it is presented, then goes
	ASSERT_FALSE(ecs::detail::FindState(client)->client->orphans.empty()) << "the driver waits for the car";
	const flecs::entity_t driverMirror = Mirror(client, driver).id();
	driver.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(driverMirror); }));
	EXPECT_TRUE(ecs::detail::FindState(client)->client->orphans.empty());
}

TEST_F(EcsHierarchy, AParentReplicatedAgainGetsItsChildrenBack)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity wheel = Replicated().child_of(car);
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, wheel, car); }));
	car.remove<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, car) && ParentOf(client, wheel) == 0; }));
	car.add<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, wheel, car); }));
}

TEST_F(EcsHierarchy, AChildItsClientOwnsOutlivesAParentWithNothingToPresent)
{
	// A parent with no interpolated value is deleted as soon as it is despawned.
	flecs::world &client = Start();
	flecs::entity car = server.entity().add<ecs::Replicated>();
	flecs::entity driver = Replicated().child_of(car);
	driver.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, car); }));
	const flecs::entity_t carMirror = Mirror(client, car).id(), driverMirror = Mirror(client, driver).id();
	car.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(carMirror); }));
	ASSERT_TRUE(client.is_alive(driverMirror)) << "deleted with its parent";
	EXPECT_EQ(0u, ParentOf(client, driver));
}

namespace ecs_hierarchy_tests_detail
{
// A moving car (presented, so it lingers once despawned) with a driver the client owns.
class EcsHierarchyLinger : public EcsHierarchy
{
protected:
	flecs::entity car, driver;
	flecs::entity_t carMirror = 0, driverMirror = 0;

	flecs::world &StartDriving()
	{
		flecs::world &client = Start();
		car = Replicated();
		driver = Replicated().child_of(car);
		driver.add<ecs::OwnedBy>(ClientEntity(0));
		server.system("Move").kind<ecs::SimulatePhase>().run([this](flecs::iter &)
		                                                     { car.set(Position{car.get<Position>().x + 1}); });
		EXPECT_TRUE(RunUntil([&]
		                     { return Under(client, driver, car) && client.get<ecs::Timeline>().synced; }));
		Frames(30);
		carMirror = Mirror(client, car).id();
		driverMirror = Mirror(client, driver).id();
		car.add<ecs::HiddenFrom>(ClientEntity(0));
		EXPECT_TRUE(RunUntil([&]
		                     { return !Spawned(client, car); }));
		EXPECT_TRUE(client.is_alive(carMirror) && flecs::entity(client, carMirror).has<ecs::Despawning>()) << "not lingering";
		return client;
	}
};
} // namespace ecs_hierarchy_tests_detail

TEST_F(EcsHierarchyLinger, AParentBackWhileItLingersKeepsTheChild)
{
	flecs::world &client = StartDriving();
	car.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, car); }));
	ASSERT_FALSE(client.is_alive(carMirror)) << "the lingering one ends when it is spawned again";
	ASSERT_TRUE(client.is_alive(driverMirror)) << "deleted with the lingering parent";
	EXPECT_TRUE(Under(client, driver, car));
}

TEST_F(EcsHierarchyLinger, AParentDroppedByAClockResyncKeepsTheChild)
{
	flecs::world &client = StartDriving();
	const uint32_t resyncs = client.get<ecs::Timeline>().interpolationResyncs;
	for (int burst = 0; burst < 60; ++burst)
	{
		server.progress();
	}
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().interpolationResyncs > resyncs; }));
	ASSERT_FALSE(client.is_alive(carMirror));
	ASSERT_TRUE(client.is_alive(driverMirror)) << "deleted with the lingering parent";
	EXPECT_EQ(0u, ParentOf(client, driver));
}

TEST_F(EcsHierarchy, AChildMovedBetweenParentsItCannotSeeWaitsForTheLastOnly)
{
	flecs::world &client = Start();
	flecs::entity car = Replicated(), truck = Replicated();
	car.add<ecs::HiddenFrom>(ClientEntity(0));
	truck.add<ecs::HiddenFrom>(ClientEntity(0));
	flecs::entity driver = Replicated();
	driver.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, driver); }));
	const auto &orphans = ecs::detail::FindState(client)->client->orphans;
	for (int i = 0; i < 4; ++i)
	{
		driver.child_of(i % 2 ? truck : car);
		Frames(5);
		EXPECT_EQ(1u, orphans.size()) << "after move " << i;
	}
	// The last parent (the truck) shows up: the driver goes under it, and waits for nothing.
	truck.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, truck); }));
	EXPECT_TRUE(orphans.empty());
}

TEST_F(EcsHierarchy, AChildKeptUnderTwoLingeringAncestorsSurvivesBoth)
{
	// The car and its seat linger after they leave the view; the driver in the seat is the
	// client's own. Whichever of the two goes first, the driver must not go with it.
	flecs::world &client = Start();
	flecs::entity car = Replicated();
	flecs::entity seat = Replicated().child_of(car);
	flecs::entity driver = Replicated().child_of(seat);
	driver.add<ecs::OwnedBy>(ClientEntity(0));
	server.system("Move").kind<ecs::SimulatePhase>().run([&](flecs::iter &)
	                                                     {
		car.set(Position{car.get<Position>().x + 1});
		seat.set(Position{seat.get<Position>().x + 1}); });
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, seat) && Under(client, seat, car) && client.get<ecs::Timeline>().synced; }));
	Frames(30);
	const flecs::entity_t carMirror = Mirror(client, car).id(), seatMirror = Mirror(client, seat).id(), driverMirror = Mirror(client, driver).id();
	car.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Spawned(client, car) && !Spawned(client, seat); }));
	ASSERT_TRUE(flecs::entity(client, carMirror).has<ecs::Despawning>() && flecs::entity(client, seatMirror).has<ecs::Despawning>()) << "not lingering";
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(carMirror) && !client.is_alive(seatMirror); }));
	ASSERT_TRUE(client.is_alive(driverMirror)) << "deleted with a lingering ancestor";
	EXPECT_EQ(0u, ParentOf(client, driver));
	car.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Under(client, driver, seat) && Under(client, seat, car); }));
	EXPECT_EQ(driverMirror, Mirror(client, driver).id());
}
