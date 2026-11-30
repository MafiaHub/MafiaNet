/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS-first replication (mafianet/ecs.h): a server flecs::world and client
 *  worlds over the in-process SimulatedNetwork. Deterministic, virtual clock.
 */

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/ecs.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace
{
struct Position
{
	float x = 0, y = 0;
};

struct Health
{
	int value = 0;
	std::string label;
	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & value & label;
	}
};

struct Frozen
{
};

// A component naming another entity: mapped through the codec context.
struct Target
{
	flecs::entity_t entity = 0;
};

ecs::Codec<Target> TargetCodec()
{
	ecs::Codec<Target> codec;
	codec.id = "target";
	codec.write = [](const Target &value, BitStream &out, const ecs::WriteContext &)
	{ ecs::WriteEntity(out, value.entity); };
	codec.read = [](Target &value, BitStream &in, ecs::ReadContext &context)
	{ return ecs::ReadEntity(in, context, value.entity); };
	return codec;
}

struct Chat
{
	std::string text;
	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & text;
	}
};

struct Announce
{
	uint32_t code = 0;
	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & code;
	}
};

void RegisterProtocol(flecs::world &world)
{
	// Registration order differs between peers on purpose: names decide the wire ids.
	ASSERT_TRUE(ecs::Replicate<Position>(world, "Position"));
	ASSERT_TRUE(ecs::Replicate<Health>(world, "Health"));
	ASSERT_TRUE(ecs::Replicate<Frozen>(world, "Frozen"));
	ASSERT_TRUE(ecs::Replicate<Target>(world, "Target", TargetCodec()));
	ASSERT_TRUE(ecs::AddClientMessage<Chat>(world, "Chat"));
	ASSERT_TRUE(ecs::AddServerMessage<Announce>(world, "Announce"));
}

void RegisterProtocolReversed(flecs::world &world)
{
	ASSERT_TRUE(ecs::AddServerMessage<Announce>(world, "Announce"));
	ASSERT_TRUE(ecs::AddClientMessage<Chat>(world, "Chat"));
	ASSERT_TRUE(ecs::Replicate<Target>(world, "Target", TargetCodec()));
	ASSERT_TRUE(ecs::Replicate<Frozen>(world, "Frozen"));
	ASSERT_TRUE(ecs::Replicate<Health>(world, "Health"));
	ASSERT_TRUE(ecs::Replicate<Position>(world, "Position"));
}

struct ClientNode
{
	RakPeer *peer = nullptr;
	std::unique_ptr<flecs::world> world;
};

class EcsReplication : public ::testing::Test
{
protected:
	SimulatedNetwork net;
	RakPeer *serverPeer = nullptr;
	flecs::world server;
	std::vector<ClientNode> clients;

	void SetUp() override
	{
		serverPeer = net.AddPeer(16, 16);
		net.SetReceiveEnabled(serverPeer, false);
		RegisterProtocol(server);
		ASSERT_TRUE(ecs::StartServer(server, *serverPeer));
	}

	void TearDown() override
	{
		for (auto &client : clients)
			ecs::Stop(*client.world);
		ecs::Stop(server);
	}

	// A client world whose peer is connecting to the server.
	flecs::world &AddClient(bool reversed = true, ecs::ClientConfig config = {})
	{
		ClientNode node;
		node.peer = net.AddPeer(1);
		net.SetReceiveEnabled(node.peer, false);
		node.world = std::make_unique<flecs::world>();
		if (reversed)
			RegisterProtocolReversed(*node.world);
		else
			RegisterProtocol(*node.world);
		EXPECT_TRUE(ecs::StartClient(*node.world, *node.peer, config));
		EXPECT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(node.peer, serverPeer));
		clients.push_back(std::move(node));
		return *clients.back().world;
	}

	// One frame everywhere: network time passes, then each world runs its pipeline.
	void Frame(uint32_t ms = 10)
	{
		net.Step(ms);
		server.progress();
		for (auto &client : clients)
			client.world->progress();
	}

	bool RunUntil(const std::function<bool()> &condition, uint32_t maxMs = 5000)
	{
		for (uint32_t elapsed = 0; elapsed < maxMs; elapsed += 10)
		{
			if (condition())
				return true;
			Frame();
		}
		return condition();
	}

	static bool Authorized(flecs::world &client)
	{
		const auto *status = client.try_get<ecs::ClientStatus>();
		return status && status->state == ecs::ClientStatus::State::Authorized;
	}

	static flecs::entity Mirror(flecs::world &client, flecs::entity serverEntity)
	{
		return flecs::entity(client, ecs::FindRemote(client, serverEntity.id()));
	}

	int AuthorizedClientCount()
	{
		int count = 0;
		server.each([&](flecs::entity, const ecs::ConnectedClient &)
		            { ++count; });
		int authorized = 0;
		server.query_builder<>().with<ecs::AuthorizedClient>().build().each([&](flecs::entity)
		                                                                    { ++authorized; });
		return count == authorized ? authorized : -1;
	}

	flecs::entity ClientEntityOnServer(size_t index)
	{
		const PeerGuid guid = ToPeerGuid(clients[index].peer->GetMyGUID());
		flecs::entity found;
		server.each([&](flecs::entity entity, const ecs::ConnectedClient &connected)
		            {
			if (connected.guid == guid)
				found = entity; });
		return found;
	}
};
}

TEST_F(EcsReplication, ProtocolHashIgnoresRegistrationOrder)
{
	flecs::world a, b;
	RegisterProtocol(a);
	RegisterProtocolReversed(b);
	EXPECT_NE(0u, ecs::ProtocolHash(a));
	EXPECT_EQ(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
}

TEST_F(EcsReplication, RegistrationRejectsDuplicatesAndLateRules)
{
	flecs::world world;
	ASSERT_TRUE(ecs::Replicate<Position>(world, "Position"));
	EXPECT_FALSE(ecs::Replicate<Position>(world, "Other"));
	EXPECT_FALSE(ecs::Replicate<Health>(world, "Position"));
	EXPECT_FALSE(ecs::Replicate<Health>(server, "Late")); // server already started
}

TEST_F(EcsReplication, HandshakeCreatesAuthorizedClientEntity)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	EXPECT_EQ(1, AuthorizedClientCount());
	flecs::entity entity = ClientEntityOnServer(0);
	ASSERT_TRUE(entity.is_alive());
	EXPECT_TRUE(entity.has<ecs::AuthorizedClient>());
}

TEST_F(EcsReplication, SpawnCarriesEveryReplicatedComponent)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 2}).set(Health{100, "hero"}).add<Frozen>();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid() && Mirror(client, entity).has<Position>(); }));
	flecs::entity mirror = Mirror(client, entity);
	EXPECT_EQ(entity.id(), mirror.get<ecs::Remote>().serverEntity);
	EXPECT_FLOAT_EQ(1.f, mirror.get<Position>().x);
	EXPECT_FLOAT_EQ(2.f, mirror.get<Position>().y);
	EXPECT_EQ(100, mirror.get<Health>().value);
	EXPECT_EQ("hero", mirror.get<Health>().label);
	EXPECT_TRUE(mirror.has<Frozen>());
}

TEST_F(EcsReplication, UnreplicatedEntitiesAndComponentsStayOnTheServer)
{
	struct Secret
	{
		int value;
	};
	flecs::entity hidden = server.entity().set(Position{5, 5});
	flecs::entity shown = server.entity().add<ecs::Replicated>().set(Position{1, 1}).set(Secret{7});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, shown).is_valid(); }));
	for (int i = 0; i < 10; ++i)
		Frame();
	EXPECT_FALSE(Mirror(client, hidden).is_valid());
	client.component<Secret>();
	EXPECT_FALSE(Mirror(client, shown).has<Secret>());
}

TEST_F(EcsReplication, SetIsReplicatedAsAMutation)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{0, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	entity.set(Position{3, 4});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).get<Position>().x == 3.f; }));
	EXPECT_FLOAT_EQ(4.f, Mirror(client, entity).get<Position>().y);
	EXPECT_GT(ecs::GetStats(server, ClientEntityOnServer(0)).mutationMessages, 0u);
}

TEST_F(EcsReplication, RawWriteNeedsModified)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{0, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	for (int i = 0; i < 10; ++i)
		Frame();

	entity.get_mut<Position>().x = 9; // not reported to Flecs
	for (int i = 0; i < 20; ++i)
		Frame();
	EXPECT_FLOAT_EQ(0.f, Mirror(client, entity).get<Position>().x);

	entity.modified<Position>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).get<Position>().x == 9.f; }));
}

TEST_F(EcsReplication, InsertionAndRemovalFollowTheServer)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{0, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	EXPECT_FALSE(Mirror(client, entity).has<Health>());

	entity.set(Health{5, "late"}).add<Frozen>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).has<Health>() && Mirror(client, entity).has<Frozen>(); }));
	EXPECT_EQ("late", Mirror(client, entity).get<Health>().label);

	entity.remove<Position>().remove<Frozen>();
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(client, entity).has<Position>() && !Mirror(client, entity).has<Frozen>(); }));
	EXPECT_TRUE(Mirror(client, entity).has<Health>());
}

TEST_F(EcsReplication, DeleteAndUntagDespawnOnClients)
{
	flecs::entity deleted = server.entity().add<ecs::Replicated>().set(Position{1, 0});
	flecs::entity untagged = server.entity().add<ecs::Replicated>().set(Position{2, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, deleted).is_valid() && Mirror(client, untagged).is_valid(); }));
	const flecs::entity_t deletedMirror = Mirror(client, deleted).id();
	const flecs::entity_t untaggedMirror = Mirror(client, untagged).id();

	deleted.destruct();
	untagged.remove<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return !client.is_alive(deletedMirror) && !client.is_alive(untaggedMirror); }));
	EXPECT_TRUE(untagged.is_alive()); // only the replication stopped
}

TEST_F(EcsReplication, LateJoinerReceivesCurrentState)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{0, 0});
	flecs::world &first = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(first, entity).is_valid(); }));
	for (int i = 1; i <= 5; ++i)
	{
		entity.set(Position{static_cast<float>(i), 0});
		Frame();
	}
	flecs::world &late = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(late, entity).is_valid(); }));
	EXPECT_FLOAT_EQ(5.f, Mirror(late, entity).get<Position>().x);
}

TEST_F(EcsReplication, ConvergesUnderLossJitterAndReordering)
{
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 25;
	lossy.delayMs = 30;
	lossy.jitterMs = 40;
	lossy.reorderPerThousand = 200;
	lossy.reorderDelayMs = 50;
	std::vector<flecs::entity> entities;
	for (int i = 0; i < 40; ++i)
		entities.push_back(server.entity().add<ecs::Replicated>().set(Position{0, static_cast<float>(i)}));
	flecs::world &client = AddClient();
	net.SetLinkBothWays(serverPeer, clients[0].peer, lossy);
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }, 20000));

	for (int frame = 1; frame <= 200; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
			if ((frame + static_cast<int>(i)) % 3 == 0 && entities[i].is_alive())
				entities[i].set(Position{static_cast<float>(frame), static_cast<float>(i)});
		if (frame == 120)
			entities[7].add<Frozen>();
		if (frame == 150)
			entities[8].destruct();
		Frame();
	}
	auto converged = [&]
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			flecs::entity mirror = Mirror(client, entities[i]);
			if (i == 8)
			{
				if (mirror.is_valid())
					return false;
				continue;
			}
			if (!mirror.is_valid() || !mirror.has<Position>() || mirror.get<Position>().x != entities[i].get<Position>().x)
				return false;
			if (mirror.has<Frozen>() != entities[i].has<Frozen>())
				return false;
		}
		return true;
	};
	EXPECT_TRUE(RunUntil(converged, 20000));
}

TEST_F(EcsReplication, IdleEntitiesStopProducingMutations)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{0, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	entity.set(Position{1, 1});
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).get<Position>().x == 1.f; }));
	for (int i = 0; i < 30; ++i) // let the acknowledgement arrive
		Frame();
	const uint64_t before = ecs::GetStats(server, ClientEntityOnServer(0)).mutationMessages;
	for (int i = 0; i < 30; ++i)
		Frame();
	EXPECT_EQ(before, ecs::GetStats(server, ClientEntityOnServer(0)).mutationMessages);
}

TEST_F(EcsReplication, VisibilityHidesAndRevealsPerClient)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, entity).is_valid() && Mirror(b, entity).is_valid(); }));

	ClientEntityOnServer(0).ensure<ecs::ClientVisibility>().Set(entity.id(), false);
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(a, entity).is_valid(); }));
	EXPECT_TRUE(Mirror(b, entity).is_valid());

	entity.set(Position{7, 7}); // changed while hidden
	ClientEntityOnServer(0).ensure<ecs::ClientVisibility>().Set(entity.id(), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, entity).is_valid(); }));
	EXPECT_FLOAT_EQ(7.f, Mirror(a, entity).get<Position>().x);
}

TEST(EcsReplicationPolicy, WhitelistShowsOnlyRevealedEntities)
{
	SimulatedNetwork net;
	RakPeer *serverPeer = net.AddPeer(4, 4);
	RakPeer *clientPeer = net.AddPeer(1);
	net.SetReceiveEnabled(serverPeer, false);
	net.SetReceiveEnabled(clientPeer, false);
	flecs::world server, client;
	ecs::Replicate<Position>(server, "Position");
	ecs::Replicate<Position>(client, "Position");
	ecs::ServerConfig config;
	config.visibility = ecs::VisibilityPolicy::Whitelist;
	ASSERT_TRUE(ecs::StartServer(server, *serverPeer, config));
	ASSERT_TRUE(ecs::StartClient(client, *clientPeer));
	flecs::entity shown = server.entity().add<ecs::Replicated>().set(Position{1, 0});
	flecs::entity other = server.entity().add<ecs::Replicated>().set(Position{2, 0});
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(clientPeer, serverPeer));
	auto frame = [&]
	{
		net.Step(10);
		server.progress();
		client.progress();
	};
	flecs::entity clientEntity;
	for (int i = 0; i < 300 && !clientEntity.is_valid(); ++i)
	{
		frame();
		server.each([&](flecs::entity e, const ecs::ConnectedClient &)
		            { clientEntity = e; });
	}
	ASSERT_TRUE(clientEntity.is_valid());
	clientEntity.ensure<ecs::ClientVisibility>().Set(shown.id(), true);
	for (int i = 0; i < 100; ++i)
		frame();
	EXPECT_NE(0u, ecs::FindRemote(client, shown.id()));
	EXPECT_EQ(0u, ecs::FindRemote(client, other.id()));
	ecs::Stop(client);
	ecs::Stop(server);
}

TEST_F(EcsReplication, EntityReferencesAreMappedToClientEntities)
{
	flecs::entity target = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::entity pointer = server.entity().add<ecs::Replicated>().set(Target{target.id()});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, pointer).is_valid() && Mirror(client, target).is_valid(); }));
	EXPECT_EQ(Mirror(client, target).id(), Mirror(client, pointer).get<Target>().entity);
}

TEST_F(EcsReplication, ReferenceToAnEntityNotYetSpawnedBecomesThatEntity)
{
	flecs::entity target = server.entity().set(Position{4, 4}); // not replicated yet
	flecs::entity pointer = server.entity().add<ecs::Replicated>().set(Target{target.id()});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, pointer).is_valid(); }));
	const flecs::entity_t placeholder = Mirror(client, pointer).get<Target>().entity;
	ASSERT_NE(0u, placeholder);
	target.add<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, target).is_valid() && Mirror(client, target).has<Position>(); }));
	EXPECT_EQ(placeholder, Mirror(client, target).id());
}

TEST_F(EcsReplication, ClientMessagesArriveWithTheSenderEntity)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	ASSERT_TRUE(ecs::SendToServer(client, Chat{"hello"}));
	std::vector<ecs::FromClient<Chat>> received;
	ASSERT_TRUE(RunUntil([&]
	                     {
		if (const auto *messages = server.try_get<ecs::ClientMessages<Chat>>())
			received.insert(received.end(), messages->received.begin(), messages->received.end());
		return !received.empty(); }));
	ASSERT_EQ(1u, received.size());
	EXPECT_EQ("hello", received[0].message.text);
	EXPECT_EQ(ClientEntityOnServer(0).id(), received[0].client);
}

TEST_F(EcsReplication, ServerMessagesReachTheChosenClients)
{
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(a) && Authorized(b); }));
	std::vector<uint32_t> gotA, gotB;
	auto collect = [](flecs::world &world, std::vector<uint32_t> &into)
	{
		if (const auto *messages = world.try_get<ecs::ServerMessages<Announce>>())
			for (const auto &message : messages->received)
				into.push_back(message.code);
	};
	ASSERT_TRUE(ecs::SendToClients(server, Announce{1}));
	ASSERT_TRUE(ecs::SendToClients(server, Announce{2}, ecs::ToClients::Only(ClientEntityOnServer(1))));
	ASSERT_TRUE(ecs::SendToClients(server, Announce{3}, ecs::ToClients::AllExcept(ClientEntityOnServer(1))));
	ASSERT_TRUE(RunUntil([&]
	                     {
		collect(a, gotA);
		collect(b, gotB);
		return gotA.size() == 2 && gotB.size() == 2; }));
	EXPECT_EQ((std::vector<uint32_t>{1, 3}), gotA);
	EXPECT_EQ((std::vector<uint32_t>{1, 2}), gotB);
	EXPECT_FALSE(ecs::SendToClients(server, Chat{"wrong direction"}));
	EXPECT_FALSE(ecs::SendToServer(a, Announce{9}));
}

TEST_F(EcsReplication, OrderedMessageNeverPrecedesTheEntityItNames)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	ASSERT_TRUE(ecs::SendToClients(server, Announce{static_cast<uint32_t>(entity.id() & 0xffffffffu)}));
	bool checked = false;
	ASSERT_TRUE(RunUntil([&]
	                     {
		const auto *messages = client.try_get<ecs::ServerMessages<Announce>>();
		if (messages && !messages->received.empty())
		{
			EXPECT_TRUE(Mirror(client, entity).is_valid());
			checked = true;
		}
		return checked; }));
}

TEST_F(EcsReplication, ProtocolMismatchRejectsTheClient)
{
	ClientNode node;
	node.peer = net.AddPeer(1);
	net.SetReceiveEnabled(node.peer, false);
	node.world = std::make_unique<flecs::world>();
	ASSERT_TRUE(ecs::Replicate<Position>(*node.world, "Position"));
	ASSERT_TRUE(ecs::StartClient(*node.world, *node.peer));
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(node.peer, serverPeer));
	clients.push_back(std::move(node));
	flecs::world &client = *clients.back().world;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::ClientStatus>().state == ecs::ClientStatus::State::Rejected; }));
	ASSERT_TRUE(RunUntil([&]
	                     { return !ClientEntityOnServer(0).is_valid(); }));
	EXPECT_EQ(0, AuthorizedClientCount());
}

TEST_F(EcsReplication, DisconnectCleansBothSides)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	const flecs::entity_t mirror = Mirror(client, entity).id();
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return !ClientEntityOnServer(0).is_valid() && !client.is_alive(mirror); }));
	EXPECT_EQ(ecs::ClientStatus::State::Disconnected, client.get<ecs::ClientStatus>().state);
}

TEST_F(EcsReplication, UnconsumedPacketsAreSurfaced)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	BitStream bits;
	bits.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM + 3));
	bits.Write(uint32_t(42));
	clients[0].peer->Send(&bits, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(serverPeer), false);
	bool seen = false;
	ASSERT_TRUE(RunUntil([&]
	                     {
		if (const auto *packets = server.try_get<ecs::ReceivedPackets>())
			for (const auto &packet : packets->packets)
				if (!packet.data.empty() && packet.data[0] == ID_USER_PACKET_ENUM + 3)
				{
					seen = true;
					EXPECT_EQ(ClientEntityOnServer(0).id(), packet.client);
				}
		return seen; }));
}

TEST_F(EcsReplication, MalformedRecordsAreDroppedWithoutHarm)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	// Truncated and garbage records of every kind, both directions.
	uint32_t seed = 12345;
	for (int i = 0; i < 400; ++i)
	{
		BitStream bits;
		bits.Write(static_cast<MessageID>(ID_ECS_REPLICATION));
		bits.Write(static_cast<uint8_t>(i % 8));
		const int length = i % 23;
		for (int b = 0; b < length; ++b)
		{
			seed = seed * 1103515245u + 12345u;
			bits.Write(static_cast<uint8_t>(seed >> 16));
		}
		clients[0].peer->Send(&bits, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(serverPeer), false);
		serverPeer->Send(&bits, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(clients[0].peer), false);
		if (i % 20 == 0)
			Frame();
	}
	for (int i = 0; i < 50; ++i)
		Frame();
	// The session still works.
	entity.set(Position{8, 8});
	EXPECT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid() && Mirror(client, entity).get<Position>().x == 8.f; }));
}
