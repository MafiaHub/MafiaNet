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

namespace loopback_test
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

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
		world.component<Move>().member<int32_t>("dx").add<ecs::Input>();
	}
};
} // namespace loopback_test

using namespace loopback_test;

class EcsLoopback : public ::testing::Test
{
protected:
	// Declared first: the peers outlive the worlds that replicate over them.
	Peer serverPeer;
	Peer clientPeer;
	flecs::world server, client;

	// Runs both worlds at about 60 Hz until \a condition holds or \a timeoutMs passes.
	bool Pump(const std::function<bool()> &condition, TimeMS timeoutMs = 10000)
	{
		const TimeMS start = GetTimeMS();
		while (GetTimeMS() - start < timeoutMs)
		{
			server.progress();
			client.progress();
			if (condition())
			{
				return true;
			}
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
	server.import <Protocol>();
	client.import <Protocol>();
	const unsigned short port = TestHelpers::StartOnLoopback(serverPeer.get(), 4, 4);
	ASSERT_NE(0, port);
	SocketDescriptor clientSocket;
	ASSERT_EQ(RAKNET_STARTED, clientPeer->Startup(1, &clientSocket, 1));
	server.set(ecs::Server{serverPeer.get()});
	client.set(ecs::Client{clientPeer.get()});
	ASSERT_FALSE(server.has<ecs::ProtocolError>());
	ASSERT_FALSE(client.has<ecs::ProtocolError>());
	// The client drives what it controls.
	client.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
	                                                                   { it.entity(row).set(Move{1}); });

	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Position{1, 1}).set(Steer{});
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, clientPeer->Connect("127.0.0.1", port, nullptr, 0));
	ASSERT_TRUE(Pump([&]
	                 { return ecs::FindRemote(client, avatar) != 0 && flecs::entity(client, ecs::FindRemote(client, avatar)).has<Position>(); }));
	auto mirror = [&]
	{ return flecs::entity(client, ecs::FindRemote(client, avatar)); };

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
	avatar.add<ecs::OwnedBy>(ClientEntity());
	ASSERT_TRUE(Pump([&]
	                 { return mirror().has<ecs::Controlled>(); }));
	mirror().set(Steer{17});
	ASSERT_TRUE(Pump([&]
	                 { return avatar.get<Steer>().value == 17; }));

	// Inputs reach the server entity for their ticks, and the timeline measures the real tick rate.
	ASSERT_TRUE(Pump([&]
	                 {
		const auto *status = avatar.try_get<ecs::InputStatus>();
		return status && status->fresh && avatar.get<Move>().dx == 1 && client.get<ecs::Timeline>().synced; }));
	EXPECT_GT(client.get<ecs::Timeline>().tickMs, 1.0);

	// Despawn and disconnect.
	const flecs::entity_t local = mirror().id();
	avatar.destruct();
	ASSERT_TRUE(Pump([&]
	                 { return !client.is_alive(local); }));
	clientPeer->CloseConnection(serverPeer->GetMyGUID(), true);
	// Each side learns of it from its own network thread, in either order.
	ASSERT_TRUE(Pump([&]
	                 { return !ClientEntity().is_valid() && client.get<ecs::ClientStatus>().state == ecs::ClientStatus::State::Disconnected; }));
}
