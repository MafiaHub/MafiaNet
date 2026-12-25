/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  An owner's update that carries several values of one entity, with a game that deletes or disowns
 *  the entity in reaction to one of them: the values after it are not applied.
 */

#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_owner_write_deletion_tests_detail
{
struct Steer
{
	int32_t value = 0;
};

struct Brake
{
	int32_t value = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
		world.component<Brake>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
	}
};

class EcsOwnerWriteDeletion : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	// A car the first client owns, with both values replicated to it.
	flecs::entity OwnedCar(flecs::world &client)
	{
		flecs::entity car = server.entity().add<ecs::Replicated>().set(Steer{0}).set(Brake{0});
		EXPECT_TRUE(RunUntil([&]
		                     { return Spawned(client, car); }));
		car.add<ecs::OwnedBy>(ClientEntity(0));
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirror(client, car).has<ecs::Controlled>(); }));
		return car;
	}
};
} // namespace ecs_owner_write_deletion_tests_detail

using namespace ecs_owner_write_deletion_tests_detail;

// Whichever of the two values is applied first deletes the car; the other one is for a dead entity.
TEST_F(EcsOwnerWriteDeletion, ValuesAfterTheOneThatDeletedTheEntityAreNotApplied)
{
	StartServer();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
	flecs::entity car = OwnedCar(client);
	server.observer<const Steer>().event(flecs::OnSet).each([](flecs::entity e, const Steer &steer)
	                                                        {
		if (steer.value != 0){
			e.destruct();
} });
	server.observer<const Brake>().event(flecs::OnSet).each([](flecs::entity e, const Brake &brake)
	                                                        {
		if (brake.value != 0){
			e.destruct();
} });

	Mirror(client, car).set(Steer{5}).set(Brake{7});
	Frames(30);

	EXPECT_FALSE(car.is_alive());
	EXPECT_TRUE(server.has<ecs::Server>());
}

// The same when the game takes the entity from its owner: the owner's remaining values are refused.
TEST_F(EcsOwnerWriteDeletion, ValuesAfterTheOneThatDisownedTheEntityAreRefused)
{
	StartServer();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.has<ecs::SnapshotApplied>(); }));
	flecs::entity car = OwnedCar(client);
	server.observer<const Steer>().event(flecs::OnSet).each([](flecs::entity e, const Steer &steer)
	                                                        {
		if (steer.value != 0){
			e.remove<ecs::OwnedBy>(flecs::Wildcard);
} });
	server.observer<const Brake>().event(flecs::OnSet).each([](flecs::entity e, const Brake &brake)
	                                                        {
		if (brake.value != 0){
			e.remove<ecs::OwnedBy>(flecs::Wildcard);
} });

	Mirror(client, car).set(Steer{5}).set(Brake{7});
	Frames(30);

	ASSERT_TRUE(car.is_alive());
	// One of the two was applied and disowned the car; the other was not.
	EXPECT_NE(car.get<Steer>().value != 0, car.get<Brake>().value != 0);
}
