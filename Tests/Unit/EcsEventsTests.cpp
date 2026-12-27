/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: the events that say what replication decided (ecs_events.h), and that nothing
 *  is recorded for the ones nobody observes.
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

#include "mafianet/message_identifiers.h"

#include <algorithm>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace events_test
{
struct Health
{
	int32_t value = 0;
};

struct Steer
{
	int32_t value = 0;
};

struct Track
{
	float x = 0;
};

struct Ammo
{
	int32_t rounds = 0;
};

struct Chat
{
	uint32_t number = 0;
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
		world.component<Health>().member<int32_t>("value").add<ecs::Replicate>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
		world.component<Track>().member<float>("x").add<ecs::Replicate>().add<ecs::Predict>();
		world.component<Ammo>().member<int32_t>("rounds").add<ecs::Replicate>().add<ecs::Predict>();
		world.component<Chat>().member<uint32_t>("number").set(ecs::Message{ecs::Direction::ClientToServer});
		world.component<Move>().member<int32_t>("dx").add<ecs::Input>();
	}
};
} // namespace events_test

using namespace events_test;

namespace ecs_events_tests_detail
{
template <class T>
struct Seen
{
	flecs::entity_t on = 0;
	T event;
};

// Every T emitted in \a world, with the entity it was emitted on.
template <class T, class On>
flecs::entity Collect(flecs::world &world, std::vector<Seen<T>> &out)
{
	return world.observer<const On>().template event<T>().each([&out](flecs::iter &it, size_t row, const On &)
	                                                           { out.push_back({it.entity(row).id(), *it.param<T>()}); });
}

class EcsEvents : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void SetUpServer(flecs::world &world) override
	{
		world.component<Steer>().set(ecs::Validate::With<Steer>([](flecs::entity entity, const Steer &proposed, flecs::entity)
		                                                        {
			if (proposed.value == 77){
				entity.remove<ecs::OwnedBy>(flecs::Wildcard);
			}
			return proposed.value < 100; }));
	}

	flecs::world &Connect(ecs::ServerConfig config = {}, ecs::ClientConfig clientConfig = {}, const std::function<void(flecs::world &)> &setUp = {})
	{
		StartServer(config);
		flecs::world &client = AddClient(clientConfig, setUp);
		EXPECT_TRUE(RunUntil([&]
		                     { return AllAuthorized() && client.get<ecs::Timeline>().synced; }));
		return client;
	}

	flecs::entity Thing() { return server.entity().add<ecs::Replicated>().set(Health{1}).set(Steer{0}); }

	void SendRecord(RakPeer *from, RakPeer *to, const BitStream &record)
	{
		ASSERT_NE(0u, from->Send(&record, Priority::High, Reliability::ReliableOrdered, 0, to->GetMyGUID(), false));
	}

	// An owner update for one component of the entity \a id names, as client \a index.
	template <class T>
	void SendOwnerWrite(size_t index, uint64_t id, uint32_t epoch, T value)
	{
		auto state = ecs::detail::FindState(server);
		const uint32_t rule = state->ruleByComponent.at(server.id<T>());
		BitStream out, payload;
		ecs::detail::BeginRecord(out, ecs::detail::Kind::OwnerUpdate);
		out.Write(++sequence);
		out.Write(false);
		ecs::detail::WriteVarUInt(out, 1);
		ecs::detail::WriteNetworkId(out, id);
		out.Write(epoch);
		ecs::detail::WriteVarUInt(out, 1);
		ecs::detail::WriteValue(state->rules[rule].value, &value, payload, ecs::WriteContext{server.c_ptr(), 0});
		ecs::detail::WriteVarUInt(out, rule);
		ecs::detail::WriteFramed(out, payload);
		SendRecord(clients[index].peer, serverPeer, out);
	}

	uint32_t sequence = 1000;
};

using ServerView = std::vector<std::pair<char, flecs::entity_t>>;
} // namespace ecs_events_tests_detail

using namespace ecs_events_tests_detail;

// -------------------------------------------------------------------------------------------
// The view of a client
// -------------------------------------------------------------------------------------------

TEST_F(EcsEvents, SpawnsAndDespawnsAreTheClientsViewChanging)
{
	std::vector<Seen<ecs::EnteredView>> entered;
	std::vector<Seen<ecs::LeftView>> left;
	Collect<ecs::EnteredView, ecs::ConnectedClient>(server, entered);
	Collect<ecs::LeftView, ecs::ConnectedClient>(server, left);
	Connect();
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	Frames(10);
	const flecs::entity thing = Thing();
	const flecs::entity hidden = Thing().add<ecs::HiddenFrom>(ClientEntity(1));
	Frames(10);
	ASSERT_EQ(3u, entered.size());
	EXPECT_EQ(2, std::count_if(entered.begin(), entered.end(), [&](const auto &seen)
	                           { return seen.event.entity == thing.id(); }));
	EXPECT_EQ(2, std::count_if(entered.begin(), entered.end(), [&](const auto &seen)
	                           { return seen.on == ClientEntity(0).id(); }));
	EXPECT_TRUE(left.empty());

	const flecs::entity_t deleted = hidden.id();
	flecs::entity(server, deleted).destruct();
	Frames(10);
	ASSERT_EQ(1u, left.size());
	EXPECT_EQ(deleted, left[0].event.entity);
	EXPECT_EQ(ClientEntity(0).id(), left[0].on);
	EXPECT_EQ(3u, entered.size());
}

TEST_F(EcsEvents, ARetainedEntityLeavesWhenPausedAndEntersWhenResumed)
{
	ServerView view;
	server.observer<const ecs::ConnectedClient>().event<ecs::EnteredView>().each([&](flecs::iter &it, size_t, const ecs::ConnectedClient &)
	                                                                             { view.emplace_back('+', it.param<ecs::EnteredView>()->entity); });
	server.observer<const ecs::ConnectedClient>().event<ecs::LeftView>().each([&](flecs::iter &it, size_t, const ecs::ConnectedClient &)
	                                                                          { view.emplace_back('-', it.param<ecs::LeftView>()->entity); });
	ecs::ServerConfig config;
	config.visibility = ecs::VisibilityPolicy::Whitelist;
	Connect(config);
	flecs::entity thing = Thing().add<ecs::RetainOnClients>().add<ecs::VisibleTo>(ClientEntity(0));
	const flecs::entity_t id = thing.id();
	Frames(10);
	EXPECT_EQ((ServerView{{'+', id}}), view);
	thing.remove<ecs::VisibleTo>(ClientEntity(0));
	Frames(10);
	thing.add<ecs::VisibleTo>(server.entity()); // its visibility is looked at again: still not for the client
	Frames(10);
	EXPECT_EQ((ServerView{{'+', id}, {'-', id}}), view);
	thing.add<ecs::VisibleTo>(ClientEntity(0));
	Frames(10);
	EXPECT_EQ((ServerView{{'+', id}, {'-', id}, {'+', id}}), view);
	// Paused, then deleted: it left once.
	thing.remove<ecs::VisibleTo>(ClientEntity(0));
	Frames(10);
	thing.destruct();
	Frames(10);
	EXPECT_EQ((ServerView{{'+', id}, {'-', id}, {'+', id}, {'-', id}}), view);
}

// An observer may spawn, delete and even stop the server: the events are emitted once the pass is done.
TEST_F(EcsEvents, AnObserverMayChangeTheWorldAndStopTheServer)
{
	int entered = 0;
	server.observer<const ecs::ConnectedClient>().event<ecs::EnteredView>().each([&](flecs::iter &it, size_t, const ecs::ConnectedClient &)
	                                                                             {
		flecs::world world = it.world();
		if (++entered == 1){
			for (int i = 0; i < 64; ++i){
				world.entity().add<ecs::Replicated>().set(Health{i});
			}
			world.entity(it.param<ecs::EnteredView>()->entity).destruct();
		}
		else if (entered == 40){
			world.remove<ecs::Server>();
		} });
	Connect();
	Thing();
	Frames(20);
	EXPECT_EQ(40, entered);
	EXPECT_FALSE(server.has<ecs::Server>());
}

TEST_F(EcsEvents, TheClientsPassesOnAnExecutorReportTheSameView)
{
	struct Threads : ParallelExecutor
	{
		void ParallelFor(unsigned int count, void (*job)(void *context, unsigned int index), void *context) override
		{
			std::vector<std::thread> threads;
			for (unsigned int i = 0; i < count; ++i)
			{
				threads.emplace_back(job, context, i);
			}
			for (std::thread &thread : threads)
			{
				thread.join();
			}
		}
	} executor;

	std::vector<Seen<ecs::EnteredView>> entered;
	Collect<ecs::EnteredView, ecs::ConnectedClient>(server, entered);
	ecs::ServerConfig config;
	config.executor = &executor;
	Connect(config);
	AddClient();
	AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	for (int i = 0; i < 50; ++i)
	{
		Thing();
	}
	Frames(20);
	EXPECT_EQ(150u, entered.size());
	server.remove<ecs::Server>(); // the executor goes before the world
}

// -------------------------------------------------------------------------------------------
// Owner writes
// -------------------------------------------------------------------------------------------

TEST_F(EcsEvents, ARefusedOwnerWriteSaysWhy)
{
	std::vector<Seen<ecs::OwnerWriteRefused>> refused;
	Collect<ecs::OwnerWriteRefused, ecs::ConnectedClient>(server, refused);
	Connect();
	flecs::entity mine = Thing().add<ecs::OwnedBy>(ClientEntity(0));
	flecs::entity other = Thing();
	Frames(10);
	const auto &records = ecs::detail::FindState(server)->server->entities;
	const uint64_t mineId = ecs::GetNetworkId(server, mine).value;
	const uint32_t epoch = records.at(mine.id()).epoch;
	const auto expect = [&](ecs::WriteRefusal reason, flecs::entity_t entity, flecs::entity_t component)
	{
		Frames(5);
		ASSERT_EQ(1u, refused.size()) << static_cast<int>(reason);
		EXPECT_EQ(reason, refused[0].event.reason);
		EXPECT_EQ(entity, refused[0].event.entity);
		EXPECT_EQ(component, refused[0].event.component);
		EXPECT_EQ(ClientEntity(0).id(), refused[0].on);
		refused.clear();
	};
	SendOwnerWrite(0, mineId, epoch, Steer{5});
	Frames(5);
	EXPECT_TRUE(refused.empty());
	EXPECT_EQ(5, mine.get<Steer>().value);

	SendOwnerWrite(0, ecs::NetworkId::Of(60000, 1).value, epoch, Steer{5});
	expect(ecs::WriteRefusal::UnknownEntity, 0, server.id<Steer>());
	SendOwnerWrite(0, ecs::GetNetworkId(server, other).value, records.at(other.id()).epoch, Steer{5});
	expect(ecs::WriteRefusal::NotOwner, other.id(), server.id<Steer>());
	SendOwnerWrite(0, mineId, epoch - 1, Steer{5});
	expect(ecs::WriteRefusal::StaleAuthority, mine.id(), server.id<Steer>());
	SendOwnerWrite(0, mineId, epoch, Health{5});
	expect(ecs::WriteRefusal::NotOwnerWritten, mine.id(), server.id<Health>());
	SendOwnerWrite(0, mineId, epoch, Steer{500});
	expect(ecs::WriteRefusal::Validation, mine.id(), server.id<Steer>());
	SendOwnerWrite(0, mineId, epoch, Steer{77}); // the validator gives the entity back
	expect(ecs::WriteRefusal::OwnershipLost, mine.id(), server.id<Steer>());
}

TEST_F(EcsEvents, OneClientCausesABoundedNumberOfReportsAFrame)
{
	std::vector<Seen<ecs::OwnerWriteRefused>> refused;
	Collect<ecs::OwnerWriteRefused, ecs::ConnectedClient>(server, refused);
	Connect();
	flecs::entity other = Thing();
	Frames(10);
	const uint64_t id = ecs::GetNetworkId(server, other).value;
	const uint64_t before = ServerStats(0).ownerWritesRefused;
	for (int i = 0; i < 200; ++i)
	{
		SendOwnerWrite(0, id, 0, Steer{1});
	}
	net.Step(50);
	server.progress();
	EXPECT_EQ(ecs::MaxReportsPerFrame, refused.size());
	EXPECT_EQ(200u, ServerStats(0).ownerWritesRefused - before) << "all counted";
	SendOwnerWrite(0, id, 0, Steer{1});
	Frames(5);
	EXPECT_EQ(ecs::MaxReportsPerFrame + 1, refused.size()) << "the next frame reports again";
}

// -------------------------------------------------------------------------------------------
// Malformed records
// -------------------------------------------------------------------------------------------

TEST_F(EcsEvents, TheServerNamesTheRecordItRejected)
{
	std::vector<Seen<ecs::RecordRejected>> rejected;
	Collect<ecs::RecordRejected, ecs::ConnectedClient>(server, rejected);
	Connect();
	Frames(10);
	ASSERT_TRUE(rejected.empty());
	const auto expect = [&](const BitStream &record, ecs::RecordKind kind, flecs::entity_t type)
	{
		const uint64_t before = ServerStats(0).rejected;
		SendRecord(clients[0].peer, serverPeer, record);
		Frames(5);
		EXPECT_EQ(before + 1, ServerStats(0).rejected) << static_cast<int>(kind);
		ASSERT_EQ(1u, rejected.size()) << static_cast<int>(kind);
		EXPECT_EQ(kind, rejected[0].event.record);
		EXPECT_EQ(type, rejected[0].event.type);
		EXPECT_FALSE(rejected[0].event.beforeAuthorization);
		EXPECT_EQ(ClientEntity(0).id(), rejected[0].on);
		rejected.clear();
	};
	using ecs::detail::Kind;
	BitStream update;
	ecs::detail::BeginRecord(update, Kind::Update); // the server never takes one
	expect(update, ecs::RecordKind::Unknown, 0);
	BitStream ack;
	ecs::detail::BeginRecord(ack, Kind::Ack);
	ecs::detail::WriteVarUInt(ack, 9);
	expect(ack, ecs::RecordKind::Acknowledgement, 0);
	BitStream message;
	ecs::detail::BeginRecord(message, Kind::Message);
	ecs::detail::WriteVarUInt(message, 0); // and no Chat after it
	expect(message, ecs::RecordKind::Message, server.id<Chat>());
	BitStream noType;
	ecs::detail::BeginRecord(noType, Kind::Message);
	ecs::detail::WriteVarUInt(noType, 50);
	expect(noType, ecs::RecordKind::Message, 0);
	BitStream owner;
	ecs::detail::BeginRecord(owner, Kind::OwnerUpdate);
	expect(owner, ecs::RecordKind::OwnerUpdate, 0);
	BitStream input;
	ecs::detail::BeginRecord(input, Kind::Input);
	ecs::detail::WriteVarUInt(input, 0);
	expect(input, ecs::RecordKind::Input, 0);
}

TEST_F(EcsEvents, AValueThatDoesNotDecodeNamesItsType)
{
	std::vector<Seen<ecs::RecordRejected>> rejected;
	Collect<ecs::RecordRejected, ecs::ConnectedClient>(server, rejected);
	Connect();
	flecs::entity mine = Thing().add<ecs::OwnedBy>(ClientEntity(0));
	Frames(10);
	auto state = ecs::detail::FindState(server);
	const uint64_t id = ecs::GetNetworkId(server, mine).value;
	BitStream owner, bad;
	bad.Write(false); // one bit is no Steer, and no Move
	ecs::detail::BeginRecord(owner, ecs::detail::Kind::OwnerUpdate);
	owner.Write(uint32_t{5000});
	owner.Write(false);
	ecs::detail::WriteVarUInt(owner, 1);
	ecs::detail::WriteNetworkId(owner, id);
	owner.Write(state->server->entities.at(mine.id()).epoch);
	ecs::detail::WriteVarUInt(owner, 1);
	ecs::detail::WriteVarUInt(owner, state->ruleByComponent.at(server.id<Steer>()));
	ecs::detail::WriteFramed(owner, bad);
	SendRecord(clients[0].peer, serverPeer, owner);
	Frames(5);
	ASSERT_EQ(1u, rejected.size());
	EXPECT_EQ(ecs::RecordKind::OwnerUpdate, rejected[0].event.record);
	EXPECT_EQ(server.id<Steer>(), rejected[0].event.type);

	rejected.clear();
	BitStream input;
	bad.ResetReadPointer();
	ecs::detail::BeginRecord(input, ecs::detail::Kind::Input);
	ecs::detail::WriteVarUInt(input, 0);
	ecs::detail::WriteNetworkId(input, id);
	input.Write(state->server->tick + 5);
	ecs::detail::WriteVarUInt(input, 1);
	input.Write(false);
	ecs::detail::WriteFramed(input, bad);
	input.Write(false);
	ecs::detail::WriteVarBits(input, 0);
	SendRecord(clients[0].peer, serverPeer, input);
	Frames(5);
	ASSERT_EQ(1u, rejected.size());
	EXPECT_EQ(ecs::RecordKind::Input, rejected[0].event.record);
	EXPECT_EQ(server.id<Move>(), rejected[0].event.type);
}

TEST_F(EcsEvents, ARecordBeforeTheHandshakeIsReportedAsSuch)
{
	std::vector<Seen<ecs::RecordRejected>> rejected;
	Collect<ecs::RecordRejected, ecs::ConnectedClient>(server, rejected);
	StartServer();
	auto *peer = net.AddPeer(1);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(peer, serverPeer));
	ASSERT_TRUE(RunUntil([&]
	                     { return server.count<ecs::ConnectedClient>() == 1 && peer->GetConnectionState(serverPeer->GetMyGUID()) == IS_CONNECTED; }));
	BitStream ack;
	ecs::detail::BeginRecord(ack, ecs::detail::Kind::Ack);
	SendRecord(peer, serverPeer, ack);
	Frames(5);
	ASSERT_EQ(1u, rejected.size());
	EXPECT_TRUE(rejected[0].event.beforeAuthorization);
	EXPECT_EQ(ecs::RecordKind::Acknowledgement, rejected[0].event.record);
}

TEST_F(EcsEvents, TheClientNamesTheRecordItRejected)
{
	std::vector<Seen<ecs::RecordRejected>> rejected;
	flecs::world &client = Connect();
	Collect<ecs::RecordRejected, ecs::Client>(client, rejected);
	using ecs::detail::Kind;
	const std::vector<std::pair<Kind, ecs::RecordKind>> records = {{Kind::Update, ecs::RecordKind::Update},
	                                                               {Kind::Mutation, ecs::RecordKind::Mutation},
	                                                               {Kind::Message, ecs::RecordKind::Message},
	                                                               {Kind::OwnerAck, ecs::RecordKind::Acknowledgement},
	                                                               {Kind::Tokens, ecs::RecordKind::Tokens},
	                                                               {Kind::Hello, ecs::RecordKind::Unknown}};
	for (const auto &[kind, reported] : records)
	{
		BitStream record;
		ecs::detail::BeginRecord(record, kind);
		SendRecord(serverPeer, clients[0].peer, record);
		Frames(5);
		ASSERT_EQ(1u, rejected.size()) << static_cast<int>(kind);
		EXPECT_EQ(reported, rejected[0].event.record);
		EXPECT_EQ(client.id<ecs::Client>(), rejected[0].on);
		rejected.clear();
	}
	BitStream compressed;
	ecs::detail::BeginRecord(compressed, static_cast<Kind>(static_cast<uint8_t>(Kind::Update) | ecs::detail::CompressedKind));
	SendRecord(serverPeer, clients[0].peer, compressed);
	Frames(5);
	ASSERT_EQ(1u, rejected.size());
	EXPECT_EQ(ecs::RecordKind::Compressed, rejected[0].event.record);
	EXPECT_EQ(records.size() + 1, ClientStats(client).rejected);
}

// -------------------------------------------------------------------------------------------
// Handshake and floods
// -------------------------------------------------------------------------------------------

TEST_F(EcsEvents, AProtocolMismatchIsReportedOnBothSidesWithBothHashes)
{
	std::vector<Seen<ecs::ProtocolMismatch>> onServer, onClient;
	bool named = false;
	server.observer<const ecs::ConnectedClient>().event<ecs::ProtocolMismatch>().each([&](flecs::iter &it, size_t row, const ecs::ConnectedClient &connected)
	                                                                                  {
		onServer.push_back({it.entity(row).id(), *it.param<ecs::ProtocolMismatch>()});
		named = connected.guid == ToPeerGuid(clients[0].peer->GetMyGUID()); });
	StartServer();
	ClientNode node;
	node.peer = net.AddPeer(1);
	net.SetReceiveEnabled(node.peer, false);
	node.world = std::make_unique<flecs::world>();
	node.world->import <ecs::Replication>();
	node.world->component<Health>().member<int32_t>("value").add<ecs::Replicate>();
	node.world->set(ecs::Client{node.peer});
	Collect<ecs::ProtocolMismatch, ecs::Client>(*node.world, onClient);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(node.peer, serverPeer));
	clients.push_back(std::move(node));
	flecs::world &client = *clients[0].world;
	Frames(100);
	ASSERT_EQ(1u, onServer.size());
	EXPECT_TRUE(named);
	EXPECT_EQ(ecs::ProtocolHash(server), onServer[0].event.serverHash);
	EXPECT_EQ(ecs::ProtocolHash(client), onServer[0].event.clientHash);
	ASSERT_EQ(1u, onClient.size());
	EXPECT_EQ(ecs::ProtocolHash(server), onClient[0].event.serverHash);
	EXPECT_EQ(ecs::ProtocolHash(client), onClient[0].event.clientHash);
	EXPECT_FALSE(ClientEntity(0).is_valid()) << "still dropped";
}

// The observer may change the world, so it runs once every packet of the frame is handled, and its client is there.
TEST_F(EcsEvents, AMismatchIsReportedOnceTheFramesPacketsAreHandled)
{
	std::vector<std::string> order;
	flecs::entity_t mismatched = 0;
	server.observer<const ecs::ConnectedClient>().event<ecs::ProtocolMismatch>().each([&](flecs::iter &it, size_t row, const ecs::ConnectedClient &)
	                                                                                  {
		mismatched = it.entity(row).id();
		order.push_back("mismatch"); });
	server.observer<const ecs::ConnectedClient>().event<Chat>().each([&](flecs::iter &, size_t, const ecs::ConnectedClient &)
	                                                                 { order.push_back("chat"); });
	flecs::world &client = Connect();
	auto *peer = net.AddPeer(1);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(peer, serverPeer));
	ASSERT_TRUE(RunUntil([&]
	                     { return server.count<ecs::ConnectedClient>() == 2 && peer->GetConnectionState(serverPeer->GetMyGUID()) == IS_CONNECTED; }));
	BitStream hello;
	ecs::detail::BeginRecord(hello, ecs::detail::Kind::Hello);
	hello.Write(ecs::ProtocolHash(server) + 1);
	SendRecord(peer, serverPeer, hello);
	SendRecord(peer, serverPeer, hello); // the second one is of a client already refused
	net.Step(50);
	ASSERT_TRUE(ecs::SendToServer(client, Chat{1}));
	client.progress();
	net.Step(50);
	ASSERT_TRUE(order.empty());
	server.progress(); // all of them in one frame
	EXPECT_EQ((std::vector<std::string>{"chat", "mismatch"}), order);
	EXPECT_NE(0u, mismatched);
	EXPECT_FALSE(server.is_alive(mismatched)) << "dropped in the same frame";
	EXPECT_EQ(1, server.count<ecs::ConnectedClient>());
}

// The packets of one frame, handed over directly: what follows the mismatch depends on the network's timing.
class EcsMismatchFrame : public EcsEvents
{
protected:
	int seen = 0;
	RakPeer *peer = nullptr;

	void ConnectMismatched()
	{
		server.observer<const ecs::ConnectedClient>().event<ecs::ProtocolMismatch>().each([this](flecs::iter &, size_t, const ecs::ConnectedClient &)
		                                                                                  { ++seen; });
		StartServer();
		peer = net.AddPeer(1);
		ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(peer, serverPeer));
		ASSERT_TRUE(RunUntil([&]
		                     { return server.count<ecs::ConnectedClient>() == 1 && peer->GetConnectionState(serverPeer->GetMyGUID()) == IS_CONNECTED; }));
		BitStream hello;
		ecs::detail::BeginRecord(hello, ecs::detail::Kind::Hello);
		hello.Write(ecs::ProtocolHash(server) + 1);
		Handle(hello);
	}

	void Handle(BitStream &data)
	{
		Packet packet{};
		packet.data = data.GetData();
		packet.length = data.GetNumberOfBytesUsed();
		packet.bitSize = data.GetNumberOfBitsUsed();
		packet.guid = peer->GetMyGUID();
		packet.systemAddress = net.AddressOf(peer);
		ecs::detail::HandlePacket(server, packet);
	}

	void Handle(MessageID id)
	{
		BitStream data;
		data.Write(id);
		Handle(data);
	}
};

TEST_F(EcsMismatchFrame, AClosureInTheSameFrameDoesNotLoseTheReport)
{
	ConnectMismatched();
	Handle(MessageID(ID_CONNECTION_LOST));
	EXPECT_EQ(0, seen);
	server.progress();
	EXPECT_EQ(1, seen);
	EXPECT_EQ(0, server.count<ecs::ConnectedClient>());
}

TEST_F(EcsMismatchFrame, ANewConnectionOfTheGuidInTheSameFrameIsKept)
{
	ConnectMismatched();
	Handle(MessageID(ID_NEW_INCOMING_CONNECTION));
	server.progress();
	EXPECT_EQ(1, server.count<ecs::ConnectedClient>());
}

// The observer may stop the server: there is nobody left to drop.
TEST_F(EcsEvents, AMismatchObserverMayStopTheServer)
{
	int seen = 0;
	server.observer<const ecs::ConnectedClient>().event<ecs::ProtocolMismatch>().each([&](flecs::iter &it, size_t, const ecs::ConnectedClient &)
	                                                                                  {
		++seen;
		it.world().set(ecs::Server{nullptr, {}}); });
	StartServer();
	auto *peer = net.AddPeer(1);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(peer, serverPeer));
	ASSERT_TRUE(RunUntil([&]
	                     { return server.count<ecs::ConnectedClient>() == 1 && peer->GetConnectionState(serverPeer->GetMyGUID()) == IS_CONNECTED; }));
	BitStream hello;
	ecs::detail::BeginRecord(hello, ecs::detail::Kind::Hello);
	hello.Write(ecs::ProtocolHash(server) + 1);
	SendRecord(peer, serverPeer, hello);
	Frames(5);
	EXPECT_EQ(1, seen);
}

TEST_F(EcsEvents, AMessageFloodThatIsDroppedIsReportedOncePerWindow)
{
	std::vector<Seen<ecs::MessageFlood>> floods;
	Collect<ecs::MessageFlood, ecs::ConnectedClient>(server, floods);
	ecs::ServerConfig config;
	config.messageRateLimit.flood_per_second = 10;
	flecs::world &client = Connect(config);
	const auto flood = [&]
	{
		for (uint32_t i = 0; i < 40; ++i)
		{
			ASSERT_TRUE(ecs::SendToServer(client, Chat{i}));
		}
		Frames(10);
	};
	flood();
	ASSERT_EQ(1u, floods.size());
	EXPECT_EQ(ClientEntity(0).id(), floods[0].on);
	Frames(110);
	flood();
	EXPECT_EQ(2u, floods.size());
}

// -------------------------------------------------------------------------------------------
// Predictions
// -------------------------------------------------------------------------------------------

namespace ecs_events_tests_detail
{
void Advance(flecs::world &world)
{
	world.system<Track>("Advance").kind<ecs::SimulatePhase>().each([](flecs::entity entity, Track &track)
	                                                               {
		track.x += 1;
		entity.modified<Track>(); });
}

class EcsMispredictions : public EcsEvents
{
protected:
	std::vector<Seen<ecs::Mispredicted>> seen;
	flecs::entity thing;
	flecs::world *client = nullptr;

	// A client that predicts \a thing right for a while.
	void Predict(bool simulate)
	{
		if (simulate)
		{
			Advance(server);
		}
		client = &Connect({}, {}, [&](flecs::world &world)
		                  {
			if (simulate){
				Advance(world);
			} });
		thing = server.entity().add<ecs::Replicated>().set(Track{}).set(Ammo{10});
		ASSERT_TRUE(RunUntil([&]
		                     { return Spawned(*client, thing); }));
		Mirror(*client, thing).add<ecs::Predicted>();
		Frames(100);
		Collect<ecs::Mispredicted, ecs::Client>(*client, seen);
		const uint32_t before = client->get<ecs::Timeline>().rollbacks;
		Frames(100);
		ASSERT_EQ(before, client->get<ecs::Timeline>().rollbacks) << "a right prediction";
		ASSERT_TRUE(seen.empty());
	}
};
} // namespace ecs_events_tests_detail

TEST_F(EcsMispredictions, ARollbackNamesWhatWasMispredicted)
{
	ASSERT_NO_FATAL_FAILURE(Predict(true));
	const uint32_t before = client->get<ecs::Timeline>().rollbacks;
	thing.set(Ammo{3});
	const uint32_t tick = server.get<ecs::ReplicationTick>().value;
	Frames(60);
	EXPECT_EQ(before + 1, client->get<ecs::Timeline>().rollbacks);
	ASSERT_EQ(1u, seen.size());
	EXPECT_EQ(client->id<ecs::Client>(), seen[0].on);
	EXPECT_EQ(Mirror(*client, thing).id(), seen[0].event.entity);
	EXPECT_EQ(client->id<Ammo>(), seen[0].event.component);
	EXPECT_TRUE(seen[0].event.replayed);
	EXPECT_NEAR(static_cast<double>(tick), seen[0].event.tick, 2.0);
}

TEST_F(EcsMispredictions, EveryComponentThatDifferedIsNamed)
{
	ASSERT_NO_FATAL_FAILURE(Predict(true));
	thing.set(Ammo{3}).set(Track{5000});
	Frames(60);
	ASSERT_EQ(2u, seen.size());
	EXPECT_NE(seen[0].event.component, seen[1].event.component);
	EXPECT_EQ(seen[0].event.tick, seen[1].event.tick);
}

TEST_F(EcsMispredictions, WithoutASimulationTheEntityIsPlaced)
{
	ASSERT_NO_FATAL_FAILURE(Predict(false));
	thing.set(Ammo{3});
	// The ticks already predicted past the one corrected are not run again: a value the server resends for one
	// of them is another correction.
	Frames(60);
	ASSERT_FALSE(seen.empty());
	for (std::size_t i = 0; i < seen.size(); ++i)
	{
		EXPECT_EQ(client->id<Ammo>(), seen[i].event.component);
		EXPECT_FALSE(seen[i].event.replayed);
		EXPECT_TRUE(i == 0 || ecs::detail::TickNewer(seen[i].event.tick, seen[i - 1].event.tick)) << "a later tick each";
	}
	EXPECT_EQ(3, Mirror(*client, thing).get<Ammo>().rounds);
}

TEST_F(EcsMispredictions, AContradictedDespawnHasNoComponent)
{
	ASSERT_NO_FATAL_FAILURE(Predict(true));
	const flecs::entity_t mirror = Mirror(*client, thing).id();
	flecs::entity(*client, mirror).add<ecs::PredictedDespawn>();
	Frames(60);
	ASSERT_FALSE(seen.empty());
	EXPECT_EQ(mirror, seen[0].event.entity);
	EXPECT_EQ(0u, seen[0].event.component);
}

// -------------------------------------------------------------------------------------------
// Only for whoever observes
// -------------------------------------------------------------------------------------------

TEST_F(EcsEvents, OnlyObservedEventsAreRecorded)
{
	Connect();
	auto state = ecs::detail::FindState(server);
	Frames(2);
	EXPECT_EQ(0u, state->watched) << "the library observes none itself";
	std::vector<Seen<ecs::EnteredView>> entered;
	flecs::entity observer = Collect<ecs::EnteredView, ecs::ConnectedClient>(server, entered);
	Frames(2);
	EXPECT_EQ(ecs::detail::EventBit<ecs::EnteredView>, state->watched);
	Thing();
	Frames(5);
	EXPECT_EQ(1u, entered.size());
	observer.destruct();
	Frames(2);
	EXPECT_EQ(0u, state->watched);
	std::vector<ecs::detail::RecordedEvent>().swap(state->events);
	auto &client = state->server->clients.begin()->second;
	std::vector<std::pair<flecs::entity_t, bool>>().swap(client.viewChanges);
	flecs::entity unseen = Thing();
	Frames(5);
	unseen.destruct();
	SendOwnerWrite(0, 1, 0, Steer{1}); // refused
	Frames(5);
	EXPECT_EQ(1u, entered.size());
	EXPECT_EQ(0u, state->events.capacity()) << "nothing was recorded";
	EXPECT_EQ(0u, client.viewChanges.capacity());
	// An observer on the client's entity itself counts too.
	int onEntity = 0;
	ClientEntity(0).observe<ecs::EnteredView>([&](ecs::EnteredView &)
	                                          { ++onEntity; });
	Thing();
	Frames(5);
	EXPECT_EQ(1, onEntity);
}

TEST_F(EcsEvents, AnObserverMayDeleteTheClientOtherEventsAreFor)
{
	int refused = 0;
	server.observer<const ecs::ConnectedClient>().event<ecs::OwnerWriteRefused>().each([&](flecs::iter &it, size_t row, const ecs::ConnectedClient &)
	                                                                                   {
		++refused;
		it.entity(row).destruct(); });
	Connect();
	SendOwnerWrite(0, 1, 0, Steer{1});
	SendOwnerWrite(0, 1, 0, Steer{1});
	Frames(5);
	EXPECT_EQ(1, refused);
}

TEST_F(EcsEvents, WhatARoleRecordedGoesWithIt)
{
	std::vector<Seen<ecs::RecordRejected>> rejected;
	StartServer();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return AllAuthorized(); }));
	Collect<ecs::RecordRejected, ecs::Client>(client, rejected);
	client.observer<const Health>().event(flecs::OnSet).each([](flecs::iter &it, size_t, const Health &)
	                                                         { it.world().remove<ecs::Client>(); });
	Frames(2);
	// Both in one Receive(): a record to reject, then a spawn whose observer stops the client.
	BitStream record;
	ecs::detail::BeginRecord(record, ecs::detail::Kind::Tokens);
	SendRecord(serverPeer, clients[0].peer, record);
	Thing();
	server.progress();
	net.Step(50);
	client.progress();
	ASSERT_FALSE(client.has<ecs::Client>());
	client.set(ecs::Client{clients[0].peer});
	Frames(10);
	EXPECT_TRUE(rejected.empty());
}

// -------------------------------------------------------------------------------------------
// The protocol as text
// -------------------------------------------------------------------------------------------

namespace ecs_events_tests_detail
{
std::vector<std::string> Lines(const std::string &text)
{
	std::vector<std::string> lines;
	std::size_t start = 0;
	for (std::size_t end; (end = text.find('\n', start)) != std::string::npos; start = end + 1)
	{
		lines.push_back(text.substr(start, end - start));
	}
	return lines;
}
} // namespace ecs_events_tests_detail

TEST(EcsProtocolText, DiffersOnTheLineOfTheTypeThatDiffers)
{
	flecs::world a, b, c;
	a.import <Protocol>();
	b.import <Protocol>();
	c.import <Protocol>();
	EXPECT_EQ(ecs::DescribeProtocol(a), ecs::DescribeProtocol(b));
	c.component<Health>().set(ecs::Replicate{ecs::Audience::Owner, ecs::Writer::Server});
	const auto left = Lines(ecs::DescribeProtocol(a)), right = Lines(ecs::DescribeProtocol(c));
	ASSERT_EQ(7u, left.size()) << "a header, four components, a message, an input";
	ASSERT_EQ(left.size(), right.size());
	EXPECT_NE(left[0], right[0]) << "the header has the hash";
	int different = 0;
	for (std::size_t i = 1; i < left.size(); ++i)
	{
		if (left[i] != right[i])
		{
			++different;
			EXPECT_NE(std::string::npos, left[i].find("Health")) << left[i];
			EXPECT_NE(std::string::npos, left[i].find("audience=all")) << left[i];
			EXPECT_NE(std::string::npos, right[i].find("audience=owner")) << right[i];
		}
	}
	EXPECT_EQ(1, different);
}

TEST(EcsProtocolText, ALayoutChangeShows)
{
	flecs::world a, b;
	a.import <ecs::Replication>();
	b.import <ecs::Replication>();
	a.component<Track>().member<float>("x").add<ecs::Replicate>();
	b.component<Track>().member<float>("x").range(-10, 10).set(ecs::Quantize{0.5}).add<ecs::Replicate>();
	const auto left = Lines(ecs::DescribeProtocol(a)), right = Lines(ecs::DescribeProtocol(b));
	ASSERT_EQ(2u, left.size());
	ASSERT_EQ(2u, right.size());
	EXPECT_NE(std::string::npos, left[1].find("f32")) << left[1];
	EXPECT_NE(std::string::npos, right[1].find("0.5")) << right[1];
}

TEST(EcsProtocolText, SaysWhyAProtocolCannotBeBuilt)
{
	flecs::world world;
	world.import <ecs::Replication>();
	world.component<Track>().add<ecs::Replicate>(); // neither reflection nor a codec
	const std::string text = ecs::DescribeProtocol(world);
	EXPECT_NE(std::string::npos, text.find("Track")) << text;
	EXPECT_EQ(0u, ecs::ProtocolHash(world));
}
