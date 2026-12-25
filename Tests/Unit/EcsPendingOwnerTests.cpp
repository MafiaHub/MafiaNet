/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Ownership by guid: ecs::SetOwner / ecs::OwnerGuid give an entity to a connection whose client
 *  entity does not exist yet; it becomes (OwnedBy, client) once it does, and is dropped if the
 *  connection ends first.
 */

#include "EcsFixture.h"

#include "mafianet/message_identifiers.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_pending_owner_tests_detail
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

class PendingOwner : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	PeerGuid Guid(size_t client) { return ToPeerGuid(clients[client].peer->GetMyGUID()); }

	// The test answers session requests itself (ServerConfig::acceptSessions off), so that the
	// connection completes at the transport while the server world does not run: no client entity yet.
	void StartServer()
	{
		ecs::ServerConfig config;
		config.acceptSessions = false;
		EcsNet::StartServer(config);
	}

	void ConnectWithoutServerFrame()
	{
		AddClient();
		bool requested = false;
		for (int i = 0; i < 500 && !requested; ++i)
		{
			Frame();
			const auto *received = server.try_get<ecs::ReceivedPackets>();
			for (std::size_t p = 0; received && p < received->packets.size(); ++p)
			{
				requested = requested || (received->packets[p].data[0] == ID_SESSION_CONFIG_REQUEST && received->packets[p].guid == Guid(0));
			}
		}
		ASSERT_TRUE(requested);
		serverPeer->AcceptSession(ToGuid(Guid(0)), nullptr, 0);
		for (int i = 0; i < 500 && serverPeer->GetConnectionState(ToGuid(Guid(0))) != IS_CONNECTED; ++i)
		{
			net.Step(frameMs);
			clients[0].world->progress();
		}
		ASSERT_EQ(IS_CONNECTED, serverPeer->GetConnectionState(ToGuid(Guid(0))));
		ASSERT_EQ(0u, ecs::FindClient(server, Guid(0)));
	}
};
} // namespace ecs_pending_owner_tests_detail

using namespace ecs_pending_owner_tests_detail;

TEST_F(PendingOwner, ResolvesWhenTheClientEntityAppears)
{
	StartServer();
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Health{1});
	ConnectWithoutServerFrame();
	ASSERT_TRUE(ecs::SetOwner(server, avatar, Guid(0)));
	EXPECT_TRUE(avatar.has<ecs::OwnerGuid>());
	ASSERT_TRUE(RunUntil([&]
	                     { return ClientEntity(0).is_valid() && avatar.has<ecs::OwnedBy>(ClientEntity(0)); }));
	EXPECT_FALSE(avatar.has<ecs::OwnerGuid>());
	flecs::world &client = *clients[0].world;
	EXPECT_TRUE(RunUntil([&]
	                     { return Spawned(client, avatar) && Mirror(client, avatar).has<ecs::Controlled>(); }));
}

TEST_F(PendingOwner, DroppedWhenTheConnectionEndsFirst)
{
	StartServer();
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Health{1});
	ConnectWithoutServerFrame();
	ASSERT_TRUE(ecs::SetOwner(server, avatar, Guid(0)));
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	for (int i = 0; i < 100 && serverPeer->GetConnectionState(ToGuid(Guid(0))) == IS_CONNECTED; ++i)
	{
		net.Step(frameMs);
	}
	Frames(20);
	EXPECT_FALSE(avatar.has<ecs::OwnerGuid>());
	EXPECT_FALSE(avatar.has<ecs::OwnedBy>(flecs::Wildcard));
}

TEST_F(PendingOwner, DroppedWhenTheServerStops)
{
	StartServer();
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Health{1});
	ConnectWithoutServerFrame();
	ASSERT_TRUE(ecs::SetOwner(server, avatar, Guid(0)));
	server.remove<ecs::Server>();
	EXPECT_FALSE(avatar.has<ecs::OwnerGuid>()) << "a restarted server would give it to the GUID's next connection";
}

TEST_F(PendingOwner, AnExistingClientOwnsAtOnce)
{
	EcsNet::StartServer();
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && ClientEntity(0).is_valid(); }));
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Health{1});
	ASSERT_TRUE(ecs::SetOwner(server, avatar, Guid(0)));
	EXPECT_TRUE(avatar.has<ecs::OwnedBy>(ClientEntity(0)));
	EXPECT_FALSE(avatar.has<ecs::OwnerGuid>());
	ASSERT_TRUE(ecs::SetOwner(server, avatar, UNASSIGNED_PEER_GUID));
	EXPECT_FALSE(avatar.has<ecs::OwnedBy>(flecs::Wildcard));
}

TEST_F(PendingOwner, TheComponentAloneWorksToo)
{
	EcsNet::StartServer();
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized() && ClientEntity(0).is_valid(); }));
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Health{1}).set(ecs::OwnerGuid{Guid(0)});
	Frame();
	EXPECT_TRUE(avatar.has<ecs::OwnedBy>(ClientEntity(0)));
	EXPECT_FALSE(avatar.has<ecs::OwnerGuid>());
}

TEST_F(PendingOwner, RefusesAGuidThatIsNotConnected)
{
	StartServer();
	flecs::entity avatar = server.entity().add<ecs::Replicated>().set(Health{1});
	EXPECT_FALSE(ecs::SetOwner(server, avatar, PeerGuid{0x1234}));
	EXPECT_FALSE(avatar.has<ecs::OwnerGuid>());
}
