/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication codecs: values travel from their Flecs reflection (every kind it describes,
 *  std::string and std::vector included), or through a Codec trait (Of, Archive, Bytes).
 */

#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <vector>

#include "EcsFixture.h"

using namespace MafiaNet;
using MafiaNet::ecstest::EcsNet;

namespace codec_test
{
enum class Color : int32_t
{
	Red,
	Green,
	Blue
};

struct Vec2
{
	float x = 0, y = 0;
};

// A collection element with a C array member: decoded member by member, not as lanes.
struct Segment
{
	int32_t ids[3] = {};
	float weight = 0;
};

struct Route
{
	std::vector<Segment> segments;
};

// A primitive string member (flecs::String, a char *): a blob lane of its own. The component has
// no hooks of its own: the test frees what each world holds.
struct Caption
{
	char *text = nullptr;
};

// One member of every kind reflection describes.
struct Everything
{
	bool flag = false;
	char letter = 0;
	uint8_t u8 = 0;
	int16_t i16 = 0;
	uint32_t u32 = 0;
	int64_t i64 = 0;
	float f32 = 0;
	double f64 = 0;
	std::string text;
	std::vector<int32_t> numbers;
	std::vector<Vec2> points;
	Color color = Color::Red;
	Vec2 nested;
	int32_t array[3] = {0, 0, 0};
	flecs::entity_t ref = 0;
};

// serialize(Ar &) through Codec::Archive.
struct Score
{
	int32_t points = 0;
	std::string holder;

	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & points & holder;
	}
};

// Raw bytes through Codec::Bytes.
struct Packed
{
	uint16_t a = 0;
	uint8_t b = 0;
};

// Centimetres in 16 bits through Codec::Of.
struct Quantized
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
		world.component<Vec2>().member<float>("x").member<float>("y");
		ecs::ReflectVector<Vec2>(world);
		world.component<Segment>().member<int32_t>("ids", 3).member<float>("weight");
		ecs::ReflectVector<Segment>(world);
		world.component<Route>().member<std::vector<Segment>>("segments").add<ecs::Replicate>();
		world.component<Caption>().member(flecs::String, "text").add<ecs::Replicate>();
		world.component<Everything>()
		    .member<bool>("flag")
		    .member<char>("letter")
		    .member<uint8_t>("u8")
		    .member<int16_t>("i16")
		    .member<uint32_t>("u32")
		    .member<int64_t>("i64")
		    .member<float>("f32")
		    .member<double>("f64")
		    .member<std::string>("text")
		    .member<std::vector<int32_t>>("numbers")
		    .member<std::vector<Vec2>>("points")
		    .member<Color>("color")
		    .member<Vec2>("nested")
		    .member<int32_t>("array", 3)
		    .member(flecs::Entity, "ref")
		    .add<ecs::Replicate>();
		world.component<Score>().set(ecs::Replicate{}).set(ecs::Codec::Archive<Score>());
		world.component<Packed>().set(ecs::Replicate{}).set(ecs::Codec::Bytes<Packed>());
		world.component<Quantized>().set(ecs::Replicate{}).set(ecs::Codec::Of<Quantized>([](const Quantized &value, BitStream &out, const ecs::WriteContext &)
		                                                                                 { out.Write(static_cast<int16_t>(std::lround(value.x * 100))); }, [](Quantized &value, BitStream &in, ecs::ReadContext &)
		                                                                                 {
			                                                                                    int16_t centimetres;
			                                                                                    if (!in.Read(centimetres)){
				                                                                                    return false;
}
			                                                                                    value.x = centimetres / 100.0f;
			                                                                                    return true; }, "cm", 2));
	}
};
} // namespace codec_test

using namespace codec_test;

namespace ecs_codec_tests_detail
{
class EcsCodec : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override { StartServer(); }
};
} // namespace ecs_codec_tests_detail

using namespace ecs_codec_tests_detail;

TEST_F(EcsCodec, ReflectionCarriesEveryKind)
{
	flecs::entity other = server.entity().add<ecs::Replicated>();
	Everything sent;
	sent.flag = true;
	sent.letter = 'q';
	sent.u8 = 200;
	sent.i16 = -1234;
	sent.u32 = 4'000'000'000u;
	sent.i64 = -9'000'000'000ll;
	sent.f32 = 1.5f;
	sent.f64 = -2.25;
	sent.text = "hello, flecs";
	sent.numbers = {1, -2, 3, 40000};
	sent.points = {{1, 2}, {3, 4}};
	sent.color = Color::Blue;
	sent.nested = {7, 8};
	sent.array[0] = 10;
	sent.array[1] = 20;
	sent.array[2] = 30;
	sent.ref = other.id();
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(sent);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity) && Spawned(client, other) && Mirror(client, entity).has<Everything>(); }));
	const Everything got = Mirror(client, entity).get<Everything>();
	EXPECT_EQ(sent.flag, got.flag);
	EXPECT_EQ(sent.letter, got.letter);
	EXPECT_EQ(sent.u8, got.u8);
	EXPECT_EQ(sent.i16, got.i16);
	EXPECT_EQ(sent.u32, got.u32);
	EXPECT_EQ(sent.i64, got.i64);
	EXPECT_FLOAT_EQ(sent.f32, got.f32);
	EXPECT_DOUBLE_EQ(sent.f64, got.f64);
	EXPECT_EQ(sent.text, got.text);
	EXPECT_EQ(sent.numbers, got.numbers);
	ASSERT_EQ(2u, got.points.size());
	EXPECT_FLOAT_EQ(3.f, got.points[1].x);
	EXPECT_EQ(sent.color, got.color);
	EXPECT_FLOAT_EQ(8.f, got.nested.y);
	EXPECT_EQ(30, got.array[2]);
	EXPECT_EQ(Mirror(client, other).id(), got.ref);

	// Collections shrink too.
	sent.numbers = {5};
	sent.text.clear();
	entity.set(sent);
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).get<Everything>().numbers.size() == 1; }));
	EXPECT_EQ(5, Mirror(client, entity).get<Everything>().numbers[0]);
	EXPECT_TRUE(Mirror(client, entity).get<Everything>().text.empty());
}

TEST_F(EcsCodec, AnArrayMemberOfACollectionElementRoundTrips)
{
	Route sent;
	sent.segments = {{{1, 2, 3}, 0.5f}, {{4, 5, 6}, 1.5f}};
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(sent);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity) && Mirror(client, entity).has<Route>(); }));
	const Route got = Mirror(client, entity).get<Route>();
	ASSERT_EQ(2u, got.segments.size());
	for (std::size_t i = 0; i < 2; ++i)
	{
		for (int k = 0; k < 3; ++k)
		{
			EXPECT_EQ(sent.segments[i].ids[k], got.segments[i].ids[k]);
		}
		EXPECT_FLOAT_EQ(sent.segments[i].weight, got.segments[i].weight);
	}
}

TEST_F(EcsCodec, APrimitiveStringMemberRoundTrips)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Caption{ecs_os_strdup("caption")});
	flecs::world &client = AddClient();
	const bool spawned = RunUntil([&]
	                              { return Spawned(client, entity) && Mirror(client, entity).has<Caption>(); });
	const char *got = spawned ? Mirror(client, entity).get<Caption>().text : nullptr;
	EXPECT_TRUE(spawned);
	EXPECT_STREQ("caption", got ? got : "(none)");
	for (flecs::entity holder : {entity, spawned ? Mirror(client, entity) : flecs::entity()})
	{
		if (holder.is_valid() && holder.has<Caption>())
		{
			Caption &caption = holder.ensure<Caption>();
			ecs_os_free(caption.text);
			caption.text = nullptr;
		}
	}
}

TEST_F(EcsCodec, CodecTraitsOverrideReflection)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Score{42, "ana"}).set(Packed{513, 7}).set(Quantized{1.234f});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity) && Mirror(client, entity).has<Quantized>(); }));
	flecs::entity mirror = Mirror(client, entity);
	EXPECT_EQ(42, mirror.get<Score>().points);
	EXPECT_EQ("ana", mirror.get<Score>().holder);
	EXPECT_EQ(513, mirror.get<Packed>().a);
	EXPECT_EQ(7, mirror.get<Packed>().b);
	EXPECT_FLOAT_EQ(1.23f, mirror.get<Quantized>().x); // quantized to centimetres
}

TEST_F(EcsCodec, CodecVersionIsPartOfTheProtocol)
{
	flecs::world a, b;
	a.import <Protocol>();
	b.import <Protocol>();
	EXPECT_EQ(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
	b.component<Packed>().set(ecs::Codec::Bytes<Packed>(2));
	EXPECT_NE(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
}
