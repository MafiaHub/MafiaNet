/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: lag compensation. The server keeps the recent values of LagCompensate
 *  components, ecs::Rewind gives one as it was at a past tick, and inputs say which tick their
 *  client was showing the others at (InputStatus::viewTick).
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/plugin_interface2.h"

#include <cmath>
#include <memory>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace lagcomp_test
{
// Server-written, interpolated, kept for rewinding.
struct Position
{
	float x = 0;
};

// Server-written, kept for rewinding, not interpolated.
struct Level
{
	int32_t value = 0;
};

// Owner-written, interpolated, kept for rewinding.
struct Body
{
	float x = 0;
};

// The shooter's input: what it saw of the target this tick, and when that was.
struct Aim
{
	float seenX = 0;
	double seenTick = 0;
};

// A second input type of the shooter.
struct Crouch
{
	int32_t on = 0;
};

Position LerpPosition(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

Body LerpBody(const Body &a, const Body &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>().set(ecs::Interpolate::With(&LerpPosition)).set(ecs::LagCompensate{16});
		world.component<Level>().member<int32_t>("value").add<ecs::Replicate>().set(ecs::LagCompensate{16});
		world.component<Body>().member<float>("x").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner}).set(ecs::Interpolate::With(&LerpBody)).set(ecs::LagCompensate{32});
		world.component<Aim>().member<float>("seenX").member<double>("seenTick").add<ecs::Input>();
		world.component<Crouch>().member<int32_t>("on").add<ecs::Input>();
	}
};
} // namespace lagcomp_test

using namespace lagcomp_test;

namespace ecs_lagcomp_tests_detail
{
class EcsLagCompensation : public EcsNet
{
protected:
	flecs::entity target;

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	// The target moves one unit a tick: its x and level are the tick being simulated.
	void StartMovingTarget()
	{
		StartServer();
		target = server.entity().add<ecs::Replicated>().set(Position{}).set(Level{});
		server.system("Move").kind<ecs::SimulatePhase>().run([this](flecs::iter &it)
		                                                     {
			const uint32_t tick = it.world().get<ecs::ReplicationTick>().value + 1;
			target.set(Position{static_cast<float>(tick)}).set(Level{static_cast<int32_t>(tick)}); });
	}

	uint32_t Now() { return server.get<ecs::ReplicationTick>().value; }
};
} // namespace ecs_lagcomp_tests_detail

using namespace ecs_lagcomp_tests_detail;

TEST_F(EcsLagCompensation, RewindGivesAValueAsItWasAtAPastTick)
{
	StartMovingTarget();
	Frames(40);
	const double past = Now() - 10.0;
	auto rewound = ecs::Rewind<Position>(server, target, past);
	ASSERT_TRUE(rewound.has_value());
	EXPECT_FLOAT_EQ(static_cast<float>(past), rewound->x);
}

TEST_F(EcsLagCompensation, RewindInterpolatesBetweenTicksWithTheLerp)
{
	StartMovingTarget();
	Frames(40);
	const double past = Now() - 10.25;
	auto rewound = ecs::Rewind<Position>(server, target, past);
	ASSERT_TRUE(rewound.has_value());
	EXPECT_FLOAT_EQ(static_cast<float>(past), rewound->x);
}

TEST_F(EcsLagCompensation, WithoutALerpRewindGivesTheValueAtOrBeforeTheTick)
{
	StartMovingTarget();
	Frames(40);
	auto rewound = ecs::Rewind<Level>(server, target, Now() - 10.25);
	ASSERT_TRUE(rewound.has_value());
	EXPECT_EQ(static_cast<int32_t>(Now() - 11), rewound->value);
}

TEST_F(EcsLagCompensation, RewindRefusesTicksOlderThanTheTraitKeeps)
{
	StartMovingTarget();
	Frames(40);
	EXPECT_TRUE(ecs::Rewind<Position>(server, target, Now() - 15.0).has_value());
	EXPECT_FALSE(ecs::Rewind<Position>(server, target, Now() - 17.0).has_value()) << "LagCompensate{16}";
}

TEST_F(EcsLagCompensation, ALaterTickGivesTheCurrentValue)
{
	StartMovingTarget();
	Frames(40);
	auto rewound = ecs::Rewind<Position>(server, target, Now() + 5.0);
	ASSERT_TRUE(rewound.has_value());
	EXPECT_EQ(target.get<Position>().x, rewound->x);
}

TEST_F(EcsLagCompensation, AnUnchangedValueIsKeptPastTheWindowBeforeIt)
{
	// Set once, long ago: it is still what the entity held 10 ticks back.
	StartServer();
	flecs::entity still = server.entity().set(Position{7}).add<ecs::Replicated>();
	Frames(40);
	auto rewound = ecs::Rewind<Position>(server, still, Now() - 10.0);
	ASSERT_TRUE(rewound.has_value());
	EXPECT_EQ(7.0f, rewound->x);
}

TEST_F(EcsLagCompensation, InputsSayWhenTheirClientSawTheOthers)
{
	// The client puts in each input what it shows of the target; the server rewinds the target to
	// the input's viewTick and finds the same.
	StartMovingTarget();
	flecs::entity shooter = server.entity().add<ecs::Replicated>();
	float worst = 0;
	int checked = 0;
	bool measuring = false; // once the first values shown are no longer placed or blended
	server.system<const Aim, const ecs::InputStatus>("Check").kind<ecs::SimulatePhase>().each([&](const Aim &aim, const ecs::InputStatus &status)
	                                                                                          {
		if (!measuring || !status.fresh || aim.seenTick == 0){
			return;
}
		auto rewound = ecs::Rewind<Position>(server, target, status.viewTick);
		ASSERT_TRUE(rewound.has_value());
		worst = std::max(worst, std::abs(rewound->x - aim.seenX));
		++checked; });
	flecs::world &client = AddClient({}, [this](flecs::world &world)
	                                 {
		world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                  { it.entity(row).set(Aim{}); });
		world.system<Aim>("See").with<ecs::Controlled>().kind(flecs::OnUpdate).each([this](flecs::iter &it, size_t, Aim &aim)
		                                                                          {
			flecs::world w = it.world();
			flecs::entity seen(w, ecs::FindRemote(w, target));
			if (seen.is_valid() && seen.has<ecs::Interpolated<Position>>()){
				aim = Aim{seen.get<ecs::Interpolated<Position>>().value.x, 1};
} }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, shooter); }));
	shooter.add<ecs::OwnedBy>(ClientEntity(0));
	Frames(30);
	measuring = true;
	Frames(50);
	// The latency rises while measuring: the client must simulate further ahead and skips ticks
	// to get there, and inputs repeated for a skipped tick must keep the view they were made with.
	const uint32_t adjusted = client.get<ecs::Timeline>().adjustedTicks;
	SimulatedNetwork::LinkRule slower;
	slower.delayMs = 25;
	net.SetLinkBothWays(clients[0].peer, serverPeer, slower);
	Frames(150);
	EXPECT_GT(client.get<ecs::Timeline>().adjustedTicks, adjusted) << "no tick was skipped while measuring";
	EXPECT_GT(checked, 100);
	EXPECT_LT(worst, 0.6f);
}

TEST_F(EcsLagCompensation, OwnerWrittenValuesRewindOnTheirOwnersTime)
{
	// One client moves its body one unit a frame over a slow uplink; another shows it on the owner's
	// time (Presentation::tick) and says so in its inputs. The server's rewind at that tick finds
	// what the shooter showed, not where the body was when its values arrived.
	StartServer();
	flecs::entity body = server.entity().add<ecs::Replicated>().set(Body{});
	flecs::entity shooter = server.entity().add<ecs::Replicated>();
	float worst = 0;
	int checked = 0;
	bool measuring = false; // once the first values shown are no longer placed or blended
	server.system<const Aim, const ecs::InputStatus>("Check").kind<ecs::SimulatePhase>().each([&](const Aim &aim, const ecs::InputStatus &status)
	                                                                                          {
		if (!measuring || !status.fresh || aim.seenTick == 0){
			return;
}
		auto rewound = ecs::Rewind<Body>(server, body, aim.seenTick);
		ASSERT_TRUE(rewound.has_value());
		worst = std::max(worst, std::abs(rewound->x - aim.seenX));
		++checked; });
	flecs::world &mover = AddClient({}, [](flecs::world &world)
	                                { world.system<Body>("Walk").with<ecs::Controlled>().kind(flecs::OnUpdate).each([](flecs::entity e, Body &b)
		                                                                                                            {
			b.x += 1;
			e.modified<Body>(); }); });
	flecs::world &watcher = AddClient({}, [body](flecs::world &world)
	                                  {
		world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                  { it.entity(row).set(Aim{}); });
		world.system<Aim>("See").with<ecs::Controlled>().kind(flecs::OnUpdate).each([body](flecs::iter &it, size_t, Aim &aim)
		                                                                           {
			flecs::world w = it.world();
			flecs::entity seen(w, ecs::FindRemote(w, body));
			if (seen.is_valid() && seen.has<ecs::Interpolated<Body>>() && seen.has<ecs::Presentation>()){
				aim = Aim{seen.get<ecs::Interpolated<Body>>().value.x, seen.get<ecs::Presentation>().tick};
} }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && Spawned(mover, body) && Spawned(watcher, shooter) && watcher.get<ecs::Timeline>().synced; }));
	SimulatedNetwork::LinkRule slow;
	slow.delayMs = 40;
	net.SetLink(clients[0].peer, serverPeer, slow);
	body.add<ecs::OwnedBy>(ClientEntity(0));
	shooter.add<ecs::OwnedBy>(ClientEntity(1));
	Frames(30);
	measuring = true;
	Frames(200);
	EXPECT_GT(checked, 50);
	EXPECT_LT(worst, 0.6f);
}

TEST_F(EcsLagCompensation, RewindRefusesATickThatIsNotANumber)
{
	StartMovingTarget();
	Frames(10);
	EXPECT_FALSE(ecs::Rewind<Position>(server, target, std::nan("")).has_value());
	EXPECT_FALSE(ecs::Rewind<Position>(server, target, HUGE_VAL).has_value());
	EXPECT_FALSE(ecs::Rewind<Position>(server, target, -HUGE_VAL).has_value());
}

namespace lagcomp_test
{
// A component that cannot be copied (a unique_ptr member): its values cannot be kept for rewinding.
struct Unshared
{
	int32_t value = 0;
	std::unique_ptr<int> resource;
};
} // namespace lagcomp_test

TEST(EcsLagCompensationProtocol, ANonCopyableComponentCannotBeLagCompensated)
{
	flecs::world world;
	world.import <ecs::Replication>();
	world.component<Unshared>().member(&Unshared::value, "value").add<ecs::Replicate>().set(ecs::LagCompensate{});
	EXPECT_EQ(0u, ecs::ProtocolHash(world)) << "the protocol cannot be built";
}

TEST_F(EcsLagCompensation, RewindWorksAcrossTheTickWrap)
{
	StartServer();
	ecs::detail::FindState(server)->server->tick = 0xffffffffu - 20;
	flecs::entity counted = server.entity().add<ecs::Replicated>().set(Level{});
	int32_t passes = 0;
	server.system("Count").kind<ecs::SimulatePhase>().run([&](flecs::iter &)
	                                                      { counted.set(Level{++passes}); });
	Frames(28); // the tick wrapped a few passes ago
	ASSERT_LT(Now(), 12u);
	auto recent = ecs::Rewind<Level>(server, counted, Now() - 5.0);
	ASSERT_TRUE(recent.has_value());
	EXPECT_EQ(passes - 5, recent->value);
	// A tick from before the wrap (within LagCompensate{16}), as an input's view tick says it
	// (simulated - lag): below zero.
	auto older = ecs::Rewind<Level>(server, counted, static_cast<double>(Now()) - 12.0);
	ASSERT_TRUE(older.has_value());
	EXPECT_EQ(passes - 12, older->value);
}

TEST_F(EcsLagCompensation, RewindIsEmptyWhileTheComponentWasAbsent)
{
	// The target loses its Position for three passes (a dead player's hitbox) and gets it back.
	StartServer();
	flecs::entity body = server.entity().add<ecs::Replicated>().set(Position{});
	uint32_t goneFrom = 0;
	server.system("Live").kind<ecs::SimulatePhase>().immediate().run([&](flecs::iter &it)
	                                                                 {
		const uint32_t tick = it.world().get<ecs::ReplicationTick>().value + 1;
		if (goneFrom && tick >= goneFrom && tick < goneFrom + 3){
			body.remove<Position>();
}
		else{
			body.set(Position{static_cast<float>(tick)});
} });
	Frames(10);
	goneFrom = Now() + 1;
	Frames(10);
	EXPECT_FALSE(ecs::Rewind<Position>(server, body, goneFrom + 1.0).has_value()) << "it had no Position then";
	auto lastHeld = ecs::Rewind<Position>(server, body, goneFrom - 0.5);
	ASSERT_TRUE(lastHeld.has_value()) << "it still had its Position then";
	EXPECT_EQ(goneFrom - 1.0f, lastHeld->x) << "not interpolated towards the absence after it";
	auto before = ecs::Rewind<Position>(server, body, goneFrom - 2.0);
	ASSERT_TRUE(before.has_value());
	EXPECT_EQ(goneFrom - 2.0f, before->x);
	auto after = ecs::Rewind<Position>(server, body, goneFrom + 4.0);
	ASSERT_TRUE(after.has_value());
	EXPECT_EQ(goneFrom + 4.0f, after->x);
}

TEST_F(EcsLagCompensation, AMissedInputKeepsTheViewItWasMadeWith)
{
	// Over a lossy uplink some inputs miss their tick: the server keeps the previous input, and
	// its view tick must stay that input's.
	StartMovingTarget();
	flecs::entity shooter = server.entity().add<ecs::Replicated>();
	double lastFresh = -1;
	int kept = 0, wrong = 0;
	server.system<const ecs::InputStatus>("Check").kind<ecs::SimulatePhase>().each([&](const ecs::InputStatus &status)
	                                                                               {
		if (status.fresh){
			lastFresh = status.viewTick;
}
		else if (lastFresh >= 0)
		{
			++kept;
			if (status.viewTick != lastFresh){
				++wrong;
}
		} });
	AddClient({}, [](flecs::world &world)
	          {
		world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                  { it.entity(row).set(Aim{}); });
		world.system<Aim>("Aim").with<ecs::Controlled>().kind(flecs::OnUpdate).each([](flecs::iter &it, size_t, Aim &aim)
		                                                                          { aim.seenX = static_cast<float>(it.world().get<ecs::Timeline>().simulationTick); }); });
	flecs::world &client = *clients[0].world;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, shooter); }));
	shooter.add<ecs::OwnedBy>(ClientEntity(0));
	Frames(30);
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 40;
	net.SetLink(clients[0].peer, serverPeer, lossy);
	Frames(300);
	ASSERT_GT(kept, 0) << "no input was ever missed";
	EXPECT_EQ(0, wrong);
}

TEST_F(EcsLagCompensation, RewindHasTheValueAComponentIsAddedBackWith)
{
	// The hitbox comes back with add<>(): the value it is constructed with, never set.
	StartServer();
	flecs::entity body = server.entity().add<ecs::Replicated>().set(Position{5});
	Frames(5);
	body.remove<Position>();
	Frames(3);
	const double back = Now() + 1.0;
	body.add<Position>();
	Frames(3);
	EXPECT_FALSE(ecs::Rewind<Position>(server, body, back - 1.0).has_value()) << "it had no Position then";
	auto rewound = ecs::Rewind<Position>(server, body, back + 1.0);
	ASSERT_TRUE(rewound.has_value()) << "it had one again";
	EXPECT_EQ(0.0f, rewound->x);
}

namespace ecs_lagcomp_tests_detail
{
// Drops the inputs of one type the server receives: they never arrive, the other type's do.
class InputDrop : public PluginInterface2
{
public:
	uint64_t index = ~uint64_t(0);

	PluginReceiveResult OnReceive(Packet *packet) override
	{
		if (packet->length < 3 || packet->data[0] != ID_ECS_REPLICATION || packet->data[1] != static_cast<uint8_t>(ecs::detail::Kind::Input))
		{
			return RR_CONTINUE_PROCESSING;
		}
		BitStream in(packet->data, packet->length, false);
		in.IgnoreBytes(2);
		uint64_t type = 0;
		if (ecs::detail::ReadVarUInt(in, type) && type == index)
		{
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		return RR_CONTINUE_PROCESSING;
	}
};
} // namespace ecs_lagcomp_tests_detail

TEST_F(EcsLagCompensation, TheViewIsTheOneOfTheInputsThatArrived)
{
	// The shooter has two input types and one stops getting through: it is kept, with the view it
	// was made with long ago. The status gives the view of the input that arrived, whatever order
	// the types were registered in.
	StartMovingTarget();
	flecs::entity shooter = server.entity().add<ecs::Replicated>();
	static InputDrop drop; // outlives the peers it is attached to
	const auto &inputs = ecs::detail::FindState(server)->inputs;
	for (uint64_t i = 0; i < inputs.size(); ++i)
	{
		if (inputs[i].value.id == server.id<Crouch>())
		{
			drop.index = i;
		}
	}
	ASSERT_NE(~uint64_t(0), drop.index);
	double worst = 0;
	int checked = 0;
	bool measuring = false;
	server.system<const ecs::InputStatus>("Check").kind<ecs::SimulatePhase>().each([&](const ecs::InputStatus &status)
	                                                                               {
		if (!measuring){
			return;
}
		worst = std::max(worst, static_cast<double>(status.tick) - status.viewTick);
		++checked; });
	flecs::world &client = AddClient({}, [](flecs::world &world)
	                                 {
		world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                  { it.entity(row).set(Aim{}).set(Crouch{}); });
		world.system<Aim>("Aim").with<ecs::Controlled>().kind(flecs::OnUpdate).each([](flecs::iter &it, size_t, Aim &aim)
		                                                                          { aim.seenX = static_cast<float>(it.world().get<ecs::Timeline>().simulationTick); }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, shooter); }));
	shooter.add<ecs::OwnedBy>(ClientEntity(0));
	Frames(30);
	serverPeer->AttachPlugin(&drop);
	Frames(60);
	measuring = true;
	Frames(30);
	serverPeer->DetachPlugin(&drop);
	EXPECT_GT(checked, 20);
	EXPECT_LT(worst, 20.0) << "the view of the input kept since it stopped arriving";
}
