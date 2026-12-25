/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication's value encoding: the bit codes, lanes (quantization, smallest-three
 *  rotations, every reflected kind), delta encoding against a baseline, extrapolation, rule sets;
 *  and, end to end on the simulated network, deltas against acknowledged baselines.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "../../Source/src/ecs_internal.h"
#include "EcsFixture.h"

using namespace MafiaNet;
using MafiaNet::ecstest::EcsNet;
namespace lanes = MafiaNet::ecs::detail;

namespace lanes_test
{
struct Position
{
	float x = 0, y = 0, z = 0;
};

struct Rotation
{
	float x = 0, y = 0, z = 0, w = 1;
};

struct Pose
{
	Position position;
	Rotation rotation;
};

// Unbounded quantization (no range): a signed integer of the precision.
struct Altitude
{
	double metres = 0;
};

struct Stats
{
	bool alive = false;
	int32_t health = 0; // ranged 0..200: 8 bits
	uint16_t ammo = 0; // unranged: var-bits
	int64_t score = 0; // unranged, signed
	uint8_t team = 0; // 8 bits
	float raw = 0; // unquantized: 32 bits
	std::string name; // a blob
	std::vector<int32_t> inventory;
	flecs::entity_t target = 0;
};

// Steady motion, delta-encoded against an extrapolation of the last two acknowledged values.
struct Glider
{
	float x = 0;
};

struct Drifter
{
	float x = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		ecs::ReflectVector<int32_t>(world);
		world.component<Position>()
		    .member<float>("x")
		    .range(-8192, 8192)
		    .member<float>("y")
		    .range(-8192, 8192)
		    .member<float>("z")
		    .range(-64, 1024)
		    .set(ecs::Quantize{0.01})
		    .add<ecs::Replicate>();
		world.component<Rotation>().member<float>("x").member<float>("y").member<float>("z").member<float>("w").set(ecs::SmallestThree{12});
		world.component<Pose>().member<Position>("position").member<Rotation>("rotation").add<ecs::Replicate>();
		world.component<Altitude>().member<double>("metres").set(ecs::Quantize{0.001}).add<ecs::Replicate>();
		world.component<Stats>()
		    .member<bool>("alive")
		    .member<int32_t>("health")
		    .range(0, 200)
		    .member<uint16_t>("ammo")
		    .member<int64_t>("score")
		    .member<uint8_t>("team")
		    .member<float>("raw")
		    .member<std::string>("name")
		    .member<std::vector<int32_t>>("inventory")
		    .member(flecs::Entity, "target")
		    .add<ecs::Replicate>();
		world.component<Glider>().member<float>("x").range(-10000, 10000).set(ecs::Quantize{0.01}).add<ecs::Replicate>().add<ecs::Extrapolate>();
		world.component<Drifter>().member<float>("x").range(-10000, 10000).set(ecs::Quantize{0.01}).add<ecs::Replicate>();
	}
};

// A resolved value type of \a T (as the protocol builds it), for the codec-level tests.
template <class T>
lanes::ValueType TypeOf(flecs::world &world)
{
	world.import <Protocol>();
	lanes::ValueType type;
	std::string error;
	EXPECT_TRUE(lanes::ResolveValueType(world.c_ptr(), world.component<T>().id(), type, error)) << error;
	return type;
}

template <class T>
lanes::Lanes LanesOf(const lanes::ValueType &type, const T &value)
{
	lanes::Lanes lanes;
	lanes::QuantizeValue(type, &value, lanes, ecs::WriteContext{type.world, 0});
	return lanes;
}

template <class T>
T ValueOf(const lanes::ValueType &type, const lanes::Lanes &lanes)
{
	T value{};
	ecs::ReadContext context;
	context.world = type.world;
	EXPECT_TRUE(lanes::DequantizeValue(type, lanes, &value, context));
	return value;
}

unsigned TotalBits(const lanes::ValueType &type)
{
	unsigned bits = 0;
	for (const auto &lane : type.lanes)
	{
		bits += lane.bits;
	}
	return bits;
}
} // namespace lanes_test

using namespace lanes_test;

// --- Bit codes ---------------------------------------------------------------------------------

TEST(EcsBitCodes, FixedWidthVarBitsAndGapsRoundTrip)
{
	std::mt19937_64 random(7);
	BitStream out;
	std::vector<std::pair<uint64_t, unsigned>> fixed;
	for (unsigned bits = 0; bits <= 64; ++bits)
	{
		const uint64_t value = bits == 64 ? random() : bits == 0 ? 0
		                                                         : random() & ((uint64_t(1) << bits) - 1);
		fixed.emplace_back(value, bits);
		lanes::WriteBitsU(out, value, bits);
	}
	const std::vector<uint64_t> varValues = {0, 15, 16, 255, 256, 65535, 65536, 0xffffffffull, 0x100000000ull, std::numeric_limits<uint64_t>::max()};
	for (uint64_t v : varValues)
	{
		lanes::WriteVarBits(out, v);
	}
	const std::vector<uint64_t> gaps = {0, 7, 8, 63, 64, 1023, 1024, 0xffffffffull};
	for (uint64_t g : gaps)
	{
		lanes::WriteGap(out, g);
	}

	for (const auto &[value, bits] : fixed)
	{
		uint64_t read = 0;
		ASSERT_TRUE(lanes::ReadBitsU(out, read, bits));
		EXPECT_EQ(value, read) << bits << " bits";
	}
	for (uint64_t v : varValues)
	{
		uint64_t read = 0;
		ASSERT_TRUE(lanes::ReadVarBits(out, read));
		EXPECT_EQ(v, read);
	}
	for (uint64_t g : gaps)
	{
		uint64_t read = 0;
		ASSERT_TRUE(lanes::ReadGap(out, read));
		EXPECT_EQ(g, read);
	}
	uint64_t past;
	EXPECT_FALSE(lanes::ReadBitsU(out, past, 1));
	EXPECT_FALSE(lanes::ReadVarBits(out, past));
}

TEST(EcsBitCodes, SmallValuesAreShort)
{
	BitStream a, b;
	lanes::WriteVarBits(a, 9);
	lanes::WriteGap(b, 3);
	EXPECT_EQ(5u, a.GetNumberOfBitsUsed()); // 1 prefix bit + 4
	EXPECT_EQ(4u, b.GetNumberOfBitsUsed()); // 1 prefix bit + 3
}

TEST(EcsBitCodes, RuleSetsRoundTripAndPickTheSmallerForm)
{
	for (uint32_t ruleCount : {1u, 5u, 16u, 40u, 64u})
	{
		for (uint64_t mask : {uint64_t(0), uint64_t(1), uint64_t(0x5), uint64_t(1) << (ruleCount - 1), ruleCount == 64 ? ~uint64_t(0) : (uint64_t(1) << ruleCount) - 1})
		{
			BitStream out;
			lanes::WriteRuleSet(out, mask, ruleCount);
			uint64_t read = 0;
			ASSERT_TRUE(lanes::ReadRuleSet(out, read, ruleCount));
			EXPECT_EQ(mask & (ruleCount == 64 ? ~uint64_t(0) : (uint64_t(1) << ruleCount) - 1), read);
		}
	}
	// One rule of 40: a count and one index (1 + 6 + 6 bits), not 40 mask bits.
	BitStream one;
	lanes::WriteRuleSet(one, uint64_t(1) << 33, 40);
	EXPECT_EQ(13u, one.GetNumberOfBitsUsed());
}

// --- Lanes ---------------------------------------------------------------------------------------

TEST(EcsLanes, RangedFloatsTakeTheBitsTheirPrecisionNeeds)
{
	flecs::world world;
	const auto type = TypeOf<Position>(world);
	ASSERT_EQ(3u, type.lanes.size());
	EXPECT_EQ(21u, type.lanes[0].bits); // 16384 m at 1 cm
	EXPECT_EQ(21u, type.lanes[1].bits);
	EXPECT_EQ(17u, type.lanes[2].bits); // 1088 m at 1 cm
}

TEST(EcsLanes, QuantizedValuesRoundTripWithinPrecisionAndClamp)
{
	flecs::world world;
	const auto type = TypeOf<Position>(world);
	std::mt19937 random(3);
	std::uniform_real_distribution<float> coordinate(-8000, 8000);
	for (int i = 0; i < 1000; ++i)
	{
		const Position p{coordinate(random), coordinate(random), coordinate(random) / 20 + 480};
		const Position q = ValueOf<Position>(type, LanesOf(type, p));
		EXPECT_NEAR(p.x, q.x, 0.0051);
		EXPECT_NEAR(p.y, q.y, 0.0051);
		EXPECT_NEAR(p.z, q.z, 0.0051);
	}
	const Position outside = ValueOf<Position>(type, LanesOf(type, Position{1e9f, -1e9f, std::numeric_limits<float>::quiet_NaN()}));
	EXPECT_NEAR(8192.0f, outside.x, 0.01);
	EXPECT_NEAR(-8192.0f, outside.y, 0.01);
	EXPECT_NEAR(-64.0f, outside.z, 0.01); // NaN: the lower bound
}

TEST(EcsLanes, UnboundedQuantizationIsASignedInteger)
{
	flecs::world world;
	const auto type = TypeOf<Altitude>(world);
	ASSERT_EQ(1u, type.lanes.size());
	EXPECT_EQ(lanes::LaneKind::Signed, type.lanes[0].kind);
	for (double metres : {0.0, 1.2345, -98765.4321, 1e12})
	{
		EXPECT_NEAR(metres, ValueOf<Altitude>(type, LanesOf(type, Altitude{metres})).metres, 0.00051);
	}
}

TEST(EcsLanes, SmallestThreeKeepsTheRotation)
{
	flecs::world world;
	const auto type = TypeOf<Pose>(world);
	// Position 3 lanes, rotation index + 3 parts.
	ASSERT_EQ(7u, type.lanes.size());
	EXPECT_EQ(2u + 3 * 12, type.lanes[3].bits + type.lanes[4].bits + type.lanes[5].bits + type.lanes[6].bits);
	std::mt19937 random(11);
	std::normal_distribution<float> normal;
	for (int i = 0; i < 1000; ++i)
	{
		Rotation r{normal(random), normal(random), normal(random), normal(random)};
		const float length = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
		r = {r.x / length, r.y / length, r.z / length, r.w / length};
		const Pose back = ValueOf<Pose>(type, LanesOf(type, Pose{{}, r}));
		// q and -q are the same rotation.
		const float dot = r.x * back.rotation.x + r.y * back.rotation.y + r.z * back.rotation.z + r.w * back.rotation.w;
		EXPECT_GT(std::fabs(dot), 0.9999f);
	}
}

TEST(EcsLanes, EveryKindRoundTripsInFullAndAsADelta)
{
	flecs::world world;
	const auto type = TypeOf<Stats>(world);
	Stats a;
	a.alive = true;
	a.health = 150;
	a.ammo = 31000;
	a.score = -123'456'789'012;
	a.team = 7;
	a.raw = 3.25f;
	a.name = "hello, lanes";
	a.inventory = {1, -2, 300'000};
	Stats b = a;
	b.health = 151;
	b.name = "changed";
	b.inventory.push_back(4);
	b.raw = -1.5f;

	const lanes::Lanes la = LanesOf(type, a), lb = LanesOf(type, b);
	ecs::ReadContext context;
	context.world = world.c_ptr();

	BitStream full;
	lanes::WriteAbsolute(type, lb, full);
	lanes::Lanes readFull;
	ASSERT_TRUE(lanes::ReadAbsolute(type, full, readFull, context));
	EXPECT_TRUE(readFull == lb);

	BitStream delta;
	lanes::WriteDelta(type, lb, la, delta);
	lanes::Lanes readDelta;
	ASSERT_TRUE(lanes::ReadDelta(type, delta, &la, readDelta, context));
	EXPECT_TRUE(readDelta == lb);
	const Stats back = ValueOf<Stats>(type, readDelta);
	EXPECT_EQ(151, back.health);
	EXPECT_EQ("changed", back.name);
	EXPECT_EQ(4u, back.inventory.size());
	EXPECT_EQ(-123'456'789'012, back.score);
	EXPECT_FLOAT_EQ(-1.5f, back.raw);
	// A delta is smaller than the value in full, and against itself every lane is one bit.
	EXPECT_LT(delta.GetNumberOfBitsUsed(), full.GetNumberOfBitsUsed());
	BitStream same;
	lanes::WriteDelta(type, lb, lb, same);
	EXPECT_EQ(type.lanes.size(), same.GetNumberOfBitsUsed());
}

TEST(EcsLanes, RangedIntegersClampToTheirRange)
{
	flecs::world world;
	const auto type = TypeOf<Stats>(world);
	Stats s;
	s.health = 999;
	EXPECT_EQ(200, ValueOf<Stats>(type, LanesOf(type, s)).health);
	s.health = -5;
	EXPECT_EQ(0, ValueOf<Stats>(type, LanesOf(type, s)).health);
}

TEST(EcsLanes, MalformedInputIsRefused)
{
	flecs::world world;
	const auto type = TypeOf<Stats>(world);
	Stats s;
	s.name = "x";
	const lanes::Lanes lanes = LanesOf(type, s);
	BitStream full;
	lanes::WriteAbsolute(type, lanes, full);
	ecs::ReadContext context;
	context.world = world.c_ptr();
	// Every truncation of a valid encoding is refused.
	for (BitSize_t cut = 0; cut < full.GetNumberOfBitsUsed(); ++cut)
	{
		BitStream truncated(full.GetData(), BITS_TO_BYTES(cut), true);
		truncated.SetWriteOffset(cut);
		lanes::Lanes out;
		EXPECT_FALSE(lanes::ReadAbsolute(type, truncated, out, context)) << cut;
	}
	// A bounded lane beyond its range is refused.
	const auto position = TypeOf<Position>(world);
	BitStream bad;
	lanes::WriteBitsU(bad, (uint64_t(1) << 21) - 1, 21); // above 1638400
	lanes::WriteBitsU(bad, 0, 21);
	lanes::WriteBitsU(bad, 0, 17);
	lanes::Lanes out;
	EXPECT_FALSE(lanes::ReadAbsolute(position, bad, out, context));
}

TEST(EcsLanes, ExtrapolationContinuesLinearMotion)
{
	flecs::world world;
	const auto type = TypeOf<Glider>(world);
	const lanes::Lanes older = LanesOf(type, Glider{100.0f}), newer = LanesOf(type, Glider{110.0f});
	const Glider predicted = ValueOf<Glider>(type, lanes::Extrapolated(type, older, 10, newer, 12, 14));
	EXPECT_NEAR(120.0f, predicted.x, 0.011);
	// Steady motion against the prediction is a single unchanged bit.
	BitStream delta;
	lanes::WriteDelta(type, LanesOf(type, Glider{120.0f}), lanes::Extrapolated(type, older, 10, newer, 12, 14), delta);
	EXPECT_EQ(1u, delta.GetNumberOfBitsUsed());
}

TEST(EcsLanes, QuantizationIsPartOfTheProtocol)
{
	flecs::world a, b;
	a.import <Protocol>();
	b.import <Protocol>();
	EXPECT_EQ(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
	b.component<Position>().set(ecs::Quantize{0.001});
	EXPECT_NE(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
}

// --- End to end ---------------------------------------------------------------------------------

namespace ecs_lanes_tests_detail
{
class EcsDelta : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }
};
} // namespace ecs_lanes_tests_detail

using namespace ecs_lanes_tests_detail;

TEST_F(EcsDelta, NetworkIdsAreDenseAndNameMirrors)
{
	StartServer();
	flecs::entity a = server.entity().add<ecs::Replicated>().set(Drifter{1});
	flecs::entity b = server.entity().add<ecs::Replicated>().set(Drifter{2});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, a) && Spawned(client, b); }));
	EXPECT_EQ(1u, a.get<ecs::NetworkId>().value);
	EXPECT_EQ(2u, b.get<ecs::NetworkId>().value);
	EXPECT_EQ(2u, Mirror(client, b).get<ecs::Remote>().networkId);
	// A freed id waits out its quarantine: the next entity gets a new one.
	a.destruct();
	flecs::entity c = server.entity().add<ecs::Replicated>().set(Drifter{3});
	Frames(2);
	EXPECT_EQ(3u, c.get<ecs::NetworkId>().value);
}

TEST_F(EcsDelta, QuantizedValuesArriveWithinTheirPrecision)
{
	StartServer();
	flecs::entity e = server.entity().add<ecs::Replicated>().set(Position{12.3456f, -7000.001f, 1.0f});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, e); }));
	const Position p = Mirror(client, e).get<Position>();
	EXPECT_NEAR(12.3456f, p.x, 0.0051);
	EXPECT_NEAR(-7000.001f, p.y, 0.0051);
}

TEST(EcsDeltaSizes, AcknowledgedBaselinesAndExtrapolationShrinkMutations)
{
	// One moving entity, once per configuration: deltas against defaults, against acknowledged
	// baselines, and against an extrapolation of the last two.
	auto run = [](uint32_t window, bool extrapolate)
	{
		SimulatedNetwork net;
		RakPeer *serverPeer = net.AddPeer(4, 4);
		RakPeer *clientPeer = net.AddPeer(1);
		net.SetReceiveEnabled(serverPeer, false);
		net.SetReceiveEnabled(clientPeer, false);
		flecs::world server, client;
		server.import <Protocol>();
		client.import <Protocol>();
		ecs::ServerConfig config;
		config.deltaHistoryTicks = window;
		server.set(ecs::Server{serverPeer, config});
		client.set(ecs::Client{clientPeer});
		flecs::entity e = server.entity().add<ecs::Replicated>();
		if (extrapolate)
		{
			e.set(Glider{0});
		}
		else
		{
			e.set(Drifter{0});
		}
		EXPECT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(clientPeer, serverPeer));
		// A real round trip: baselines are several ticks old.
		SimulatedNetwork::LinkRule link;
		link.delayMs = 30;
		net.SetLinkBothWays(clientPeer, serverPeer, link);
		auto frame = [&]
		{
			net.Step(10);
			server.progress();
			client.progress();
		};
		for (int i = 0; i < 100 && !ecs::FindRemote(client, e); ++i)
		{
			frame();
		}
		for (int i = 0; i < 20; ++i)
		{
			frame();
		}
		uint64_t before = 0;
		server.each([&](const ecs::ConnectedClient &, const ecs::ReplicationStats &s)
		            { before = s.mutationBytes; });
		for (int i = 1; i <= 200; ++i)
		{
			// 25 m/s at 100 ticks per second, from far away: big absolute values, steady steps.
			const float x = 5000.0f + static_cast<float>(i) * 0.25f;
			if (extrapolate)
			{
				e.set(Glider{x});
			}
			else
			{
				e.set(Drifter{x});
			}
			frame();
		}
		uint64_t after = 0;
		server.each([&](const ecs::ConnectedClient &, const ecs::ReplicationStats &s)
		            { after = s.mutationBytes; });
		for (int i = 0; i < 20; ++i)
		{
			frame();
		}
		const flecs::entity mirror(client, ecs::FindRemote(client, e));
		const float x = extrapolate ? mirror.get<Glider>().x : mirror.get<Drifter>().x;
		EXPECT_NEAR(5050.0f, x, 0.011) << "window " << window;
		return after - before;
	};
	const uint64_t againstDefaults = run(0, false);
	const uint64_t againstBaselines = run(32, false);
	const uint64_t extrapolated = run(32, true);
	EXPECT_LT(againstBaselines, againstDefaults);
	EXPECT_LT(extrapolated, againstBaselines);
}

TEST_F(EcsDelta, ConvergesUnderLossWithAShortWindow)
{
	// A window shorter than the round trip: most baselines are too old, and the encoder falls
	// back to defaults; loss and reordering on top. Every value still converges.
	ecs::ServerConfig config;
	config.deltaHistoryTicks = 3;
	StartServer(config);
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 20; ++i)
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Position{static_cast<float>(i), 0, 0}).set(Stats{}));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && Spawned(client, entities.back()); }));
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 40;
	lossy.jitterMs = 30;
	lossy.reorderPerThousand = 100;
	lossy.reorderDelayMs = 30;
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	for (int frame = 1; frame <= 300; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			Stats s;
			s.health = static_cast<int32_t>((frame + i) % 200);
			s.name = "n" + std::to_string(frame % 7);
			entities[i].set(Position{static_cast<float>(i) + frame * 0.1f, 0, 0}).set(s);
		}
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     {
		for (size_t i = 0; i < entities.size(); ++i)
		{
			const flecs::entity mirror = Mirror(client, entities[i]);
			if (std::fabs(mirror.get<Position>().x - entities[i].get<Position>().x) > 0.006f || mirror.get<Stats>().health != entities[i].get<Stats>().health ||
			    mirror.get<Stats>().name != entities[i].get<Stats>().name){
				return false;
}
		}
		return true; }));
	EXPECT_EQ(0u, ClientStats(client).rejected);
}

TEST(EcsLanes, ParsingWithoutABaselineConsumesTheSameBits)
{
	// An entry for an entity the receiver no longer holds (or a stale one whose baseline is gone)
	// is parsed without its baseline: the rest of the message must still line up.
	flecs::world world;
	const auto type = TypeOf<Stats>(world);
	Stats a, b;
	a.name = "a";
	b.name = "bb";
	b.health = 77;
	b.inventory = {9, 8, 7};
	const lanes::Lanes la = LanesOf(type, a), lb = LanesOf(type, b);
	BitStream delta;
	lanes::WriteDelta(type, lb, la, delta);
	lanes::WriteBitsU(delta, 0x2a, 7); // what follows the entry
	ecs::ReadContext context;
	context.world = world.c_ptr();
	lanes::Lanes parsed;
	ASSERT_TRUE(lanes::ReadDelta(type, delta, nullptr, parsed, context));
	uint64_t marker = 0;
	ASSERT_TRUE(lanes::ReadBitsU(delta, marker, 7));
	EXPECT_EQ(0x2au, marker);
}

// --- Entropy coding ------------------------------------------------------------------------------

TEST(EcsEntropy, RoundTripsAnyBitsAndShrinksPatterns)
{
	std::mt19937 random(5);
	for (BitSize_t bits : {BitSize_t(0), BitSize_t(1), BitSize_t(7), BitSize_t(9), BitSize_t(1000), BitSize_t(20000)})
	{
		// Patterned data: a repeated 13-bit shape with a little noise, like entries of one type.
		BitStream plain;
		for (BitSize_t i = 0; i < bits; ++i)
		{
			plain.Write((i % 13 == 3 || i % 13 == 7 || random() % 50 == 0) != 0);
		}
		BitStream packed;
		lanes::CompressBits(plain.GetData(), plain.GetNumberOfBitsUsed(), packed);
		BitStream back;
		ASSERT_TRUE(lanes::DecompressBits(packed, back));
		ASSERT_EQ(plain.GetNumberOfBitsUsed(), back.GetNumberOfBitsUsed());
		for (BitSize_t i = 0; i < bits; ++i)
		{
			bool a = false, b = true;
			ASSERT_TRUE(plain.Read(a));
			ASSERT_TRUE(back.Read(b));
			ASSERT_EQ(a, b) << i;
		}
		if (bits >= 20000) // long enough for the model to learn the shape
		{
			EXPECT_LT(packed.GetNumberOfBitsUsed(), bits / 2);
		}
	}
}

TEST(EcsEntropy, MalformedInputIsRefusedWithoutHarm)
{
	std::mt19937 random(9);
	BitStream plain;
	for (int i = 0; i < 4000; ++i)
	{
		plain.Write(random() % 3 == 0);
	}
	BitStream packed;
	lanes::CompressBits(plain.GetData(), plain.GetNumberOfBitsUsed(), packed);
	// Truncated: refused.
	BitStream truncated(packed.GetData(), packed.GetNumberOfBytesUsed() / 2, true);
	BitStream out;
	EXPECT_FALSE(lanes::DecompressBits(truncated, out));
	// Garbage: refused or decoded to something bounded, never a crash or an overrun.
	for (int round = 0; round < 200; ++round)
	{
		std::vector<unsigned char> bytes(1 + random() % 64);
		for (auto &b : bytes)
		{
			b = static_cast<unsigned char>(random());
		}
		BitStream garbage(bytes.data(), static_cast<unsigned int>(bytes.size()), true);
		BitStream result;
		if (lanes::DecompressBits(garbage, result))
		{
			EXPECT_LE(result.GetNumberOfBitsUsed(), lanes::MaxRecordBits);
		}
	}
}

TEST(EcsEntropy, CompressedMessagesReplicateAndAreSmaller)
{
	// Many entities of one shape changing a little each tick: the coder learns their entries.
	auto run = [](bool compress)
	{
		SimulatedNetwork net;
		RakPeer *serverPeer = net.AddPeer(4, 4);
		RakPeer *clientPeer = net.AddPeer(1);
		net.SetReceiveEnabled(serverPeer, false);
		net.SetReceiveEnabled(clientPeer, false);
		flecs::world server, client;
		server.import <Protocol>();
		client.import <Protocol>();
		ecs::ServerConfig config;
		config.compressMessages = compress;
		server.set(ecs::Server{serverPeer, config});
		client.set(ecs::Client{clientPeer});
		std::vector<flecs::entity> entities;
		for (int i = 0; i < 200; ++i)
		{
			entities.push_back(server.entity().add<ecs::Replicated>().set(Position{static_cast<float>(i), 0, 0}));
		}
		EXPECT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(clientPeer, serverPeer));
		auto frame = [&]
		{
			net.Step(10);
			server.progress();
			client.progress();
		};
		for (int i = 0; i < 100 && !ecs::FindRemote(client, entities.back()); ++i)
		{
			frame();
		}
		for (int tick = 1; tick <= 100; ++tick)
		{
			for (size_t i = 0; i < entities.size(); ++i)
			{
				entities[i].set(Position{static_cast<float>(i) + tick * 0.05f, 0, 0});
			}
			frame();
		}
		for (int i = 0; i < 10; ++i)
		{
			frame();
		}
		for (size_t i = 0; i < entities.size(); ++i)
		{
			EXPECT_NEAR(static_cast<float>(i) + 5.0f, flecs::entity(client, ecs::FindRemote(client, entities[i])).get<Position>().x, 0.006);
		}
		uint64_t bytes = 0;
		server.each([&](const ecs::ConnectedClient &, const ecs::ReplicationStats &s)
		            { bytes = s.mutationBytes + s.updateBytes; });
		const auto *stats = client.try_get<ecs::ReplicationStats>();
		EXPECT_EQ(0u, stats ? stats->rejected : 1u);
		return bytes;
	};
	const uint64_t plain = run(false), compressed = run(true);
	EXPECT_LT(compressed, plain);
}
