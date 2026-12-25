// Copyright (c) 2026, MafiaHub. MIT license.
//
// A server world and a client world in one process, each run by its own thread, as a listen server
// or a consumer's tests have them. Under the tsan preset this is what shows races on Flecs' process
// state (its allocation counters are compiled out: FLECS_DISABLE_COUNTERS in cmake/FetchFlecs.cmake).
#include "TestHelpers.h"

#include "mafianet/ecs.h"
#include "mafianet/get_time.h"
#include "mafianet/peer_handle.h"
#include "mafianet/sleep.h"

#include <atomic>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

using namespace MafiaNet;

namespace two_world_threads_test
{
struct Position
{
	float x = 0, y = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
	}
};
} // namespace two_world_threads_test

using namespace two_world_threads_test;

TEST(TwoWorldThreads, ServerAndClientWorldsReplicateFromTheirOwnThreads)
{
	constexpr int entityCount = 32;
	// Declared first: the peers outlive the worlds. The worlds are created and destroyed on this thread:
	// Flecs counts its OS API initializations in a plain integer.
	Peer serverPeer;
	Peer clientPeer;
	flecs::world server, client;
	server.import <Protocol>();
	client.import <Protocol>();
	const unsigned short port = TestHelpers::StartOnLoopback(serverPeer.get(), 4, 4);
	ASSERT_NE(0, port);
	SocketDescriptor clientSocket;
	ASSERT_EQ(RAKNET_STARTED, clientPeer->Startup(1, &clientSocket, 1));
	server.set(ecs::Server{serverPeer.get()});
	client.set(ecs::Client{clientPeer.get()});
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, clientPeer->Connect("127.0.0.1", port, nullptr, 0));

	std::atomic<bool> stop{false};
	std::atomic<bool> move{false}; // y stays 0 until every spawn arrived, so only an update can make it nonzero
	std::atomic<int> mirrored{0};
	std::atomic<int> settled{0};
	std::thread serverThread([&]
	                         {
		std::vector<flecs::entity> entities;
		for (int i = 0; i < entityCount; ++i){
			entities.push_back(server.entity().add<ecs::Replicated>().set(Position{static_cast<float>(i), 0}));
}
		for (int frame = 0; !stop; ++frame)
		{
			// Churn, so that both worlds allocate and free while the other runs.
			for (int i = 0; i < entityCount; ++i){
				entities[i].set(Position{static_cast<float>(i), move ? static_cast<float>(1 + frame % 100) : 0.0f});
}
			flecs::entity scratch = server.entity().set(Position{});
			scratch.destruct();
			server.progress();
			RakSleep(5);
		} });
	std::thread clientThread([&]
	                         {
		for (; !stop;)
		{
			client.progress();
			int count = 0;
			int moving = 0;
			client.each([&](flecs::entity, const ecs::Remote &, const Position &position)
			            {
				++count;
				if (position.y != 0){
					++moving;
} });
			mirrored = count;
			settled = moving;
			RakSleep(5);
		} });

	const TimeMS start = GetTimeMS();
	while (GetTimeMS() - start < 15000 && mirrored < entityCount)
	{
		RakSleep(30);
	}
	const int spawnedStill = settled;
	move = true;
	while (GetTimeMS() - start < 30000 && mirrored == entityCount && settled < entityCount)
	{
		RakSleep(30);
	}
	stop = true;
	serverThread.join();
	clientThread.join();
	EXPECT_EQ(entityCount, mirrored.load());
	EXPECT_EQ(0, spawnedStill) << "the spawns carry y = 0";
	EXPECT_EQ(entityCount, settled.load()) << "every mirror follows its entity's updates";
}
