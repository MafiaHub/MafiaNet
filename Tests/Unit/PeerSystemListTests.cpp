/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  RakPeer's list-returning public API (GetSystemList, GetStatisticsList,
 *  GetSockets / ReleaseSockets) on std::vector out-params, run on the
 *  simulated network.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/instance_ptr.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/statistics.h"

using namespace MafiaNet;

namespace peer_system_list_tests_detail
{
const MessageID ID_TEST_PAYLOAD = ID_USER_PACKET_ENUM + 11;

void SendPayload(RakPeer *from, const RakNetGUID &to, unsigned int bytes)
{
	BitStream bs;
	bs.Write(ID_TEST_PAYLOAD);
	for (unsigned int i = 1; i < bytes; i++)
	{
		bs.Write(static_cast<unsigned char>(i));
	}
	ASSERT_NE(0u, from->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, to, false));
}
} // namespace peer_system_list_tests_detail

using namespace peer_system_list_tests_detail;

TEST(PeerSystemList, GetSystemListReturnsEveryConnectedPeer)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(4, 4);
	RakPeer *clients[3] = {net.AddPeer(1), net.AddPeer(1), net.AddPeer(1)};
	for (RakPeer *client : clients)
	{
		ASSERT_TRUE(net.Connect(client, server));
	}

	std::vector<SystemAddress> addresses;
	std::vector<RakNetGUID> guids;
	// Stale contents must be replaced, not appended to.
	addresses.push_back(UNASSIGNED_SYSTEM_ADDRESS);
	guids.push_back(UNASSIGNED_RAKNET_GUID);
	server->GetSystemList(addresses, guids);

	ASSERT_EQ(addresses.size(), 3u);
	ASSERT_EQ(guids.size(), 3u);
	for (std::size_t i = 0; i < guids.size(); i++)
	{
		EXPECT_EQ(server->GetGuidFromSystemAddress(addresses[i]), guids[i]) << "index " << i;
	}
	for (RakPeer *client : clients)
	{
		const RakNetGUID guid = client->GetMyGUID();
		EXPECT_NE(std::find(guids.begin(), guids.end(), guid), guids.end());
	}

	// A client sees exactly its server.
	clients[0]->GetSystemList(addresses, guids);
	ASSERT_EQ(guids.size(), 1u);
	EXPECT_EQ(guids[0], server->GetMyGUID());
	EXPECT_EQ(addresses[0], net.AddressOf(server));
}

TEST(PeerSystemList, GetStatisticsListIsIndexAlignedWithGuids)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(4, 4);
	RakPeer *clients[3] = {net.AddPeer(1), net.AddPeer(1), net.AddPeer(1)};
	for (RakPeer *client : clients)
	{
		ASSERT_TRUE(net.Connect(client, server));
	}

	// A distinct amount of user data to each client, so each connection's
	// statistics identify the client they belong to.
	std::map<RakNetGUID, unsigned int> payloadBytes;
	for (unsigned int k = 0; k < 3; k++)
	{
		payloadBytes[clients[k]->GetMyGUID()] = 1000 * (k + 1);
		SendPayload(server, clients[k]->GetMyGUID(), 1000 * (k + 1));
	}
	for (RakPeer *client : clients)
	{
		ASSERT_TRUE(net.RunUntilReceived(client, ID_TEST_PAYLOAD, 2000));
	}

	std::vector<SystemAddress> addresses;
	std::vector<RakNetGUID> guids;
	std::vector<RakNetStatistics> statistics;
	server->GetStatisticsList(addresses, guids, statistics);

	ASSERT_EQ(addresses.size(), 3u);
	ASSERT_EQ(guids.size(), 3u);
	ASSERT_EQ(statistics.size(), 3u);
	for (std::size_t i = 0; i < guids.size(); i++)
	{
		ASSERT_EQ(payloadBytes.count(guids[i]), 1u) << "index " << i;
		const uint64_t pushed = statistics[i].runningTotal[USER_MESSAGE_BYTES_PUSHED];
		// The payload plus a few internal messages (connection handshake, pings).
		EXPECT_GE(pushed, payloadBytes[guids[i]]) << "index " << i;
		EXPECT_LT(pushed, payloadBytes[guids[i]] + 500u) << "index " << i;

		RakNetStatistics single;
		ASSERT_NE(server->GetStatistics(addresses[i], &single), nullptr);
		EXPECT_EQ(single.runningTotal[USER_MESSAGE_BYTES_PUSHED], pushed) << "index " << i;
	}
}

namespace peer_system_list_tests_detail
{
struct StatisticsPeer : RakPeer
{
	using RakPeer::SlotReader;

	bool SlotsReadable() const { return slotsReadable.load(); }

	bool ShutdownHeldBySlotReader() const { return shutdownHeldBySlotReader.load(); }

	ConnectedSystem Published(const RakNetGUID guid) const { return FindDatagramTarget(guid); }

	bool ReadPublishedStatistics(const ConnectedSystem &system, RakNetStatistics *rns) { return RakPeer::ReadPublishedStatistics(system, rns, connectedSystems); }

	// The entry of activeSlots for \a address, whatever the state of its connection: none (generation 0) if not there.
	ConnectedSystem ActiveSlot(const SystemAddress address) const
	{
		const auto slots = std::atomic_load(&activeSlots);
		return slots ? FindDatagramTarget(*slots, address) : ConnectedSystem{UNASSIGNED_SYSTEM_ADDRESS, UNASSIGNED_RAKNET_GUID, 0};
	}

	bool ReadActiveSlotStatistics(const ConnectedSystem &slot, RakNetStatistics *rns) { return RakPeer::ReadPublishedStatistics(slot, rns, activeSlots); }
};
} // namespace peer_system_list_tests_detail

using namespace peer_system_list_tests_detail;

// A thread that found a connection in the published list just before it ended reads a slot that may be another
// connection's by then, even one of the same peer: refused.
TEST(PeerSystemList, StatisticsOfAConnectionThatEndedWhileBeingReadAreRefused)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto found = server->Published(client->GetMyGUID());
	RakNetStatistics statistics;
	EXPECT_TRUE(server->ReadPublishedStatistics(found, &statistics));

	client->CloseConnection(net.AddressOf(server), true);
	ASSERT_TRUE(net.RunUntilReceived(server, ID_DISCONNECTION_NOTIFICATION, 5000));
	EXPECT_FALSE(server->ReadPublishedStatistics(found, &statistics));

	net.Step(1000);
	net.Inbox(client).clear();
	net.Inbox(server).clear();
	ASSERT_TRUE(net.Connect(client, server));
	const auto again = server->Published(client->GetMyGUID());
	EXPECT_EQ(again.guid.systemIndex, found.guid.systemIndex);
	EXPECT_FALSE(server->ReadPublishedStatistics(found, &statistics));
	EXPECT_TRUE(server->ReadPublishedStatistics(again, &statistics));
}

TEST(PeerSystemList, GetSocketsReturnsBoundSockets)
{
	SimulatedNetwork net;
	// Declared after net: destroyed (through DestroyInstance) first, even when an ASSERT returns early.
	InstancePtr<RakPeerInterface> owner = MakeInstance<RakPeerInterface>();
	RakPeer *peer = static_cast<RakPeer *>(owner.get());
	peer->SetSocketFactory(&net);
	peer->SetManualUpdate(true);
	SocketDescriptor descriptors[2] = {SocketDescriptor(61000, "10.0.0.200"), SocketDescriptor(61001, "10.0.0.200")};
	ASSERT_EQ(peer->Startup(2, descriptors, 2), RAKNET_STARTED);

	std::vector<RakNetSocket2 *> sockets;
	sockets.push_back(nullptr); // stale contents must be replaced
	peer->GetSockets(sockets);
	ASSERT_EQ(sockets.size(), 2u);
	ASSERT_NE(sockets[0], nullptr);
	ASSERT_NE(sockets[1], nullptr);
	EXPECT_EQ(sockets[0]->GetBoundAddress().GetPort(), 61000);
	EXPECT_EQ(sockets[1]->GetBoundAddress().GetPort(), 61001);

	peer->ReleaseSockets(sockets);
	EXPECT_TRUE(sockets.empty());

	peer->Shutdown(0);
}

TEST(PeerSystemList, PublishesNewAddressForConnectedGuid)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto guid = client->GetMyGUID();
	const SystemAddress newAddress("10.0.1.42", 4242);
	server->ChangeSystemAddress(guid, newAddress);
	net.Step(1);

	std::vector<SystemAddress> addresses;
	std::vector<RakNetGUID> guids;
	server->GetSystemList(addresses, guids);
	EXPECT_EQ(std::vector<SystemAddress>{newAddress}, addresses);
	EXPECT_EQ(std::vector<RakNetGUID>{guid}, guids);
}

TEST(PeerSystemList, SilentCloseRemovesConnectedSlot)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	server->CloseConnection(net.AddressOf(client), false);
	net.Step(1);

	std::vector<SystemAddress> addresses;
	std::vector<RakNetGUID> guids;
	server->GetSystemList(addresses, guids);
	EXPECT_TRUE(addresses.empty());
	EXPECT_TRUE(guids.empty());
}

// A thread that found the connection just before the peer shut down reads nothing: the slots are gone.
TEST(PeerSystemList, StatisticsOfAPeerThatShutDownWhileBeingReadAreRefused)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto found = server->Published(client->GetMyGUID());
	ASSERT_NE(found.mtu, 0);
	server->Shutdown(0);
	RakNetStatistics statistics;
	EXPECT_FALSE(server->ReadPublishedStatistics(found, &statistics));
}

// A connection found before a Shutdown and a Startup with fewer slots names a slot of the old list, possibly past
// the end of the new one: refused before the slot is touched.
TEST(PeerSystemList, AConnectionFromBeforeARestartIsRefusedBeforeItsSlotIsRead)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	auto stale = server->Published(client->GetMyGUID());
	ASSERT_NE(stale.mtu, 0);
	// A connection of a previous run with far more slots: its slot is so far past the end of this run's list that
	// reading it faults on any build, not only under a sanitizer, whose guard zones a slot this size would skip.
	stale.guid.systemIndex = 65000;
	stale.generation += 1000;
	RakNetStatistics statistics;
	EXPECT_FALSE(server->ReadPublishedStatistics(stale, &statistics));
}

// A connection still connecting is not in the published list of connections, but its statistics are read: from
// its entry among the active slots.
TEST(PeerSystemList, StatisticsOfAConnectionStillConnectingAreRead)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(client, server));
	// Until the server holds a slot for the client that is not yet connected.
	ASSERT_TRUE(net.RunUntil([&]
	                         { return server->ActiveSlot(net.AddressOf(client)).generation != 0; },
	                         5000, 1));
	ASSERT_EQ(0u, server->Published(client->GetMyGUID()).mtu);
	RakNetStatistics statistics;
	EXPECT_NE(nullptr, server->GetStatistics(net.AddressOf(client), &statistics));
}

// The entry of a slot freed and given to another connection, as a reader that found it just before holds it: its
// counters are not read as the old connection's, by address, by index or in the sum.
TEST(PeerSystemList, StatisticsOfASlotGivenToAnotherConnectionAreRefusedToItsOldEntry)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto old = server->ActiveSlot(net.AddressOf(client));
	ASSERT_NE(0u, old.generation);
	RakNetStatistics statistics;
	EXPECT_TRUE(server->ReadActiveSlotStatistics(old, &statistics));

	// Freed: out of the active slots, before anything in it is reset.
	client->CloseConnection(net.AddressOf(server), true);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return server->ActiveSlot(net.AddressOf(client)).generation == 0; },
	                         5000));
	EXPECT_FALSE(server->ReadActiveSlotStatistics(old, &statistics));
	EXPECT_FALSE(server->GetStatistics(old.guid.systemIndex, &statistics));

	net.Step(1000);
	net.Inbox(client).clear();
	net.Inbox(server).clear();
	ASSERT_TRUE(net.Connect(client, server));
	const auto again = server->ActiveSlot(net.AddressOf(client));
	ASSERT_EQ(again.guid.systemIndex, old.guid.systemIndex);
	ASSERT_NE(again.generation, old.generation);
	EXPECT_FALSE(server->ReadActiveSlotStatistics(old, &statistics));
	EXPECT_TRUE(server->ReadActiveSlotStatistics(again, &statistics));
	EXPECT_TRUE(server->GetStatistics(again.guid.systemIndex, &statistics));
	EXPECT_NE(nullptr, server->GetStatistics(net.AddressOf(client), &statistics));
	EXPECT_NE(nullptr, server->GetStatistics(UNASSIGNED_SYSTEM_ADDRESS, &statistics));
}

// A slot whose last connection was closed silently, still CONNECTED as it was freed, is given to a connection still
// in its handshake: not published as connected until that one connects.
TEST(PeerSystemList, ASlotGivenToAConnectionStillConnectingIsNotPublishedAsConnected)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *first = net.AddPeer(1);
	RakPeer *second = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(first, server));
	const auto old = server->ActiveSlot(net.AddressOf(first));
	server->CloseConnection(net.AddressOf(first), false);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return server->ActiveSlot(net.AddressOf(first)).generation == 0; },
	                         5000, 1));

	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(second, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return server->ActiveSlot(net.AddressOf(second)).generation != 0; },
	                         5000, 1));
	ASSERT_EQ(server->ActiveSlot(net.AddressOf(second)).guid.systemIndex, old.guid.systemIndex);
	ASSERT_NE(IS_CONNECTED, server->GetConnectionState(net.AddressOf(second)));
	EXPECT_EQ(0, server->Published(second->GetMyGUID()).mtu);
}

// A connection still in its handshake that moves to another address is found at that address, not its old one.
TEST(PeerSystemList, StatisticsOfAConnectionStillConnectingFollowItsNewAddress)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return server->ActiveSlot(net.AddressOf(client)).generation != 0; },
	                         5000, 1));
	ASSERT_NE(IS_CONNECTED, server->GetConnectionState(net.AddressOf(client)));

	const SystemAddress newAddress("10.0.1.42", 4242);
	server->ChangeSystemAddress(client->GetMyGUID(), newAddress);
	net.Step(1);
	ASSERT_NE(IS_CONNECTED, server->GetConnectionState(newAddress));
	RakNetStatistics statistics;
	EXPECT_NE(nullptr, server->GetStatistics(newAddress, &statistics));
	EXPECT_EQ(nullptr, server->GetStatistics(net.AddressOf(client), &statistics));
}

// The sum over no connection is all zeros, not what the buffer held from the last call.
TEST(PeerSystemList, TheSumOfNoConnectionIsZeroInAReusedBuffer)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1);
	RakNetStatistics statistics;
	std::memset(&statistics, 0xFF, sizeof(statistics));
	ASSERT_NE(nullptr, server->GetStatistics(UNASSIGNED_SYSTEM_ADDRESS, &statistics));
	EXPECT_EQ(0u, statistics.runningTotal[ACTUAL_BYTES_SENT]);
	EXPECT_EQ(0u, statistics.messageInSendBuffer[0]);
	EXPECT_EQ(0u, statistics.expiredUnreliableMessages);
}

// Shutdown does not free the slots while a thread reads them: it waits for the reader to leave.
TEST(PeerSystemList, ShutdownWaitsForAReaderOfTheSlots)
{
	SimulatedNetwork net;
	auto owned = std::make_unique<StatisticsPeer>();
	StatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	std::atomic<bool> shutDown{false};
	std::thread closing;
	{
		const StatisticsPeer::SlotReader reader(*server);
		ASSERT_TRUE(static_cast<bool>(reader));
		closing = std::thread([&]
		                      {
			server->Shutdown(0);
			shutDown.store(true); });
		// Waited for, not slept on: Shutdown says when this reader is what holds it up, so a closing thread the
		// scheduler has not run yet proves nothing either way. Without the wait it never says so, and is done.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!server->ShutdownHeldBySlotReader() && !shutDown.load() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}
		EXPECT_TRUE(server->ShutdownHeldBySlotReader());
		EXPECT_FALSE(shutDown.load());
	}
	closing.join();
	EXPECT_TRUE(shutDown.load());
	const StatisticsPeer::SlotReader late(*server);
	EXPECT_FALSE(static_cast<bool>(late));
}
