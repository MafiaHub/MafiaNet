/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication, lightyear's half: the client timeline, tick-stamped inputs on controlled
 *  entities, interpolation of remote entities, and prediction with rollback through SimulatePhase.
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace prediction_test
{
struct Position
{
	float x = 0, y = 0;
};

// An input: what the owner wants this tick.
struct Move
{
	int32_t dx = 0;
	uint32_t stamp = 0; // the tick the client meant it for
};

// An input with a codec that, as documented, counts on reading into a default-constructed value.
struct Once
{
	int32_t value = 0;
};

// Quantized (centimetres) and predicted: the simulation moves it by steps that are not a whole
// number of centimetres, so a restored state rounds.
struct Glide
{
	float x = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>().add<ecs::Predict>().set(ecs::Interpolate::With(&Lerp));
		world.component<Move>().member<int32_t>("dx").member<uint32_t>("stamp").add<ecs::Input>();
		world.component<Once>().add<ecs::Input>().set(ecs::Codec::Of<Once>([](const Once &once, BitStream &out, const ecs::WriteContext &)
		                                                                   { out.Write(once.value); }, [](Once &once, BitStream &in, ecs::ReadContext &)
		                                                                   { return once.value == 0 && in.Read(once.value); }, "once"));
		world.component<Glide>().member<float>("x").range(-100'000, 100'000).set(ecs::Quantize{0.01}).add<ecs::Replicate>().add<ecs::Predict>();
	}
};

// The game simulation, the same system on server and client: an entity moves by its input.
void AddSimulation(flecs::world &world)
{
	world.system<Position, const Move>("Simulate").kind<ecs::SimulatePhase>().each([](flecs::entity e, Position &p, const Move &move)
	                                                                               {
		p.x += static_cast<float>(move.dx);
		e.modified<Position>(); });
	world.system<Glide, const Move>("SimulateGlide").kind<ecs::SimulatePhase>().each([](flecs::entity e, Glide &g, const Move &move)
	                                                                                 {
		g.x += static_cast<float>(move.dx) * 0.337f;
		e.modified<Glide>(); });
}

// A client that drives every entity it controls with Move{1}: it gives the entity the input when
// it gains control, then writes it in place every frame.
void AddDriver(flecs::world &world)
{
	world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
	                                                                  { it.entity(row).set(Move{}); });
	world.system<Move>("Drive").with<ecs::Controlled>().kind(flecs::OnUpdate).each([](flecs::iter &it, size_t, Move &move)
	                                                                               { move = Move{1, it.world().get<ecs::Timeline>().simulationTick}; });
}
} // namespace prediction_test

using namespace prediction_test;

namespace ecs_prediction_tests_detail
{
class EcsTime : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override { StartServer(); }

	void SendOnceInputs(flecs::entity avatar, const std::vector<int32_t> &values, size_t padded = SIZE_MAX);
	size_t BufferedInputs();
};
} // namespace ecs_prediction_tests_detail

using namespace ecs_prediction_tests_detail;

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

TEST_F(EcsTime, InputsArriveOnTheEntityForTheTickTheyWereStampedWith)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	flecs::world &client = AddClient({}, &AddDriver);
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return avatar.has<ecs::InputStatus>(); }));
	Frames(100); // the server's input-lead reports settle the simulation tick
	int fresh = 0, matching = 0;
	for (int i = 0; i < 100; ++i)
	{
		Frame();
		const auto &status = avatar.get<ecs::InputStatus>();
		EXPECT_EQ(server.get<ecs::ReplicationTick>().value, status.tick);
		if (status.fresh)
		{
			++fresh;
			matching += avatar.get<Move>().stamp == status.tick ? 1 : 0;
		}
	}
	EXPECT_GE(fresh, 98);
	EXPECT_EQ(fresh, matching);
}

// A controlled entity the client disabled (a despawn it predicted does) is still controlled: its
// inputs keep going.
TEST_F(EcsTime, ADisabledControlledEntityKeepsSendingItsInputs)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	flecs::world &client = AddClient({}, &AddDriver);
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return avatar.has<ecs::InputStatus>(); }));
	Frames(100);
	Mirror(client, avatar).disable();
	Frames(20);
	int fresh = 0;
	for (int i = 0; i < 50; ++i)
	{
		Frame();
		fresh += avatar.get<ecs::InputStatus>().fresh ? 1 : 0;
	}
	EXPECT_GE(fresh, 48);
}

TEST_F(EcsTime, InputsForAnEntityTheClientDoesNotOwnAreIgnored)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	flecs::world &client = AddClient({}, &AddDriver);
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return avatar.has<Move>(); }));
	avatar.remove<ecs::OwnedBy>(flecs::Wildcard);
	Frames(10);
	const uint32_t tick = avatar.get<ecs::InputStatus>().tick;
	Mirror(client, avatar).set(Move{5}); // no longer controlled: not sent
	Frames(30);
	EXPECT_EQ(tick, avatar.get<ecs::InputStatus>().tick);
	EXPECT_EQ(1, avatar.get<Move>().dx);
}

// An input names its entity by index and generation: one for another generation of the index is
// not the entity's.
TEST_F(EcsTime, AnInputForAnotherGenerationOfTheIndexIsIgnored)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	flecs::world &client = AddClient(); // no driver: the only inputs are the ones written below
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Controlled>(); }));
	auto state = ecs::detail::FindState(server);
	auto send = [&](ecs::NetworkId named, int32_t dx)
	{
		BitStream message, payload;
		ecs::detail::BeginRecord(message, ecs::detail::Kind::Input);
		ecs::detail::WriteVarUInt(message, 0);
		ecs::detail::WriteNetworkId(message, named.value);
		message.Write(static_cast<uint32_t>(state->server->tick + 3));
		ecs::detail::WriteVarUInt(message, 1);
		const Move move{dx, 0};
		ecs::detail::WriteValue(state->inputs[0].value, &move, payload, ecs::WriteContext{server.c_ptr(), state->server->tick});
		message.Write(false);
		ecs::detail::WriteFramed(message, payload);
		message.Write(false);
		ecs::detail::WriteVarBits(message, 0);
		clients[0].peer->Send(&message, Priority::High, Reliability::Reliable, 0, serverPeer->GetMyGUID(), false);
	};
	const ecs::NetworkId id = ecs::GetNetworkId(server, avatar);
	send(ecs::NetworkId::Of(id.Index(), id.Generation() + 1), 99);
	Frames(20);
	EXPECT_FALSE(avatar.has<Move>());
	// The same input, naming the entity itself.
	send(id, 99);
	EXPECT_TRUE(RunUntil([&]
	                     { return avatar.has<Move>() && avatar.get<Move>().dx == 99; }, 1000));
}

// An input is kept encoded, for every tick the message says it is for, until its tick is simulated.
// One that is not an input of its type is not kept: sixty-four copies of four kilobytes of anything.
TEST_F(EcsTime, AnInputThatDoesNotDecodeIsNotBuffered)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	AddClient(); // no driver: the only inputs are the ones written below
	flecs::world &client = *clients[0].world;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Controlled>(); }));
	auto state = ecs::detail::FindState(server);
	const uint64_t rejected = ServerStats(0).rejected;

	BitStream message, payload;
	ecs::detail::BeginRecord(message, ecs::detail::Kind::Input);
	ecs::detail::WriteVarUInt(message, 0);
	ecs::detail::WriteNetworkId(message, ecs::GetNetworkId(server, avatar).value);
	message.Write(static_cast<uint32_t>(state->server->tick + 70));
	ecs::detail::WriteVarUInt(message, 64);
	const std::vector<unsigned char> junk(4096, 0x5A);
	payload.Write(reinterpret_cast<const char *>(junk.data()), static_cast<unsigned int>(junk.size()));
	message.Write(false);
	ecs::detail::WriteFramed(message, payload);
	message.Write(false);
	ecs::detail::WriteVarBits(message, 0);
	for (int i = 1; i < 64; ++i)
	{
		message.Write(true); // the same input
		message.Write(true); // made with the same view
	}
	clients[0].peer->Send(&message, Priority::High, Reliability::Reliable, 0, serverPeer->GetMyGUID(), false);
	Frames(3);

	size_t held = 0;
	for (auto &entry : state->server->clients)
	{
		for (auto &buffer : entry.second.inputs)
		{
			held += buffer.second.ticks.size();
		}
	}
	EXPECT_EQ(0u, held);
	EXPECT_EQ(rejected + 1, ServerStats(0).rejected);
	EXPECT_FALSE(avatar.has<Move>());
}

// Sends client 0's input message for the Once input of \a avatar: one entry per value, newest
// first, for the ticks that end eight after the server's. Entry \a padded holds more than its input.
void EcsTime::SendOnceInputs(flecs::entity avatar, const std::vector<int32_t> &values, size_t padded)
{
	auto state = ecs::detail::FindState(server);
	uint64_t index = 0;
	while (index < state->inputs.size() && state->inputs[index].value.id != server.id<Once>())
	{
		++index;
	}
	ASSERT_LT(index, state->inputs.size());
	BitStream message;
	ecs::detail::BeginRecord(message, ecs::detail::Kind::Input);
	ecs::detail::WriteVarUInt(message, index);
	ecs::detail::WriteNetworkId(message, ecs::GetNetworkId(server, avatar).value);
	message.Write(static_cast<uint32_t>(state->server->tick + 8));
	ecs::detail::WriteVarUInt(message, values.size());
	for (size_t i = 0; i < values.size(); ++i)
	{
		BitStream payload;
		const Once once{values[i]};
		ecs::detail::WriteValue(state->inputs[index].value, &once, payload, ecs::WriteContext{server.c_ptr(), state->server->tick});
		if (i == padded)
		{
			payload.Write(static_cast<uint8_t>(0x5A));
		}
		message.Write(false);
		ecs::detail::WriteFramed(message, payload);
		message.Write(i != 0); // made with the same view as the newer one
		if (i == 0)
		{
			ecs::detail::WriteVarBits(message, 0);
		}
	}
	clients[0].peer->Send(&message, Priority::High, Reliability::Reliable, 0, serverPeer->GetMyGUID(), false);
}

size_t EcsTime::BufferedInputs()
{
	size_t held = 0;
	for (auto &entry : ecs::detail::FindState(server)->server->clients)
	{
		for (auto &buffer : entry.second.inputs)
		{
			held += buffer.second.ticks.size();
		}
	}
	return held;
}

// A codec reads into a default-constructed value: the second input of a message is not decoded
// over the first.
TEST_F(EcsTime, EachInputOfAMessageIsDecodedIntoAFreshValue)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	AddClient(); // no driver: the only inputs are the ones written below
	flecs::world &client = *clients[0].world;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Controlled>(); }));
	const uint64_t rejected = ServerStats(0).rejected;

	SendOnceInputs(avatar, {5, 6});
	Frames(3);

	EXPECT_EQ(rejected, ServerStats(0).rejected);
	EXPECT_EQ(2u, BufferedInputs());
}

// A message is rejected whole: the inputs before the one that does not decode are not kept.
TEST_F(EcsTime, AMessageWithALaterInputThatDoesNotDecodeBuffersNothing)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	AddClient(); // no driver: the only inputs are the ones written below
	flecs::world &client = *clients[0].world;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, avatar).has<ecs::Controlled>(); }));
	const uint64_t rejected = ServerStats(0).rejected;

	SendOnceInputs(avatar, {5, 6}, 1); // the second holds more than an input
	Frames(3);

	EXPECT_EQ(rejected + 1, ServerStats(0).rejected);
	EXPECT_EQ(0u, BufferedInputs());
}

TEST_F(EcsTime, RedundancyCoversLostInputs)
{
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{});
	flecs::world &client = AddClient({}, &AddDriver);
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced && Spawned(client, avatar); }));
	avatar.add<ecs::OwnedBy>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return avatar.has<ecs::InputStatus>(); }));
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
			const auto &s = avatar.get<ecs::InputStatus>();
			printf("srv=%u sim=%u est=%.2f tickMs=%.2f input=%u fresh=%d stamp=%u\n", server.get<ecs::ReplicationTick>().value, t.simulationTick, t.serverTick, t.tickMs, s.tick, s.fresh,
			       avatar.get<Move>().stamp);
		}
	}
	const auto before = ServerStats(0);
	Frames(200);
	const auto after = ServerStats(0);
	const uint64_t received = after.inputs - before.inputs, missed = after.inputsMissed - before.inputsMissed;
	EXPECT_GT(received, 0u);
	EXPECT_LE(missed * 20, received + missed); // at most 5% repeated despite 25% loss
}

TEST_F(EcsTime, RemoteEntitiesAreInterpolatedBehindTheServer)
{
	flecs::entity mover = server.entity().add<ecs::Replicated>().set(Position{});
	server.system("Move").kind<ecs::SimulatePhase>().run([mover](flecs::iter &it)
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
		EXPECT_GE(presented, previous); // smooth: never goes back
		previous = presented;
	}
}

namespace ecs_prediction_tests_detail
{
// Server and client run the same simulation; the client predicts the avatar it controls.
class EcsPrediction : public EcsTime
{
protected:
	flecs::entity avatar;
	bool bump = false; // the server alone adds an impulse (a collision the client cannot predict)

	void SetUp() override
	{
		StartServer();
		AddSimulation(server);
		server.system("Bump").kind<ecs::SimulatePhase>().run([this](flecs::iter &)
		                                                     {
			if (!bump){
				return;
}
			Position p = avatar.get<Position>();
			p.x += 100;
			avatar.set(p);
			bump = false; });
		avatar = server.entity().add<ecs::Replicated>().set(Position{});
	}

	flecs::world &AddPredictingClient(double correctionTicks = 0)
	{
		ecs::ClientConfig config;
		config.predictControlled = true;
		config.correctionTicks = correctionTicks;
		return AddClient(config, [](flecs::world &world)
		                 {
			AddDriver(world);
			AddSimulation(world); });
	}

	void Control(flecs::world &client)
	{
		ASSERT_TRUE(RunUntil([&]
		                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
		avatar.add<ecs::OwnedBy>(ClientEntity(0));
		ASSERT_TRUE(RunUntil([&]
		                     { return Mirror(client, avatar).has<ecs::Predicted>(); }));
		Frames(60);
	}

	// The prediction is ahead of the confirmed state by the ticks in flight, one unit per tick.
	void ExpectAheadByTheTicksInFlight(flecs::world &client)
	{
		const auto &timeline = client.get<ecs::Timeline>();
		const float predicted = Mirror(client, avatar).get<Position>().x;
		const float confirmed = avatar.get<Position>().x;
		const float ahead = static_cast<float>(timeline.simulationTick) - static_cast<float>(server.get<ecs::ReplicationTick>().value);
		EXPECT_NEAR(confirmed + ahead, predicted, 2.0f);
	}
};
} // namespace ecs_prediction_tests_detail

using namespace ecs_prediction_tests_detail;

TEST_F(EcsPrediction, CorrectPredictionsNeverRollBack)
{
	flecs::world &client = AddPredictingClient();
	Control(client);
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	Frames(200);
	EXPECT_EQ(settled, client.get<ecs::Timeline>().rollbacks);
	ExpectAheadByTheTicksInFlight(client);
}

TEST_F(EcsPrediction, QuantizedPredictionsDoNotRollBackOnRounding)
{
	// After any restore the client simulates from a value rounded to the centimetre while the
	// server keeps its exact float: a prediction a rounding away is still a correct one.
	avatar.set(Glide{0.123f});
	flecs::world &client = AddPredictingClient();
	Control(client);
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	Frames(200);
	EXPECT_LE(client.get<ecs::Timeline>().rollbacks, settled + 1);
	const auto &timeline = client.get<ecs::Timeline>();
	const float ahead = static_cast<float>(timeline.simulationTick) - static_cast<float>(server.get<ecs::ReplicationTick>().value);
	EXPECT_NEAR(avatar.get<Glide>().x + ahead * 0.337f, Mirror(client, avatar).get<Glide>().x, 0.7f);
}

TEST_F(EcsPrediction, MispredictionRollsBackAndReplaysSimulatePhase)
{
	flecs::world &client = AddPredictingClient();
	Control(client);
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	bump = true;
	Frames(60);
	EXPECT_GT(client.get<ecs::Timeline>().rollbacks, before);
	// After the replay the prediction includes the impulse and is ahead again.
	ExpectAheadByTheTicksInFlight(client);
	// And it is stable again.
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	Frames(60);
	EXPECT_EQ(settled, client.get<ecs::Timeline>().rollbacks);
}

TEST_F(EcsPrediction, AReplayRunsTheSimulationInThePipelinesOrder)
{
	std::string forward, replayed;
	ecs::ClientConfig config;
	config.predictControlled = true;
	flecs::world &client = AddClient(config, [&](flecs::world &world)
	                                 {
		AddDriver(world);
		AddSimulation(world);
		// A freed id, which the next system recycles: the pipeline orders systems by their whole
		// id, generation included.
		world.entity().destruct();
		auto record = [&world, &forward, &replayed](char name)
		{
			return [&world, &forward, &replayed, name](flecs::iter &)
			{ (world.get<ecs::Timeline>().rollingBack ? replayed : forward) += name; };
		};
		const flecs::entity first = world.system("First").kind<ecs::SimulatePhase>().run(record('a'));
		const flecs::entity second = world.system("Second").kind<ecs::SimulatePhase>().run(record('b'));
		ASSERT_NE(static_cast<uint32_t>(first.id()) < static_cast<uint32_t>(second.id()), first.id() < second.id()); });
	Control(client);
	bump = true;
	Frames(60);
	ASSERT_GT(client.get<ecs::Timeline>().rollbacks, 0u);
	ASSERT_GE(forward.size(), 2u);
	ASSERT_GE(replayed.size(), 2u);
	EXPECT_EQ(forward.substr(0, 2), replayed.substr(0, 2));
}

TEST_F(EcsPrediction, WithoutAMispredictionThePredictionIsPresented)
{
	flecs::world &client = AddPredictingClient(10);
	Control(client);
	for (int i = 0; i < 30; ++i)
	{
		Frame();
		flecs::entity mirror = Mirror(client, avatar);
		ASSERT_TRUE(mirror.has<ecs::Interpolated<Position>>());
		EXPECT_EQ(mirror.get<Position>().x, mirror.get<ecs::Interpolated<Position>>().value.x);
	}
}

TEST_F(EcsPrediction, CorrectionTicksSmoothAMispredictionInsteadOfJumping)
{
	// The server alone adds 100 to x: the prediction jumps by 100 at the rollback, what is
	// presented joins it over 10 ticks.
	flecs::world &client = AddPredictingClient(10);
	Control(client);
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	bump = true;
	float shown = Mirror(client, avatar).get<ecs::Interpolated<Position>>().value.x;
	float largestStep = 0, largestJump = 0;
	float previous = Mirror(client, avatar).get<Position>().x;
	for (int i = 0; i < 40; ++i)
	{
		Frame();
		flecs::entity mirror = Mirror(client, avatar);
		const float now = mirror.get<ecs::Interpolated<Position>>().value.x;
		largestStep = std::max(largestStep, now - shown);
		largestJump = std::max(largestJump, mirror.get<Position>().x - previous);
		shown = now;
		previous = mirror.get<Position>().x;
	}
	ASSERT_GT(client.get<ecs::Timeline>().rollbacks, before);
	EXPECT_GT(largestJump, 90.0f) << "the prediction itself jumps";
	EXPECT_LT(largestStep, 13.0f) << "a tick's own move (1) plus a tenth of the error (10), and some";
	// Corrected in full once the ticks have passed.
	flecs::entity mirror = Mirror(client, avatar);
	EXPECT_FLOAT_EQ(mirror.get<Position>().x, mirror.get<ecs::Interpolated<Position>>().value.x);
}

TEST_F(EcsPrediction, ConfirmedValuesDoNotOverwriteThePrediction)
{
	flecs::world &client = AddPredictingClient();
	Control(client);
	// The live value runs ahead of every value the server has confirmed.
	EXPECT_GT(Mirror(client, avatar).get<Position>().x, avatar.get<Position>().x);
}

TEST_F(EcsPrediction, ReplayRunsWithThePastInputs)
{
	// The client's input changes every tick: a replay that used the newest input instead of
	// each tick's own would never converge.
	ecs::ClientConfig config;
	config.predictControlled = true;
	flecs::world &client = AddClient(config, [](flecs::world &world)
	                                 {
		world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                  { it.entity(row).set(Move{}); });
		world.system<Move>("Drive").with<ecs::Controlled>().kind(flecs::OnUpdate).each([](flecs::iter &it, size_t, Move &move)
		                                                                                 {
			const uint32_t tick = it.world().get<ecs::Timeline>().simulationTick;
			move = Move{static_cast<int32_t>(tick % 3), tick}; });
		AddSimulation(world); });
	Control(client);
	const uint32_t before = client.get<ecs::Timeline>().rollbacks;
	bump = true;
	Frames(60);
	EXPECT_GT(client.get<ecs::Timeline>().rollbacks, before);
	const uint32_t settled = client.get<ecs::Timeline>().rollbacks;
	Frames(60);
	EXPECT_EQ(settled, client.get<ecs::Timeline>().rollbacks);
}

namespace ecs_prediction_tests_detail
{
// Latency rises mid-session, so the client must simulate ~5 ticks further ahead. Returns the
// ticks it repeated or skipped, its resyncs, and its final tick scale. With honorScale the game
// loop applies Timeline::tickScale to its fixed step, as a game using stretchTime does.
struct Drift
{
	uint32_t adjusted = 0, resyncs = 0;
	double scale = 1.0, lowestScale = 1.0;
	bool steady = false;
};

class EcsTimeStretch : public EcsTime
{
protected:
	Drift RunLatencyRise(flecs::world &client, bool honorScale);
};

Drift EcsTimeStretch::RunLatencyRise(flecs::world &client, bool honorScale)
{
	double nextServer = 0, nextClient = 0, now = 0, lowest = 1.0;
	auto run = [&](double ms)
	{
		for (const double end = now + ms; now < end; now += 1)
		{
			net.Step(1);
			if (now >= nextServer)
			{
				server.progress();
				nextServer += 10;
			}
			if (now >= nextClient)
			{
				client.progress();
				lowest = std::min(lowest, client.get<ecs::Timeline>().tickScale);
				nextClient += 10 * (honorScale ? client.get<ecs::Timeline>().tickScale : 1.0);
			}
		}
	};
	run(2000);
	const ecs::Timeline before = client.get<ecs::Timeline>();
	SimulatedNetwork::LinkRule slower;
	slower.delayMs = 25;
	net.SetLinkBothWays(clients[0].peer, serverPeer, slower);
	run(6000);
	const ecs::Timeline after = client.get<ecs::Timeline>();
	Drift drift;
	drift.adjusted = after.adjustedTicks - before.adjustedTicks;
	drift.resyncs = after.resyncs - before.resyncs;
	drift.scale = after.tickScale;
	drift.steady = std::abs(after.tickScale - 1.0) < 1e-9;
	drift.lowestScale = lowest;
	return drift;
}
} // namespace ecs_prediction_tests_detail

using namespace ecs_prediction_tests_detail;

TEST_F(EcsTimeStretch, StretchingTimeFollowsALatencyRiseWithoutRepeatingTicks)
{
	ecs::ClientConfig config;
	config.stretchTime = true;
	flecs::world &client = AddClient(config);
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced; }));
	const Drift drift = RunLatencyRise(client, true);
	EXPECT_LT(drift.lowestScale, 0.99) << "the client sped up to get further ahead";
	EXPECT_EQ(0u, drift.adjusted) << "stretching should absorb the drift";
	EXPECT_EQ(0u, drift.resyncs);
	EXPECT_TRUE(drift.steady) << "back on target, tick scale " << drift.scale;
}

TEST_F(EcsTimeStretch, WithoutStretchingTheClientRepeatsOrSkipsTicks)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::Timeline>().synced; }));
	const Drift drift = RunLatencyRise(client, false);
	EXPECT_GT(drift.adjusted, 0u);
	EXPECT_EQ(1.0, client.get<ecs::Timeline>().tickScale);
}

TEST_F(EcsPrediction, TurningCorrectionsOffRemovesWhatTheyPresented)
{
	flecs::world &client = AddPredictingClient(10);
	Control(client);
	ASSERT_TRUE(Mirror(client, avatar).has<ecs::Interpolated<Position>>());
	ecs::ClientConfig config = client.get<ecs::Client>().config;
	config.correctionTicks = 0;
	client.set(ecs::Client{clients[0].peer, config});
	Frame();
	EXPECT_FALSE(Mirror(client, avatar).has<ecs::Interpolated<Position>>()) << "it would show a frozen value";
}

TEST(EcsPredictionConfig, AnInfiniteCorrectionIsRefused)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(1);
	flecs::world world;
	world.import <Protocol>();
	ecs::ClientConfig config;
	config.correctionTicks = HUGE_VAL;
	world.set(ecs::Client{peer, config});
	EXPECT_TRUE(world.has<ecs::ProtocolError>());
}
