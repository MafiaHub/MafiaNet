/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: frame interpolation. A game that renders more often than it ticks calls
 *  ecs::PresentFrame between ticks, and Interpolated<T> is then between what the last two ticks
 *  showed (lightyear's FrameInterpolate), for remote and predicted entities alike.
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

#include <cmath>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace frame_test
{
struct Position
{
	float x = 0;
};

// Predicted and presented like Position, with no rule for teleports.
struct Height
{
	float y = 0;
};

Height LerpHeight(const Height &a, const Height &b, float t)
{
	return {a.y + (b.y - a.y) * t};
}

// An input: move by this much every tick.
struct Drive
{
	float speed = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

// A jump of more than 100 is a teleport.
bool Teleport(const Position &a, const Position &b, float)
{
	return std::fabs(b.x - a.x) > 100;
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>().add<ecs::Predict>().set(ecs::Interpolate::With(&Lerp, &Teleport).ExtrapolateFor(8));
		world.component<Height>().member<float>("y").add<ecs::Replicate>().add<ecs::Predict>().set(ecs::Interpolate::With(&LerpHeight));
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
} // namespace frame_test

using namespace frame_test;

namespace ecs_frame_tests_detail
{
class EcsFrame : public EcsNet
{
protected:
	flecs::entity mover; // moved by the server, one unit a tick
	flecs::entity avatar; // moved by its client's input
	float moverStep = 1;

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	// A server with a moving entity and an avatar, and a client that predicts the avatar.
	flecs::world &Start(bool frameInterpolation = true, double correctionTicks = 0)
	{
		StartServer();
		AddSimulation(server);
		mover = server.entity().add<ecs::Replicated>().set(Position{});
		avatar = server.entity().add<ecs::Replicated>().set(Position{});
		server.system("MoveMover").kind<ecs::SimulatePhase>().run([this](flecs::iter &)
		                                                          {
			if (mover.is_alive()){
				mover.set(Position{mover.get<Position>().x + moverStep});
} });
		ecs::ClientConfig config;
		config.predictControlled = true;
		config.frameInterpolation = frameInterpolation;
		config.correctionTicks = correctionTicks;
		flecs::world &client = AddClient(config, [](flecs::world &world)
		                                 {
			AddSimulation(world);
			world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
			                                                                  { it.entity(row).set(Drive{2}); }); });
		EXPECT_TRUE(RunUntil([&]
		                     { return Spawned(client, mover) && Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
		avatar.add<ecs::OwnedBy>(ClientEntity(0));
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirror(client, avatar).has<ecs::Predicted>(); }));
		Frames(60);
		return client;
	}

	static float Shown(flecs::entity entity) { return entity.get<ecs::Interpolated<Position>>().value.x; }
};
} // namespace ecs_frame_tests_detail

using namespace ecs_frame_tests_detail;

TEST_F(EcsFrame, ARemoteEntityIsShownBetweenItsLastTwoTicks)
{
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, mover);
	const float before = Shown(shown);
	Frame();
	const float now = Shown(shown);
	ASSERT_NE(before, now);
	ecs::PresentFrame(client, 0.25f);
	EXPECT_FLOAT_EQ(before + (now - before) * 0.25f, Shown(shown));
	ecs::PresentFrame(client, 0.75f);
	EXPECT_FLOAT_EQ(before + (now - before) * 0.75f, Shown(shown));
	ecs::PresentFrame(client, 1);
	EXPECT_FLOAT_EQ(now, Shown(shown));
	ecs::PresentFrame(client, 0);
	EXPECT_FLOAT_EQ(before, Shown(shown));
}

TEST_F(EcsFrame, APredictedEntityIsShownBetweenItsLastTwoTicks)
{
	// Without corrections a Predicted entity had no Interpolated<T>: with frame interpolation it
	// has, from its prediction.
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, avatar);
	ASSERT_TRUE(shown.has<ecs::Interpolated<Position>>());
	const float before = shown.get<Position>().x;
	EXPECT_FLOAT_EQ(before, Shown(shown));
	Frame();
	const float now = shown.get<Position>().x;
	ASSERT_FLOAT_EQ(before + 2, now);
	EXPECT_FLOAT_EQ(now, Shown(shown)) << "a tick shows its own value until a frame is presented";
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(before + 1, Shown(shown));
	EXPECT_FLOAT_EQ(now, shown.get<Position>().x) << "the simulation's value is not touched";
}

TEST_F(EcsFrame, AShotTheServerHasNotAdoptedIsShownTheSameWay)
{
	flecs::world &client = Start();
	flecs::entity shot;
	client.system("Fire").kind<ecs::SimulatePhase>().immediate().run([&](flecs::iter &it)
	                                                                 {
		if (!shot.is_valid()){
			shot = it.world().entity().add<ecs::Replicated>().set(ecs::PreSpawned{7}).set(Position{}).set(Drive{3});
} });
	Frames(3);
	ASSERT_TRUE(shot.is_alive());
	ASSERT_TRUE(shot.has<ecs::Interpolated<Position>>());
	const float before = shot.get<Position>().x;
	Frame();
	const float now = shot.get<Position>().x;
	ASSERT_FLOAT_EQ(before + 3, now);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(before + 1.5f, Shown(shot));
}

TEST_F(EcsFrame, ATeleportIsNotBlended)
{
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, mover);
	moverStep = 1000;
	float before = Shown(shown);
	bool jumped = false;
	for (int i = 0; i < 60 && !jumped; ++i)
	{
		before = Shown(shown);
		Frame();
		jumped = Shown(shown) - before > 100;
	}
	ASSERT_TRUE(jumped);
	const float now = Shown(shown);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(now, Shown(shown)) << "shown halfway through a teleport";
}

TEST_F(EcsFrame, AnEntityIsNotBlendedFromBeforeItWasShown)
{
	flecs::world &client = Start();
	flecs::entity late = server.entity().add<ecs::Replicated>().set(Position{500});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, late) && Mirror(client, late).has<ecs::Interpolated<Position>>(); }));
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(500, Shown(Mirror(client, late)));
}

namespace ecs_frame_tests_detail
{
// One whole game over a lossy downlink: what each tick showed of the mover.
class LossyRun : public EcsFrame
{
public:
	void TestBody() override {}

	std::vector<float> Go(bool present)
	{
		flecs::world &client = Start();
		SimulatedNetwork::LinkRule lossy;
		lossy.lossPercent = 40;
		net.SetLink(serverPeer, clients[0].peer, lossy);
		std::vector<float> shown;
		for (int i = 0; i < 300; ++i)
		{
			Frame();
			shown.push_back(Shown(Mirror(client, mover)));
			if (present)
			{
				for (float fraction : {0.2f, 0.6f})
				{
					ecs::PresentFrame(client, fraction);
				}
			}
		}
		return shown;
	}
};
} // namespace ecs_frame_tests_detail

TEST(EcsFrameTicks, PresentingFramesDoesNotChangeWhatTicksShow)
{
	// Lost updates make the entity extrapolate and blend back, which reads what was last shown:
	// that must be the tick's value, not a frame's. The same game without PresentFrame agrees.
	std::vector<float> plain, presented;
	{
		LossyRun game;
		plain = game.Go(false);
	}
	{
		LossyRun game;
		presented = game.Go(true);
	}
	ASSERT_EQ(plain.size(), presented.size());
	int different = 0;
	bool moved = false;
	for (std::size_t i = 0; i < plain.size(); ++i)
	{
		different += plain[i] != presented[i];
		moved = moved || plain[i] != plain[0];
	}
	EXPECT_TRUE(moved);
	EXPECT_EQ(0, different);
}

TEST_F(EcsFrame, WithoutFrameInterpolationNothingIsPresentedBetweenTicks)
{
	flecs::world &client = Start(false);
	EXPECT_FALSE(Mirror(client, avatar).has<ecs::Interpolated<Position>>());
	flecs::entity shown = Mirror(client, mover);
	Frame();
	const float now = Shown(shown);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(now, Shown(shown));
}

TEST_F(EcsFrame, TurningItOffRemovesWhatItPresented)
{
	flecs::world &client = Start();
	ASSERT_TRUE(Mirror(client, avatar).has<ecs::Interpolated<Position>>());
	flecs::entity shot = client.entity().add<ecs::Replicated>().set(ecs::PreSpawned{7}).set(Position{});
	Frame();
	ASSERT_TRUE(shot.has<ecs::Interpolated<Position>>());
	ecs::ClientConfig config = client.get<ecs::Client>().config;
	config.frameInterpolation = false;
	client.set(ecs::Client{clients[0].peer, config});
	Frame();
	EXPECT_FALSE(Mirror(client, avatar).has<ecs::Interpolated<Position>>()) << "it would show a frozen value";
	EXPECT_FALSE(shot.has<ecs::Interpolated<Position>>()) << "it would show a frozen value";
	flecs::entity shown = Mirror(client, mover);
	const float now = Shown(shown);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(now, Shown(shown));
}

TEST_F(EcsFrame, ACorrectionIsShownBetweenTicksToo)
{
	// With corrections on, what a tick shows is the corrected value: frames blend those, not the
	// raw prediction. The server alone moves the avatar by 50: a rollback, joined over 10 ticks.
	flecs::world &client = Start(true, 10);
	flecs::entity shown = Mirror(client, avatar);
	const uint32_t rollbacks = client.get<ecs::Timeline>().rollbacks;
	avatar.set(Position{avatar.get<Position>().x + 50});
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().rollbacks > rollbacks; }));
	const float before = Shown(shown);
	ASSERT_GT(std::fabs(before - shown.get<Position>().x), 10) << "no correction is running";
	Frame();
	const float now = Shown(shown);
	ASSERT_GT(std::fabs(now - shown.get<Position>().x), 10) << "no correction is running";
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ((before + now) / 2, Shown(shown));
}

TEST_F(EcsFrame, AFractionOutsideTheTickIsClamped)
{
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, mover);
	const float before = Shown(shown);
	Frame();
	const float now = Shown(shown);
	ecs::PresentFrame(client, 3);
	EXPECT_FLOAT_EQ(now, Shown(shown));
	ecs::PresentFrame(client, -1);
	EXPECT_FLOAT_EQ(before, Shown(shown));
	ecs::PresentFrame(client, std::nanf(""));
	EXPECT_FLOAT_EQ(now, Shown(shown));
}

TEST_F(EcsFrame, EntitiesThatAreGoneAreForgotten)
{
	flecs::world &client = Start();
	const auto &frames = ecs::detail::FindState(client)->client->frames;
	const std::size_t kept = frames.size();
	ASSERT_GE(kept, 2u);
	const flecs::entity_t mirror = Mirror(client, mover).id();
	mover.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(mirror); }));
	Frames(2);
	EXPECT_EQ(kept - 1, frames.size());
	ecs::PresentFrame(client, 0.5f); // nothing of the entity is touched
}

TEST_F(EcsFrame, AServerPresentsNoFrames)
{
	Start();
	ecs::PresentFrame(server, 0.5f);
	flecs::world neither;
	ecs::PresentFrame(neither, 0.5f);
}

TEST_F(EcsFrame, AnEntityThatLingersAfterItsDespawnIsStillBlended)
{
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, mover);
	mover.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return shown.is_alive() && shown.has<ecs::Despawning>(); }));
	const float before = Shown(shown);
	Frame();
	ASSERT_TRUE(shown.is_alive() && shown.has<ecs::Despawning>());
	const float now = Shown(shown);
	ASSERT_NE(before, now);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ((before + now) / 2, Shown(shown));
}

TEST_F(EcsFrame, APredictedEntitysTeleportIsNotBlended)
{
	// A Predicted entity has no Presentation to say it was placed: the component's discontinuity
	// tells.
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, avatar);
	const float before = shown.get<Position>().x;
	shown.set(Drive{1000});
	Frame();
	shown.set(Drive{2});
	const float now = shown.get<Position>().x;
	ASSERT_GT(now - before, 100);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(now, Shown(shown)) << "shown halfway through a teleport";
}

TEST_F(EcsFrame, AnEntityPlacedAfterAClockResyncIsNotBlended)
{
	// The server runs 60 ticks at once: the client restarts its presentation and places the mover
	// where it is now, 60 units on (not a teleport by the component's own rule).
	flecs::world &client = Start();
	flecs::entity shown = Mirror(client, mover);
	const uint32_t resyncs = client.get<ecs::Timeline>().interpolationResyncs;
	for (int burst = 0; burst < 60; ++burst)
	{
		server.progress();
	}
	float before = Shown(shown);
	bool placed = false;
	for (int i = 0; i < 60 && !placed; ++i)
	{
		before = Shown(shown);
		Frame();
		placed = client.get<ecs::Timeline>().interpolationResyncs > resyncs && shown.get<ecs::Presentation>().snapped;
	}
	ASSERT_TRUE(placed);
	const float now = Shown(shown);
	ASSERT_GT(now - before, 10);
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(now, Shown(shown)) << "shown halfway to where it was placed";
}

TEST_F(EcsFrame, AComponentBackAfterATickAwayIsNotBlendedFromItsOldValue)
{
	// The shot keeps its Position (so it stays presented) while its Height goes for a tick.
	flecs::world &client = Start();
	flecs::entity shot = client.entity().add<ecs::Replicated>().set(ecs::PreSpawned{7}).set(Position{}).set(Height{10});
	Frames(2);
	ASSERT_TRUE(shot.has<ecs::Interpolated<Height>>());
	shot.remove<Height>().remove<ecs::Interpolated<Height>>();
	Frame();
	shot.set(Height{50});
	Frame();
	ASSERT_TRUE(shot.has<ecs::Interpolated<Height>>());
	ecs::PresentFrame(client, 0.5f);
	EXPECT_FLOAT_EQ(50, shot.get<ecs::Interpolated<Height>>().value.y) << "blended from the value it had before it went";
}
