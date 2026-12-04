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
#include <functional>
#include <memory>
#include <optional>
#include <string>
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

// An application message of the session layer, beside replication on the same peers.
struct Note
{
	uint32_t value = 0;
	template <class Archive>
	void serialize(Archive &ar) { ar & value; }
};
constexpr MessageID noteId = ID_USER_PACKET_ENUM;

// The client entity replication keeps for \a guid, 0 when it has none.
flecs::entity_t ClientEntity(flecs::world &world, PeerGuid guid)
{
	flecs::entity_t found = 0;
	world.each([&](flecs::entity entity, const ecs::ConnectedClient &connected)
	           {
		if (connected.guid == guid)
			found = entity.id(); });
	return found;
}

int ClientEntityCount(flecs::world &world)
{
	int count = 0;
	world.each([&](const ecs::ConnectedClient &)
	           { ++count; });
	return count;
}

// What a leave handler saw of the leaving connection's entity.
struct Leave
{
	const char *event;
	ConnectionKey connection;
	flecs::entity_t entity; // 0: replication has no client entity for the connection's GUID
	bool authorized;        // the entity still had AuthorizedClient
	std::size_t notesBefore;
	std::string detail;
};

// A MafiaNet::Server with replication on its peer (sharedPeer) and session clients, replicating too, that
// join, send notes and leave. The server is polled only by frame(), so a test decides what waits in its
// transport. Worlds are declared after the peers they replicate over, which outlive them.
struct Rig
{
	std::optional<Server> server;
	std::vector<std::unique_ptr<Client>> clients;
	std::vector<bool> ended;
	std::optional<flecs::world> world;
	std::vector<std::unique_ptr<flecs::world>> clientWorlds;
	std::vector<Leave> leaves;
	std::vector<uint32_t> notes;
	std::vector<ConnectionKey> connected;
	std::size_t joined = 0;

	Rig()
	{
		auto listening = Server::listen(0, {4});
		EXPECT_TRUE(listening);
		if (!listening)
			return;
		server.emplace(std::move(*listening));
		server->on<ConnectionRequested>([](const ConnectionRequest &request)
		                                { request.accept(); });
		server->on<ClientConnected>([this](ClientConnection client)
		                            {
			connected.push_back(client.key());
			client.accept_player(); });
		server->on<PlayerJoined>([this](Player)
		                         { ++joined; });
		server->on<PlayerLeft>([this](const PlayerLeft &event)
		                       { leaves.push_back(leave("PlayerLeft", event.connection, event.detail)); });
		server->on<ClientDisconnected>([this](const ClientDisconnected &event)
		                               { leaves.push_back(leave("ClientDisconnected", event.connection, event.detail)); });
		server->messages().on<Note>(noteId, [this](const Note &note, const Sender &)
		                            { notes.push_back(note.value); });
		world.emplace();
		world->import <Protocol>();
		replicate();
	}

	// Sets the world's server role on the session layer's peer.
	void replicate()
	{
		ecs::ServerConfig config;
		config.sharedPeer = true;
		world->set(ecs::Server{&server->transport(), config});
	}

	Leave leave(const char *event, ConnectionKey connection, const std::string &detail)
	{
		const flecs::entity_t entity = world ? ClientEntity(*world, connection.guid) : 0;
		return {event, connection, entity, entity && flecs::entity(*world, entity).has<ecs::AuthorizedClient>(), notes.size(), detail};
	}

	// One server frame: the session layer polls, then the world runs (ReceivePhase included).
	void frame(PollBudget budget = {})
	{
		server->poll(budget);
		if (world)
			world->progress();
	}

	void run_clients()
	{
		for (auto &client : clients)
			client->poll();
		for (auto &clientWorld : clientWorlds)
			clientWorld->progress();
	}

	bool wait(const std::function<bool()> &condition, const std::function<void()> &pump)
	{
		const TimeMS start = GetTimeMS();
		while (GetTimeMS() - start < 10000 && !condition())
		{
			pump();
			RakSleep(5);
		}
		return condition();
	}

	PeerGuid guid_of(std::size_t index) { return ToPeerGuid(clients[index]->transport().GetMyGUID()); }

	bool authorized(PeerGuid guid)
	{
		const flecs::entity_t entity = ClientEntity(*world, guid);
		return entity && flecs::entity(*world, entity).has<ecs::AuthorizedClient>();
	}

	// Connects one more client and waits until it joined and replication authorized it.
	bool add_client()
	{
		auto connecting = Client::connect("127.0.0.1", TestHelpers::BoundPort(&server->transport()));
		EXPECT_TRUE(connecting);
		if (!connecting)
			return false;
		const std::size_t index = clients.size();
		clients.push_back(std::make_unique<Client>(std::move(*connecting)));
		ended.push_back(false);
		Client &client = *clients.back();
		client.messages().register_message<Note>(noteId);
		client.on<ServerDisconnected>([this, index](const ServerDisconnected &)
		                              { ended[index] = true; });
		clientWorlds.push_back(std::make_unique<flecs::world>());
		clientWorlds.back()->import <Protocol>();
		ecs::ClientConfig config;
		config.sharedPeer = true;
		clientWorlds.back()->set(ecs::Client{&client.transport(), config});
		const std::size_t wanted = joined + 1;
		return wait([&]
		            { return joined >= wanted && client.connected() && authorized(guid_of(index)); },
		            [&]
		            {
			            frame();
			            run_clients();
		            });
	}

	// Client \a index sends \a count notes and disconnects; returns once all of it waits in the server's
	// transport, which nobody polled meanwhile.
	bool send_notes_and_leave(std::size_t index, uint32_t count)
	{
		for (uint32_t i = 0; i < count; ++i)
			EXPECT_NE(0u, clients[index]->send(Note{i}));
		EXPECT_TRUE(clients[index]->disconnect(7, "bye"));
		// The client's close completes once the server acknowledged the notification, which it received
		// behind the notes.
		return wait([&]
		            { return ended[index] && server->backlog() >= count + 1; },
		            [&]
		            { run_clients(); });
	}

	// Frames with \a budget until the session layer reported \a events leave events (or a deadline).
	bool frames_until_leaves(PollBudget budget, std::size_t events)
	{
		return wait([&]
		            { return leaves.size() >= events; },
		            [&]
		            { frame(budget); });
	}
};

// One note per connection and call with room for four in the call: a call handles four notes of a lone
// connection and parks the rest, with the closure behind them.
constexpr PollBudget tight{4, 1};
constexpr uint32_t noteCount = 12;

// The rig after one budgeted frame that took a leaving client's closure from the transport and parked it:
// the session layer has not reported the leave, and replication still has the client's entity.
struct HeldClosure : Rig
{
	PeerGuid guid{};
	flecs::entity_t entity = 0;

	bool hold()
	{
		if (!server || !add_client())
			return false;
		guid = guid_of(0);
		entity = ClientEntity(*world, guid);
		if (!entity || !send_notes_and_leave(0, noteCount))
			return false;
		frame(tight);
		EXPECT_EQ(4u, notes.size());
		EXPECT_TRUE(leaves.empty()) << "the closure waits behind the parked notes";
		EXPECT_EQ(entity, ClientEntity(*world, guid));
		return notes.size() == 4 && leaves.empty();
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

// Issue #197: a budgeted poll parks a connection's closure behind its parked packets; replication must not
// delete the connection's entity before the session layer reported the leave.
TEST(EcsSharedPeer, BudgetedPollReportsTheLeaveWhileTheClientEntityIsAlive)
{
	HeldClosure rig;
	ASSERT_TRUE(rig.hold());
	// Replication to the closed connection has stopped; its entity waits for the session layer.
	EXPECT_FALSE(rig.authorized(rig.guid));

	ASSERT_TRUE(rig.frames_until_leaves(tight, 2));
	ASSERT_EQ(2u, rig.leaves.size());
	EXPECT_STREQ("PlayerLeft", rig.leaves[0].event);
	EXPECT_STREQ("ClientDisconnected", rig.leaves[1].event);
	for (const Leave &leave : rig.leaves)
	{
		EXPECT_EQ(rig.guid, leave.connection.guid);
		EXPECT_EQ("bye", leave.detail);
		EXPECT_EQ(noteCount, leave.notesBefore) << leave.event << " stays behind the connection's own packets";
		EXPECT_EQ(rig.entity, leave.entity) << leave.event << " fired after replication deleted the client entity";
		EXPECT_FALSE(leave.authorized);
	}
	// Replication drops the client in the ReceivePhase after the session layer reported it.
	rig.world->progress();
	EXPECT_EQ(0u, ClientEntity(*rig.world, rig.guid));
	EXPECT_FALSE(flecs::entity(*rig.world, rig.entity).is_alive());
}

// Without a budget nothing is parked: the leave is reported in the poll that receives it, to a client that
// is still authorized, and the next ReceivePhase drops it.
TEST(EcsSharedPeer, UnbudgetedPollReportsTheLeaveBeforeTheNextReceivePhase)
{
	Rig rig;
	ASSERT_TRUE(rig.server);
	ASSERT_TRUE(rig.add_client());
	const PeerGuid guid = rig.guid_of(0);
	const flecs::entity_t entity = ClientEntity(*rig.world, guid);
	ASSERT_NE(0u, entity);
	ASSERT_TRUE(rig.send_notes_and_leave(0, noteCount));

	rig.server->poll();
	ASSERT_EQ(2u, rig.leaves.size());
	for (const Leave &leave : rig.leaves)
	{
		EXPECT_EQ(noteCount, leave.notesBefore);
		EXPECT_EQ(entity, leave.entity);
		EXPECT_TRUE(leave.authorized) << "replication learns of the closure with the session layer";
	}
	EXPECT_EQ(entity, ClientEntity(*rig.world, guid));
	rig.world->progress();
	EXPECT_EQ(0u, ClientEntity(*rig.world, guid));
	EXPECT_FALSE(flecs::entity(*rig.world, entity).is_alive());
}

// The same GUID connects again while its previous connection's closure is parked: the old client is
// reported and dropped first, then the new connection gets its own entity.
TEST(EcsSharedPeer, ReconnectWhileTheClosureIsHeldGetsANewClientEntity)
{
	HeldClosure rig;
	ASSERT_TRUE(rig.hold());
	// The same peer, so the same GUID. Its session request reaches the transport behind the closure.
	const std::size_t waiting = rig.server->backlog();
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, rig.clients[0]->transport().Connect("127.0.0.1", TestHelpers::BoundPort(&rig.server->transport()), nullptr, 0));
	ASSERT_TRUE(rig.wait([&]
	                     { return rig.server->backlog() > waiting; },
	                     [&]
	                     { rig.run_clients(); }));

	ASSERT_TRUE(rig.wait([&]
	                     { return rig.joined == 2 && rig.authorized(rig.guid); },
	                     [&]
	                     {
		                     rig.frame(tight);
		                     // One client entity for the GUID at any time: the old one until its leave was reported.
		                     EXPECT_LE(ClientEntityCount(*rig.world), 1);
		                     if (rig.leaves.empty())
		                     {
			                     EXPECT_EQ(rig.entity, ClientEntity(*rig.world, rig.guid));
		                     }
		                     rig.run_clients();
	                     }));
	ASSERT_EQ(2u, rig.leaves.size());
	for (const Leave &leave : rig.leaves)
	{
		EXPECT_EQ(noteCount, leave.notesBefore);
		EXPECT_EQ(rig.entity, leave.entity) << leave.event;
		EXPECT_EQ(rig.connected[0], leave.connection);
	}
	ASSERT_EQ(2u, rig.connected.size());
	EXPECT_EQ(rig.connected[0].guid, rig.connected[1].guid);
	EXPECT_NE(rig.connected[0].generation, rig.connected[1].generation);
	const flecs::entity_t again = ClientEntity(*rig.world, rig.guid);
	EXPECT_NE(0u, again);
	EXPECT_NE(rig.entity, again);
	EXPECT_FALSE(flecs::entity(*rig.world, rig.entity).is_alive());
	EXPECT_EQ(1, ClientEntityCount(*rig.world));
	// The client's replication was answered on the new connection, and was sent nothing meant for the old one.
	EXPECT_TRUE(rig.wait([&]
	                     {
		                     const auto *status = rig.clientWorlds[0]->try_get<ecs::ClientStatus>();
		                     return status && status->state == ecs::ClientStatus::State::Authorized; },
	                     [&]
	                     {
		                     rig.frame(tight);
		                     rig.run_clients();
	                     }));
	const auto *stats = rig.clientWorlds[0]->try_get<ecs::ReplicationStats>();
	EXPECT_TRUE(!stats || stats->rejected == 0);
}

// The world goes first: the session layer still reports the leave and frees the parked closure, which
// replication no longer follows.
TEST(EcsSharedPeer, WorldDestroyedWhileTheClosureIsHeld)
{
	HeldClosure rig;
	ASSERT_TRUE(rig.hold());
	rig.world.reset();
	ASSERT_TRUE(rig.frames_until_leaves(tight, 2));
	for (const Leave &leave : rig.leaves)
		EXPECT_EQ(noteCount, leave.notesBefore);
	rig.server.reset();
}

// Replication stops and the server is destroyed with the closure still parked: its packets are freed
// without replication, and the world runs on.
TEST(EcsSharedPeer, ServerDestroyedWhileTheClosureIsHeld)
{
	HeldClosure rig;
	ASSERT_TRUE(rig.hold());
	rig.world->remove<ecs::Server>();
	rig.world->progress();
	EXPECT_EQ(0, ClientEntityCount(*rig.world)) << "stopping replication destroys the client entities";
	rig.clientWorlds.clear();
	rig.clients.clear();
	rig.server.reset();
	EXPECT_TRUE(rig.leaves.empty());
	for (int i = 0; i < 3; ++i)
		rig.world->progress();
	EXPECT_EQ(0, ClientEntityCount(*rig.world));
}

// The role is removed while the closure is parked, then set again: the session layer reports the leave of
// a client replication has already let go, and the restarted replication does not see the stale closure.
TEST(EcsSharedPeer, ReplicationRemovedWhileTheClosureIsHeld)
{
	HeldClosure rig;
	ASSERT_TRUE(rig.hold());
	rig.world->remove<ecs::Server>();
	rig.world->progress();
	EXPECT_EQ(0, ClientEntityCount(*rig.world));
	rig.replicate();
	ASSERT_TRUE(rig.frames_until_leaves(tight, 2));
	for (const Leave &leave : rig.leaves)
	{
		EXPECT_EQ(noteCount, leave.notesBefore);
		EXPECT_EQ(0u, leave.entity);
	}
	// Replication still works for who comes next.
	ASSERT_TRUE(rig.add_client());
	EXPECT_EQ(1, ClientEntityCount(*rig.world));
}
