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

#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <vector>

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

// The session layer names a connection by guid (Player::key().guid); FindClient gives its entity.
TEST(EcsSharedPeer, FindClientMapsASessionPlayerToItsClientEntity)
{
	auto server = Server::listen(0, {4});
	ASSERT_TRUE(server);
	const unsigned short port = TestHelpers::BoundPort(&server->transport());
	ASSERT_NE(0, port);
	std::vector<Player> joined;
	std::vector<PeerGuid> left;
	server->on<ConnectionRequested>([](const ConnectionRequest &request)
	                                { request.accept(); });
	server->on<ClientConnected>([](ClientConnection client)
	                            { client.accept_player(); });
	flecs::world serverWorld;
	// Replication learns of a connection, and of its end, at the ReceivePhase after the poll that
	// reports it: these handlers run inside that poll.
	std::vector<flecs::entity_t> foundWhenJoined, foundWhenLeft;
	server->on<PlayerJoined>([&](Player player)
	                         {
		joined.push_back(player);
		foundWhenJoined.push_back(ecs::FindClient(serverWorld, player.key().guid)); });
	server->on<PlayerLeft>([&](const PlayerLeft &event)
	                       {
		left.push_back(event.connection.guid);
		foundWhenLeft.push_back(ecs::FindClient(serverWorld, event.connection.guid)); });

	serverWorld.import <Protocol>();
	ecs::ServerConfig serverConfig;
	serverConfig.sharedPeer = true;
	serverWorld.set(ecs::Server{&server->transport(), serverConfig});
	// What an observer of ConnectedClient finds for the connection it is told about.
	int observed = 0, observedItself = 0;
	serverWorld.observer<const ecs::ConnectedClient>().event(flecs::OnSet).each([&](flecs::entity entity, const ecs::ConnectedClient &connected)
	                                                                            {
		++observed;
		if (ecs::FindClient(serverWorld, connected.guid) == entity.id())
			++observedItself; });

	struct Node
	{
		explicit Node(unsigned short port)
		    : session(Client::connect("127.0.0.1", port)) {}
		Result<Client> session;
		flecs::world world;
	};
	std::vector<std::unique_ptr<Node>> nodes;
	for (int i = 0; i < 2; ++i)
	{
		auto node = std::make_unique<Node>(port);
		ASSERT_TRUE(node->session);
		node->world.import <Protocol>();
		ecs::ClientConfig clientConfig;
		clientConfig.sharedPeer = true;
		node->world.set(ecs::Client{&node->session->transport(), clientConfig});
		nodes.push_back(std::move(node));
	}

	auto pump = [&]
	{
		server->poll();
		serverWorld.progress();
		for (auto &node : nodes)
		{
			node->session->poll();
			node->world.progress();
		}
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
	auto authorized = [](flecs::world &world)
	{
		const auto *status = world.try_get<ecs::ClientStatus>();
		return status && status->state == ecs::ClientStatus::State::Authorized;
	};

	ASSERT_TRUE(waitFor([&]
	                    { return joined.size() == 2 && authorized(nodes[0]->world) && authorized(nodes[1]->world); }));
	const PeerGuid first = joined[0].key().guid;
	const PeerGuid second = joined[1].key().guid;
	ASSERT_NE(first, second);
	const flecs::entity firstEntity(serverWorld, ecs::FindClient(serverWorld, first));
	const flecs::entity secondEntity(serverWorld, ecs::FindClient(serverWorld, second));
	ASSERT_TRUE(firstEntity.is_valid() && firstEntity.is_alive());
	ASSERT_TRUE(secondEntity.is_valid() && secondEntity.is_alive());
	EXPECT_NE(firstEntity, secondEntity);
	EXPECT_EQ(first, firstEntity.get<ecs::ConnectedClient>().guid);
	EXPECT_EQ(second, secondEntity.get<ecs::ConnectedClient>().guid);
	EXPECT_TRUE(firstEntity.has<ecs::AuthorizedClient>());
	EXPECT_EQ(std::vector<flecs::entity_t>({0, 0}), foundWhenJoined) << "not yet inside the poll that admits the player";
	EXPECT_EQ(2, observed);
	EXPECT_EQ(2, observedItself) << "findable inside the ConnectedClient observer";
	EXPECT_EQ(0u, ecs::FindClient(serverWorld, ToPeerGuid(server->transport().GetMyGUID())));

	// The player whose session ends is no longer found; the other one still is.
	const size_t leaving = ToPeerGuid(nodes[0]->session->transport().GetMyGUID()) == first ? 0 : 1;
	ASSERT_TRUE(nodes[leaving]->session->disconnect());
	ASSERT_TRUE(waitFor([&]
	                    { return left.size() == 1 && !firstEntity.is_alive(); }));
	EXPECT_EQ(first, left[0]);
	EXPECT_EQ(std::vector<flecs::entity_t>({firstEntity.id()}), foundWhenLeft) << "still there inside the poll that reports the leave";
	EXPECT_EQ(0u, ecs::FindClient(serverWorld, first));
	EXPECT_EQ(secondEntity.id(), ecs::FindClient(serverWorld, second));
}
