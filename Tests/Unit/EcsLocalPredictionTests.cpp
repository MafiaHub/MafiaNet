/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: prediction state that is not replicated (PredictLocal). What the simulation
 *  keeps beside the replicated values (a cooldown, a counter, a random state) is recorded with the
 *  prediction and restored by a rollback, so the replay starts from the state the tick had.
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

#include <memory>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace local_prediction_test
{
struct Position
{
	float x = 0;
};

// Predicted, written by nothing but the server's Bump: a misprediction that leaves the rest alone.
struct Fuel
{
	float value = 0;
};

// Not replicated: how many ticks the entity was simulated.
struct Steps
{
	int32_t count = 0;
};

// Not replicated: added by the simulation at one step, while there is little fuel.
struct Charging
{
	int32_t since = 0;
};

// Not replicated, a singleton: how often the simulation rolled.
struct Dice
{
	uint32_t rolls = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>().add<ecs::Predict>();
		world.component<Fuel>().member<float>("value").add<ecs::Replicate>().add<ecs::Predict>();
		world.component<Steps>().add<ecs::PredictLocal>();
		world.component<Charging>().add<ecs::PredictLocal>();
		world.component<Dice>().add(flecs::Singleton).add<ecs::PredictLocal>();
	}
};

// The step at which the simulation starts charging (0: never).
struct ChargeAt
{
	int32_t step = 0;
};

// The game simulation, run by both peers.
void AddSimulation(flecs::world &world)
{
	world.component<ChargeAt>().add(flecs::Singleton);
	world.set(ChargeAt{});
	world.set(Dice{});
	world.system<Steps, Position>("Step").kind<ecs::SimulatePhase>().each([](flecs::entity e, Steps &steps, Position &p)
	                                                                      {
		++steps.count;
		p.x += 1;
		e.modified<Position>(); });
	world.system<const Steps, const Fuel>("Charge").kind<ecs::SimulatePhase>().each([](flecs::entity e, const Steps &steps, const Fuel &fuel)
	                                                                                {
		const int32_t at = e.world().get<ChargeAt>().step;
		if (at && steps.count == at && fuel.value < 50){
			e.set(Charging{steps.count});
} });
	world.system<Dice>("Roll").kind<ecs::SimulatePhase>().each([](Dice &dice)
	                                                           { ++dice.rolls; });
}
} // namespace local_prediction_test

using namespace local_prediction_test;

namespace ecs_local_prediction_tests_detail
{
class EcsLocalPrediction : public EcsNet
{
protected:
	flecs::entity avatar;
	bool bump = false; // the server alone refuels the avatar (a rollback)

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	flecs::world &Start()
	{
		StartServer();
		AddSimulation(server);
		server.system("Bump").kind<ecs::SimulatePhase>().run([this](flecs::iter &)
		                                                     {
			if (!bump){
				return;
}
			avatar.set(Fuel{avatar.get<Fuel>().value + 100});
			bump = false; });
		avatar = server.entity().add<ecs::Replicated>().set(Position{}).set(Fuel{}).set(Steps{});
		ecs::ClientConfig config;
		config.predictControlled = true;
		config.predictionTimeoutTicks = 1000; // the shots of these tests are never adopted
		flecs::world &client = AddClient(config, [](flecs::world &world)
		                                 {
			AddSimulation(world);
			world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
			                                                                  { it.entity(row).set(Steps{}); }); });
		EXPECT_TRUE(RunUntil([&]
		                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
		avatar.add<ecs::OwnedBy>(ClientEntity(0));
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirror(client, avatar).has<ecs::Predicted>() && Mirror(client, avatar).has<Steps>(); }));
		Frames(60);
		return client;
	}

	// Refuels on the server and runs until the client rolled back for it; \return the frames run.
	int RollBack(flecs::world &client)
	{
		const uint32_t before = client.get<ecs::Timeline>().rollbacks;
		bump = true;
		int frames = 0;
		while (frames < 200 && client.get<ecs::Timeline>().rollbacks == before)
		{
			Frame();
			++frames;
		}
		EXPECT_GT(client.get<ecs::Timeline>().rollbacks, before);
		return frames;
	}
};
} // namespace ecs_local_prediction_tests_detail

using namespace ecs_local_prediction_tests_detail;

TEST_F(EcsLocalPrediction, ARollbackRestoresTheLocalStateOfThePrediction)
{
	// Every tick counts a step. A replay that started from the count the client had got to would
	// count the replayed ticks twice.
	flecs::world &client = Start();
	flecs::entity mirror = Mirror(client, avatar);
	const int32_t before = mirror.get<Steps>().count;
	const int frames = RollBack(client);
	EXPECT_EQ(before + frames, mirror.get<Steps>().count);
	Frames(10);
	EXPECT_EQ(before + frames + 10, mirror.get<Steps>().count);
	// The replay recorded its ticks over the ones it replaced: one sample a tick, in order.
	const auto &kept = ecs::detail::FindState(client)->client->localHistory;
	ASSERT_TRUE(kept.count(mirror.id()));
	int checked = 0;
	for (const auto &samples : kept.at(mirror.id()).rules)
	{
		for (std::size_t i = 1; i < samples.size(); ++i, ++checked)
		{
			ASSERT_EQ(samples[i - 1].tick + 1, samples[i].tick);
		}
	}
	EXPECT_GT(checked, 10);
}

TEST_F(EcsLocalPrediction, ARollbackRemovesWhatThePredictionAddedAfterTheRestoredTick)
{
	// The client starts charging at its next step, with no fuel. The server had refuelled before:
	// the replay does not charge, and the rollback must take the component away first.
	flecs::world &client = Start();
	flecs::entity mirror = Mirror(client, avatar);
	client.set(ChargeAt{mirror.get<Steps>().count + 1});
	bump = true;
	Frame();
	ASSERT_TRUE(mirror.has<Charging>()) << "the client never charged";
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().rollbacks > before; }));
	EXPECT_FALSE(mirror.has<Charging>());
}

TEST_F(EcsLocalPrediction, ARollbackPutsBackWhatThePredictionRemovedAfterTheRestoredTick)
{
	flecs::world &client = Start();
	flecs::entity mirror = Mirror(client, avatar);
	mirror.set(Charging{7});
	Frames(40); // further back than the client simulates ahead: the rollback restores a tick after this
	// Removed by the client's game now; the rollback goes back to before that.
	bump = true;
	Frame();
	mirror.remove<Charging>();
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().rollbacks > before; }));
	ASSERT_TRUE(mirror.has<Charging>());
	EXPECT_EQ(7, mirror.get<Charging>().since);
}

TEST_F(EcsLocalPrediction, ARollbackRestoresALocalSingleton)
{
	flecs::world &client = Start();
	const uint32_t before = client.get<Dice>().rolls;
	const int frames = RollBack(client);
	EXPECT_EQ(before + static_cast<uint32_t>(frames), client.get<Dice>().rolls);
}

TEST_F(EcsLocalPrediction, ARollbackRestoresTheLocalStateOfAShotTheServerHasNotAdopted)
{
	flecs::world &client = Start();
	flecs::entity shot = client.entity().add<ecs::Replicated>().set(ecs::PreSpawned{7}).set(Position{}).set(Steps{});
	Frames(40); // spawned before the tick the rollback restores: it is restored, not spawned again
	ASSERT_TRUE(shot.is_alive());
	const int32_t before = shot.get<Steps>().count;
	const int frames = RollBack(client);
	ASSERT_TRUE(shot.is_alive());
	EXPECT_EQ(before + frames, shot.get<Steps>().count);
}

TEST_F(EcsLocalPrediction, WhatIsNotPredictedIsLeftAlone)
{
	// An entity of the client's own, not part of any prediction: a rollback does not touch it.
	flecs::world &client = Start();
	flecs::entity local = client.entity().set(Steps{}).set(Position{});
	Frames(3);
	const int32_t before = local.get<Steps>().count;
	const int frames = RollBack(client);
	EXPECT_GT(local.get<Steps>().count, before + frames) << "the replay ran over it and nothing restored it";
	EXPECT_FALSE(ecs::detail::FindState(client)->client->localHistory.count(local.id()));
}

TEST_F(EcsLocalPrediction, EntitiesThatAreGoneAreForgotten)
{
	flecs::world &client = Start();
	const auto &kept = ecs::detail::FindState(client)->client->localHistory;
	flecs::entity shot = client.entity().add<ecs::Replicated>().set(ecs::PreSpawned{7}).set(Position{}).set(Steps{});
	Frames(2);
	ASSERT_TRUE(kept.count(shot.id()));
	const std::size_t before = kept.size();
	shot.destruct();
	Frames(2);
	EXPECT_EQ(before - 1, kept.size());
}

TEST_F(EcsLocalPrediction, AServerKeepsNothing)
{
	Start();
	Frames(5);
	EXPECT_FALSE(ecs::detail::FindState(server)->client);
	EXPECT_EQ(server.get<Dice>().rolls, static_cast<uint32_t>(avatar.get<Steps>().count));
}

namespace local_prediction_test
{
struct Unshared
{
	std::unique_ptr<int> value;
};

struct Marker
{
};

template <class Setup>
bool Refused(Setup setup)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(1);
	flecs::world world;
	world.import <ecs::Replication>();
	setup(world);
	world.set(ecs::Client{peer, {}});
	return world.has<ecs::ProtocolError>();
}
} // namespace local_prediction_test

TEST(EcsLocalPredictionProtocol, AReplicatedComponentIsNotPredictLocal)
{
	EXPECT_TRUE(Refused([](flecs::world &world)
	                    { world.component<Position>().member<float>("x").add<ecs::Replicate>().add<ecs::PredictLocal>(); }));
}

TEST(EcsLocalPredictionProtocol, ATagIsNotPredictLocal)
{
	EXPECT_TRUE(Refused([](flecs::world &world)
	                    { world.component<Marker>().add<ecs::PredictLocal>(); }));
}

TEST(EcsLocalPredictionProtocol, AComponentThatCannotBeCopiedIsNotPredictLocal)
{
	EXPECT_TRUE(Refused([](flecs::world &world)
	                    { world.component<Unshared>().add<ecs::PredictLocal>(); }));
}

TEST(EcsLocalPredictionProtocol, APlainComponentIsAccepted)
{
	EXPECT_FALSE(Refused([](flecs::world &world)
	                     { world.component<Steps>().add<ecs::PredictLocal>(); }));
}

TEST_F(EcsLocalPrediction, APredictionThatIsRightDoesNotRollBack)
{
	// The avatar has two predicted components and the server sends only the one that changes
	// (Position): no value of the other (Fuel) for a tick is not a misprediction.
	flecs::world &client = Start();
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	Frames(60);
	EXPECT_EQ(before, client.get<ecs::Timeline>().rollbacks);
	EXPECT_EQ(static_cast<float>(client.get<ecs::Timeline>().simulationTick - 1), Mirror(client, avatar).get<Position>().x);
}
