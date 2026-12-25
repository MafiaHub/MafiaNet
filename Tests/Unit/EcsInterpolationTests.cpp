/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: how remote entities are presented. Owner-written values carry the time
 *  their owner read them (origin time), the interpolation clock is slewed, each entity is
 *  delayed by how late and how seldom its values arrive, and despawns wait for what is presented.
 */

#include <cmath>
#include <vector>

#include "EcsFixture.h"

#include "../../Source/src/ecs_internal.h"
#include "mafianet/bit_stream.h"
#include "mafianet/get_time.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace interpolation_test
{
// Written by its owner (a client's game moves it): what the other clients interpolate.
struct Pose
{
	float x = 0;
};

// Written by the server.
struct Track
{
	float x = 0;
};

// Written by the server; a change of more than 50 is a teleport.
struct Warp
{
	float x = 0;
};

// Not interpolated.
struct Plain
{
	int32_t value = 0;
};

// Written by its owner; keeps moving for 4 ticks past its newest value. Not plain data: its
// values are copied by its copy operator.
struct Coast
{
	float x = 0;
	std::string label;
};

// Points on a path, written by the server: presented along a curve, and along chords.
struct Curve
{
	float x = 0, y = 0;
};

struct Straight
{
	float x = 0, y = 0;
};

// Written by its owner; presented along a curve.
struct Swerve
{
	float x = 0;
};

// Names an entity (itself, in the tests).
struct Tether
{
	float x = 0;
	flecs::entity_t to = 0;
};

// Written by the server; its trait is written by hand (apply alone).
struct Manual
{
	float x = 0;
};

Coast LerpCoast(const Coast &a, const Coast &b, float t)
{
	return {a.x + (b.x - a.x) * t, b.label};
}

Curve LerpCurve(const Curve &a, const Curve &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

Swerve LerpSwerve(const Swerve &a, const Swerve &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

Straight LerpStraight(const Straight &a, const Straight &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

Tether LerpTether(const Tether &a, const Tether &b, float t)
{
	return {a.x + (b.x - a.x) * t, b.to};
}

Pose LerpPose(const Pose &a, const Pose &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

Track LerpTrack(const Track &a, const Track &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

Warp LerpWarp(const Warp &a, const Warp &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

bool Teleported(const Warp &a, const Warp &b, float)
{
	return std::fabs(b.x - a.x) > 50;
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Pose>().member<float>("x").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner}).set(ecs::Interpolate::With(&LerpPose));
		world.component<Track>().member<float>("x").add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpTrack));
		world.component<Warp>().member<float>("x").add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpWarp, &Teleported));
		world.component<Plain>().member<int32_t>("value").add<ecs::Replicate>();
		world.component<Tether>().member<float>("x").member(flecs::Entity, "to").add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpTether));
		ecs::Interpolate manual;
		manual.apply = [](flecs::entity entity, const void *from, const void *to, float fraction)
		{
			const float a = static_cast<const Manual *>(from)->x, b = static_cast<const Manual *>(to)->x;
			entity.set<ecs::Interpolated<Manual>>({{a + (b - a) * fraction}});
		};
		world.component<Manual>().member<float>("x").add<ecs::Replicate>().set(manual);
		world.component<Coast>().member<float>("x").range(0, 1000).member<std::string>("label").set(ecs::Quantize{0.01}).set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner}).set(ecs::Interpolate::With(&LerpCoast).ExtrapolateFor(4));
		world.component<Curve>().member<float>("x").member<float>("y").add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpCurve).Smooth());
		world.component<Straight>().member<float>("x").member<float>("y").add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpStraight));
		world.component<Swerve>().member<float>("x").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner}).set(ecs::Interpolate::With(&LerpSwerve).Smooth());
	}
};
} // namespace interpolation_test

using namespace interpolation_test;

namespace ecs_interpolation_tests_detail
{
class EcsPresentation : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override { StartServer(); }

	static ecs::detail::ClientSide &Internal(flecs::world &client)
	{
		return *ecs::detail::FindState(client)->client;
	}

	// What the client keeps for the server's \a entity.
	static ecs::detail::RemoteEntity &Remote(flecs::world &client, flecs::entity entity)
	{
		return Internal(client).remote.at(entity.get<ecs::NetworkId>().value);
	}

	bool Synced()
	{
		for (auto &client : clients)
		{
			if (!client.world->get<ecs::Timeline>().synced)
			{
				return false;
			}
		}
		return true;
	}

	// The time the game on the owner reads its state at: frames since the test began.
	float now = 0;

	// An entity owned by client 0, which writes Pose{now} every frame (a game moving it at a
	// constant speed); the other clients see it.
	flecs::entity AddOwned()
	{
		flecs::entity entity = server.entity().add<ecs::Replicated>().set(Pose{});
		EXPECT_TRUE(RunUntil([&]
		                     {
			for (auto &client : clients){
				if (!Spawned(*client.world, entity)){
					return false;
}}
			return Synced(); }));
		entity.add<ecs::OwnedBy>(ClientEntity(0));
		EXPECT_TRUE(RunUntil([&]
		                     { return Mirror(*clients[0].world, entity).has<ecs::Controlled>(); }));
		return entity;
	}

	// A frame in which every owner writes the state its game is in.
	void OwnerFrame(flecs::entity entity, size_t owner = 0)
	{
		now += 1;
		flecs::entity mirror = Mirror(*clients[owner].world, entity);
		if (mirror.is_valid() && mirror.is_alive() && mirror.has<ecs::Controlled>())
		{
			mirror.set(Pose{now});
		}
		Frame();
	}

	// From now on, client \a owner dates what its game reads at \a dated (its clock is driven by hand).
	void DriveOriginClock(size_t owner, double &dated)
	{
		dated = Internal(*clients[owner].world).originClock.value;
		clients[owner].world->system("Driven").kind(flecs::OnUpdate).run([&dated](flecs::iter &it)
		                                                                 {
			flecs::world w = it.world();
			ecs::detail::FindState(w)->client->originClock.value = dated; });
	}

	// The largest distance of a frame's step from one tick's worth, over \a frames.
	template <class T>
	double WorstStep(flecs::world &client, flecs::entity entity, int frames, const std::function<void()> &frame)
	{
		double worst = 0;
		float previous = Mirror(client, entity).template get<ecs::Interpolated<T>>().value.x;
		for (int i = 0; i < frames; ++i)
		{
			frame();
			const float presented = Mirror(client, entity).template get<ecs::Interpolated<T>>().value.x;
			worst = std::max(worst, std::fabs(static_cast<double>(presented - previous) - 1.0));
			previous = presented;
		}
		return worst;
	}
};

class EcsServerHitch : public EcsPresentation, public ::testing::WithParamInterface<int>
{
};
} // namespace ecs_interpolation_tests_detail

using namespace ecs_interpolation_tests_detail;

TEST(EcsPresentTiming, TheSmallestEligibleGapExpiresWithItsFirstOrigin)
{
	ecs::detail::PresentTiming timing;
	for (double origin : {0.0, 0.125, 0.375, 3.375, 6.375, 9.375, 12.375, 15.375})
	{
		timing.Record(origin);
	}
	EXPECT_DOUBLE_EQ(0.25, timing.minimumGap);
	timing.Record(18.375);
	EXPECT_DOUBLE_EQ(0.25, timing.minimumGap);
	timing.Record(21.375);
	EXPECT_DOUBLE_EQ(3.0, timing.minimumGap);
	timing = {};
	timing.Record(100.0);
	EXPECT_DOUBLE_EQ(0.0, timing.minimumGap);
}

TEST(EcsSlewedClock, FollowsItsTargetWithinTheSlewAndSnapsPastTheLimit)
{
	ecs::detail::SlewedClock clock;
	bool snapped = true;
	EXPECT_DOUBLE_EQ(1.0, clock.Advance(100, 1, 0.05, 8, snapped));
	EXPECT_FALSE(snapped); // the first use is not a resync
	EXPECT_DOUBLE_EQ(100, clock.value);
	// The target steps a tick ahead: the clock catches up at 5% at most, and never goes back.
	double target = 102, previous = clock.value;
	for (int i = 0; i < 200; ++i, target += 1)
	{
		const double rate = clock.Advance(target, 1, 0.05, 8, snapped);
		EXPECT_FALSE(snapped);
		EXPECT_GE(rate, 0.95);
		EXPECT_LE(rate, 1.05);
		EXPECT_GT(clock.value, previous);
		previous = clock.value;
	}
	EXPECT_NEAR(target - 1, clock.value, 0.05);
	// The target steps a tick back: the clock slows down, it does not stop.
	target -= 1;
	for (int i = 0; i < 200; ++i, target += 1)
	{
		const double rate = clock.Advance(target, 1, 0.05, 8, snapped);
		EXPECT_GE(rate, 0.95);
		EXPECT_GT(clock.value, previous);
		previous = clock.value;
	}
	EXPECT_NEAR(target - 1, clock.value, 0.05);
	clock.Advance(target + 20, 1, 0.05, 8, snapped);
	EXPECT_TRUE(snapped);
	EXPECT_DOUBLE_EQ(target + 20, clock.value);
}

TEST(EcsOriginTime, DifferencesAndSumsWrapWithTheTick)
{
	using ecs::detail::OriginAdd;
	using ecs::detail::OriginDiff;
	using ecs::detail::OriginTime;
	EXPECT_EQ(16, OriginDiff(OriginTime{5, 0}, OriginTime{4, 0}));
	EXPECT_EQ(-3, OriginDiff(OriginTime{4, 13}, OriginTime{5, 0}));
	EXPECT_EQ(33, OriginDiff(OriginTime{1, 1}, OriginTime{0xffffffffu, 0}));
	const OriginTime back = OriginAdd(OriginTime{0, 2}, -5);
	EXPECT_EQ(0xffffffffu, back.tick);
	EXPECT_EQ(13, back.fraction);
	const OriginTime forward = OriginAdd(OriginTime{7, 15}, 1);
	EXPECT_EQ(8u, forward.tick);
	EXPECT_EQ(0, forward.fraction);
}

TEST_F(EcsPresentation, OwnerStateIsPresentedAtASteadySpeedDespiteUplinkJitter)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	// The owner's datagrams take 10 to 40 ms (1 to 4 ticks) to reach the server.
	SimulatedNetwork::LinkRule uplink;
	uplink.delayMs = 10;
	uplink.jitterMs = 30;
	net.SetLink(clients[0].peer, serverPeer, uplink);
	for (int i = 0; i < 300; ++i)
	{
		OwnerFrame(entity);
	}
	// The owner moved one unit a frame: so does what the observer presents, whenever each value
	// happened to arrive.
	const double worst = WorstStep<Pose>(observer, entity, 300, [&]
	                                     { OwnerFrame(entity); });
	EXPECT_LT(worst, 0.25);
	EXPECT_EQ(0u, ServerStats(0).originAdjusted);
}

TEST_F(EcsPresentation, ALateOwnerIsPresentedFurtherBack)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	flecs::entity local = server.entity().add<ecs::Replicated>().set(Track{});
	server.system("Advance").kind<ecs::SimulatePhase>().run([local](flecs::iter &it)
	                                                        { local.set(Track{static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1)}); });
	SimulatedNetwork::LinkRule uplink;
	uplink.delayMs = 50;
	net.SetLink(clients[0].peer, serverPeer, uplink);
	for (int i = 0; i < 400; ++i)
	{
		OwnerFrame(entity);
	}
	// Its values are 5 ticks old when they reach the server, and up to 2 more when the pass that
	// relays them reaches the observer (whole frames here): it is presented that much further back
	// (plus its interval, less the delay everything has), and what the server writes is not.
	EXPECT_NEAR(5.0 + 1.8 + 1.2 - 2.0, Remote(observer, entity).extraDelay, 1.0);
	EXPECT_NEAR(0.0, Remote(observer, local).extraDelay, 0.5);
	// What is presented is what the owner's game held at the presented time.
	const auto &timeline = observer.get<ecs::Timeline>();
	const double presentedTick = timeline.interpolationTick - Remote(observer, entity).extraDelay;
	const double ownerTickNow = static_cast<double>(server.get<ecs::ReplicationTick>().value);
	const float presented = Mirror(observer, entity).get<ecs::Interpolated<Pose>>().value.x;
	EXPECT_NEAR(now - (ownerTickNow - presentedTick), presented, 1.5);
}

TEST_F(EcsPresentation, LostOwnerUpdatesLeaveTheMotionMonotonic)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	SimulatedNetwork::LinkRule uplink;
	uplink.delayMs = 20;
	uplink.jitterMs = 10;
	uplink.lossPercent = 20;
	net.SetLink(clients[0].peer, serverPeer, uplink);
	for (int i = 0; i < 300; ++i)
	{
		OwnerFrame(entity);
	}
	float previous = Mirror(observer, entity).get<ecs::Interpolated<Pose>>().value.x;
	const float first = previous;
	for (int i = 0; i < 300; ++i)
	{
		OwnerFrame(entity);
		const float presented = Mirror(observer, entity).get<ecs::Interpolated<Pose>>().value.x;
		EXPECT_GE(presented, previous);
		EXPECT_LT(presented - previous, 3.0f);
		previous = presented;
	}
	EXPECT_NEAR(300.0f, previous - first, 6.0f);
}

TEST_F(EcsPresentation, OriginTimesOutOfBoundsAreClampedAndCounted)
{
	// Client 0's clock is wrong by 1000 ticks, forwards then backwards.
	double offset = 1000;
	AddClient({}, [&offset](flecs::world &world)
	          { world.system("Skew").kind(flecs::OnUpdate).run([&offset](flecs::iter &it)
		                                                       {
			flecs::world w = it.world();
			ecs::detail::FindState(w)->client->originClock.value += offset; }); });
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 50; ++i)
	{
		OwnerFrame(entity);
	}
	const uint64_t forwards = ServerStats(0).originAdjusted;
	EXPECT_GT(forwards, 20u);
	// The values were applied, dated no later than the pass that carried them.
	EXPECT_NEAR(now, entity.get<Pose>().x, 3.0f);
	const auto &newest = Remote(observer, entity).present.at(ecs::detail::FindState(observer)->ruleByComponent.at(observer.id<Pose>())).back();
	EXPECT_LE(newest.origin, static_cast<double>(newest.tick));
	EXPECT_GE(newest.origin, static_cast<double>(newest.tick) - 1.0);

	offset = -1000;
	for (int i = 0; i < 50; ++i)
	{
		OwnerFrame(entity);
	}
	EXPECT_GT(ServerStats(0).originAdjusted, forwards + 20);
	EXPECT_NEAR(now, entity.get<Pose>().x, 3.0f);
	// An origin time is at most ServerConfig::maxOwnerLagTicks before its pass, and never before
	// the previous one.
	const auto &list = Remote(observer, entity).present.at(ecs::detail::FindState(observer)->ruleByComponent.at(observer.id<Pose>()));
	EXPECT_GE(list.back().origin, static_cast<double>(list.back().tick) - 32.0);
	for (std::size_t i = 1; i < list.size(); ++i)
	{
		EXPECT_GT(list[i].origin, list[i - 1].origin);
	}
}

TEST_F(EcsPresentation, ValuesWithoutAnOwnerClockAreDatedByTheServer)
{
	// Client 0 has no origin clock (as before its timeline is known).
	AddClient({}, [](flecs::world &world)
	          { world.system("NoClock").kind(flecs::OnUpdate).run([](flecs::iter &it)
		                                                          {
			flecs::world w = it.world();
			ecs::detail::FindState(w)->client->originClock.started = false; }); });
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 50; ++i)
	{
		OwnerFrame(entity);
	}
	EXPECT_NEAR(now, entity.get<Pose>().x, 3.0f);
	const auto &newest = Remote(observer, entity).present.at(ecs::detail::FindState(observer)->ruleByComponent.at(observer.id<Pose>())).back();
	EXPECT_DOUBLE_EQ(static_cast<double>(newest.tick), newest.origin);
	EXPECT_EQ(0u, ServerStats(0).originAdjusted);
}

TEST_F(EcsPresentation, AServerWriteIsDatedByTheServer)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	SimulatedNetwork::LinkRule uplink;
	uplink.delayMs = 30;
	net.SetLink(clients[0].peer, serverPeer, uplink);
	for (int i = 0; i < 100; ++i)
	{
		OwnerFrame(entity);
	}
	const uint32_t rule = ecs::detail::FindState(observer)->ruleByComponent.at(observer.id<Pose>());
	{
		const auto &newest = Remote(observer, entity).present.at(rule).back();
		EXPECT_LT(newest.origin, static_cast<double>(newest.tick) - 2.0); // the owner's, three ticks old
	}
	// The owner goes quiet (its last updates land) and the server moves the entity (a teleport by
	// a script).
	Frames(20);
	entity.set(Pose{-500});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(observer, entity).get<Pose>().x == -500; }));
	const auto &newest = Remote(observer, entity).present.at(rule).back();
	EXPECT_DOUBLE_EQ(static_cast<double>(newest.tick), newest.origin);
}

TEST_F(EcsPresentation, ANewOwnerWhoseClockIsBehindIsNotHeldBack)
{
	// Client 0 dates its values as late as the server allows; client 1 is honest, behind a slow
	// uplink: its origin times are older than the last ones client 0 gave.
	AddClient({}, [](flecs::world &world)
	          { world.system("Ahead").kind(flecs::OnUpdate).run([](flecs::iter &it)
		                                                        {
			flecs::world w = it.world();
			ecs::detail::FindState(w)->client->originClock.value += 4; }); });
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	SimulatedNetwork::LinkRule uplink;
	uplink.delayMs = 40;
	net.SetLink(clients[1].peer, serverPeer, uplink);
	for (int i = 0; i < 60; ++i)
	{
		OwnerFrame(entity);
	}
	entity.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(*clients[1].world, entity).has<ecs::Controlled>(); }));
	for (int i = 0; i < 100; ++i)
	{
		OwnerFrame(entity, 1);
	}
	EXPECT_EQ(0u, ServerStats(1).originAdjusted);
	const auto &newest = Remote(observer, entity).present.at(ecs::detail::FindState(observer)->ruleByComponent.at(observer.id<Pose>())).back();
	EXPECT_NEAR(static_cast<double>(newest.tick) - 5.0, newest.origin, 1.5); // its uplink, and a frame
	EXPECT_NEAR(now, entity.get<Pose>().x, 6.0f);
}

TEST_F(EcsPresentation, AMalformedOwnerUpdateIsRejected)
{
	AddClient();
	flecs::entity entity = AddOwned();
	const uint64_t before = ServerStats(0).rejected;
	// An owner update that says it has an origin time and ends there.
	BitStream truncated;
	ecs::detail::BeginRecord(truncated, ecs::detail::Kind::OwnerUpdate);
	truncated.Write(static_cast<uint32_t>(1000));
	truncated.Write(true);
	truncated.Write(static_cast<uint16_t>(7));
	clients[0].peer->Send(&truncated, Priority::High, Reliability::Reliable, 0, serverPeer->GetMyGUID(), false);
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerStats(0).rejected > before; }));
	// The connection and the entity are as they were.
	OwnerFrame(entity);
	Frames(20);
	EXPECT_NEAR(now, entity.get<Pose>().x, 0.5f);
}

TEST_F(EcsPresentation, TheInterpolationClockNeverStepsUnderDownlinkJitter)
{
	flecs::entity mover = server.entity().add<ecs::Replicated>().set(Track{});
	server.system("Advance").kind<ecs::SimulatePhase>().run([mover](flecs::iter &it)
	                                                        { mover.set(Track{static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1)}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, mover); }));
	SimulatedNetwork::LinkRule downlink;
	downlink.delayMs = 20;
	downlink.jitterMs = 30;
	net.SetLink(serverPeer, clients[0].peer, downlink);
	Frames(300);
	const uint32_t resyncs = client.get<ecs::Timeline>().resyncs;
	double previous = client.get<ecs::Timeline>().interpolationTick;
	for (int i = 0; i < 500; ++i)
	{
		Frame();
		const auto &timeline = client.get<ecs::Timeline>();
		// One tick a frame, within the slew (and what the measured tick length varies by).
		EXPECT_NEAR(1.0, timeline.interpolationTick - previous, 0.08);
		EXPECT_NEAR(1.0, timeline.interpolationScale, 0.0501);
		EXPECT_LT(timeline.interpolationTick, timeline.serverTick);
		previous = timeline.interpolationTick;
	}
	EXPECT_EQ(resyncs, client.get<ecs::Timeline>().resyncs);
}

TEST_F(EcsPresentation, AnEntitySentEveryFourthTickMovesAtASteadySpeed)
{
	flecs::entity slow = server.entity().add<ecs::Replicated>().set(Track{}).set(ecs::SendInterval{4});
	flecs::entity fast = server.entity().add<ecs::Replicated>().set(Track{});
	server.system("Advance").kind<ecs::SimulatePhase>().run([slow, fast](flecs::iter &it)
	                                                        {
		const float tick = static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1);
		slow.set(Track{tick});
		fast.set(Track{tick}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, slow) && Spawned(client, fast); }));
	Frames(300);
	EXPECT_LT(WorstStep<Track>(client, slow, 200, [&]
	                           { Frame(); }),
	          0.15);
	// It is presented further back, by what its interval needs; the other is not delayed for it.
	const auto &timeline = client.get<ecs::Timeline>();
	EXPECT_NEAR(1.2 * 4 - 2.0, Remote(client, slow).extraDelay, 0.5);
	EXPECT_NEAR(timeline.interpolationTick - Remote(client, slow).extraDelay, Mirror(client, slow).get<ecs::Interpolated<Track>>().value.x, 0.5);
	EXPECT_NEAR(0.0, Remote(client, fast).extraDelay, 0.3);
	EXPECT_NEAR(timeline.interpolationTick, Mirror(client, fast).get<ecs::Interpolated<Track>>().value.x, 0.5);
}

TEST_F(EcsPresentation, AMoveAfterARestTakesItsOwnTimeOnly)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(200); // at rest
	entity.set(Track{100});
	// Nothing is presented of the move until its time, then the whole of it: not the long rest
	// with a little of the move every frame, nor most of the move at once when it is first known.
	std::vector<float> moving;
	for (int i = 0; i < 40; ++i)
	{
		Frame();
		const float presented = Mirror(client, entity).get<ecs::Interpolated<Track>>().value.x;
		if (presented > 0 && presented < 100)
		{
			moving.push_back(presented);
		}
	}
	EXPECT_FLOAT_EQ(100, Mirror(client, entity).get<ecs::Interpolated<Track>>().value.x);
	ASSERT_FALSE(moving.empty());
	EXPECT_LE(moving.size(), 3u);
	EXPECT_LT(moving.front(), 75.0f);
}

TEST_F(EcsPresentation, ATeleportShowsNothingInBetween)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Warp{0});
	server.system("Creep").kind<ecs::SimulatePhase>().run([entity](flecs::iter &)
	                                                      { entity.set(Warp{entity.get<Warp>().x + 0.5f}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	const float before = entity.get<Warp>().x;
	entity.set(Warp{before + 1000});
	bool arrived = false;
	for (int i = 0; i < 40; ++i)
	{
		Frame();
		const float presented = Mirror(client, entity).get<ecs::Interpolated<Warp>>().value.x;
		// Either side of the teleport, creeping: never the way between.
		EXPECT_TRUE(presented < before + 30 || presented > before + 990) << presented;
		arrived = arrived || presented > before + 990;
	}
	EXPECT_TRUE(arrived);
}

TEST_F(EcsPresentation, AGroupOfDeferredDespawnsKeepsOnlyThoseStillWaitingInOrder)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced(); }));
	auto &queue = Internal(client).despawning;
	std::vector<flecs::entity> mirrors;
	for (uint64_t id = 1; id <= 6; ++id)
	{
		mirrors.push_back(client.entity());
		auto &entry = queue.emplace_back();
		entry.networkId = id;
		entry.remote.local = mirrors.back().id();
		entry.at = client.get<ecs::Timeline>().serverTick + (id % 2 == 0 ? 5.0 : -10000.0);
	}
	Frame();
	ASSERT_EQ(3u, queue.size());
	for (std::size_t i = 0; i < queue.size(); ++i)
	{
		EXPECT_EQ(2 * i + 2, queue[i].networkId);
		EXPECT_FALSE(mirrors[2 * i].is_alive());
		EXPECT_TRUE(mirrors[2 * i + 1].is_alive());
	}
	Frames(30);
	EXPECT_TRUE(queue.empty());
}

TEST_F(EcsPresentation, ADespawnWaitsForWhatIsPresented)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{});
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity](flecs::iter &it)
	                                                        {
		if (entity.is_alive()){
			entity.set(Track{static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1)});
} });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	const uint32_t despawnTick = server.get<ecs::ReplicationTick>().value + 1;
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	// The server's entity is gone for the client, but what it presents has not reached that yet.
	ASSERT_TRUE(mirror.is_alive());
	EXPECT_TRUE(mirror.has<ecs::Despawning>());
	EXPECT_EQ(0u, ecs::GetNetworkId(client, mirror).value); // it names no server entity any more
	EXPECT_EQ(1u, ClientStats(client).despawns);
	float last = mirror.get<ecs::Interpolated<Track>>().value.x;
	EXPECT_LT(last, static_cast<float>(despawnTick) - 1.0f);
	int frames = 0;
	while (mirror.is_alive() && frames < 100)
	{
		last = mirror.get<ecs::Interpolated<Track>>().value.x;
		Frame();
		++frames;
	}
	EXPECT_FALSE(mirror.is_alive());
	EXPECT_LT(frames, 10);
	// It was presented up to its last value.
	EXPECT_NEAR(static_cast<float>(despawnTick) - 1.0f, last, 1.0f);
}

TEST_F(EcsPresentation, AnEntityThatIsNotInterpolatedDespawnsAtOnce)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Plain{1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	EXPECT_FALSE(mirror.is_alive());
}

TEST_F(EcsPresentation, AnEntityBackInViewReplacesItsWaitingDespawn)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity first = Mirror(client, entity);
	// Out of the client's view and back in the next tick: the despawn is still waiting.
	entity.add<ecs::HiddenFrom>(ClientEntity(0));
	Frame();
	entity.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity) && Mirror(client, entity) != first; }));
	EXPECT_FALSE(first.is_alive());
	EXPECT_FALSE(Mirror(client, entity).has<ecs::Despawning>());
	EXPECT_TRUE(Internal(client).despawning.empty());
}

TEST_F(EcsPresentation, StoppingTheClientDropsWaitingDespawns)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	ASSERT_TRUE(mirror.is_alive());
	client.remove<ecs::Client>();
	client.progress();
	EXPECT_FALSE(mirror.is_alive());
}

TEST_F(EcsPresentation, LosingTheConnectionDropsWaitingDespawns)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	ASSERT_TRUE(mirror.is_alive());
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::ClientStatus>().state == ecs::ClientStatus::State::Disconnected; }));
	EXPECT_FALSE(mirror.is_alive());
	EXPECT_TRUE(Internal(client).despawning.empty());
}

TEST_F(EcsPresentation, AGameDeletingAWaitingDespawnIsForgotten)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	ASSERT_TRUE(mirror.is_alive());
	ASSERT_EQ(1u, Internal(client).despawning.size());
	mirror.destruct();
	Frames(3);
	EXPECT_TRUE(Internal(client).despawning.empty());
	EXPECT_TRUE(Authorized(client));
}

// A client presenting further back than the values it keeps never reaches the despawn: the
// entity goes once the despawn is older than that history.
TEST_F(EcsPresentation, AWaitingDespawnWhatIsPresentedCannotReachEndsAnyway)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	ecs::ClientConfig config;
	config.interpolationDelayTicks = 300;
	config.historyCapacity = 64;
	flecs::world &client = AddClient(config);
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	Frames(30);
	EXPECT_TRUE(mirror.is_alive());
	Frames(60);
	EXPECT_FALSE(mirror.is_alive());
}

// A despawn dated far from the client's clock (a server whose tick jumped) is not waited for.
TEST_F(EcsPresentation, ADespawnDatedFarAheadIsNotWaitedFor)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	ASSERT_EQ(1u, Internal(client).despawning.size());
	Internal(client).despawning[0].at += 1'000'000;
	Frames(2);
	EXPECT_FALSE(mirror.is_alive());
}

// The client that owned an entity sees it from its new owner like any other observer.
TEST_F(EcsPresentation, AnEntityThisClientNoLongerControlsIsPresentedFromItsNewOwner)
{
	flecs::world &first = AddClient();
	AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 60; ++i)
	{
		OwnerFrame(entity);
	}
	entity.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(*clients[1].world, entity).has<ecs::Controlled>(); }));
	flecs::entity mirror = Mirror(first, entity);
	EXPECT_FALSE(mirror.has<ecs::Controlled>());
	for (int i = 0; i < 80; ++i)
	{
		OwnerFrame(entity, 1);
	}
	float previous = mirror.get<ecs::Interpolated<Pose>>().value.x;
	for (int i = 0; i < 60; ++i)
	{
		OwnerFrame(entity, 1);
		const float x = mirror.get<ecs::Interpolated<Pose>>().value.x;
		EXPECT_NEAR(1.0f, x - previous, 0.25f) << "frame " << i;
		previous = x;
	}
	EXPECT_NEAR(now - 5.0f, previous, 3.0f);
}

// An entity owned by client 0, whose game moves it one unit a frame and writes Coast; client 1
// observes. The owner's uplink can go dark: its values are lost while its game goes on. (An
// owner whose game stops writing says so: its last value is sent again with a later origin
// time, and nothing is extrapolated.)
class EcsExtrapolation : public EcsPresentation
{
protected:
	flecs::entity entity;
	flecs::world *observer = nullptr;

	void Uplink(bool up)
	{
		SimulatedNetwork::LinkRule rule;
		rule.dark = !up;
		net.SetLink(clients[0].peer, serverPeer, rule);
	}

	void Begin()
	{
		AddClient();
		observer = &AddClient();
		entity = server.entity().add<ecs::Replicated>().set(Coast{0, "coasting"});
		ASSERT_TRUE(RunUntil([&]
		                     { return Synced() && Spawned(*clients[0].world, entity) && Spawned(*observer, entity); }));
		entity.add<ecs::OwnedBy>(ClientEntity(0));
		ASSERT_TRUE(RunUntil([&]
		                     { return Mirror(*clients[0].world, entity).has<ecs::Controlled>(); }));
		for (int i = 0; i < 100; ++i)
		{
			Step();
		}
	}

	void Step()
	{
		now += 1;
		Mirror(*clients[0].world, entity).set(Coast{now, "coasting"});
		Frame();
	}

	float Shown() { return Mirror(*observer, entity).get<ecs::Interpolated<Coast>>().value.x; }

	ecs::Presentation How() { return Mirror(*observer, entity).get<ecs::Presentation>(); }
};

TEST_F(EcsExtrapolation, ValuesLostForAFewTicksAreNotSeen)
{
	ASSERT_NO_FATAL_FAILURE(Begin());
	// Three frames of values lost, then the motion goes on from where the game is by then.
	float previous = Shown();
	bool extrapolated = false;
	for (int i = 0; i < 40; ++i)
	{
		Uplink(i < 5 || i >= 8);
		Step();
		const float shown = Shown();
		EXPECT_NEAR(1.0f, shown - previous, 0.35f) << "frame " << i;
		previous = shown;
		extrapolated = extrapolated || How().extrapolatedTicks > 0;
	}
	EXPECT_TRUE(extrapolated);
	EXPECT_GT(ClientStats(*observer).presentedExtrapolated, 0u);
}

TEST_F(EcsExtrapolation, AStalledEntityGoesOnForItsLimitThenComesBack)
{
	ASSERT_NO_FATAL_FAILURE(Begin());
	Uplink(false);
	float last = 0, furthest = Shown(), previous = Shown();
	for (int i = 0; i < 30; ++i)
	{
		Step();
		if (i == 5)
		{
			last = entity.get<Coast>().x; // the last value that got through
		}
		const float shown = Shown();
		EXPECT_LE(std::fabs(shown - previous), 1.3f) << "frame " << i; // out and back at its speed
		previous = shown;
		furthest = std::max(furthest, shown);
	}
	EXPECT_GT(furthest, last + 3.0f);
	EXPECT_LE(furthest, last + 4.01f);
	EXPECT_NEAR(last, Shown(), 0.01f);
	EXPECT_EQ(0.0f, How().extrapolatedTicks);
	EXPECT_GT(How().staleTicks, 8.0f);

	// It moves again, 30 units from where it stopped: what is shown blends there, in no single step.
	Uplink(true);
	bool blended = false;
	float largest = 0;
	for (int i = 0; i < 30; ++i)
	{
		Step();
		const float shown = Shown();
		largest = std::max(largest, std::fabs(shown - previous));
		previous = shown;
		blended = blended || How().blending;
	}
	EXPECT_TRUE(blended);
	EXPECT_LT(largest, 24.0f);
	EXPECT_FALSE(How().blending);
	EXPECT_EQ(0.0f, How().staleTicks);
	EXPECT_NEAR(now - 4.0f, Shown(), 3.0f);
}

// An owner whose clock stops a little ahead of the server: once the server's tick passes it,
// each origin time is pushed 1/16 tick past the last, so consecutive values a whole frame's
// movement apart look 1/16 tick apart.
TEST_F(EcsExtrapolation, ValuesTooCloseInTimeGiveNoDirection)
{
	ASSERT_NO_FATAL_FAILURE(Begin());
	const double stopped = Internal(*clients[0].world).originClock.value + 6;
	clients[0].world->system("Stopped").kind(flecs::OnUpdate).run([stopped](flecs::iter &it)
	                                                              {
		flecs::world w = it.world();
		ecs::detail::FindState(w)->client->originClock.value = stopped; });
	const uint64_t adjusted = ServerStats(0).originAdjusted;
	float furthest = 0, newest = 0;
	for (int i = 0; i < 30; ++i)
	{
		// Its values stop arriving two frames after the server began pushing its times.
		if (ServerStats(0).originAdjusted > adjusted + 8)
		{
			Uplink(false);
		}
		else
		{
			newest = now;
		}
		Step();
		furthest = std::max(furthest, Shown());
	}
	EXPECT_GT(ServerStats(0).originAdjusted, adjusted + 8);
	EXPECT_LE(furthest, newest + 4.5f);
}

// An owner whose clock runs fast for a frame: its last value is dated a quarter tick after the one
// before it, though the game moved it a whole step. It goes on at most ExtrapolateFor's 4 steps,
// not 4 ticks at four times its speed.
TEST_F(EcsExtrapolation, AQuarterTickStepIsNotExtrapolatedAtFourTimesItsSpeed)
{
	ASSERT_NO_FATAL_FAILURE(Begin());
	double dated = 0;
	DriveOriginClock(0, dated);
	dated -= 2;
	for (int i = 0; i < 40; ++i)
	{
		dated += 1;
		Step();
	}
	dated += 0.25;
	Step();
	const float last = now;
	Frame(); // its value goes out
	Uplink(false);
	float furthest = Shown();
	for (int i = 0; i < 30; ++i)
	{
		Step();
		furthest = std::max(furthest, Shown());
	}
	EXPECT_GT(furthest, last + 1.0f); // it is extrapolated
	EXPECT_LE(furthest, last + 4.01f);
	EXPECT_NEAR(last, Shown(), 0.01f);
}

// What is shown past a component's range (extrapolated there) is where its blend starts from.
TEST_F(EcsExtrapolation, ABlendStartsFromWhatWasShownEvenOutOfRange)
{
	now = 900;
	ASSERT_NO_FATAL_FAILURE(Begin()); // 100 frames: at 1000, where the range ends
	Uplink(false);
	float furthest = 0;
	for (int i = 0; i < 4; ++i)
	{
		Step();
		furthest = std::max(furthest, Shown());
	}
	ASSERT_GT(furthest, 1000.5f); // shown out of the range, and going further
	Uplink(true);
	bool blended = false;
	for (int i = 0; i < 20 && !blended; ++i)
	{
		Step();
		blended = How().blending;
		if (blended)
		{
			EXPECT_GT(Shown(), 1001.2f); // most of the way out still, not cut to the range
		}
	}
	EXPECT_TRUE(blended);
}

// The server's tick wraps: the interpolation clock is set to it, and entities go on from their
// newest values, placed.
TEST_F(EcsPresentation, TheTickWrappingRestartsThePresentation)
{
	ecs::detail::FindState(server)->server->tick = 0xffffffffu - 250;
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{}).set(ecs::SendInterval{4});
	float value = 0;
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity, &value](flecs::iter &)
	                                                        { entity.set(Track{value += 1}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	flecs::entity mirror = Mirror(client, entity);
	// Across the wrap.
	ASSERT_TRUE(RunUntil([&]
	                     { return server.get<ecs::ReplicationTick>().value < 1000 && server.get<ecs::ReplicationTick>().value > 100; }));
	ASSERT_TRUE(Authorized(client));
	EXPECT_EQ(1u, client.get<ecs::Timeline>().interpolationResyncs);
	EXPECT_EQ(2u, ClientStats(client).presentedSnaps); // its first value, and the one after the wrap
	float previous = mirror.get<ecs::Interpolated<Track>>().value.x;
	for (int i = 0; i < 40; ++i)
	{
		Frame();
		const float shown = mirror.get<ecs::Interpolated<Track>>().value.x;
		EXPECT_NEAR(1.0f, shown - previous, 0.25f) << "frame " << i;
		previous = shown;
	}
	EXPECT_NEAR(value - 7.0f, previous, 4.0f);
	EXPECT_GT(mirror.get<ecs::Presentation>().delayTicks, 1.0f); // its delay is measured again
}

// The server's game hitches, then runs the ticks it missed at once: for the client the server's
// tick stands still, then jumps ahead of where its estimate has it.
TEST_F(EcsPresentation, AServerCatchingUpItsTicksAtOnceRestartsThePresentation)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{});
	float value = 0;
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity, &value](flecs::iter &)
	                                                        { entity.set(Track{value += 1}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	const uint32_t resyncs = client.get<ecs::Timeline>().interpolationResyncs;
	for (int burst = 0; burst < 60; ++burst)
	{
		server.progress();
	}
	Frames(20);
	EXPECT_EQ(resyncs + 1, client.get<ecs::Timeline>().interpolationResyncs);
	ASSERT_TRUE(Authorized(client));
	float previous = mirror.get<ecs::Interpolated<Track>>().value.x;
	for (int i = 0; i < 60; ++i)
	{
		Frame();
		const float shown = mirror.get<ecs::Interpolated<Track>>().value.x;
		EXPECT_NEAR(1.0f, shown - previous, 0.25f) << "frame " << i;
		EXPECT_LE(shown, value);
		previous = shown;
	}
	EXPECT_NEAR(value - 3.0f, previous, 3.0f);
}

// The server stops for a while (a long frame) and goes on from the tick it was at: the client's
// estimate ran ahead of it.
TEST_P(EcsServerHitch, AServerStandingStillRestartsThePresentation)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{});
	float value = 0;
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity, &value](flecs::iter &)
	                                                        { entity.set(Track{value += 1}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	const uint32_t resyncs = client.get<ecs::Timeline>().interpolationResyncs;
	for (int i = 0; i < GetParam(); ++i)
	{
		net.Step(frameMs);
		client.progress();
		EXPECT_LE(mirror.get<ecs::Interpolated<Track>>().value.x, value) << "frame " << i; // nothing made up
	}
	Frames(20);
	EXPECT_EQ(resyncs + 1, client.get<ecs::Timeline>().interpolationResyncs);
	ASSERT_TRUE(Authorized(client));
	float previous = mirror.get<ecs::Interpolated<Track>>().value.x;
	for (int i = 0; i < 60; ++i)
	{
		Frame();
		const float shown = mirror.get<ecs::Interpolated<Track>>().value.x;
		EXPECT_NEAR(1.0f, shown - previous, 0.25f) << "frame " << i;
		EXPECT_LE(shown, value);
		previous = shown;
	}
	EXPECT_NEAR(value - 3.0f, previous, 3.0f);
}

// Past 32 ticks the first tick received tells; under it, ticks that stay behind do.
INSTANTIATE_TEST_SUITE_P(Ticks, EcsServerHitch, ::testing::Values(20, 60));

// One datagram held back on the way, the ones after it lost: its tick is far behind where the
// server is by then, and that is the network's doing, not the server's.
TEST_F(EcsPresentation, ALoneLateDatagramIsNotAServerStandingStill)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{});
	float value = 0;
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity, &value](flecs::iter &)
	                                                        { entity.set(Track{value += 1}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	const uint32_t resyncs = client.get<ecs::Timeline>().interpolationResyncs;
	const uint32_t before = client.get<ecs::Timeline>().latestServerTick;
	SimulatedNetwork::LinkRule downlink;
	downlink.delayMs = 150;
	net.SetLink(serverPeer, clients[0].peer, downlink);
	Frame();
	downlink.dark = true;
	net.SetLink(serverPeer, clients[0].peer, downlink);
	Frames(16);
	EXPECT_EQ(before + 1, client.get<ecs::Timeline>().latestServerTick); // it came, alone
	EXPECT_EQ(1u, Internal(client).lateFrames);
	net.SetLink(serverPeer, clients[0].peer, SimulatedNetwork::LinkRule{});
	Frames(60);
	EXPECT_EQ(resyncs, client.get<ecs::Timeline>().interpolationResyncs);
	EXPECT_EQ(0u, Internal(client).lateFrames);
	EXPECT_NEAR(10.0, client.get<ecs::Timeline>().tickMs, 0.05);
	EXPECT_NEAR(static_cast<double>(server.get<ecs::ReplicationTick>().value), client.get<ecs::Timeline>().serverTick, 1.5);
}

// The last change of a value comes in the ticks a server runs at once, far past where the client
// has the server: it is what is shown.
TEST_F(EcsPresentation, TheValueAServerCatchingUpEndsOnIsShown)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{});
	float value = 0;
	bool moving = true;
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity, &value, &moving](flecs::iter &)
	                                                        {
		if (moving){
			entity.set(Track{value += 1});
} });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	// More ticks than the values kept, and only the last of them gets through.
	SimulatedNetwork::LinkRule downlink;
	downlink.dark = true;
	net.SetLink(serverPeer, clients[0].peer, downlink);
	for (int burst = 0; burst < 99; ++burst)
	{
		server.progress();
	}
	net.SetLink(serverPeer, clients[0].peer, SimulatedNetwork::LinkRule{});
	server.progress();
	moving = false;
	Frames(3); // before the server says the value again
	EXPECT_EQ(value, mirror.get<Track>().x);
	EXPECT_EQ(value, mirror.get<ecs::Interpolated<Track>>().value.x);
}

// An owner's value in a message from before another owner took over, arriving after: not shown.
TEST(EcsPresentationValues, AnOwnerSupersededByAnotherIsNotPresentedAgain)
{
	using namespace ecs::detail;
	using namespace ecs::detail::ecs_client_detail;
	ClientSide client;
	RemoteEntity remote;
	for (uint32_t i = 0; i < 10; ++i)
	{
		RecordPresent(client, remote, 0, 1, Lanes{}, 100 + i, 98.0 + i, true, true);
	}
	RecordPresent(client, remote, 0, 1, Lanes{}, 111, 100.0, true, true); // another owner, on its time base
	ASSERT_EQ(1u, client.stats.presentedHandoffs);
	ASSERT_EQ(100.0, remote.present[0].back().origin);
	RecordPresent(client, remote, 0, 1, Lanes{}, 110, 108.0, true, false); // the first owner's, late
	EXPECT_EQ(100.0, remote.present[0].back().origin);
	RecordPresent(client, remote, 0, 1, Lanes{}, 112, 101.0, true, true); // the new owner goes on
	EXPECT_EQ(101.0, remote.present[0].back().origin);
	EXPECT_EQ(4u, remote.present[0].size());
	EXPECT_EQ(1u, client.stats.presentedHandoffs);
}

// A value far past where the client has the server: kept when its message is the server's
// newest (the server ran ahead), dropped when it is not (a datagram from before the tick wrapped).
TEST(EcsPresentationValues, AValueFarAheadIsKeptWhenItsMessageIsTheNewest)
{
	using namespace ecs::detail;
	using namespace ecs::detail::ecs_client_detail;
	ClientSide client;
	client.tickMs = 10;
	client.timelineSamples = 100;
	client.lastSampleTick = 100;
	client.anchorTick = 100;
	client.anchorMs = static_cast<double>(GetTimeUS()) / 1000.0;
	RemoteEntity remote;
	RecordPresent(client, remote, 0, 1, Lanes{}, 100, 100.0, false, true);
	RecordPresent(client, remote, 0, 1, Lanes{}, 300, 300.0, false, true);
	ASSERT_EQ(2u, remote.present[0].size());
	EXPECT_EQ(300.0, remote.present[0].back().origin);
	RecordPresent(client, remote, 0, 1, Lanes{}, 0xfffffff0u, 4294967280.0, false, false);
	EXPECT_EQ(2u, remote.present[0].size());
}

// An origin time at the message's own tick is still the owner's.
TEST(EcsOriginTime, AnAgeOfZeroIsStillAnOriginTime)
{
	using namespace ecs::detail;
	using namespace ecs::detail::ecs_client_detail;
	BitStream stream;
	WriteOriginAge(stream, 0);
	WriteOriginAge(stream, -1);
	WriteOriginAge(stream, 24);
	double origin = 0;
	bool dated = false;
	ASSERT_TRUE(ReadOrigin(stream, 500, origin, dated));
	EXPECT_TRUE(dated);
	EXPECT_EQ(500.0, origin);
	ASSERT_TRUE(ReadOrigin(stream, 500, origin, dated));
	EXPECT_FALSE(dated);
	EXPECT_EQ(500.0, origin);
	ASSERT_TRUE(ReadOrigin(stream, 500, origin, dated));
	EXPECT_TRUE(dated);
	EXPECT_EQ(498.5, origin);
}

// An entity kept until its despawn is presented names itself in a value: it is not made anew.
TEST_F(EcsPresentation, AnEntityKeptForItsDespawnStillNamesItself)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>();
	entity.set(Tether{0, entity.id()});
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity](flecs::iter &)
	                                                        {
		if (entity.is_alive()){
			entity.set(Tether{entity.get<Tether>().x + 1, entity.id()});
} });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	ASSERT_EQ(mirror.id(), mirror.get<Tether>().to);
	ASSERT_EQ(mirror.id(), mirror.get<ecs::Interpolated<Tether>>().value.to);
	const std::size_t known = Internal(client).remote.size();
	entity.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return ecs::FindRemote(client, id) == 0; }));
	ASSERT_TRUE(mirror.is_alive());
	int kept = 0;
	while (mirror.is_alive() && kept < 100)
	{
		EXPECT_EQ(mirror.id(), mirror.get<ecs::Interpolated<Tether>>().value.to);
		EXPECT_EQ(0u, ecs::FindRemote(client, id));
		EXPECT_EQ(known - 1, Internal(client).remote.size());
		Frame();
		++kept;
	}
	EXPECT_GT(kept, 1);
	EXPECT_FALSE(mirror.is_alive());
	EXPECT_EQ(known - 1, Internal(client).remote.size());
}

// A client given an entity it was shown: what said how it was shown is gone with the showing.
TEST_F(EcsPresentation, PresentationIsDroppedByTheClientThatTakesControl)
{
	AddClient();
	flecs::world &other = AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 40; ++i)
	{
		OwnerFrame(entity);
	}
	flecs::entity mirror = Mirror(other, entity);
	ASSERT_TRUE(mirror.has<ecs::Presentation>());
	entity.add<ecs::OwnedBy>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return mirror.has<ecs::Controlled>(); }));
	Frames(5);
	EXPECT_FALSE(mirror.has<ecs::Presentation>());
}

// An owner update whose second value does not parse: the first was set, and is dated by it.
TEST_F(EcsPresentation, AnOwnerUpdateCutShortStillDatesWhatItSet)
{
	using namespace ecs::detail;
	AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 20; ++i)
	{
		OwnerFrame(entity);
	}
	auto state = FindState(server);
	const auto &record = state->server->entities.at(entity.id());
	uint64_t poseRule = 0, coastRule = 0;
	for (uint32_t i = 0; i < state->rules.size(); ++i)
	{
		if (state->rules[i].value.id == server.id<Pose>())
		{
			poseRule = i;
		}
		if (state->rules[i].value.id == server.id<Coast>())
		{
			coastRule = i;
		}
	}
	const uint32_t stampTick = state->server->tick;
	const uint64_t rejected = ServerStats(0).rejected;
	BitStream update, payload, garbage;
	BeginRecord(update, Kind::OwnerUpdate);
	update.Write(static_cast<uint32_t>(record.lastOwnerSeq + 1000));
	update.Write(true);
	update.Write(stampTick);
	WriteBitsU(update, 5, OriginFractionBits);
	WriteVarUInt(update, 1);
	WriteNetworkId(update, entity.get<ecs::NetworkId>().value);
	update.Write(record.epoch);
	WriteVarUInt(update, 2);
	const Pose pose{777};
	WriteValue(state->rules[poseRule].value, &pose, payload, ecs::WriteContext{server.c_ptr(), stampTick});
	WriteVarUInt(update, poseRule);
	WriteFramed(update, payload);
	WriteVarUInt(update, coastRule);
	WriteFramed(update, garbage); // a value that is not there
	clients[0].peer->Send(&update, Priority::High, Reliability::Reliable, 0, serverPeer->GetMyGUID(), false);
	// The owner's game says nothing more: only the server runs.
	for (int i = 0; i < 20 && ServerStats(0).rejected == rejected; ++i)
	{
		net.Step(frameMs);
		server.progress();
	}
	ASSERT_EQ(rejected + 1, ServerStats(0).rejected);
	EXPECT_EQ(777.0f, entity.get<Pose>().x);
	ASSERT_TRUE(record.hasOrigin);
	EXPECT_EQ(stampTick, record.origin.tick);
	EXPECT_EQ(5u, record.origin.fraction);
}

// An owner's write names its entity by index and generation: one for the entity that had the index
// before, or will have it next, sets nothing.
TEST_F(EcsPresentation, AnOwnerUpdateForAnotherGenerationOfTheIndexSetsNothing)
{
	using namespace ecs::detail;
	AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 20; ++i)
	{
		OwnerFrame(entity);
	}
	auto state = FindState(server);
	const auto &record = state->server->entities.at(entity.id());
	uint64_t poseRule = 0;
	for (uint32_t i = 0; i < state->rules.size(); ++i)
	{
		if (state->rules[i].value.id == server.id<Pose>())
		{
			poseRule = i;
		}
	}
	const ecs::NetworkId id = entity.get<ecs::NetworkId>();
	auto send = [&](ecs::NetworkId named, float x, uint32_t sequence)
	{
		BitStream update, payload;
		BeginRecord(update, Kind::OwnerUpdate);
		update.Write(sequence);
		update.Write(false);
		WriteVarUInt(update, 1);
		WriteNetworkId(update, named.value);
		update.Write(record.epoch);
		WriteVarUInt(update, 1);
		const Pose pose{x};
		WriteValue(state->rules[poseRule].value, &pose, payload, ecs::WriteContext{server.c_ptr(), state->server->tick});
		WriteVarUInt(update, poseRule);
		WriteFramed(update, payload);
		clients[0].peer->Send(&update, Priority::High, Reliability::Reliable, 0, serverPeer->GetMyGUID(), false);
	};
	const uint64_t refused = ServerStats(0).ownerWritesRefused;
	send(ecs::NetworkId::Of(id.Index(), id.Generation() + 1), 555, record.lastOwnerSeq + 1000);
	for (int i = 0; i < 20 && ServerStats(0).ownerWritesRefused == refused; ++i)
	{
		net.Step(frameMs);
		server.progress();
	}
	EXPECT_EQ(refused + 1, ServerStats(0).ownerWritesRefused);
	EXPECT_NE(555.0f, entity.get<Pose>().x);
	// The same write, naming the entity itself.
	send(id, 777, record.lastOwnerSeq + 2000);
	for (int i = 0; i < 20 && entity.get<Pose>().x != 777.0f; ++i)
	{
		net.Step(frameMs);
		server.progress();
	}
	EXPECT_EQ(777.0f, entity.get<Pose>().x);
}

// A long frame passes several values at once, a teleport among them.
TEST_F(EcsPresentation, ATeleportPassedInALongFrameIsStillPlaced)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Warp{0});
	server.system("Creep").kind<ecs::SimulatePhase>().run([entity](flecs::iter &)
	                                                      { entity.set(Warp{entity.get<Warp>().x + 0.5f}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	const float before = entity.get<Warp>().x;
	// The client's game hitches for 6 ticks; the teleport happens early in them.
	for (int i = 0; i < 6; ++i)
	{
		if (i == 1)
		{
			entity.set(Warp{before + 1000});
		}
		net.Step(frameMs);
		server.progress();
	}
	const uint64_t snaps = ClientStats(client).presentedSnaps;
	int placed = 0;
	for (int i = 0; i < 10; ++i)
	{
		Frame();
		const bool across = mirror.get<ecs::Interpolated<Warp>>().value.x > before + 990;
		if (mirror.get<ecs::Presentation>().snapped)
		{
			++placed;
			EXPECT_TRUE(across);
		}
		else if (placed == 0)
		{
			EXPECT_FALSE(across) << "frame " << i; // never across without being told
		}
	}
	EXPECT_EQ(1, placed);
	EXPECT_EQ(snaps + 1, ClientStats(client).presentedSnaps);
}

TEST_F(EcsPresentation, ASmoothPathBendsThroughItsValues)
{
	// A circle of radius 100, a value every fourth tick 0.4 rad apart: chords cut 2 units inside.
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Curve{100, 0}).set(Straight{100, 0}).set(ecs::SendInterval{4});
	server.system("Turn").kind<ecs::SimulatePhase>().run([entity](flecs::iter &it)
	                                                     {
		const float angle = static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1) * 0.1f;
		entity.set(Curve{100 * std::cos(angle), 100 * std::sin(angle)}).set(Straight{100 * std::cos(angle), 100 * std::sin(angle)}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	float curveError = 0, chordError = 0;
	for (int i = 0; i < 120; ++i)
	{
		Frame();
		const Curve curve = mirror.get<ecs::Interpolated<Curve>>().value;
		const Straight chord = mirror.get<ecs::Interpolated<Straight>>().value;
		curveError = std::max(curveError, std::fabs(std::hypot(curve.x, curve.y) - 100.0f));
		chordError = std::max(chordError, std::fabs(std::hypot(chord.x, chord.y) - 100.0f));
	}
	EXPECT_GT(chordError, 1.5f);
	EXPECT_LT(curveError, chordError * 0.25f) << curveError << " vs " << chordError;
}

// An owner whose clock runs late, then catches up: a value dated a quarter tick after the one
// before it, the next 8 ticks after it, each a step of the game further. The parabola through
// them would leave the quarter-tick step at its speed and come back from far past the newer value.
TEST_F(EcsPresentation, ASmoothPathDoesNotCurveOutOfAQuarterTickStep)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Swerve{});
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(*clients[0].world, entity) && Spawned(observer, entity); }));
	entity.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(*clients[0].world, entity).has<ecs::Controlled>(); }));
	double dated = 0;
	DriveOriginClock(0, dated);
	dated -= 8.5;
	auto step = [&](double ticks)
	{
		now += 1;
		dated += ticks;
		Mirror(*clients[0].world, entity).set(Swerve{now});
		Frame();
	};
	for (int i = 0; i < 60; ++i)
	{
		step(1);
	}
	flecs::entity mirror = Mirror(observer, entity);
	float previous = mirror.get<ecs::Interpolated<Swerve>>().value.x, highest = previous, lowest = 0;
	step(0.25);
	step(8);
	for (int i = 0; i < 40; ++i)
	{
		step(1);
		const float shown = mirror.get<ecs::Interpolated<Swerve>>().value.x;
		lowest = std::min(lowest, shown - previous);
		highest = std::max(highest, shown);
		ASSERT_LE(shown, now + 0.01f) << "frame " << i; // never past what the game wrote
		previous = shown;
	}
	EXPECT_GE(lowest, -0.01f); // never back
	EXPECT_GT(highest, now - 20.0f); // it moved on
}

TEST_F(EcsPresentation, ANewOwnerDatingItsValuesEarlierIsBlendedInto)
{
	// Client 1's clock is 12 ticks behind (a client whose estimate of server time is off): its
	// first values are dated before the last ones of client 0.
	AddClient();
	AddClient({}, [](flecs::world &world)
	          { world.system("Behind").kind(flecs::OnUpdate).run([](flecs::iter &it)
		                                                         {
			flecs::world w = it.world();
			ecs::detail::FindState(w)->client->originClock.value -= 12; }); });
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 60; ++i)
	{
		OwnerFrame(entity);
	}
	flecs::entity mirror = Mirror(observer, entity);
	entity.add<ecs::OwnedBy>(ClientEntity(1));
	float previous = mirror.get<ecs::Interpolated<Pose>>().value.x;
	float largest = 0, smallest = 0;
	bool blended = false;
	for (int i = 0; i < 100; ++i)
	{
		OwnerFrame(entity, 1);
		const float shown = mirror.get<ecs::Interpolated<Pose>>().value.x;
		largest = std::max(largest, shown - previous);
		smallest = std::min(smallest, shown - previous);
		previous = shown;
		blended = blended || mirror.get<ecs::Presentation>().blending;
	}
	EXPECT_GT(ClientStats(observer).presentedHandoffs, 0u);
	EXPECT_TRUE(blended);
	// Never back, never a jump: at most twice its speed while it catches up.
	EXPECT_GE(smallest, -0.05f);
	EXPECT_LE(largest, 2.0f);
	EXPECT_NEAR(now - 3.0f, previous, 4.0f);
}

TEST_F(EcsPresentation, ATraitWrittenByHandIsInterpolated)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Manual{}).set(ecs::SendInterval{4});
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity](flecs::iter &it)
	                                                        { entity.set(Manual{static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1)}); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	float previous = mirror.get<ecs::Interpolated<Manual>>().value.x;
	for (int i = 0; i < 40; ++i)
	{
		Frame();
		const float shown = mirror.get<ecs::Interpolated<Manual>>().value.x;
		EXPECT_NEAR(1.0f, shown - previous, 0.25f) << "frame " << i;
		previous = shown;
	}
	EXPECT_EQ(0.0f, mirror.get<ecs::Presentation>().staleTicks);
}

TEST_F(EcsPresentation, PresentationSaysHowAnEntityIsShown)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Warp{0});
	bool creeping = true;
	server.system("Creep").kind<ecs::SimulatePhase>().run([entity, &creeping](flecs::iter &)
	                                                      {
		if (creeping){
			entity.set(Warp{entity.get<Warp>().x + 0.5f});
} });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(100);
	flecs::entity mirror = Mirror(client, entity);
	// Its first value was placed; since then it moves.
	EXPECT_EQ(1u, ClientStats(client).presentedSnaps);
	ecs::Presentation how = mirror.get<ecs::Presentation>();
	EXPECT_FALSE(how.snapped);
	EXPECT_EQ(0.0f, how.staleTicks);
	EXPECT_NEAR(client.get<ecs::Timeline>().interpolationTick - how.delayTicks, how.tick, 1e-6);

	// A teleport is placed on the frame it is shown, and on that frame only.
	const float before = entity.get<Warp>().x;
	entity.set(Warp{before + 1000});
	int snaps = 0;
	for (int i = 0; i < 40; ++i)
	{
		Frame();
		const bool across = mirror.get<ecs::Interpolated<Warp>>().value.x > before + 990;
		if (mirror.get<ecs::Presentation>().snapped)
		{
			++snaps;
			EXPECT_TRUE(across);
		}
	}
	EXPECT_EQ(1, snaps);
	EXPECT_EQ(2u, ClientStats(client).presentedSnaps);

	// At rest it is past its newest value, by more every tick.
	creeping = false;
	Frames(30);
	EXPECT_GT(mirror.get<ecs::Presentation>().staleTicks, 20.0f);
	EXPECT_EQ(0.0f, mirror.get<ecs::Presentation>().extrapolatedTicks);
}

// The age of an origin time beside relayed values: a byte for an owner a few ticks away (the
// cost at scale is measured by the Ecs_OwnedAvatars benchmark).
TEST(EcsOriginTime, AnAgeOfAFewTicksIsOneByte)
{
	using namespace ecs::detail;
	const int64_t ages[] = {-1, 0, 1, 40, 126, 127, 2046, 2047, 1'048'574, 1'048'575, static_cast<int64_t>(MaxOriginAge)};
	for (int64_t age : ages)
	{
		BitStream plain;
		WriteOriginAge(plain, age);
		EXPECT_EQ(OriginAgeBits(age), plain.GetNumberOfBitsUsed()) << age;
		int64_t read = -2;
		ASSERT_TRUE(ReadOriginAge(plain, read)) << age;
		EXPECT_EQ(age, read);

		FastBitWriter fast;
		WriteOriginAge(fast, age);
		Encoded encoded;
		fast.Into(encoded);
		BitStream copy;
		AppendEncoded(copy, encoded);
		EXPECT_EQ(plain.GetNumberOfBitsUsed(), copy.GetNumberOfBitsUsed()) << age;
		read = -2;
		ASSERT_TRUE(ReadOriginAge(copy, read)) << age;
		EXPECT_EQ(age, read);
	}
	EXPECT_EQ(8u, OriginAgeBits(-1));
	EXPECT_EQ(8u, OriginAgeBits(126)); // 7.9 ticks
	EXPECT_EQ(13u, OriginAgeBits(127));
	EXPECT_EQ(23u, OriginAgeBits(2047));
	EXPECT_EQ(40u, OriginAgeBits(1'048'575));
}

TEST(EcsOriginTime, AnAgeBeyondAnyTickDistanceIsRefused)
{
	using namespace ecs::detail;
	// The widest tier holds more than the largest age: three prefix bits, then 37 bits.
	BitStream in;
	in.Write1();
	in.Write1();
	in.Write1();
	WriteBitsU(in, MaxOriginAge + 2, 37);
	int64_t age = 0;
	EXPECT_FALSE(ReadOriginAge(in, age));
	// Truncated after the prefix.
	BitStream cut;
	cut.Write1();
	EXPECT_FALSE(ReadOriginAge(cut, age));
}

TEST_F(EcsPresentation, AnOwnedEntityAtRestComingIntoViewIsNotHeldBack)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	for (int i = 0; i < 50; ++i)
	{
		OwnerFrame(entity);
	}
	// The owner parks it; much later it comes into the observer's view, its values 300 ticks old.
	entity.add<ecs::HiddenFrom>(ClientEntity(1));
	Frames(300);
	entity.remove<ecs::HiddenFrom>(ClientEntity(1));
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(observer, entity); }));
	Frames(5);
	// An old value is a rest, not a slow link: once the entity moves it is presented as any other.
	for (int i = 0; i < 100; ++i)
	{
		OwnerFrame(entity);
	}
	EXPECT_LT(Remote(observer, entity).extraDelay, 3.0);
	EXPECT_LT(WorstStep<Pose>(observer, entity, 100, [&]
	                          { OwnerFrame(entity); }),
	          0.25);
}

TEST_F(EcsPresentation, ServerWrittenValuesOfAnOwnedEntityKeepTheServersTime)
{
	AddClient();
	flecs::world &observer = AddClient();
	flecs::entity entity = AddOwned();
	entity.set(Track{});
	bool advance = true;
	server.system("Advance").kind<ecs::SimulatePhase>().run([entity, &advance](flecs::iter &it)
	                                                        {
		if (advance){
			entity.set(Track{static_cast<float>(it.world().get<ecs::ReplicationTick>().value + 1)});
} });
	SimulatedNetwork::LinkRule uplink;
	uplink.delayMs = 30;
	net.SetLink(clients[0].peer, serverPeer, uplink);
	for (int i = 0; i < 300; ++i)
	{
		OwnerFrame(entity);
	}
	// Track holds the tick it was written at: what is presented of it is the presented tick,
	// whatever the age of the owner's values that travel with it.
	for (int i = 0; i < 50; ++i)
	{
		OwnerFrame(entity);
		const double presented = observer.get<ecs::Timeline>().interpolationTick - Remote(observer, entity).extraDelay;
		EXPECT_NEAR(presented, Mirror(observer, entity).get<ecs::Interpolated<Track>>().value.x, 0.5);
	}
	// And it ends on the last value, not on an older one.
	advance = false;
	for (int i = 0; i < 40; ++i)
	{
		OwnerFrame(entity);
	}
	EXPECT_FLOAT_EQ(entity.get<Track>().x, Mirror(observer, entity).get<ecs::Interpolated<Track>>().value.x);
}

TEST_F(EcsPresentation, AComponentRemovedAndBackStartsFromItsNewValue)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{10}).set(Plain{1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(30);
	entity.remove<Track>();
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(client, entity).has<Track>(); }));
	entity.set(Track{500});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).has<Track>(); }));
	for (int i = 0; i < 10; ++i)
	{
		Frame();
		EXPECT_FLOAT_EQ(500, Mirror(client, entity).get<ecs::Interpolated<Track>>().value.x);
	}
}

// Counts the OnSet events of a component on one entity of a client.
template <class T>
static void CountSets(flecs::world &client, flecs::entity_t mirror, int &count)
{
	client.observer<const T>().event(flecs::OnSet).each([mirror, &count](flecs::entity e, const T &)
	                                                    {
		if (e.id() == mirror){
			++count;
} });
}

TEST_F(EcsPresentation, AnEntityAtRestIsNotSetAgain)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{0});
	bool moving = false;
	server.system("Move").kind<ecs::SimulatePhase>().run([entity, &moving](flecs::iter &)
	                                                     {
		if (moving){
			entity.set(Track{entity.get<Track>().x + 1});
} });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	flecs::entity mirror = Mirror(client, entity);
	int sets = 0, described = 0;
	CountSets<ecs::Interpolated<Track>>(client, mirror.id(), sets);
	CountSets<ecs::Presentation>(client, mirror.id(), described);
	Frames(100);
	// At rest: what is shown is set once, and only Presentation goes on being set.
	sets = described = 0;
	const float stale = mirror.get<ecs::Presentation>().staleTicks;
	Frames(50);
	EXPECT_EQ(0, sets);
	EXPECT_EQ(50, described);
	EXPECT_GT(mirror.get<ecs::Presentation>().staleTicks, stale + 40);
	EXPECT_FLOAT_EQ(0, mirror.get<ecs::Interpolated<Track>>().value.x);
	// Moving: set every frame.
	moving = true;
	Frames(40);
	sets = 0;
	Frames(50);
	EXPECT_EQ(50, sets);
	// At rest again, once it has reached its last value.
	moving = false;
	Frames(40);
	sets = 0;
	Frames(50);
	EXPECT_EQ(0, sets);
	EXPECT_FLOAT_EQ(entity.get<Track>().x, mirror.get<ecs::Interpolated<Track>>().value.x);
}

TEST_F(EcsPresentation, WhatIsShownIsSetAgainOnceTheGameRemovedIt)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{7});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	mirror.remove<ecs::Interpolated<Track>>();
	Frame();
	ASSERT_TRUE(mirror.has<ecs::Interpolated<Track>>());
	EXPECT_FLOAT_EQ(7, mirror.get<ecs::Interpolated<Track>>().value.x);
}

// A value naming an entity is looked up each frame, at rest too: the entity named may be gone.
TEST_F(EcsPresentation, AnEntityNamedByAValueAtRestIsLookedUpAgain)
{
	flecs::entity named = server.entity().add<ecs::Replicated>().set(Plain{1});
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Tether{3, named.id()});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity) && Spawned(client, named); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	const flecs::entity_t namedMirror = Mirror(client, named).id();
	ASSERT_EQ(namedMirror, mirror.get<ecs::Interpolated<Tether>>().value.to);
	named.destruct();
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(namedMirror); }));
	Frame();
	EXPECT_EQ(0u, mirror.get<ecs::Interpolated<Tether>>().value.to);
	EXPECT_FLOAT_EQ(3, mirror.get<ecs::Interpolated<Tether>>().value.x);
}

// A string-carrying value presented past its newest one: set while it goes on and comes back,
// then held (no set) on exactly the last value, until values come again.
TEST_F(EcsExtrapolation, AStalledEntityIsSetUntilItIsBackOnItsLastValue)
{
	ASSERT_NO_FATAL_FAILURE(Begin());
	flecs::entity mirror = Mirror(*observer, entity);
	int sets = 0;
	CountSets<ecs::Interpolated<Coast>>(*observer, mirror.id(), sets);
	Uplink(false);
	float last = 0;
	for (int i = 0; i < 30; ++i)
	{
		Step();
		if (i == 5)
		{
			last = entity.get<Coast>().x; // the last value that got through
		}
	}
	EXPECT_GT(sets, 8); // out and back
	EXPECT_EQ(0.0f, How().extrapolatedTicks);
	sets = 0;
	for (int i = 0; i < 20; ++i)
	{
		Step();
	}
	EXPECT_EQ(0, sets);
	EXPECT_EQ(0.0f, How().extrapolatedTicks);
	EXPECT_FLOAT_EQ(last, Shown());
	EXPECT_EQ("coasting", mirror.get<ecs::Interpolated<Coast>>().value.label);
	Uplink(true);
	for (int i = 0; i < 30; ++i)
	{
		Step();
	}
	sets = 0;
	for (int i = 0; i < 20; ++i)
	{
		Step();
	}
	EXPECT_EQ(20, sets);
	EXPECT_EQ("coasting", mirror.get<ecs::Interpolated<Coast>>().value.label);
}

// While Predicted, an entity is shown by its prediction (corrections, the game): its values are
// shown again once it is not, even at rest.
TEST_F(EcsPresentation, AnEntityNoLongerPredictedIsShownFromItsValuesAgain)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Track{5});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Synced() && Spawned(client, entity); }));
	Frames(50);
	flecs::entity mirror = Mirror(client, entity);
	ASSERT_FLOAT_EQ(5, mirror.get<ecs::Interpolated<Track>>().value.x);
	mirror.add<ecs::Predicted>();
	Frame();
	mirror.set(ecs::Interpolated<Track>{{40}});
	Frame();
	mirror.remove<ecs::Predicted>();
	Frame();
	EXPECT_FLOAT_EQ(5, mirror.get<ecs::Interpolated<Track>>().value.x);
}

// A value received again for the same time replaces the one kept, and what was decoded of it.
TEST(EcsPresentationValues, AValueReplacedAtTheSameTimeIsDecodedAgain)
{
	using namespace ecs::detail;
	using namespace ecs::detail::ecs_client_detail;
	flecs::world world;
	world.import <Protocol>();
	ValueType type;
	std::string error;
	ASSERT_TRUE(ResolveValueType(world.c_ptr(), world.id<Track>(), type, error)) << error;
	ClientSide client;
	RemoteEntity remote;
	Lanes first, second;
	first.v = {1};
	second.v = {2};
	RecordPresent(client, remote, 0, 1, first, 100, 100.0, false, true);
	PresentSample &kept = remote.present[0].back();
	kept.decoded = std::make_shared<Scratch>(type);
	const uint64_t serial = kept.serial;
	RecordPresent(client, remote, 0, 1, second, 101, 100.0, false, true);
	ASSERT_EQ(1u, remote.present[0].size());
	EXPECT_EQ(second, remote.present[0].back().lanes);
	EXPECT_EQ(nullptr, remote.present[0].back().decoded);
	EXPECT_NE(serial, remote.present[0].back().serial);
}
