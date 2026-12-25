/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: reflected vectors (ecs::ReflectVector) travel per element, so a change to a
 *  long list sends the elements that changed.
 */

#include "EcsFixture.h"

#include <string>
#include <vector>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace vector_test
{
struct Item
{
	std::string kind;
	int32_t count = 0;
};

struct Inventory
{
	std::vector<Item> items;
};

struct Slots
{
	std::vector<int32_t> values;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Item>().member<std::string>("kind").member<int32_t>("count");
		ecs::ReflectVector<Item>(world);
		ecs::ReflectVector<int32_t>(world);
		world.component<Inventory>().member<std::vector<Item>>("items").add<ecs::Replicate>();
		world.component<Slots>().member<std::vector<int32_t>>("values").add<ecs::Replicate>();
	}
};
} // namespace vector_test

using namespace vector_test;

namespace ecs_vector_tests_detail
{
class EcsVectors : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUp() override
	{
		ecs::ServerConfig config;
		config.componentStats = true;
		StartServer(config);
	}

	static Inventory Stock(int size)
	{
		Inventory inventory;
		for (int i = 0; i < size; ++i)
		{
			inventory.items.push_back({"item/kind/" + std::to_string(i % 7), i});
		}
		return inventory;
	}

	static bool Same(const Inventory &a, const Inventory &b)
	{
		if (a.items.size() != b.items.size())
		{
			return false;
		}
		for (size_t i = 0; i < a.items.size(); ++i)
		{
			if (a.items[i].kind != b.items[i].kind || a.items[i].count != b.items[i].count)
			{
				return false;
			}
		}
		return true;
	}
};
} // namespace ecs_vector_tests_detail

using namespace ecs_vector_tests_detail;

TEST_F(EcsVectors, OneChangedElementSendsThatElement)
{
	Inventory inventory = Stock(100);
	flecs::entity e = server.entity().add<ecs::Replicated>().set(inventory);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, e); }));
	const ecs::ComponentTraffic before = ClientEntity(0).get<ecs::ComponentTraffic>();
	for (int frame = 1; frame <= 20; ++frame)
	{
		inventory.items[static_cast<size_t>(frame * 13 % 100)].count += 1;
		e.set(inventory);
		Frame();
	}
	ASSERT_TRUE(RunUntil([&]
	                     { return Same(Mirror(client, e).get<Inventory>(), inventory); }));
	const ecs::ComponentTraffic after = ClientEntity(0).get<ecs::ComponentTraffic>();
	const ecs::ComponentBytes &spawn = *after.Find(server.id<Inventory>());
	const uint64_t changes = spawn.mutations - before.Find(server.id<Inventory>())->mutations;
	const uint64_t bits = spawn.mutationBits - before.Find(server.id<Inventory>())->mutationBits;
	ASSERT_GE(changes, 20u);
	// A change is a bit per element and the elements that differ from the client's acknowledged
	// list (a few: it is some ticks old), not the list.
	EXPECT_LT(bits / changes * 20, spawn.insertionBits) << bits / changes << " bits per change, the list " << spawn.insertionBits;
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
}

TEST_F(EcsVectors, GrowingShrinkingAndEditingConvergeUnderLoss)
{
	Inventory inventory = Stock(10);
	Slots slots{{1, 2, 3}};
	flecs::entity e = server.entity().add<ecs::Replicated>().set(inventory).set(slots);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, e); }));
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 30;
	net.SetLinkBothWays(clients[0].peer, serverPeer, lossy);
	uint32_t x = 12345;
	auto next = [&x]
	{
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		return x;
	};
	for (int frame = 1; frame <= 150; ++frame)
	{
		switch (next() % 4)
		{
		case 0:
			inventory.items.push_back({"new/" + std::to_string(frame), frame});
			break;
		case 1:
			if (!inventory.items.empty())
			{
				inventory.items.erase(inventory.items.begin() + static_cast<long>(next() % inventory.items.size()));
			}
			break;
		default:
			if (!inventory.items.empty())
			{
				inventory.items[next() % inventory.items.size()].count = frame;
			}
			break;
		}
		slots.values.resize(next() % 6);
		for (auto &value : slots.values)
		{
			value = static_cast<int32_t>(next() % 100);
		}
		e.set(inventory).set(slots);
		Frame();
	}
	net.SetLinkBothWays(clients[0].peer, serverPeer, SimulatedNetwork::LinkRule{});
	ASSERT_TRUE(RunUntil([&]
	                     { return Same(Mirror(client, e).get<Inventory>(), inventory) && Mirror(client, e).get<Slots>().values == slots.values; }));
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
}

TEST_F(EcsVectors, EmptyAndNewListsArrive)
{
	flecs::entity e = server.entity().add<ecs::Replicated>().set(Inventory{});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, e); }));
	EXPECT_TRUE(Mirror(client, e).get<Inventory>().items.empty());
	const Inventory full = Stock(40);
	e.set(full);
	ASSERT_TRUE(RunUntil([&]
	                     { return Same(Mirror(client, e).get<Inventory>(), full); }));
	e.set(Inventory{});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, e).get<Inventory>().items.empty(); }));
}

TEST_F(EcsVectors, InsertionsRemovalsAndMovesCostTheirElements)
{
	// Elements are matched by content: inserting at the front, removing from the middle or
	// swapping two items sends the new elements and a few bits per kept one, not the list.
	Inventory inventory = Stock(100);
	flecs::entity e = server.entity().add<ecs::Replicated>().set(inventory);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, e); }));
	auto changeCost = [&](const std::function<void()> &edit)
	{
		const ecs::ComponentTraffic before = ClientEntity(0).get<ecs::ComponentTraffic>();
		edit();
		e.set(inventory);
		EXPECT_TRUE(RunUntil([&]
		                     { return Same(Mirror(client, e).get<Inventory>(), inventory); }));
		const ecs::ComponentTraffic after = ClientEntity(0).get<ecs::ComponentTraffic>();
		return after.Find(server.id<Inventory>())->mutationBits - before.Find(server.id<Inventory>())->mutationBits;
	};
	const uint64_t list = ClientEntity(0).get<ecs::ComponentTraffic>().Find(server.id<Inventory>())->insertionBits;
	const uint64_t front = changeCost([&]
	                                  { inventory.items.insert(inventory.items.begin(), Item{"new/front", 7}); });
	const uint64_t middle = changeCost([&]
	                                   { inventory.items.erase(inventory.items.begin() + 50); });
	const uint64_t swap = changeCost([&]
	                                 { std::swap(inventory.items[10], inventory.items[90]); });
	EXPECT_LT(front * 5, list) << front << " vs " << list;
	EXPECT_LT(middle * 5, list) << middle << " vs " << list;
	EXPECT_LT(swap * 5, list) << swap << " vs " << list;
	EXPECT_EQ(0u, client.get<ecs::ReplicationStats>().rejected);
}
