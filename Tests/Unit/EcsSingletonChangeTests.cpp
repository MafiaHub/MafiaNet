/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  The singletons replication writes (ReplicationTick, Timeline, ClientStatus, ReceivedPackets) are
 *  changes Flecs reports: their OnSet observers run with the value replication wrote.
 */

#include "EcsFixture.h"

#include "mafianet/message_identifiers.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_singleton_change_tests_detail
{
struct Health
{
	float value = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Health>().member<float>("value").add<ecs::Replicate>();
	}
};

class SingletonChanges : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }
};
} // namespace ecs_singleton_change_tests_detail

using namespace ecs_singleton_change_tests_detail;

TEST_F(SingletonChanges, TheServersReplicationTickIsSetEveryPass)
{
	StartServer();
	int sets = 0;
	uint32_t seen = 0;
	server.observer<const ecs::ReplicationTick>().event(flecs::OnSet).each([&](const ecs::ReplicationTick &tick)
	                                                                       {
		++sets;
		seen = tick.value; });
	Frames(5);
	EXPECT_GE(sets, 5);
	EXPECT_EQ(server.get<ecs::ReplicationTick>().value, seen);
}

TEST_F(SingletonChanges, AClientsReplicationTickIsSetWhenANewerTickArrives)
{
	StartServer();
	int sets = 0;
	uint32_t seen = 0;
	flecs::world &client = AddClient({}, [&](flecs::world &world)
	                                 { world.observer<const ecs::ReplicationTick>().event(flecs::OnSet).each([&](const ecs::ReplicationTick &tick)
		                                                                                                     {
		++sets;
		seen = tick.value; }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	Frames(10);
	EXPECT_GT(sets, 0);
	EXPECT_NE(0u, seen);
	EXPECT_EQ(client.get<ecs::ReplicationTick>().value, seen);
}

TEST_F(SingletonChanges, AClientsTimelineIsSetEveryFrame)
{
	StartServer();
	int sets = 0;
	bool synced = false;
	flecs::world &client = AddClient({}, [&](flecs::world &world)
	                                 { world.observer<const ecs::Timeline>().event(flecs::OnSet).each([&](const ecs::Timeline &timeline)
		                                                                                              {
		++sets;
		synced = synced || timeline.synced; }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client) && client.get<ecs::Timeline>().synced; }));
	const int before = sets;
	Frames(5);
	EXPECT_EQ(5, sets - before); // once a frame, with the frame's final values
	EXPECT_TRUE(synced);
}

TEST_F(SingletonChanges, AClientsStatusIsSetWhenTheSessionChanges)
{
	StartServer();
	std::vector<ecs::ClientStatus::State> states;
	flecs::world &client = AddClient({}, [&](flecs::world &world)
	                                 { world.observer<const ecs::ClientStatus>().event(flecs::OnSet).each([&](const ecs::ClientStatus &status)
		                                                                                                  { states.push_back(status.state); }); });
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	ASSERT_FALSE(states.empty());
	EXPECT_EQ(ecs::ClientStatus::State::Authorized, states.back());
}

TEST_F(SingletonChanges, KeptPacketsAreSet)
{
	StartServer();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	bool seen = false;
	server.observer<const ecs::ReceivedPackets>().event(flecs::OnSet).each([&](const ecs::ReceivedPackets &received)
	                                                                       {
		for (const auto &packet : received.packets)
		{
			seen = seen || (!packet.data.empty() && packet.data[0] == ID_USER_PACKET_ENUM + 3);
		} });
	BitStream bits;
	bits.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM + 3));
	clients[0].peer->Send(&bits, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(serverPeer), false);
	EXPECT_TRUE(RunUntil([&]
	                     { return seen; }, 1000));
}
