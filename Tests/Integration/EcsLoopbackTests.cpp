/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication over real UDP loopback, with the peers' network threads and the wall clock:
 *  what the simulated network cannot show (socket layer, threaded receive, real timing). One
 *  sequential scenario: connect, spawn, stream mutations, owner writes upstream, inputs, the
 *  timeline, despawn and disconnect.
 */

#include <gtest/gtest.h>

#include "TestHelpers.h"

#include "mafianet/ecs.h"
#include "mafianet/get_time.h"
#include "mafianet/peer_handle.h"
#include "mafianet/sleep.h"

#include <functional>

using namespace MafiaNet;

namespace
{
struct Position
{
	float x = 0, y = 0;
};
struct Steer
{
	int32_t value = 0;
};
struct Move
{
	int32_t dx = 0;
};

void Register(flecs::world &world)
{
	ASSERT_TRUE(ecs::Replicate<Position>(world, "Position"));
	ASSERT_TRUE(ecs::Replicate<Steer>(world, "Steer", ecs::RuleOptions{ecs::Audience::All, ecs::Writer::Owner}));
	ASSERT_TRUE(ecs::AddInput<Move>(world, "Move"));
}
}

class EcsLoopback : public ::testing::Test
{
protected:
	Peer serverPeer;
	Peer clientPeer;
	flecs::world server, client;

	void TearDown() override
	{
		ecs::Stop(client);
		ecs::Stop(server);
	}

	// Runs both worlds at about 60 Hz until \a condition holds or \a timeoutMs passes.
	bool Pump(const std::function<bool()> &condition, TimeMS timeoutMs = 10000)
	{
		const TimeMS start = GetTimeMS();
		while (GetTimeMS() - start < timeoutMs)
		{
			server.progress();
			client.progress();
			if (condition())
				return true;
			RakSleep(16);
		}
		return condition();
	}

	flecs::entity ClientEntity()
	{
		flecs::entity found;
		server.each([&](flecs::entity e, const ecs::ConnectedClient &)
		            { found = e; });
		return found;
	}
};

TEST_F(EcsLoopback, ReplicatesAWholeSessionOverUdp)
{
	Register(server);
	Register(client);
	const unsigned short port = TestHelpers::StartOnLoopback(serverPeer.get(), 4, 4);
	ASSERT_NE(0, port);
	SocketDescriptor clientSocket;
	ASSERT_EQ(RAKNET_STARTED, clientPeer->Startup(1, &clientSocket, 1));
	ASSERT_TRUE(ecs::StartServer(server, *serverPeer.get()));
	ASSERT_TRUE(ecs::StartClient(client, *clientPeer.get()));
	client.system("Input").kind(flecs::OnUpdate).run([](flecs::iter &it)
	                                                 { ecs::SetInput(it.world(), Move{1}); });

	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{1, 1}).set(Steer{});
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, clientPeer->Connect("127.0.0.1", port, nullptr, 0));
	ASSERT_TRUE(Pump([&]
	                 { return ecs::FindRemote(client, avatar.id()) != 0 && flecs::entity(client, ecs::FindRemote(client, avatar.id())).has<Position>(); }));
	auto mirror = [&]
	{ return flecs::entity(client, ecs::FindRemote(client, avatar.id())); };

	// Mutations stream (unreliable, acknowledged).
	for (int i = 2; i <= 40; ++i)
	{
		avatar.set(Position{static_cast<float>(i), 0});
		server.progress();
		client.progress();
		RakSleep(5);
	}
	ASSERT_TRUE(Pump([&]
	                 { return mirror().get<Position>().x == 40.0f; }));

	// Owner writes go upstream.
	avatar.set(ecs::Owner{ClientEntity().id()});
	ASSERT_TRUE(Pump([&]
	                 { return mirror().has<ecs::Controlled>(); }));
	mirror().set(Steer{17});
	ASSERT_TRUE(Pump([&]
	                 { return avatar.get<Steer>().value == 17; }));

	// Inputs reach the server for their ticks, and the timeline measures the real tick rate.
	ASSERT_TRUE(Pump([&]
	                 {
		const auto *action = ClientEntity().try_get<ecs::ActionState<Move>>();
		return action && action->fresh && action->value.dx == 1 && client.get<ecs::Timeline>().synced; }));
	EXPECT_GT(client.get<ecs::Timeline>().tickMs, 1.0);

	// Despawn and disconnect.
	const flecs::entity_t local = mirror().id();
	avatar.destruct();
	ASSERT_TRUE(Pump([&]
	                 { return !client.is_alive(local); }));
	clientPeer->CloseConnection(serverPeer->GetMyGUID(), true);
	ASSERT_TRUE(Pump([&]
	                 { return !ClientEntity().is_valid(); }));
	EXPECT_EQ(ecs::ClientStatus::State::Disconnected, client.get<ecs::ClientStatus>().state);
}
