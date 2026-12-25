/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: the per-client limit on ClientToServer messages
 *  (ServerConfig::messageRateLimit, ClientMessageLimit), on the simulated network and its virtual
 *  clock.
 */

#include "EcsFixture.h"

#include "mafianet/client.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/server.h"

#include <string>
#include <vector>

using namespace MafiaNet;
using MafiaNet::ecstest::EcsNet;

namespace message_rate_limit_test
{
struct Chat
{
	uint32_t number = 0;
};

struct Announce
{
	uint32_t code = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Chat>().member<uint32_t>("number").set(ecs::Message{ecs::Direction::ClientToServer});
		world.component<Announce>().member<uint32_t>("code").set(ecs::Message{ecs::Direction::ServerToClient});
	}
};

InboundRateLimit Rate(uint32_t perSecond, uint32_t burst = 0)
{
	InboundRateLimit limit;
	limit.messages_per_second = perSecond;
	limit.burst = burst;
	return limit;
}

InboundRateLimit Flood(uint32_t perSecond, FloodAction action, std::string reason = {})
{
	InboundRateLimit limit;
	limit.flood_per_second = perSecond;
	limit.flood_action = action;
	limit.flood_reason = std::move(reason);
	return limit;
}

ecs::ServerConfig Limited(InboundRateLimit limit)
{
	ecs::ServerConfig config;
	config.messageRateLimit = std::move(limit);
	return config;
}

// Queues \a count messages; the client's next SendPhase sends them together.
void SendChats(flecs::world &client, unsigned count, uint32_t first = 0)
{
	for (unsigned i = 0; i < count; ++i)
	{
		ASSERT_TRUE(ecs::SendToServer(client, Chat{first + i}));
	}
}

// The Chat numbers a server world received, by sending client entity.
struct Received
{
	std::vector<std::pair<flecs::entity_t, uint32_t>> chats;

	void Listen(flecs::world &server)
	{
		server.observer<const ecs::ConnectedClient>().event<Chat>().each([this](flecs::iter &it, size_t row, const ecs::ConnectedClient &)
		                                                                 { chats.emplace_back(it.entity(row).id(), it.param<Chat>()->number); });
	}

	size_t From(flecs::entity client) const
	{
		size_t count = 0;
		for (const auto &chat : chats)
		{
			count += chat.first == client.id() ? 1 : 0;
		}
		return count;
	}
};
} // namespace message_rate_limit_test

using namespace message_rate_limit_test;

class EcsMessageRateLimit : public EcsNet
{
protected:
	Received received;

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUpServer(flecs::world &world) override { received.Listen(world); }

	// A server with \a limit and \a count authorized clients.
	void Start(InboundRateLimit limit, int count = 1)
	{
		StartServer(Limited(std::move(limit)));
		for (int i = 0; i < count; ++i)
		{
			AddClient();
		}
		ASSERT_TRUE(RunUntil([&]
		                     { return AllAuthorized(); }));
	}
};

TEST_F(EcsMessageRateLimit, OffByDefault)
{
	EXPECT_FALSE(ecs::ServerConfig{}.messageRateLimit.enabled());
	Start({});
	SendChats(*clients[0].world, 300);
	Frames(20);
	EXPECT_EQ(received.chats.size(), 300u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 0u);
	EXPECT_EQ(ServerStats(0).messageFloods, 0u);
}

TEST_F(EcsMessageRateLimit, MessagesBeyondTheRateAreDroppedAndTheBucketRefills)
{
	Start(Rate(10));
	SendChats(*clients[0].world, 50);
	Frames(20);
	// In order, from the first: the bucket started full.
	ASSERT_EQ(received.chats.size(), 10u);
	for (uint32_t i = 0; i < 10; ++i)
	{
		EXPECT_EQ(received.chats[i].second, i);
	}
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 40u);
	EXPECT_EQ(ServerStats(0).messageFloods, 0u);
	EXPECT_EQ(ServerStats(0).rejected, 0u);

	// Half a second refills five messages (the 20 frames above already refilled two).
	Frames(30);
	SendChats(*clients[0].world, 20, 100);
	Frames(10);
	ASSERT_EQ(received.chats.size(), 15u);
	EXPECT_EQ(received.chats[10].second, 100u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 55u);
	EXPECT_TRUE(Authorized(*clients[0].world)) << "a rate limit never closes the connection";
}

TEST_F(EcsMessageRateLimit, BurstIsAcceptedAtOnceAboveTheRate)
{
	Start(Rate(10, 30));
	SendChats(*clients[0].world, 50);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 30u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 20u);
}

TEST_F(EcsMessageRateLimit, FloodWithDropActionMutesTheRestOfTheWindow)
{
	Start(Flood(20, FloodAction::Drop));
	SendChats(*clients[0].world, 30);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 20u);
	EXPECT_EQ(ServerStats(0).messageFloods, 1u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 10u);

	// Still within the second the flood started in.
	SendChats(*clients[0].world, 5, 100);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 20u);
	EXPECT_EQ(ServerStats(0).messageFloods, 1u) << "a flood is counted once per window";
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 15u);

	Frames(100);
	SendChats(*clients[0].world, 5, 200);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 25u);
	EXPECT_TRUE(Authorized(*clients[0].world));
	EXPECT_TRUE(ClientEntity(0).is_valid());
}

TEST_F(EcsMessageRateLimit, MessagesDroppedByTheRateStillCountTowardsAFlood)
{
	InboundRateLimit limit = Rate(5);
	limit.flood_per_second = 20;
	Start(limit);
	SendChats(*clients[0].world, 30);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 5u);
	EXPECT_EQ(ServerStats(0).messageFloods, 1u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 25u);
}

TEST_F(EcsMessageRateLimit, FloodWithDisconnectActionClosesWithTheReasonOnBothEnds)
{
	Start(Flood(20, FloodAction::Disconnect, "flood"));
	// What each world's game sees of the close: the packets replication leaves it.
	std::vector<ecs::ReceivedPacket> serverSaw, clientSaw;
	auto collect = [](flecs::world &world, std::vector<ecs::ReceivedPacket> &into)
	{
		if (const auto *packets = world.try_get<ecs::ReceivedPackets>())
		{
			for (const auto &packet : packets->packets)
			{
				if (!packet.data.empty() && packet.data[0] == ID_DISCONNECTION_NOTIFICATION)
				{
					into.push_back(packet);
				}
			}
		}
	};
	uint64_t floods = 0, limited = 0;
	SendChats(*clients[0].world, 100);
	ASSERT_TRUE(RunUntil([&]
	                     {
		collect(server, serverSaw);
		collect(*clients[0].world, clientSaw);
		if (ClientEntity(0).is_valid())
		{
			floods = ServerStats(0).messageFloods;
			limited = ServerStats(0).messagesRateLimited;
		}
		return !serverSaw.empty() && !clientSaw.empty(); }));
	EXPECT_EQ(received.chats.size(), 20u);
	EXPECT_EQ(floods, 1u);
	EXPECT_EQ(limited, 80u);

	ASSERT_EQ(serverSaw.size(), 1u);
	EXPECT_EQ(serverSaw[0].disconnectCause, DisconnectCause::InboundFlood);
	EXPECT_EQ(std::string(serverSaw[0].data.begin() + 1, serverSaw[0].data.end()), "flood");
	ASSERT_EQ(clientSaw.size(), 1u);
	EXPECT_EQ(clientSaw[0].disconnectCause, DisconnectCause::Unspecified);
	EXPECT_EQ(std::string(clientSaw[0].data.begin() + 1, clientSaw[0].data.end()), "flood");

	EXPECT_FALSE(ClientEntity(0).is_valid()) << "the client entity goes with the connection";
	EXPECT_EQ(clients[0].world->get<ecs::ClientStatus>().state, ecs::ClientStatus::State::Disconnected);
	EXPECT_EQ(serverPeer->GetConnectionState(net.AddressOf(clients[0].peer)), IS_DISCONNECTED);
	// Reported once.
	for (int i = 0; i < 200; ++i)
	{
		Frame();
		collect(server, serverSaw);
	}
	EXPECT_EQ(serverSaw.size(), 1u);
	EXPECT_EQ(received.chats.size(), 20u);
}

TEST_F(EcsMessageRateLimit, NothingAFloodingClientSentAfterTheFloodIsApplied)
{
	Start(Flood(20, FloodAction::Disconnect, "flood"));
	// Two batches in two frames: the second reaches the server after the flood closed the client.
	SendChats(*clients[0].world, 30);
	clients[0].world->progress();
	SendChats(*clients[0].world, 30, 100);
	ASSERT_TRUE(RunUntil([&]
	                     { return !ClientEntity(0).is_valid(); }));
	EXPECT_EQ(received.chats.size(), 20u);
}

TEST_F(EcsMessageRateLimit, EachClientHasItsOwnBudget)
{
	Start(Rate(5), 2);
	const flecs::entity noisy = ClientEntity(0), quiet = ClientEntity(1);
	SendChats(*clients[0].world, 50);
	SendChats(*clients[1].world, 5);
	Frames(10);
	EXPECT_EQ(received.From(noisy), 5u);
	EXPECT_EQ(received.From(quiet), 5u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 45u);
	EXPECT_EQ(ServerStats(1).messagesRateLimited, 0u);
}

TEST_F(EcsMessageRateLimit, AFloodDisconnectLeavesTheOtherClientsAlone)
{
	Start(Flood(20, FloodAction::Disconnect, "flood"), 2);
	const flecs::entity quiet = ClientEntity(1);
	SendChats(*clients[0].world, 100);
	SendChats(*clients[1].world, 10);
	ASSERT_TRUE(RunUntil([&]
	                     { return !ClientEntity(0).is_valid(); }));
	Frames(20);
	EXPECT_EQ(received.From(quiet), 10u);
	EXPECT_TRUE(quiet.is_alive());
	EXPECT_TRUE(Authorized(*clients[1].world));
	EXPECT_EQ(ServerStats(1).messageFloods, 0u);
	SendChats(*clients[1].world, 10, 100);
	Frames(10);
	EXPECT_EQ(received.From(quiet), 20u);
}

TEST_F(EcsMessageRateLimit, ServerMessagesAreNotLimited)
{
	Start(Rate(1));
	std::vector<uint32_t> got;
	clients[0].world->observer<const ecs::Client>().event<Announce>().each([&got](flecs::iter &it, size_t, const ecs::Client &)
	                                                                       { got.push_back(it.param<Announce>()->code); });
	for (uint32_t i = 0; i < 50; ++i)
	{
		ASSERT_TRUE(ecs::SendToClients(server, Announce{i}));
	}
	Frames(10);
	EXPECT_EQ(got.size(), 50u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 0u);
}

TEST_F(EcsMessageRateLimit, AClientLimitComponentReplacesTheServerLimit)
{
	Start(Rate(5), 3);
	// Client 0 is trusted (no limit), client 1 gets a tighter one, client 2 keeps the server's.
	ClientEntity(0).set(ecs::ClientMessageLimit{});
	ClientEntity(1).set(ecs::ClientMessageLimit{Rate(2)});
	const flecs::entity trusted = ClientEntity(0), tight = ClientEntity(1), plain = ClientEntity(2);
	for (auto &client : clients)
	{
		SendChats(*client.world, 40);
	}
	Frames(10);
	EXPECT_EQ(received.From(trusted), 40u);
	EXPECT_EQ(received.From(tight), 2u);
	EXPECT_EQ(received.From(plain), 5u);
	EXPECT_EQ(ServerStats(0).messagesRateLimited, 0u);
	EXPECT_EQ(ServerStats(1).messagesRateLimited, 38u);
	EXPECT_EQ(ServerStats(2).messagesRateLimited, 35u);

	// Removing the component returns the client to the server's limit.
	Frames(200);
	trusted.remove<ecs::ClientMessageLimit>();
	SendChats(*clients[0].world, 40, 100);
	Frames(10);
	EXPECT_EQ(received.From(trusted), 45u);
}

TEST_F(EcsMessageRateLimit, AClientLimitComponentWorksWithoutAServerLimit)
{
	Start({}, 2);
	ClientEntity(0).set(ecs::ClientMessageLimit{Rate(3)});
	const flecs::entity limited = ClientEntity(0), free = ClientEntity(1);
	for (auto &client : clients)
	{
		SendChats(*client.world, 20);
	}
	Frames(10);
	EXPECT_EQ(received.From(limited), 3u);
	EXPECT_EQ(received.From(free), 20u);
}

TEST_F(EcsMessageRateLimit, TheLimitFollowsTheServerConfiguration)
{
	Start({});
	SendChats(*clients[0].world, 20);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 20u);
	// Setting the singleton again updates the configuration of a running server.
	server.set(ecs::Server{serverPeer, Limited(Rate(4))});
	SendChats(*clients[0].world, 20, 100);
	Frames(10);
	EXPECT_EQ(received.chats.size(), 24u);
	EXPECT_TRUE(Authorized(*clients[0].world));
}

// Beside MafiaNet::Server and MafiaNet::Client on the same peers (sharedPeer): the session layer
// reports the flood the way it reports the transport limiter's.
TEST(EcsMessageRateLimitSharedPeer, ServerReportsAFloodedPlayerLeaving)
{
	SimulatedNetwork net;
	auto &server = net.AddServer({4});
	auto *host = static_cast<RakPeer *>(&server.transport());
	std::vector<PlayerLeft> left;
	std::vector<ClientDisconnected> disconnected;
	server.on<ConnectionRequested>([](const ConnectionRequest &request)
	                               { EXPECT_EQ(request.accept(), SessionAcceptResult::Accepted); });
	server.on<ClientConnected>([](ClientConnection connection)
	                           { EXPECT_TRUE(connection.accept_player()); });
	server.on<PlayerLeft>([&](const PlayerLeft &event)
	                      { left.push_back(event); });
	server.on<ClientDisconnected>([&](const ClientDisconnected &event)
	                              { disconnected.push_back(event); });
	auto &client = net.AddClient(host);
	std::vector<ServerDisconnected> ended;
	client.on<ServerDisconnected>([&](const ServerDisconnected &event)
	                              { ended.push_back(event); });

	flecs::world serverWorld, clientWorld;
	serverWorld.import <Protocol>();
	clientWorld.import <Protocol>();
	Received received;
	received.Listen(serverWorld);
	ecs::ServerConfig serverConfig = Limited(Flood(10, FloodAction::Disconnect, "flood"));
	serverConfig.sharedPeer = true;
	serverWorld.set(ecs::Server{&server.transport(), serverConfig});
	ecs::ClientConfig clientConfig;
	clientConfig.sharedPeer = true;
	clientWorld.set(ecs::Client{&client.transport(), clientConfig});
	auto runUntil = [&](const std::function<bool()> &condition)
	{
		return net.RunUntil([&]
		                    {
			server.poll();
			client.poll();
			serverWorld.progress();
			clientWorld.progress();
			return condition(); },
		                    5000);
	};
	ASSERT_TRUE(runUntil([&]
	                     {
		const auto *status = clientWorld.try_get<ecs::ClientStatus>();
		return server.players().size() == 1 && status && status->state == ecs::ClientStatus::State::Authorized; }));

	SendChats(clientWorld, 50);
	ASSERT_TRUE(runUntil([&]
	                     { return !disconnected.empty() && !ended.empty(); }));
	EXPECT_EQ(received.chats.size(), 10u);
	ASSERT_EQ(left.size(), 1u);
	EXPECT_EQ(left[0].player_id, PlayerId{1});
	EXPECT_EQ(left[0].reason, LeaveReason::InboundFlood);
	EXPECT_EQ(left[0].detail, "flood");
	ASSERT_EQ(disconnected.size(), 1u);
	EXPECT_EQ(disconnected[0].reason, LeaveReason::InboundFlood);
	EXPECT_EQ(disconnected[0].detail, "flood");
	EXPECT_TRUE(server.players().empty());
	// The client was told why, like any server close with a reason.
	ASSERT_EQ(ended.size(), 1u);
	EXPECT_EQ(ended[0].reason, LeaveReason::Disconnected);
	EXPECT_EQ(ended[0].detail, "flood");
	// Replication let go of the client too.
	ASSERT_TRUE(runUntil([&]
	                     {
		bool connected = false;
		serverWorld.each([&](const ecs::ConnectedClient &)
		                 { connected = true; });
		return !connected; }));
}
