/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication sharing a peer with MafiaNet::Server / MafiaNet::Client over real UDP: the
 *  session layer polls the peers (admission, players), replication takes its own packets through
 *  a plugin (ServerConfig / ClientConfig::sharedPeer).
 */

#include "TestHelpers.h"

#include "mafianet/client.h"
#include "mafianet/ecs.h"
#include "mafianet/server.h"

#include <gtest/gtest.h>
#include <optional>

using namespace MafiaNet;

namespace shared_peer_test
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
}

using namespace shared_peer_test;

TEST(EcsSharedPeer, ReplicationRunsBesideTheSessionLayer)
{
	auto server = Server::listen(0, {4});
	ASSERT_TRUE(server);
	const unsigned short port = TestHelpers::BoundPort(&server->transport());
	ASSERT_NE(0, port);
	std::optional<Player> joined;
	bool left = false;
	server->on<ConnectionRequested>([](const ConnectionRequest &request)
	                                { request.accept(); });
	server->on<ClientConnected>([](ClientConnection client)
	                            { client.accept_player(); });
	server->on<PlayerJoined>([&](Player player)
	                         { joined = player; });
	server->on<PlayerLeft>([&](const PlayerLeft &)
	                       { left = true; });

	auto client = Client::connect("127.0.0.1", port);
	ASSERT_TRUE(client);
	bool accepted = false;
	client->on<ConnectionAccepted>([&](const ConnectionAccepted &)
	                               { accepted = true; });

	flecs::world serverWorld, clientWorld;
	serverWorld.import <Protocol>();
	clientWorld.import <Protocol>();
	ecs::ServerConfig serverConfig;
	serverConfig.sharedPeer = true;
	serverWorld.set(ecs::Server{&server->transport(), serverConfig});
	ecs::ClientConfig clientConfig;
	clientConfig.sharedPeer = true;
	clientWorld.set(ecs::Client{&client->transport(), clientConfig});
	flecs::entity car = serverWorld.entity().add<ecs::Replicated>().set(Position{1, 2});

	// The session layers poll their peers; the worlds only run.
	auto pump = [&]
	{
		server->poll();
		client->poll();
		serverWorld.progress();
		clientWorld.progress();
	};
	auto waitFor = [&](const std::function<bool()> &condition)
	{
		const TimeMS start = GetTimeMS();
		while (GetTimeMS() - start < 5000 && !condition())
		{
			pump();
			RakSleep(10);
		}
		return condition();
	};

	ASSERT_TRUE(waitFor([&]
	                    { return joined.has_value() && accepted; }))
	    << "the session layer still admits the player";
	ASSERT_TRUE(waitFor([&]
	                    {
		const auto *status = clientWorld.try_get<ecs::ClientStatus>();
		return status && status->state == ecs::ClientStatus::State::Authorized && ecs::FindRemote(clientWorld, car); }))
	    << "replication runs on the same peers";
	car.set(Position{3, 4});
	ASSERT_TRUE(waitFor([&]
	                    {
		const flecs::entity mirror(clientWorld, ecs::FindRemote(clientWorld, car));
		return mirror && mirror.get<Position>().x == 3.0f; }));
	EXPECT_EQ(0u, clientWorld.get<ecs::ReplicationStats>().rejected);

	// Leaving the session releases the client on both layers.
	ASSERT_TRUE(client->disconnect());
	ASSERT_TRUE(waitFor([&]
	                    {
		bool connected = false;
		serverWorld.each([&](const ecs::ConnectedClient &)
		                 { connected = true; });
		return left && !connected; }));
}
