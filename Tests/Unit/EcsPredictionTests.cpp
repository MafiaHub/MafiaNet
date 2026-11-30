/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication, lightyear's half: the client timeline, tick-stamped inputs, interpolation of
 *  remote entities, and prediction with rollback.
 */

#include "EcsFixture.h"

#include <cmath>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace
{
struct Position
{
	float x = 0, y = 0;
};

struct Move
{
	int32_t dx = 0;
	uint32_t stamp = 0; // the tick the client meant it for
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

class EcsTime : public EcsNet
{
protected:
	void Register(flecs::world &world) override
	{
		ASSERT_TRUE(ecs::Replicate<Position>(world, "Position"));
		ASSERT_TRUE(ecs::AddInput<Move>(world, "Move"));
		ASSERT_TRUE(ecs::Interpolate<Position>(world, &Lerp));
		ASSERT_TRUE(ecs::Predict<Position>(world));
	}

	void SetUp() override { StartServer(); }
};

// The game simulation, shared by server and client: an avatar moves by its owner's input.
void Simulate(flecs::entity avatar, const Move &move)
{
	Position p = avatar.get<Position>();
	p.x += static_cast<float>(move.dx);
	avatar.set(p);
}
}

TEST_F(EcsTime, TimelineSyncsToTheServerTick)
{
	server.entity().add<ecs::Replicated>().set(Position{});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced; }));
	Frames(100);
	const auto &timeline = client.get<ecs::Timeline>();
	EXPECT_NEAR(10.0, timeline.tickMs, 1.0);
	const double serverTick = server.get<ecs::ReplicationTick>().value;
	// Received ticks lag the server by about the one-way latency (a few milliseconds here).
	EXPECT_NEAR(serverTick, timeline.serverTick, 3.0);
	EXPECT_LT(timeline.interpolationTick, timeline.serverTick);
	EXPECT_GT(timeline.simulationTick, static_cast<uint32_t>(timeline.serverTick));
	// Simulation ticks advance one per frame.
	const uint32_t before = timeline.simulationTick;
	Frame();
	EXPECT_EQ(before + 1, client.get<ecs::Timeline>().simulationTick);
}

TEST_F(EcsTime, HeartbeatKeepsAnIdleTimelineSynced)
{
	flecs::world &client = AddClient(); // nothing replicated at all
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced; }));
	EXPECT_NEAR(10.0, client.get<ecs::Timeline>().tickMs, 1.0);
}

TEST_F(EcsTime, InputsArriveForTheTickTheyWereStampedWith)
{
	flecs::world &client = AddClient();
	client.system("Steer").kind(flecs::OnUpdate).run([](flecs::iter &it)
	                                                 {
		flecs::world world = it.world();
		ecs::SetInput(world, Move{1, world.get<ecs::Timeline>().simulationTick}); });
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced; }));
	Frames(20);
	int fresh = 0, matching = 0;
	for (int i = 0; i < 100; ++i)
	{
		Frame();
		const auto *action = ClientEntity(0).try_get<ecs::ActionState<Move>>();
		ASSERT_NE(nullptr, action);
		EXPECT_EQ(server.get<ecs::ReplicationTick>().value, action->tick);
		if (action->fresh)
		{
			++fresh;
			matching += action->value.stamp == action->tick ? 1 : 0;
		}
	}
	EXPECT_GE(fresh, 98);
	EXPECT_EQ(fresh, matching);
}

TEST_F(EcsTime, RedundancyCoversLostInputs)
{
	flecs::world &client = AddClient();
	client.system("Steer").kind(flecs::OnUpdate).run([](flecs::iter &it)
	                                                 {
		flecs::world world = it.world();
		ecs::SetInput(world, Move{1, world.get<ecs::Timeline>().simulationTick}); });
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced; }));
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 25;
	lossy.delayMs = 15;
	lossy.jitterMs = 10;
	net.SetLinkBothWays(serverPeer, clients[0].peer, lossy);
	for (int i = 0; i < 60; ++i)
	{
		Frame();
		if (getenv("ECS_DEBUG"))
		{
			const auto &t = client.get<ecs::Timeline>();
			const auto *a = ClientEntity(0).try_get<ecs::ActionState<Move>>();
			printf("srv=%u sim=%u est=%.2f tickMs=%.2f ping=%d action=%u fresh=%d stamp=%u\n", server.get<ecs::ReplicationTick>().value, t.simulationTick, t.serverTick, t.tickMs, clients[0].peer->GetAveragePing(serverPeer->GetMyGUID()), a ? a->tick : 0, a ? a->fresh : 0, a ? a->value.stamp : 0);
		}
	}
	const auto before = ecs::GetStats(server, ClientEntity(0));
	Frames(200);
	const auto after = ecs::GetStats(server, ClientEntity(0));
	const uint64_t received = after.inputs - before.inputs, missed = after.inputsMissed - before.inputsMissed;
	EXPECT_GT(received, 0u);
	EXPECT_LE(missed * 20, received + missed); // at most 5% repeated despite 25% loss
}

TEST_F(EcsTime, RemoteEntitiesAreInterpolatedBehindTheServer)
{
	flecs::entity mover = server.entity().add<ecs::Replicated>().set(Position{});
	server.system("Move").kind(flecs::OnUpdate).run([mover](flecs::iter &it)
	                                                {
		flecs::world world = it.world();
		// Position x is the tick being simulated: the interpolated x is then the presented tick.
		mover.set(Position{static_cast<float>(world.get<ecs::ReplicationTick>().value + 1), 0}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, mover); }));
	Frames(50);
	float previous = -1;
	for (int i = 0; i < 100; ++i)
	{
		Frame();
		flecs::entity mirror = Mirror(client, mover);
		ASSERT_TRUE(mirror.has<ecs::Interpolated<Position>>());
		const float presented = mirror.get<ecs::Interpolated<Position>>().value.x;
		const auto &timeline = client.get<ecs::Timeline>();
		EXPECT_NEAR(timeline.interpolationTick, presented, 1.0);
		EXPECT_LT(presented, mirror.get<Position>().x); // behind the newest received value
		EXPECT_GE(presented, previous);                 // smooth: never goes back
		previous = presented;
	}
}

namespace
{
// Server and client run the same avatar simulation; the client predicts its own avatar.
class EcsPrediction : public EcsTime
{
protected:
	flecs::entity avatar;
	bool bump = false; // the server alone adds an impulse (a collision the client cannot predict)

	void SetUp() override
	{
		StartServer();
		avatar = server.entity().add<ecs::Replicated>().set(Position{});
		server.system("Simulate").kind(flecs::OnUpdate).run([this](flecs::iter &)
		                                                    {
			if (!avatar.has<ecs::Owner>())
				return;
			flecs::entity owner(server, avatar.get<ecs::Owner>().client);
			if (const auto *action = owner.try_get<ecs::ActionState<Move>>())
				Simulate(avatar, action->value);
			if (bump)
			{
				Position p = avatar.get<Position>();
				p.x += 100;
				avatar.set(p);
				bump = false;
			} });
	}

	flecs::world &AddPredictingClient()
	{
		ecs::ClientConfig config;
		config.predictControlled = true;
		flecs::world &client = AddClient(config, [](flecs::world &world)
		                                 {
			auto step = [](flecs::world &w, uint32_t)
			{
				ForEachPredicted(w, [&](flecs::entity e)
				                 { Simulate(e, ecs::GetInput<Move>(w)); });
			};
			ecs::SetRollbackStep(world, step);
			world.system("Input").kind(flecs::OnUpdate).run([](flecs::iter &it)
			                                                {
				flecs::world w = it.world();
				ecs::SetInput(w, Move{1, w.get<ecs::Timeline>().simulationTick}); });
			world.system("Predict").kind(flecs::OnUpdate).run([step](flecs::iter &it)
			                                                  {
				flecs::world w = it.world();
				step(w, w.get<ecs::Timeline>().simulationTick); }); });
		return client;
	}

	template <class Fn>
	static void ForEachPredicted(flecs::world &world, Fn &&fn)
	{
		// Predicted is a tag: iterate its tables by id (a typed each needs data).
		std::vector<flecs::entity> predicted;
		ecs_iter_t it = ecs_each_id(world, world.id<ecs::Predicted>());
		while (ecs_each_next(&it))
			for (int32_t i = 0; i < it.count; ++i)
				predicted.push_back(flecs::entity(world, it.entities[i]));
		for (auto &e : predicted)
			if (e.has<Position>())
				fn(e);
	}
};
}

TEST_F(EcsPrediction, CorrectPredictionsNeverRollBack)
{
	flecs::world &client = AddPredictingClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
	avatar.set(ecs::Owner{ClientEntity(0).id()});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Predicted>(); }));
	Frames(60);
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	Frames(200);
	EXPECT_EQ(settled, client.get<ecs::Timeline>().rollbacks);
	// The prediction is ahead of the confirmed state by the ticks in flight, one unit per tick.
	const auto &timeline = client.get<ecs::Timeline>();
	const float predicted = Mirror(client, avatar).get<Position>().x;
	const float confirmed = avatar.get<Position>().x;
	const float ahead = static_cast<float>(timeline.simulationTick) - static_cast<float>(server.get<ecs::ReplicationTick>().value);
	EXPECT_NEAR(confirmed + ahead, predicted, 2.0f);
}

TEST_F(EcsPrediction, MispredictionRollsBackAndReplays)
{
	flecs::world &client = AddPredictingClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
	avatar.set(ecs::Owner{ClientEntity(0).id()});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Predicted>(); }));
	Frames(60);
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	bump = true;
	Frames(60);
	EXPECT_GT(client.get<ecs::Timeline>().rollbacks, before);
	// After the replay the prediction includes the impulse and is ahead again by the ticks in flight.
	const auto &timeline = client.get<ecs::Timeline>();
	const float predicted = Mirror(client, avatar).get<Position>().x;
	const float confirmed = avatar.get<Position>().x;
	const float ahead = static_cast<float>(timeline.simulationTick) - static_cast<float>(server.get<ecs::ReplicationTick>().value);
	EXPECT_NEAR(confirmed + ahead, predicted, 2.0f);
	// And it is stable again.
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	Frames(60);
	EXPECT_EQ(settled, client.get<ecs::Timeline>().rollbacks);
}

TEST_F(EcsPrediction, ConfirmedValuesDoNotOverwriteThePrediction)
{
	flecs::world &client = AddPredictingClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
	avatar.set(ecs::Owner{ClientEntity(0).id()});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Predicted>(); }));
	Frames(60);
	flecs::entity mirror = Mirror(client, avatar);
	ASSERT_TRUE(mirror.has<ecs::ConfirmedHistory<Position>>());
	const auto &confirmed = mirror.get<ecs::ConfirmedHistory<Position>>().samples;
	ASSERT_FALSE(confirmed.empty());
	EXPECT_GT(mirror.get<Position>().x, confirmed.back().second.x); // the live value is ahead
}
