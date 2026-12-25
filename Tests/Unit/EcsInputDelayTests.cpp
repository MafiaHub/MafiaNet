/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: input delay. With ClientConfig::inputDelayTicks an input made now is for a tick
 *  that many ticks ahead: the client simulates it then, the server has it earlier, and the client
 *  predicts that much less far ahead (fewer and shallower rollbacks, for a little latency).
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

#include <cmath>
#include <map>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace input_delay_test
{
struct Position
{
	float x = 0;
};

// An input: move by this much.
struct Drive
{
	float speed = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>().add<ecs::Predict>();
		world.component<Drive>().member<float>("speed").add<ecs::Input>();
	}
};

void AddSimulation(flecs::world &world)
{
	world.system<Position, const Drive>("Move").kind<ecs::SimulatePhase>().each([](flecs::entity e, Position &p, const Drive &drive)
	                                                                            {
		p.x += drive.speed;
		e.modified<Position>(); });
}
} // namespace input_delay_test

using namespace input_delay_test;

namespace ecs_input_delay_tests_detail
{
class EcsInputDelay : public EcsNet
{
public:
	void TestBody() override {}

protected:
	flecs::entity avatar;
	// The speed each simulation read, by the tick simulated (the client's outside replays).
	std::map<uint32_t, float> clientUsed, serverUsed;
	std::map<uint32_t, float> firstUsed; // the client's, from the tick it took control
	std::map<uint32_t, float> clientAt, serverAt; // the avatar's x after each tick
	bool pad = true; // the client writes its input every frame: the tick it is made in
	bool bump = false; // the server alone moves the avatar (a rollback)
	float firstSpeed = 0; // the input the client gives the avatar when it takes control

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	flecs::world &Start(uint32_t delay, uint32_t linkDelayMs = 0)
	{
		StartServer();
		AddSimulation(server);
		avatar = server.entity().add<ecs::Replicated>().set(Position{});
		server.system<const Drive, const ecs::InputStatus>("Log").kind<ecs::SimulatePhase>().each([this](const Drive &drive, const ecs::InputStatus &status)
		                                                                                          {
			if (status.fresh){
				serverUsed[status.tick] = drive.speed;
} });
		server.system("Bump").kind<ecs::SimulatePhase>().run([this](flecs::iter &)
		                                                     {
			if (bump){
				avatar.set(Position{avatar.get<Position>().x + 1000});
}
			bump = false; });
		server.system<const Position>("At").kind(flecs::OnStore).each([this](flecs::entity e, const Position &p)
		                                                              { serverAt[e.world().get<ecs::ReplicationTick>().value + 1] = p.x; });
		ecs::ClientConfig config;
		config.predictControlled = true;
		config.inputDelayTicks = delay;
		flecs::world &client = AddClient(config, [this](flecs::world &world)
		                                 {
			AddSimulation(world);
			world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([this](flecs::iter &it, size_t row)
			                                                                  { it.entity(row).set(Drive{firstSpeed}); });
			world.system<Drive>("Pad").with<ecs::Controlled>().kind(flecs::OnUpdate).each([this](flecs::iter &it, size_t, Drive &drive)
			                                                                              {
				if (pad){
					drive.speed = static_cast<float>(it.world().get<ecs::Timeline>().simulationTick % 1000);
} });
			world.system<const Drive, const Position>("Log").with<ecs::Controlled>().kind<ecs::SimulatePhase>().each([this](flecs::iter &it, size_t, const Drive &drive, const Position &)
			                                                                                                         {
				const ecs::Timeline timeline = it.world().get<ecs::Timeline>();
				if (!timeline.rollingBack){
					clientUsed[timeline.simulationTick] = drive.speed;
} });
			world.system<const Position>("At").with<ecs::Controlled>().kind(flecs::OnStore).each([this](flecs::iter &it, size_t, const Position &p)
			                                                                                     { clientAt[it.world().get<ecs::Timeline>().simulationTick] = p.x; }); });
		if (linkDelayMs)
		{
			SimulatedNetwork::LinkRule slow;
			slow.delayMs = linkDelayMs;
			net.SetLinkBothWays(clients[0].peer, serverPeer, slow);
		}
		EXPECT_TRUE(RunUntil([&]
		                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
		avatar.add<ecs::OwnedBy>(ClientEntity(0));
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirror(client, avatar).has<ecs::Predicted>() && avatar.has<ecs::InputStatus>(); }));
		Frames(150); // the lead settles
		firstUsed = clientUsed;
		clientUsed.clear();
		serverUsed.clear();
		return client;
	}

	// How far ahead of the newest server tick received the client simulates, at worst and at best.
	std::pair<int32_t, int32_t> Lead(flecs::world &client, int frames)
	{
		int32_t least = INT32_MAX, most = INT32_MIN;
		for (int i = 0; i < frames; ++i)
		{
			Frame();
			const auto &timeline = client.get<ecs::Timeline>();
			const int32_t lead = static_cast<int32_t>(timeline.simulationTick - timeline.latestServerTick);
			least = std::min(least, lead);
			most = std::max(most, lead);
		}
		return {least, most};
	}
};
} // namespace ecs_input_delay_tests_detail

using namespace ecs_input_delay_tests_detail;

TEST_F(EcsInputDelay, TheSimulationReadsTheInputMadeThatManyTicksEarlier)
{
	Start(3);
	Frames(100);
	ASSERT_GT(clientUsed.size(), 80u);
	int wrong = 0;
	for (const auto &[tick, speed] : clientUsed)
	{
		wrong += speed != static_cast<float>((tick - 3) % 1000);
	}
	EXPECT_EQ(0, wrong) << "of " << clientUsed.size();
}

TEST_F(EcsInputDelay, TheServerSimulatesTheSameInputForTheSameTick)
{
	Start(3);
	Frames(100);
	ASSERT_GT(serverUsed.size(), 80u) << "the inputs did not arrive in time";
	int wrong = 0;
	for (const auto &[tick, speed] : serverUsed)
	{
		wrong += speed != static_cast<float>((tick - 3) % 1000);
	}
	EXPECT_EQ(0, wrong) << "of " << serverUsed.size();
}

TEST_F(EcsInputDelay, ThePredictionStaysRight)
{
	flecs::world &client = Start(3);
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	clientAt.clear();
	serverAt.clear();
	Frames(100);
	EXPECT_EQ(before, client.get<ecs::Timeline>().rollbacks);
	int compared = 0;
	for (const auto &[tick, x] : serverAt)
	{
		if (auto mine = clientAt.find(tick); mine != clientAt.end())
		{
			EXPECT_EQ(x, mine->second) << "at tick " << tick;
			++compared;
		}
	}
	EXPECT_GT(compared, 50);
}

TEST(EcsInputDelayLead, TheClientPredictsThatMuchLessFarAhead)
{
	// 40 ms each way: without a delay the client simulates some ten ticks ahead of what it receives.
	std::pair<int32_t, int32_t> plain, delayed;
	{
		struct Run : EcsInputDelay
		{
			std::pair<int32_t, int32_t> Go(uint32_t delay) { return Lead(Start(delay, 40), 100); }
		} game;

		plain = game.Go(0);
	}
	{
		struct Run : EcsInputDelay
		{
			std::pair<int32_t, int32_t> Go(uint32_t delay) { return Lead(Start(delay, 40), 100); }
		} game;

		delayed = game.Go(4);
	}
	ASSERT_GT(plain.first, 6) << "not far enough ahead to take the delay off";
	EXPECT_EQ(plain.first - 4, delayed.first);
	EXPECT_EQ(plain.second - 4, delayed.second);
}

TEST_F(EcsInputDelay, ADelayLongerThanTheLeadKeepsTheClientAheadOfTheServer)
{
	// Hardly any latency and a delay of 20 ticks: the client cannot simulate 20 ticks less far
	// ahead than the two or three it is. It stays ahead of what it receives, the inputs simply
	// reach the server earlier, and the lead it steers by does not run away.
	flecs::world &client = Start(20);
	const auto lead = Lead(client, 200);
	EXPECT_GT(lead.first, 0) << "simulating ticks the server already sent";
	EXPECT_LT(std::fabs(ecs::detail::FindState(client)->client->leadCorrection), 8.0);
	// The inputs kept still reach back as far as a rollback can go, with 20 ticks kept ahead.
	const auto &kept = ecs::detail::FindState(client)->client->remote.begin()->second.inputs;
	ASSERT_FALSE(kept.empty() || kept[0].empty());
	EXPECT_LE(static_cast<int32_t>(kept[0].front().first - (client.get<ecs::Timeline>().simulationTick - ecs::ClientConfig{}.maxRollbackTicks)), 0);
	ASSERT_GT(serverUsed.size(), 150u);
	int wrong = 0;
	for (const auto &[tick, speed] : serverUsed)
	{
		wrong += speed != static_cast<float>((tick - 20) % 1000);
	}
	EXPECT_EQ(0, wrong);
	wrong = 0;
	for (const auto &[tick, speed] : clientUsed)
	{
		wrong += speed != static_cast<float>((tick - 20) % 1000);
	}
	EXPECT_EQ(0, wrong);
}

TEST_F(EcsInputDelay, AnInputSetOnceIsDelayedThenKept)
{
	// A game that sets its input when it changes, not every frame, reads back what it set.
	pad = false;
	flecs::world &client = Start(3);
	flecs::entity mirror = Mirror(client, avatar);
	mirror.set(Drive{5});
	Frames(20);
	clientUsed.clear();
	const uint32_t changedAt = client.get<ecs::Timeline>().simulationTick;
	mirror.set(Drive{7});
	EXPECT_EQ(7, mirror.get<Drive>().speed);
	Frames(20);
	EXPECT_EQ(7, mirror.get<Drive>().speed) << "the game reads another tick's input between frames";
	ASSERT_GT(clientUsed.size(), 15u);
	for (const auto &[tick, speed] : clientUsed)
	{
		EXPECT_EQ(static_cast<int32_t>(tick - changedAt) < 3 ? 5.0f : 7.0f, speed) << "at tick " << tick << ", changed at " << changedAt;
	}
}

TEST_F(EcsInputDelay, ARollbackReplaysEveryTickWithItsOwnInput)
{
	flecs::world &client = Start(3);
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	bump = true;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().rollbacks > before; }));
	Frames(5);
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	clientAt.clear();
	serverAt.clear();
	Frames(60);
	EXPECT_EQ(settled, client.get<ecs::Timeline>().rollbacks) << "the replay left a prediction the server keeps correcting";
	int compared = 0;
	for (const auto &[tick, x] : serverAt)
	{
		if (auto mine = clientAt.find(tick); mine != clientAt.end())
		{
			EXPECT_EQ(x, mine->second) << "at tick " << tick;
			++compared;
		}
	}
	EXPECT_GT(compared, 30);
	// And the game still reads the input it made this frame.
	EXPECT_EQ(static_cast<float>((client.get<ecs::Timeline>().simulationTick - 1) % 1000), Mirror(client, avatar).get<Drive>().speed);
}

TEST_F(EcsInputDelay, TurningItOffGoesBackToInputsForTheTickTheyAreMadeIn)
{
	flecs::world &client = Start(3);
	ecs::ClientConfig config = client.get<ecs::Client>().config;
	config.inputDelayTicks = 0;
	client.set(ecs::Client{clients[0].peer, config});
	Frames(150);
	clientUsed.clear();
	serverUsed.clear();
	Frames(50);
	int wrong = 0;
	for (const auto &[tick, speed] : clientUsed)
	{
		wrong += speed != static_cast<float>(tick % 1000);
	}
	for (const auto &[tick, speed] : serverUsed)
	{
		wrong += speed != static_cast<float>(tick % 1000);
	}
	EXPECT_EQ(0, wrong);
	EXPECT_GT(serverUsed.size(), 40u);
}

TEST_F(EcsInputDelay, ARollbackLeavesTheGameItsOwnInput)
{
	// A game that sets its input when it changes: after a replay the component is the input it
	// set, not the one of the last tick replayed, and the simulation goes on with it.
	pad = false;
	flecs::world &client = Start(3);
	flecs::entity mirror = Mirror(client, avatar);
	mirror.set(Drive{5});
	Frames(20);
	mirror.set(Drive{7});
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	bump = true; // corrected from a tick whose input was still 5
	int frames = 0;
	while (frames < 100 && client.get<ecs::Timeline>().rollbacks == before)
	{
		Frame();
		++frames;
		ASSERT_EQ(7, mirror.get<Drive>().speed) << "after frame " << frames;
	}
	ASSERT_GT(client.get<ecs::Timeline>().rollbacks, before);
	ASSERT_LT(frames, 3 + 3) << "the rollback came after the delayed input took effect: nothing replayed the old one";
	clientUsed.clear();
	Frames(20);
	for (const auto &[tick, speed] : clientUsed)
	{
		if (static_cast<int32_t>(tick - (client.get<ecs::Timeline>().simulationTick - 15)) > 0)
		{
			EXPECT_EQ(7, speed) << "at tick " << tick;
		}
	}
}

TEST_F(EcsInputDelay, TheFirstInputStandsForTheTicksBeforeItsOwn)
{
	// The client takes control with an input that moves the avatar at once. The ticks before the
	// first delayed input's own are simulated with it on both peers: the positions agree from the
	// start, and nothing is rolled back for it.
	pad = false;
	firstSpeed = 5;
	flecs::world &client = Start(3);
	EXPECT_EQ(0u, client.get<ecs::Timeline>().rollbacks);
	clientAt.clear();
	serverAt.clear();
	Frames(30);
	int compared = 0;
	for (const auto &[tick, x] : serverAt)
	{
		if (auto mine = clientAt.find(tick); mine != clientAt.end())
		{
			EXPECT_EQ(x, mine->second) << "at tick " << tick;
			++compared;
		}
	}
	EXPECT_GT(compared, 15);
}

namespace ecs_input_delay_tests_detail
{
// A game that sets its input when it changes writes one between two frames, and the next frame
// rolls back: the replay must not cost the game what it wrote.
class EcsInputWrites : public EcsInputDelay
{
protected:
	void AWriteJustBeforeARollbackIsKept(uint32_t delay)
	{
		pad = false;
		flecs::world &client = Start(delay);
		flecs::entity mirror = Mirror(client, avatar);
		const uint32_t before = client.get<ecs::Timeline>().rollbacks;
		bump = true;
		int frames = 0;
		while (frames < 100 && client.get<ecs::Timeline>().rollbacks == before)
		{
			++frames;
			const float written = static_cast<float>(100 + frames);
			mirror.set(Drive{written});
			Frame();
			ASSERT_EQ(written, mirror.get<Drive>().speed) << "after frame " << frames;
		}
		ASSERT_GT(client.get<ecs::Timeline>().rollbacks, before);
		// And it is the input the simulation gets to, not an older one recorded again.
		const float last = static_cast<float>(100 + frames);
		clientUsed.clear();
		Frames(static_cast<int>(delay) + 5);
		ASSERT_FALSE(clientUsed.empty());
		EXPECT_EQ(last, clientUsed.rbegin()->second);
	}
};
} // namespace ecs_input_delay_tests_detail

TEST_F(EcsInputWrites, AWriteJustBeforeARollbackIsKept)
{
	AWriteJustBeforeARollbackIsKept(0);
}

TEST_F(EcsInputWrites, AWriteJustBeforeARollbackIsKeptWithADelay)
{
	AWriteJustBeforeARollbackIsKept(3);
}

TEST_F(EcsInputDelay, TheTicksBeforeTheFirstDelayedInputUseTheOldestOne)
{
	// The client writes a different input every frame from the moment it takes control. Until the
	// first one's own tick the simulation has only that one to go by, as the server does.
	Start(3);
	ASSERT_FALSE(firstUsed.empty());
	const uint32_t first = firstUsed.begin()->first;
	int checked = 0;
	for (uint32_t tick = first; tick != first + 3; ++tick)
	{
		if (auto used = firstUsed.find(tick); used != firstUsed.end())
		{
			EXPECT_EQ(static_cast<float>(first % 1000), used->second) << "at tick " << tick << ", control from " << first;
			++checked;
		}
	}
	EXPECT_GE(checked, 2);
}
