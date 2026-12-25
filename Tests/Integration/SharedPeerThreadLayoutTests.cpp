// Copyright (c) 2026, MafiaHub. MIT license.
//
// The thread layout docs/advanced/threading.rst documents for ServerConfig / ClientConfig::sharedPeer:
// the session layer polls the peer on its own thread while another thread runs the world, and a third
// thread reads the player roster. The roles are set before the pollers start and removed after they
// stopped. Run under the tsan preset, this is what proves the layout race-free.
#include "TestHelpers.h"

#include "mafianet/client.h"
#include "mafianet/ecs.h"
#include "mafianet/get_time.h"
#include "mafianet/server.h"
#include "mafianet/sleep.h"

#include <atomic>
#include <gtest/gtest.h>
#include <thread>
#include <utility>
#include <vector>

using namespace MafiaNet;

namespace shared_peer_thread_layout_test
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
} // namespace shared_peer_thread_layout_test

using namespace shared_peer_thread_layout_test;

TEST(SharedPeerThreadLayout, PollerWorldAndRosterReadersOnTheirOwnThreads)
{
	auto server = Server::listen(0, {4});
	ASSERT_TRUE(server);
	const unsigned short port = TestHelpers::BoundPort(&server->transport());
	ASSERT_NE(0, port);
	std::atomic<uint64_t> joinedGuid{0};
	std::atomic<bool> left{false};
	server->on<ConnectionRequested>([](const ConnectionRequest &request)
	                                { request.accept(); });
	server->on<ClientConnected>([](ClientConnection client)
	                            { client.accept_player(); });
	server->on<PlayerJoined>([&](Player player)
	                         { joinedGuid = static_cast<uint64_t>(player.key().guid); });
	server->on<PlayerLeft>([&](const PlayerLeft &)
	                       { left = true; });
	auto client = Client::connect("127.0.0.1", port);
	ASSERT_TRUE(client);
	std::atomic<bool> accepted{false};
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
	// The first progress() attaches replication's plugin: before the pollers start.
	serverWorld.progress();
	clientWorld.progress();
	flecs::entity car = serverWorld.entity().add<ecs::Replicated>().set(Position{1, 2});

	std::atomic<bool> stopPolling{false};
	std::atomic<bool> leave{false};
	std::atomic<float> mirroredX{0};
	std::atomic<int> rosterHits{0};
	std::thread serverPoller([&]
	                         {
		while (!stopPolling)
		{
			server->poll();
			RakSleep(2);
		} });
	// The client's session layer and world share a thread here; the server's are split.
	std::thread clientThread([&]
	                         {
		bool disconnected = false;
		while (!stopPolling)
		{
			client->poll();
			clientWorld.progress();
			// The only replicated entity (ecs::FindRemote would read the server's world from this thread).
			clientWorld.each([&](flecs::entity, const ecs::Remote &, const Position &position)
			                 { mirroredX = position.x; });
			if (leave && !disconnected){
				disconnected = client->disconnect();
}
			RakSleep(5);
		} });
	std::thread rosterReader([&]
	                         {
		std::vector<std::pair<PlayerId, PeerGuid>> players;
		while (!stopPolling)
		{
			server->transport().GetPlayerList(players);
			for (const auto &player : players){
				if (server->transport().GetPlayerId(player.second) == player.first){
					++rosterHits;
}}
			RakSleep(1);
		} });

	auto runUntil = [&](auto condition)
	{
		const TimeMS start = GetTimeMS();
		while (GetTimeMS() - start < 10000 && !condition())
		{
			serverWorld.progress();
			RakSleep(5);
		}
		return condition();
	};
	bool replicated = runUntil([&]
	                           { return joinedGuid != 0 && accepted && mirroredX == 1.0f; });
	bool moved = false;
	if (replicated)
	{
		car.set(Position{3, 4});
		moved = runUntil([&]
		                 { return mirroredX == 3.0f && rosterHits > 0; });
	}
	leave = true;
	const bool gone = runUntil([&]
	                           {
		bool connected = false;
		serverWorld.each([&](const ecs::ConnectedClient &)
		                 { connected = true; });
		return left && !connected; });
	stopPolling = true;
	serverPoller.join();
	clientThread.join();
	rosterReader.join();
	// The roles go (detaching the plugin) only now that nothing polls.
	serverWorld.remove<ecs::Server>();
	clientWorld.remove<ecs::Client>();

	EXPECT_TRUE(replicated) << "the session layer admits the player and replication runs";
	EXPECT_TRUE(moved) << "updates reach the client while the roster is read";
	EXPECT_TRUE(gone) << "the leave reaches both layers";
}
