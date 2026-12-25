/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication on a peer another poller drains (ServerConfig::sharedPeer): a closed connection's
 *  client entity lives until that poller deallocates the closure's packet, and what the same GUID sends
 *  meanwhile waits behind it. The poller here is the test, which receives connection events it pushed
 *  into a started, unconnected peer; and the plugin notification this rests on
 *  (RakPeerInterface::NotifyOnDeallocate).
 */

#include "SimulatedNetwork.h"

#include "mafianet/ecs.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/plugin_interface2.h"

#include <gtest/gtest.h>
#include <vector>

using namespace MafiaNet;

namespace ecs_shared_peer_tests_detail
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

// A server world sharing a peer with a poller that is the test itself.
struct SharedPeer : ::testing::Test
{
	// Declared first: the peer outlives the world that replicates over it.
	SimulatedNetwork net;
	RakPeer *peer = nullptr;
	flecs::world world;
	const SystemAddress address{"127.0.0.1", 40000};
	RakNetGUID guid;

	void SetUp() override
	{
		peer = net.AddPeer(4, 4);
		ASSERT_NE(nullptr, peer);
		net.SetReceiveEnabled(peer, false);
		guid.g = 0x1234;
		world.import <Protocol>();
		ecs::ServerConfig config;
		config.sharedPeer = true;
		world.set(ecs::Server{peer, config});
		world.progress();
		ASSERT_FALSE(world.has<ecs::ProtocolError>());
	}

	// The transport surfaces a connection event of the remote peer, and the poller receives it.
	Packet *receive(MessageID id)
	{
		Packet *packet = peer->AllocatePacket(1);
		packet->data[0] = id;
		packet->guid = guid;
		packet->systemAddress = address;
		peer->PushBackPacket(packet, false);
		return receive();
	}

	Packet *receive()
	{
		Packet *packet = peer->Receive();
		EXPECT_NE(nullptr, packet);
		return packet;
	}

	std::vector<flecs::entity_t> clients()
	{
		std::vector<flecs::entity_t> found;
		world.each([&](flecs::entity entity, const ecs::ConnectedClient &)
		           { found.push_back(entity.id()); });
		return found;
	}

	// Connects the remote peer and returns its client entity.
	flecs::entity_t connect()
	{
		peer->DeallocatePacket(receive(ID_NEW_INCOMING_CONNECTION));
		world.progress();
		const std::vector<flecs::entity_t> found = clients();
		EXPECT_EQ(1u, found.size());
		return found.empty() ? 0 : found[0];
	}
};

// Counts the notifications of the packets it asked to follow.
struct FollowingPlugin : PluginInterface2
{
	bool follow = true;
	std::vector<bool> asked;
	std::vector<const Packet *> deallocated;

	PluginReceiveResult OnReceive(Packet *packet) override
	{
		if (follow)
		{
			asked.push_back(rakPeerInterface->NotifyOnDeallocate(packet, this));
		}
		return RR_CONTINUE_PROCESSING;
	}

	void OnPacketDeallocated(const Packet *packet) override { deallocated.push_back(packet); }
};

Packet *PushAndReceive(RakPeer *peer)
{
	Packet *packet = peer->AllocatePacket(1);
	packet->data[0] = ID_USER_PACKET_ENUM;
	packet->systemAddress = UNASSIGNED_SYSTEM_ADDRESS;
	peer->PushBackPacket(packet, false);
	return peer->Receive();
}
} // namespace ecs_shared_peer_tests_detail

using namespace ecs_shared_peer_tests_detail;

TEST_F(SharedPeer, ClientEntityLivesUntilThePollerDeallocatesTheClosure)
{
	const flecs::entity_t client = connect();
	ASSERT_NE(0u, client);
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	for (int i = 0; i < 3; ++i)
	{
		world.progress();
		EXPECT_EQ(std::vector<flecs::entity_t>{client}, clients()) << "the poller still has the closure";
	}
	peer->DeallocatePacket(closure);
	EXPECT_EQ(std::vector<flecs::entity_t>{client}, clients()) << "dropped by the next ReceivePhase, not by the poller";
	world.progress();
	EXPECT_TRUE(clients().empty());
	EXPECT_FALSE(flecs::entity(world, client).is_alive());
}

TEST_F(SharedPeer, ClosureDeallocatedAtOnceIsHandledByTheNextReceivePhase)
{
	const flecs::entity_t client = connect();
	ASSERT_NE(0u, client);
	peer->DeallocatePacket(receive(ID_CONNECTION_LOST));
	world.progress();
	EXPECT_TRUE(clients().empty());
}

TEST_F(SharedPeer, ReconnectingGuidWaitsBehindItsHeldClosure)
{
	const flecs::entity_t first = connect();
	ASSERT_NE(0u, first);
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	world.progress();
	// The same GUID connects again while the poller sits on the closure.
	peer->DeallocatePacket(receive(ID_NEW_INCOMING_CONNECTION));
	for (int i = 0; i < 3; ++i)
	{
		world.progress();
		EXPECT_EQ(std::vector<flecs::entity_t>{first}, clients()) << "the new connection waits for the old one to be dropped";
	}
	peer->DeallocatePacket(closure);
	world.progress();
	const std::vector<flecs::entity_t> now = clients();
	ASSERT_EQ(1u, now.size());
	EXPECT_NE(first, now[0]);
	EXPECT_FALSE(flecs::entity(world, first).is_alive());
}

// ecs::FindClient follows the client record: the closed connection's entity, no longer authorized,
// while the poller has the closure, and nothing from the moment replication drops it.
TEST_F(SharedPeer, FindClientGivesTheEntityWhileTheClosureIsHeld)
{
	const PeerGuid client = ToPeerGuid(guid);
	const flecs::entity_t entity = connect();
	ASSERT_NE(0u, entity);
	ASSERT_EQ(entity, ecs::FindClient(world, client));
	// What an OnRemove observer of the client entity is given for its guid.
	std::vector<flecs::entity_t> foundWhenRemoved;
	flecs::observer removed = world.observer<const ecs::ConnectedClient>().event(flecs::OnRemove).each([&](flecs::entity, const ecs::ConnectedClient &connected)
	                                                                                                   { foundWhenRemoved.push_back(ecs::FindClient(world, connected.guid)); });
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	EXPECT_EQ(entity, ecs::FindClient(world, client)) << "replication has not run yet";
	for (int i = 0; i < 3; ++i)
	{
		world.progress();
		EXPECT_EQ(entity, ecs::FindClient(world, client)) << "the poller still has the closure";
		EXPECT_TRUE(flecs::entity(world, entity).is_alive());
		EXPECT_FALSE(flecs::entity(world, entity).has<ecs::AuthorizedClient>());
	}
	peer->DeallocatePacket(closure);
	EXPECT_EQ(entity, ecs::FindClient(world, client)) << "dropped by the next ReceivePhase, not by the poller";
	world.progress();
	EXPECT_EQ(0u, ecs::FindClient(world, client));
	EXPECT_EQ(std::vector<flecs::entity_t>{0}, foundWhenRemoved);
	removed.destruct(); // before what it captures
}

// A GUID that reconnected behind its held closure: FindClient gives the old connection's entity until
// it is deleted, then the new connection's, and never a deleted entity.
TEST_F(SharedPeer, FindClientGivesTheOldEntityThenTheNewOneForAReconnectingGuid)
{
	const PeerGuid client = ToPeerGuid(guid);
	const flecs::entity_t first = connect();
	ASSERT_NE(0u, first);
	// What observers are given for the guid as the old entity goes and the new one comes.
	std::vector<flecs::entity_t> foundWhenRemoved, foundWhenSet;
	flecs::observer removed = world.observer<const ecs::ConnectedClient>().event(flecs::OnRemove).each([&](flecs::entity, const ecs::ConnectedClient &connected)
	                                                                                                   { foundWhenRemoved.push_back(ecs::FindClient(world, connected.guid)); });
	flecs::observer set = world.observer<const ecs::ConnectedClient>().event(flecs::OnSet).each([&](flecs::entity, const ecs::ConnectedClient &connected)
	                                                                                            { foundWhenSet.push_back(ecs::FindClient(world, connected.guid)); });
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	world.progress();
	peer->DeallocatePacket(receive(ID_NEW_INCOMING_CONNECTION));
	for (int i = 0; i < 3; ++i)
	{
		world.progress();
		EXPECT_EQ(first, ecs::FindClient(world, client)) << "the new connection waits for the old one to be dropped";
	}
	EXPECT_TRUE(foundWhenRemoved.empty());
	EXPECT_TRUE(foundWhenSet.empty());
	peer->DeallocatePacket(closure);
	EXPECT_EQ(first, ecs::FindClient(world, client));
	world.progress();
	const flecs::entity_t second = ecs::FindClient(world, client);
	ASSERT_NE(0u, second);
	EXPECT_NE(first, second);
	EXPECT_TRUE(flecs::entity(world, second).is_alive());
	EXPECT_FALSE(flecs::entity(world, first).is_alive());
	EXPECT_EQ(std::vector<flecs::entity_t>{second}, clients());
	EXPECT_EQ(std::vector<flecs::entity_t>{0}, foundWhenRemoved) << "the old entity is not found while it is deleted";
	EXPECT_EQ(std::vector<flecs::entity_t>{second}, foundWhenSet);
	// Before what they capture: the world outlives this test's locals.
	removed.destruct();
	set.destruct();
}

TEST_F(SharedPeer, SecondClosureOfAGuidIsHeldInItsTurn)
{
	const flecs::entity_t first = connect();
	Packet *closure1 = receive(ID_DISCONNECTION_NOTIFICATION);
	peer->DeallocatePacket(receive(ID_NEW_INCOMING_CONNECTION));
	Packet *closure2 = receive(ID_CONNECTION_LOST);
	world.progress();
	EXPECT_EQ(std::vector<flecs::entity_t>{first}, clients());
	// Released out of order: the second connection still comes and goes after the first.
	peer->DeallocatePacket(closure2);
	world.progress();
	EXPECT_EQ(std::vector<flecs::entity_t>{first}, clients());
	peer->DeallocatePacket(closure1);
	world.progress();
	EXPECT_TRUE(clients().empty());
	EXPECT_FALSE(flecs::entity(world, first).is_alive());
}

TEST_F(SharedPeer, OtherConnectionsAreNotHeldUp)
{
	const flecs::entity_t first = connect();
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	world.progress();
	guid.g = 0x5678;
	peer->DeallocatePacket(receive(ID_NEW_INCOMING_CONNECTION));
	world.progress();
	EXPECT_EQ(2u, clients().size());
	peer->DeallocatePacket(receive(ID_DISCONNECTION_NOTIFICATION));
	world.progress();
	EXPECT_EQ(std::vector<flecs::entity_t>{first}, clients());
	peer->DeallocatePacket(closure);
	world.progress();
	EXPECT_TRUE(clients().empty());
}

TEST_F(SharedPeer, ClosurePushedBackAndReceivedAgainDropsTheClientOnce)
{
	const flecs::entity_t first = connect();
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	peer->PushBackPacket(closure, true);
	ASSERT_EQ(closure, receive());
	// A new connection of the GUID behind the one closure.
	peer->DeallocatePacket(receive(ID_NEW_INCOMING_CONNECTION));
	world.progress();
	EXPECT_EQ(std::vector<flecs::entity_t>{first}, clients());
	peer->DeallocatePacket(closure);
	world.progress();
	const std::vector<flecs::entity_t> now = clients();
	ASSERT_EQ(1u, now.size()) << "a second copy of the closure would have dropped the new connection";
	EXPECT_NE(first, now[0]);
}

TEST_F(SharedPeer, StoppingReplicationLetsGoOfAHeldClosure)
{
	ASSERT_NE(0u, connect());
	Packet *closure = receive(ID_DISCONNECTION_NOTIFICATION);
	world.progress();
	world.remove<ecs::Server>();
	world.progress();
	EXPECT_TRUE(clients().empty()) << "stopping replication destroys the client entities";
	peer->DeallocatePacket(closure); // nobody follows it any more
	world.progress();
	EXPECT_TRUE(clients().empty());
}

// The poller hands an entity to a GUID that reconnected while it still holds the closure of the GUID's
// previous connection: the new connection owns it, not the old one, whose closure does not cancel it.
TEST(SharedPeerOwner, AReconnectingGuidOwnsWhatItWasGivenBeforeItsClosureWasHandled)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(4, 4);
	RakPeer *remote = net.AddPeer(1);
	ASSERT_NE(nullptr, server);
	ASSERT_NE(nullptr, remote);
	net.SetReceiveEnabled(server, false); // the test is the server's poller
	flecs::world world;
	world.import <Protocol>();
	ecs::ServerConfig config;
	config.sharedPeer = true;
	world.set(ecs::Server{server, config});
	auto poll = [&](MessageID wanted) -> Packet *
	{
		for (int i = 0; i < 500; ++i)
		{
			net.Step(10);
			world.progress();
			while (Packet *packet = server->Receive())
			{
				if (packet->data[0] == wanted)
				{
					return packet;
				}
				if (packet->data[0] == ID_SESSION_CONFIG_REQUEST)
				{
					server->AcceptSession(packet->guid, nullptr, 0);
				}
				server->DeallocatePacket(packet);
			}
		}
		return nullptr;
	};
	const PeerGuid guid = ToPeerGuid(remote->GetMyGUID());
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(remote, server));
	Packet *accepted = poll(ID_NEW_INCOMING_CONNECTION);
	ASSERT_NE(nullptr, accepted);
	server->DeallocatePacket(accepted);
	world.progress();
	const flecs::entity_t first = ecs::FindClient(world, guid);
	ASSERT_NE(0u, first);

	remote->CloseConnection(server->GetMyGUID(), true);
	Packet *closure = poll(ID_DISCONNECTION_NOTIFICATION);
	ASSERT_NE(nullptr, closure);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(remote, server));
	Packet *again = poll(ID_NEW_INCOMING_CONNECTION);
	ASSERT_NE(nullptr, again);
	server->DeallocatePacket(again);
	flecs::entity car = world.entity().add<ecs::Replicated>().set(Health{1});
	EXPECT_TRUE(ecs::SetOwner(world, car, guid));

	server->DeallocatePacket(closure);
	for (int i = 0; i < 5; ++i)
	{
		net.Step(10);
		world.progress();
	}
	const flecs::entity_t second = ecs::FindClient(world, guid);
	ASSERT_NE(0u, second);
	EXPECT_NE(first, second);
	EXPECT_TRUE(car.has<ecs::OwnedBy>(second));
	world.remove<ecs::Server>();
}

// As above, with server passes run while the poller still holds the closure: the pending grant waits for the
// new connection instead of attaching to the closed one's entity, which the closure then deletes.
TEST(SharedPeerOwner, APendingGrantDoesNotAttachToTheClosedConnectionsEntity)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(4, 4);
	RakPeer *remote = net.AddPeer(1);
	ASSERT_NE(nullptr, server);
	ASSERT_NE(nullptr, remote);
	net.SetReceiveEnabled(server, false); // the test is the server's poller
	flecs::world world;
	world.import <Protocol>();
	ecs::ServerConfig config;
	config.sharedPeer = true;
	world.set(ecs::Server{server, config});
	auto poll = [&](MessageID wanted) -> Packet *
	{
		for (int i = 0; i < 500; ++i)
		{
			net.Step(10);
			world.progress();
			while (Packet *packet = server->Receive())
			{
				if (packet->data[0] == wanted)
				{
					return packet;
				}
				if (packet->data[0] == ID_SESSION_CONFIG_REQUEST)
				{
					server->AcceptSession(packet->guid, nullptr, 0);
				}
				server->DeallocatePacket(packet);
			}
		}
		return nullptr;
	};
	const PeerGuid guid = ToPeerGuid(remote->GetMyGUID());
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(remote, server));
	Packet *accepted = poll(ID_NEW_INCOMING_CONNECTION);
	ASSERT_NE(nullptr, accepted);
	server->DeallocatePacket(accepted);
	world.progress();
	const flecs::entity_t first = ecs::FindClient(world, guid);
	ASSERT_NE(0u, first);

	remote->CloseConnection(server->GetMyGUID(), true);
	Packet *closure = poll(ID_DISCONNECTION_NOTIFICATION);
	ASSERT_NE(nullptr, closure);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(remote, server));
	Packet *again = poll(ID_NEW_INCOMING_CONNECTION);
	ASSERT_NE(nullptr, again);
	server->DeallocatePacket(again);
	flecs::entity car = world.entity().add<ecs::Replicated>().set(Health{1});
	EXPECT_TRUE(ecs::SetOwner(world, car, guid));
	for (int i = 0; i < 5; ++i)
	{
		net.Step(10);
		world.progress();
	}
	EXPECT_FALSE(car.has<ecs::OwnedBy>(first));

	server->DeallocatePacket(closure);
	for (int i = 0; i < 5; ++i)
	{
		net.Step(10);
		world.progress();
	}
	const flecs::entity_t second = ecs::FindClient(world, guid);
	ASSERT_NE(0u, second);
	EXPECT_NE(first, second);
	EXPECT_TRUE(car.has<ecs::OwnedBy>(second));
	world.remove<ecs::Server>();
}

TEST(PacketDeallocationNotify, PluginIsToldOnceWhenTheFollowedPacketIsDeallocated)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(1, 0);
	ASSERT_NE(nullptr, peer);
	net.SetReceiveEnabled(peer, false);
	FollowingPlugin plugin;
	peer->AttachPlugin(&plugin);
	Packet *packet = PushAndReceive(peer);
	ASSERT_NE(nullptr, packet);
	// Pushed back and received again: followed once.
	peer->PushBackPacket(packet, true);
	ASSERT_EQ(packet, peer->Receive());
	EXPECT_EQ((std::vector<bool>{true, false}), plugin.asked);
	EXPECT_TRUE(plugin.deallocated.empty());
	peer->DeallocatePacket(packet);
	EXPECT_EQ(std::vector<const Packet *>{packet}, plugin.deallocated);

	// A packet nobody follows costs no notification.
	plugin.follow = false;
	peer->DeallocatePacket(PushAndReceive(peer));
	EXPECT_EQ(1u, plugin.deallocated.size());
	peer->DetachPlugin(&plugin);
}

TEST(PacketDeallocationNotify, DetachedPluginIsNotTold)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(1, 0);
	ASSERT_NE(nullptr, peer);
	net.SetReceiveEnabled(peer, false);
	FollowingPlugin plugin, other;
	peer->AttachPlugin(&plugin);
	peer->AttachPlugin(&other);
	Packet *packet = PushAndReceive(peer);
	ASSERT_NE(nullptr, packet);
	peer->DetachPlugin(&plugin);
	peer->DeallocatePacket(packet);
	EXPECT_TRUE(plugin.deallocated.empty());
	EXPECT_EQ(std::vector<const Packet *>{packet}, other.deallocated);
	peer->DetachPlugin(&other);
}
