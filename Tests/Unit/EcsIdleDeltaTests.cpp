/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: a value that changes now and then is sent as a delta, however long ago the
 *  client acknowledged the last one, also when a hand-written codec encodes it.
 */

#include <gtest/gtest.h>

#include <map>
#include <random>
#include <string>
#include <vector>

#include "../../Source/src/ecs_internal.h"
#include "EcsFixture.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;
namespace lanes = MafiaNet::ecs::detail;

namespace idle_delta_test
{
struct Bag
{
	std::map<std::string, std::string> values;
	uint8_t flags = 0; // 3 bits: the encoding does not end on a byte
};
struct Entry
{
	std::string text;
};
struct Log
{
	std::vector<Entry> entries;
};
struct Raw
{
	std::vector<bool> bits;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Entry>().member<std::string>("text");
		ecs::ReflectVector<Entry>(world);
		world.component<Log>().member<std::vector<Entry>>("entries").add<ecs::Replicate>();
		world.component<Bag>().set(ecs::Replicate{}).set(ecs::Codec::Of<Bag>([](const Bag &bag, BitStream &out, const ecs::WriteContext &)
		                                                                     {
			out.Write(static_cast<uint8_t>(bag.values.size()));
			for (const auto &[key, value] : bag.values)
			{
				out.WriteString(key);
				out.WriteString(value);
			}
			out.WriteBits(&bag.flags, 3, true); }, [](Bag &bag, BitStream &in, ecs::ReadContext &)
		                                                                     {
			uint8_t count;
			if (!in.Read(count)){
				return false;
}
			for (uint8_t i = 0; i < count; ++i)
			{
				std::string key, value;
				if (!in.ReadString(key, 64) || !in.ReadString(value, 4096)){
					return false;
}
				bag.values.emplace(std::move(key), std::move(value));
			}
			return in.ReadBits(&bag.flags, 3, true); }, "test.bag"));
		world.component<Raw>().set(ecs::Replicate{}).set(ecs::Codec::Of<Raw>([](const Raw &raw, BitStream &out, const ecs::WriteContext &)
		                                                                     {
			for (const bool bit : raw.bits){
				out.Write(bit);
} }, [](Raw &raw, BitStream &in, ecs::ReadContext &)
		                                                                     {
			while (in.GetNumberOfUnreadBits())
			{
				bool bit;
				if (!in.Read(bit)){
					return false;
}
				raw.bits.push_back(bit);
			}
			return true; }, "test.raw"));
	}
};

Bag Filled(int keys)
{
	Bag bag;
	for (int i = 0; i < keys; ++i)
	{
		bag.values["key" + std::to_string(10 + i)] = std::string(100, static_cast<char>('a' + i));
	}
	return bag;
}
bool Same(const Bag &a, const Bag &b)
{
	return a.values == b.values && a.flags == b.flags;
}
bool Same(const Log &a, const Log &b)
{
	if (a.entries.size() != b.entries.size())
	{
		return false;
	}
	for (std::size_t i = 0; i < a.entries.size(); ++i)
	{
		if (a.entries[i].text != b.entries[i].text)
		{
			return false;
		}
	}
	return true;
}

lanes::ValueType RawType(flecs::world &world)
{
	world.import <Protocol>();
	lanes::ValueType type;
	std::string error;
	EXPECT_TRUE(lanes::ResolveValueType(world.c_ptr(), world.component<Raw>().id(), type, error)) << error;
	return type;
}
lanes::Lanes LanesOf(const lanes::ValueType &type, const Raw &raw)
{
	lanes::Lanes lanes;
	lanes::QuantizeValue(type, &raw, lanes, ecs::WriteContext{type.world, 0});
	return lanes;
}

class EcsIdleDelta : public EcsNet
{
protected:
	// Longer than the delta window (ServerConfig::deltaHistoryTicks, 32).
	static constexpr int Idle = 100;

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	// Mutation bits of T per mutation sent, for one change after a long idle time.
	template <class T>
	uint64_t BitsPerMutation(const T &first, const T &second, uint64_t &whole)
	{
		ecs::ServerConfig config;
		config.componentStats = true;
		StartServer(config);
		flecs::entity e = server.entity().add<ecs::Replicated>().set(first);
		flecs::world &client = AddClient();
		EXPECT_TRUE(RunUntil([&]
		                     { return Spawned(client, e); }));
		SimulatedNetwork::LinkRule link;
		link.delayMs = 25;
		net.SetLinkBothWays(clients[0].peer, serverPeer, link);
		Frames(Idle);
		const ecs::ComponentBytes before = *ClientEntity(0).get<ecs::ComponentTraffic>().Find(server.id<T>());
		e.set(second);
		EXPECT_TRUE(RunUntil([&]
		                     { return Same(Mirror(client, e).get<T>(), second); }));
		Frames(20);
		EXPECT_EQ(0u, ClientStats(client).rejected);
		const ecs::ComponentBytes after = *ClientEntity(0).get<ecs::ComponentTraffic>().Find(server.id<T>());
		whole = before.insertionBits;
		EXPECT_GT(after.mutations, before.mutations);
		return (after.mutationBits - before.mutationBits) / std::max<uint64_t>(1, after.mutations - before.mutations);
	}
};
}
using namespace idle_delta_test;

TEST_F(EcsIdleDelta, OneKeyOfACodecValueIsNotTheWholeValue)
{
	const Bag first = Filled(20);
	Bag second = first;
	second.values["key17"] = "changed";
	uint64_t whole = 0;
	const uint64_t bits = BitsPerMutation(first, second, whole);
	EXPECT_LT(bits * 10, whole) << bits << " bits per mutation, the value " << whole;
}

TEST_F(EcsIdleDelta, OneElementOfAVectorIsNotTheWholeVector)
{
	Log first;
	for (int i = 0; i < 20; ++i)
	{
		first.entries.push_back({std::string(100, static_cast<char>('a' + i))});
	}
	Log second = first;
	second.entries[7].text = "changed";
	uint64_t whole = 0;
	const uint64_t bits = BitsPerMutation(first, second, whole);
	EXPECT_LT(bits * 10, whole) << bits << " bits per mutation, the value " << whole;
}

TEST_F(EcsIdleDelta, SparseChangesConvergeUnderLossWithNothingRejected)
{
	// Changes further apart than the window, with mutations and acknowledgements lost, late and
	// reordered: the server may only use a baseline the client is sure to hold.
	ecs::ServerConfig config;
	config.deltaHistoryTicks = 4;
	StartServer(config);
	std::vector<flecs::entity> entities;
	std::vector<Bag> bags;
	for (int i = 0; i < 20; ++i)
	{
		bags.push_back(Filled(5));
		entities.push_back(server.entity().add<ecs::Replicated>().set(bags.back()));
	}
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && Spawned(client, entities.back()); }));
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 30;
	lossy.delayMs = 20;
	lossy.jitterMs = 30;
	lossy.reorderPerThousand = 100;
	lossy.reorderDelayMs = 60;
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	std::mt19937 random(3);
	for (int frame = 0; frame < 4000; ++frame)
	{
		for (std::size_t i = 0; i < entities.size(); ++i)
		{
			if (random() % 25 == 0)
			{
				bags[i].values["key" + std::to_string(10 + random() % 8)] = std::string(random() % 60, 'x') + std::to_string(frame);
				if (random() % 4 == 0)
				{
					bags[i].values.erase(bags[i].values.begin());
				}
				bags[i].flags = static_cast<uint8_t>(random() % 8);
				entities[i].set(bags[i]);
			}
		}
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	EXPECT_TRUE(RunUntil([&]
	                     {
		for (std::size_t i = 0; i < entities.size(); ++i){
			if (!Same(Mirror(client, entities[i]).get<Bag>(), bags[i])){
				return false;
}}
		return true; }));
	EXPECT_EQ(0u, ClientStats(client).rejected);
}

TEST(EcsCodecDelta, AnyEditRoundTripsAndParsesWithoutABaseline)
{
	flecs::world world;
	const auto type = RawType(world);
	ecs::ReadContext context;
	context.world = world.c_ptr();
	std::mt19937 random(11);
	for (int round = 0; round < 3000; ++round)
	{
		Raw before;
		for (std::size_t i = random() % 300; i > 0; --i)
		{
			before.bits.push_back(random() % 2 == 0);
		}
		Raw after = before;
		const std::size_t at = random() % (after.bits.size() + 1), gone = random() % (after.bits.size() - at + 1);
		const auto from = after.bits.begin() + static_cast<std::ptrdiff_t>(at);
		after.bits.erase(from, from + static_cast<std::ptrdiff_t>(round % 3 ? gone % 9 : gone));
		for (std::size_t i = random() % 20; i > 0; --i)
		{
			after.bits.insert(after.bits.begin() + static_cast<std::ptrdiff_t>(at), random() % 2 == 0);
		}
		const lanes::Lanes base = LanesOf(type, before), now = LanesOf(type, after);
		BitStream delta;
		lanes::WriteDelta(type, now, base, delta);
		lanes::FastBitWriter fast;
		lanes::WriteDelta(type, now, base, fast);
		ASSERT_EQ(delta.GetNumberOfBitsUsed(), fast.Bits());
		lanes::WriteBitsU(delta, 0x2a, 7); // what follows the entry
		for (const lanes::Lanes *held : {&base, static_cast<const lanes::Lanes *>(nullptr)})
		{
			delta.ResetReadPointer();
			lanes::Lanes read;
			ASSERT_TRUE(lanes::ReadDelta(type, delta, held, read, context)) << round;
			uint64_t marker = 0;
			ASSERT_TRUE(lanes::ReadBitsU(delta, marker, 7));
			ASSERT_EQ(0x2au, marker) << round;
			if (held)
			{
				Raw value;
				ASSERT_TRUE(lanes::DequantizeValue(type, read, &value, context));
				ASSERT_EQ(after.bits, value.bits) << round;
			}
		}
	}
}

TEST(EcsCodecDelta, AnEditOfBytesTheClientLacksIsRefused)
{
	flecs::world world;
	const auto type = RawType(world);
	ecs::ReadContext context;
	context.world = world.c_ptr();
	const lanes::Lanes base = LanesOf(type, Raw{std::vector<bool>(20, true)}); // 3 bytes, 20 bits
	auto read = [&](uint64_t prefix, uint64_t suffix, unsigned middleBits)
	{
		BitStream in;
		in.Write1(); // changed
		in.Write1(); // an edit
		lanes::WriteVarBits(in, prefix);
		lanes::WriteVarBits(in, suffix);
		lanes::WriteVarBits(in, middleBits);
		lanes::WriteBitsU(in, 0, middleBits);
		lanes::Lanes out;
		return lanes::ReadDelta(type, in, &base, out, context);
	};
	EXPECT_TRUE(read(1, 1, 8));
	EXPECT_TRUE(read(2, 0, 5));
	EXPECT_FALSE(read(3, 0, 8));                // the third byte is not whole
	EXPECT_FALSE(read(1, 3, 8));                // overlapping
	EXPECT_FALSE(read(0, 4, 8));                // past the end
	EXPECT_FALSE(read(~uint64_t(0), 1, 8));     // overflowing
	EXPECT_FALSE(read(1, ~uint64_t(0) - 1, 8)); // overflowing
	EXPECT_FALSE(read(1, 1, 5));                // a suffix that starts inside a byte
}
