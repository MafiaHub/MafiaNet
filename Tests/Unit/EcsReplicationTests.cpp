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

#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "EcsFixture.h"

#include "mafianet/message_identifiers.h"

using namespace MafiaNet;
using MafiaNet::ecstest::ClientNode;
using MafiaNet::ecstest::EcsNet;

namespace replication_test
{
struct Position
{
	float x = 0, y = 0;
};

struct Health
{
	int32_t value = 0;
	std::string label;
};

struct Frozen
{
};

// A component naming another entity: reflected as an entity, mapped on the client.
struct Target
{
	flecs::entity_t entity = 0;
};

struct Chat
{
	std::string text;
};

struct Announce
{
	uint32_t code = 0;
};

void Components(flecs::world &world)
{
	world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
	world.component<Health>().member<int32_t>("value").member<std::string>("label").add<ecs::Replicate>();
	world.component<Frozen>().add<ecs::Replicate>();
	world.component<Target>().member(flecs::Entity, "entity").add<ecs::Replicate>();
}

void Messages(flecs::world &world)
{
	world.component<Chat>().member<std::string>("text").set(ecs::Message{ecs::Direction::ClientToServer});
	world.component<Announce>().member<uint32_t>("code").set(ecs::Message{ecs::Direction::ServerToClient});
}

// The protocol, as both peers import it.
struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		Components(world);
		Messages(world);
	}
};

// The same protocol registered in the other order: names, not order, decide the wire ids.
struct ProtocolReversed
{
	ProtocolReversed(flecs::world &world)
	{
		world.module<ProtocolReversed>();
		world.import <ecs::Replication>();
		Messages(world);
		Components(world);
	}
};
} // namespace replication_test

using namespace replication_test;

namespace ecs_replication_tests_detail
{
class EcsReplication : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void RegisterClient(flecs::world &world) override { world.import <ProtocolReversed>(); }

	void SetUp() override { StartServer(); }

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
};
} // namespace ecs_replication_tests_detail

using namespace ecs_replication_tests_detail;

TEST_F(EcsReplication, ProtocolHashIgnoresRegistrationOrder)
{
	flecs::world a, b;
	a.import <Protocol>();
	b.import <ProtocolReversed>();
	EXPECT_NE(0u, ecs::ProtocolHash(a));
	EXPECT_EQ(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
}

TEST_F(EcsReplication, ProtocolHashFollowsTheReflectedLayout)
{
	flecs::world a, b;
	a.import <ecs::Replication>();
	b.import <ecs::Replication>();
	a.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
	b.component<Position>().member<float>("x").member<float>("z").add<ecs::Replicate>();
	EXPECT_NE(ecs::ProtocolHash(a), ecs::ProtocolHash(b));
}

TEST_F(EcsReplication, TraitsAddedAfterTheStartAreNotPartOfTheProtocol)
{
	struct Late
	{
		int32_t value;
	};

	const uint64_t before = ecs::ProtocolHash(server);
	server.component<Late>().member<int32_t>("value").add<ecs::Replicate>();
	EXPECT_EQ(before, ecs::ProtocolHash(server));
}

TEST_F(EcsReplication, ATypeWithoutReflectionOrCodecIsAProtocolError)
{
	struct Opaque
	{
		int32_t value;
	};

	flecs::world world;
	world.import <ecs::Replication>();
	world.component<Opaque>().add<ecs::Replicate>();
	RakPeer *peer = net.AddPeer(1);
	world.set(ecs::Client{peer});
	ASSERT_TRUE(world.has<ecs::ProtocolError>());
	EXPECT_NE(std::string::npos, world.get<ecs::ProtocolError>().message.find("reflection"));
	world.progress();
	EXPECT_FALSE(world.has<ecs::ClientStatus>() && world.get<ecs::ClientStatus>().state != ecs::ClientStatus::State::Disconnected);

	// Fixed, and set again: replication starts.
	world.component<Opaque>().set(ecs::Codec::Bytes<Opaque>());
	world.set(ecs::Client{peer});
	EXPECT_FALSE(world.has<ecs::ProtocolError>());
	EXPECT_NE(0u, ecs::ProtocolHash(world));
}

TEST_F(EcsReplication, HandshakeCreatesAuthorizedClientEntity)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	EXPECT_EQ(1, AuthorizedClientCount());
	flecs::entity entity = ClientEntity(0);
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
	EXPECT_EQ(entity.get<ecs::NetworkId>().value, mirror.get<ecs::Remote>().networkId);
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
	Frames(10);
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
	EXPECT_GT(ServerStats(0).mutationMessages, 0u);
	EXPECT_GT(ClientStats(client).mutationMessages, 0u);
}

TEST_F(EcsReplication, RawWriteNeedsModified)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{0, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	Frames(10);

	entity.get_mut<Position>().x = 9; // not reported to Flecs
	Frames(20);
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
	{
		entities.push_back(server.entity().add<ecs::Replicated>().set(Position{0, static_cast<float>(i)}));
	}
	flecs::world &client = AddClient();
	net.SetLinkBothWays(serverPeer, clients[0].peer, lossy);
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }, 20000));

	for (int frame = 1; frame <= 200; ++frame)
	{
		for (size_t i = 0; i < entities.size(); ++i)
		{
			if ((frame + static_cast<int>(i)) % 3 == 0 && entities[i].is_alive())
			{
				entities[i].set(Position{static_cast<float>(frame), static_cast<float>(i)});
			}
		}
		if (frame == 120)
		{
			entities[7].add<Frozen>();
		}
		if (frame == 150)
		{
			entities[8].destruct();
		}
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
				{
					return false;
				}
				continue;
			}
			if (!mirror.is_valid() || !mirror.has<Position>() || mirror.get<Position>().x != entities[i].get<Position>().x)
			{
				return false;
			}
			if (mirror.has<Frozen>() != entities[i].has<Frozen>())
			{
				return false;
			}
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
	Frames(30); // let the acknowledgement arrive
	const uint64_t before = ServerStats(0).mutationMessages;
	Frames(30);
	EXPECT_EQ(before, ServerStats(0).mutationMessages);
}

TEST_F(EcsReplication, VisibilityRelationshipsHideAndRevealPerClient)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, entity).is_valid() && Mirror(b, entity).is_valid(); }));

	entity.add<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(a, entity).is_valid(); }));
	EXPECT_TRUE(Mirror(b, entity).is_valid());

	entity.set(Position{7, 7}); // changed while hidden
	entity.remove<ecs::HiddenFrom>(ClientEntity(0));
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(a, entity).is_valid(); }));
	EXPECT_FLOAT_EQ(7.f, Mirror(a, entity).get<Position>().x);
}

TEST_F(EcsReplication, VisibilityPairsGoAwayWithTheClient)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(*clients[0].world, entity); }));
	entity.add<ecs::HiddenFrom>(ClientEntity(0));
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return !ClientEntity(0).is_valid(); }));
	EXPECT_FALSE(entity.has<ecs::HiddenFrom>(flecs::Wildcard));
}

TEST_F(EcsReplication, ChangingThePolicyLiveReevaluatesEveryEntity)
{
	flecs::entity shown = server.entity().add<ecs::Replicated>().set(Position{1, 0});
	flecs::entity other = server.entity().add<ecs::Replicated>().set(Position{2, 0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, shown) && Spawned(client, other); }));
	shown.add<ecs::VisibleTo>(ClientEntity(0));

	// Nothing about the entities changed: only the policy did.
	ecs::ServerConfig whitelist;
	whitelist.visibility = ecs::VisibilityPolicy::Whitelist;
	server.set(ecs::Server{serverPeer, whitelist});
	ASSERT_TRUE(RunUntil([&]
	                     { return !Mirror(client, other).is_valid(); }));
	EXPECT_TRUE(Spawned(client, shown));

	server.set(ecs::Server{serverPeer, ecs::ServerConfig{}});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, other); }));
}

TEST(EcsReplicationPolicy, WhitelistShowsOnlyRevealedEntities)
{
	SimulatedNetwork net;
	RakPeer *serverPeer = net.AddPeer(4, 4);
	RakPeer *clientPeer = net.AddPeer(1);
	net.SetReceiveEnabled(serverPeer, false);
	net.SetReceiveEnabled(clientPeer, false);
	flecs::world server, client;
	server.import <Protocol>();
	client.import <Protocol>();
	ecs::ServerConfig config;
	config.visibility = ecs::VisibilityPolicy::Whitelist;
	server.set(ecs::Server{serverPeer, config});
	client.set(ecs::Client{clientPeer});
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
	shown.add<ecs::VisibleTo>(clientEntity);
	for (int i = 0; i < 100; ++i)
	{
		frame();
	}
	EXPECT_NE(0u, ecs::FindRemote(client, shown));
	EXPECT_EQ(0u, ecs::FindRemote(client, other));
}

TEST_F(EcsReplication, EntityReferencesAreMappedToClientEntities)
{
	flecs::entity target = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::entity pointer = server.entity().add<ecs::Replicated>().set(Target{target.id()});
	flecs::entity none = server.entity().add<ecs::Replicated>().set(Target{0});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, pointer) && Spawned(client, target) && Spawned(client, none); }));
	EXPECT_EQ(Mirror(client, target).id(), Mirror(client, pointer).get<Target>().entity);
	EXPECT_EQ(0u, Mirror(client, none).get<Target>().entity);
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

TEST_F(EcsReplication, ClientMessagesAreEventsOnTheSenderEntity)
{
	std::vector<std::pair<flecs::entity_t, std::string>> received;
	server.observer<const ecs::ConnectedClient>().event<Chat>().each([&](flecs::iter &it, size_t row, const ecs::ConnectedClient &)
	                                                                 { received.emplace_back(it.entity(row).id(), it.param<Chat>()->text); });
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	ASSERT_TRUE(ecs::SendToServer(client, Chat{"hello"}));
	ASSERT_TRUE(RunUntil([&]
	                     { return !received.empty(); }));
	ASSERT_EQ(1u, received.size());
	EXPECT_EQ("hello", received[0].second);
	EXPECT_EQ(ClientEntity(0).id(), received[0].first);
}

TEST_F(EcsReplication, ServerMessagesReachTheChosenClients)
{
	flecs::world &a = AddClient();
	flecs::world &b = AddClient();
	std::vector<uint32_t> gotA, gotB;
	auto listen = [](flecs::world &world, std::vector<uint32_t> &into)
	{
		world.observer<const ecs::Client>().event<Announce>().each([&into](flecs::iter &it, size_t, const ecs::Client &)
		                                                           { into.push_back(it.param<Announce>()->code); });
	};
	listen(a, gotA);
	listen(b, gotB);
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(a) && Authorized(b); }));
	ASSERT_TRUE(ecs::SendToClients(server, Announce{1}));
	ASSERT_TRUE(ecs::SendToClients(server, Announce{2}, ecs::ToClients::Only(ClientEntity(1))));
	ASSERT_TRUE(ecs::SendToClients(server, Announce{3}, ecs::ToClients::AllExcept(ClientEntity(1))));
	ASSERT_TRUE(RunUntil([&]
	                     { return gotA.size() == 2 && gotB.size() == 2; }));
	EXPECT_EQ((std::vector<uint32_t>{1, 3}), gotA);
	EXPECT_EQ((std::vector<uint32_t>{1, 2}), gotB);
	EXPECT_FALSE(ecs::SendToClients(server, Chat{"wrong direction"}));
	EXPECT_FALSE(ecs::SendToServer(a, Announce{9}));
}

TEST_F(EcsReplication, OrderedMessageNeverPrecedesTheEntityItNames)
{
	flecs::world &client = AddClient();
	bool checked = false;
	flecs::entity entity;
	client.observer<const ecs::Client>().event<Announce>().each([&](flecs::iter &, size_t, const ecs::Client &)
	                                                            {
		EXPECT_TRUE(Mirror(client, entity).is_valid());
		checked = true; });
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	ASSERT_TRUE(ecs::SendToClients(server, Announce{static_cast<uint32_t>(entity.id() & 0xffffffffu)}));
	ASSERT_TRUE(RunUntil([&]
	                     { return checked; }));
}

TEST_F(EcsReplication, ProtocolMismatchRejectsTheClient)
{
	ecstest::ClientNode node;
	node.peer = net.AddPeer(1);
	net.SetReceiveEnabled(node.peer, false);
	node.world = std::make_unique<flecs::world>();
	node.world->import <ecs::Replication>();
	node.world->component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
	node.world->set(ecs::Client{node.peer});
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(node.peer, serverPeer));
	clients.push_back(std::move(node));
	flecs::world &client = *clients.back().world;
	ASSERT_TRUE(RunUntil([&]
	                     { return client.get<ecs::ClientStatus>().state == ecs::ClientStatus::State::Rejected; }));
	ASSERT_TRUE(RunUntil([&]
	                     { return !ClientEntity(0).is_valid(); }));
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
	                     { return !ClientEntity(0).is_valid() && !client.is_alive(mirror); }));
	EXPECT_EQ(ecs::ClientStatus::State::Disconnected, client.get<ecs::ClientStatus>().state);
}

TEST_F(EcsReplication, FindClientReturnsZeroForAnUnknownGuid)
{
	EXPECT_EQ(0u, ecs::FindClient(server, PeerGuid{}));
	EXPECT_EQ(0u, ecs::FindClient(server, ToPeerGuid(serverPeer->GetMyGUID())));
	// A peer that never connected.
	RakPeer *stranger = net.AddPeer(1);
	EXPECT_EQ(0u, ecs::FindClient(server, ToPeerGuid(stranger->GetMyGUID())));
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return ClientEntity(0).is_valid(); }));
	EXPECT_EQ(0u, ecs::FindClient(server, PeerGuid{}));
	EXPECT_EQ(0u, ecs::FindClient(server, ToPeerGuid(stranger->GetMyGUID())));
}

TEST_F(EcsReplication, FindClientReturnsZeroInAWorldThatIsNotARunningServer)
{
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	const PeerGuid clientGuid = ToPeerGuid(clients[0].peer->GetMyGUID());
	ASSERT_NE(0u, ecs::FindClient(server, clientGuid));

	// A client world, asked for itself and for its server.
	EXPECT_EQ(0u, ecs::FindClient(client, clientGuid));
	EXPECT_EQ(0u, ecs::FindClient(client, ToPeerGuid(serverPeer->GetMyGUID())));
	// A world without replication, and one with the module but no role: nothing is imported or started.
	flecs::world plain;
	EXPECT_EQ(0u, ecs::FindClient(plain, clientGuid));
	flecs::world idle;
	idle.import <Protocol>();
	EXPECT_EQ(0u, ecs::FindClient(idle, clientGuid));
	EXPECT_FALSE(idle.has<ecs::Server>());

	// A server that stopped (the role's removal takes effect at the next ReceivePhase).
	server.remove<ecs::Server>();
	Frame();
	EXPECT_EQ(0u, ecs::FindClient(server, clientGuid));
}

TEST_F(EcsReplication, FindClientFindsTheEntityOfAConnection)
{
	flecs::world &client = AddClient();
	const PeerGuid guid = ToPeerGuid(clients[0].peer->GetMyGUID());
	EXPECT_EQ(0u, ecs::FindClient(server, guid)) << "not connected yet";
	// From the connection, before the protocol hashes were compared.
	ASSERT_TRUE(RunUntil([&]
	                     { return ClientEntity(0).is_valid(); }));
	EXPECT_EQ(ClientEntity(0).id(), ecs::FindClient(server, guid));
	ASSERT_TRUE(RunUntil([&]
	                     { return Authorized(client); }));
	const flecs::entity found(server, ecs::FindClient(server, guid));
	ASSERT_TRUE(found.is_alive());
	EXPECT_EQ(ClientEntity(0), found);
	EXPECT_EQ(guid, found.get<ecs::ConnectedClient>().guid);
	EXPECT_TRUE(found.has<ecs::AuthorizedClient>());
}

TEST_F(EcsReplication, FindClientMapsEachGuidToItsOwnEntity)
{
	AddClient();
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	const PeerGuid first = ToPeerGuid(clients[0].peer->GetMyGUID());
	const PeerGuid second = ToPeerGuid(clients[1].peer->GetMyGUID());
	ASSERT_NE(first, second);
	const flecs::entity_t firstEntity = ecs::FindClient(server, first);
	const flecs::entity_t secondEntity = ecs::FindClient(server, second);
	ASSERT_NE(0u, firstEntity);
	ASSERT_NE(0u, secondEntity);
	EXPECT_NE(firstEntity, secondEntity);
	EXPECT_EQ(ClientEntity(0).id(), firstEntity);
	EXPECT_EQ(ClientEntity(1).id(), secondEntity);
	EXPECT_EQ(first, flecs::entity(server, firstEntity).get<ecs::ConnectedClient>().guid);
	EXPECT_EQ(second, flecs::entity(server, secondEntity).get<ecs::ConnectedClient>().guid);
}

TEST_F(EcsReplication, FindClientFindsTheEntityInsideItsConnectedClientObservers)
{
	// The guid the connection will have is known before it exists: OnAdd runs before the value is set.
	RakPeer *expected = nullptr;
	int added = 0, set = 0, removed = 0;
	flecs::entity_t foundOnAdd = 0, foundOnSet = 0, foundOnRemove = 0, entityOnAdd = 0, entityOnSet = 0;

	// The observers capture the locals above: they are deleted before those go out of scope on every
	// path, a failed ASSERT included (the fixture's world, deleted later, still holds the client).
	struct Observers
	{
		flecs::entity onAdd, onSet, onRemove;

		~Observers()
		{
			onAdd.destruct();
			onSet.destruct();
			onRemove.destruct();
		}
	} observers;

	observers.onAdd = server.observer<ecs::ConnectedClient>().event(flecs::OnAdd).each([&](flecs::entity entity, ecs::ConnectedClient &)
	                                                                                   {
		++added;
		entityOnAdd = entity.id();
		foundOnAdd = ecs::FindClient(server, ToPeerGuid(expected->GetMyGUID())); });
	observers.onSet = server.observer<const ecs::ConnectedClient>().event(flecs::OnSet).each([&](flecs::entity entity, const ecs::ConnectedClient &connected)
	                                                                                         {
		++set;
		entityOnSet = entity.id();
		foundOnSet = ecs::FindClient(server, connected.guid); });
	observers.onRemove = server.observer<const ecs::ConnectedClient>().event(flecs::OnRemove).each([&](flecs::entity, const ecs::ConnectedClient &connected)
	                                                                                               {
		++removed;
		foundOnRemove = ecs::FindClient(server, connected.guid); });

	ClientNode node;
	node.peer = expected = net.AddPeer(1);
	net.SetReceiveEnabled(node.peer, false);
	node.world = std::make_unique<flecs::world>();
	RegisterClient(*node.world);
	node.world->set(ecs::Client{node.peer});
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(node.peer, serverPeer));
	clients.push_back(std::move(node));

	ASSERT_TRUE(RunUntil([&]
	                     { return set > 0; }));
	EXPECT_EQ(1, added);
	EXPECT_EQ(1, set);
	ASSERT_NE(0u, entityOnSet);
	EXPECT_EQ(entityOnAdd, entityOnSet);
	EXPECT_EQ(entityOnAdd, foundOnAdd) << "findable from OnAdd";
	EXPECT_EQ(entityOnSet, foundOnSet) << "findable from OnSet";

	// Once the connection ended the entity is being deleted: it is no longer returned.
	foundOnRemove = entityOnSet;
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return removed > 0; }));
	EXPECT_EQ(0u, foundOnRemove);
}

TEST_F(EcsReplication, FindClientForgetsAConnectionThatEnded)
{
	AddClient();
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	const PeerGuid gone = ToPeerGuid(clients[0].peer->GetMyGUID());
	const PeerGuid kept = ToPeerGuid(clients[1].peer->GetMyGUID());
	const flecs::entity_t goneEntity = ecs::FindClient(server, gone);
	const flecs::entity_t keptEntity = ecs::FindClient(server, kept);
	ASSERT_NE(0u, goneEntity);
	clients[0].peer->CloseConnection(net.AddressOf(serverPeer), true);
	ASSERT_TRUE(RunUntil([&]
	                     { return !server.is_alive(goneEntity); }));
	EXPECT_EQ(0u, ecs::FindClient(server, gone));
	EXPECT_EQ(keptEntity, ecs::FindClient(server, kept)) << "the other connection is untouched";
}

TEST_F(EcsReplication, FindClientDoesNotReturnAClientEntityTheGameDeleted)
{
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	const PeerGuid guid = ToPeerGuid(clients[0].peer->GetMyGUID());
	const flecs::entity entity(server, ecs::FindClient(server, guid));
	ASSERT_TRUE(entity.is_alive());
	entity.destruct();
	EXPECT_EQ(0u, ecs::FindClient(server, guid));
	Frames(5);
	EXPECT_EQ(0u, ecs::FindClient(server, guid));
}

TEST_F(EcsReplication, RemovingTheRoleStopsReplication)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	const flecs::entity_t mirror = Mirror(client, entity).id();
	client.remove<ecs::Client>();
	Frame();
	EXPECT_FALSE(client.is_alive(mirror));
	EXPECT_EQ(0u, ecs::FindRemote(client, entity));

	server.remove<ecs::Server>();
	Frame();
	EXPECT_FALSE(ClientEntity(0).is_valid());
	EXPECT_EQ(nullptr, ecs::GetInterestGrid(server));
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
		if (const auto *packets = server.try_get<ecs::ReceivedPackets>()){
			for (const auto &packet : packets->packets){
				if (!packet.data.empty() && packet.data[0] == ID_USER_PACKET_ENUM + 3)
				{
					seen = true;
					EXPECT_EQ(ClientEntity(0).id(), packet.client);
				}
}}
		return seen; }));
}

TEST_F(EcsReplication, MalformedRecordsAreDroppedWithoutHarm)
{
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Position{1, 1}).set(Health{1, "x"});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid(); }));
	// Truncated and garbage records of every kind, both directions.
	uint32_t seed = 12345;
	for (int i = 0; i < 400; ++i)
	{
		BitStream bits;
		bits.Write(static_cast<MessageID>(ID_ECS_REPLICATION));
		bits.Write(static_cast<uint8_t>(i % 12));
		const int length = i % 23;
		for (int b = 0; b < length; ++b)
		{
			seed = seed * 1'103'515'245u + 12345u;
			bits.Write(static_cast<uint8_t>(seed >> 16));
		}
		clients[0].peer->Send(&bits, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(serverPeer), false);
		serverPeer->Send(&bits, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(clients[0].peer), false);
		if (i % 20 == 0)
		{
			Frame();
		}
	}
	Frames(50);
	// The session still works.
	entity.set(Position{8, 8});
	EXPECT_TRUE(RunUntil([&]
	                     { return Mirror(client, entity).is_valid() && Mirror(client, entity).get<Position>().x == 8.f; }));
}

// A protocol type in an anonymous namespace: what the check below must refuse. The namespace is
// the point of the test, so it is the one justified exception (see AGENTS.md).
namespace // anonymous namespace required: the test needs a type declared in one
{
struct Hidden
{
	int32_t value = 0;
};
} // namespace

TEST_F(EcsReplication, AProtocolTypeInAnAnonymousNamespaceIsAProtocolError)
{
	flecs::world world;
	world.import <ecs::Replication>();
	world.component<Hidden>().member<int32_t>("value").add<ecs::Replicate>();
	world.set(ecs::Client{net.AddPeer(1)});
	ASSERT_TRUE(world.has<ecs::ProtocolError>());
	EXPECT_NE(std::string::npos, world.get<ecs::ProtocolError>().message.find("anonymous namespace"));
}
