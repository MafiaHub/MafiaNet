#include <gtest/gtest.h>

#include <functional>
#include <limits>
#include <set>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

#include "SimulatedNetwork.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/statistics.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define RAISE_TESTS_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define RAISE_TESTS_SANITIZED 1
#endif
#endif

using namespace MafiaNet;

namespace raise_maximum_peers_tests_detail
{
// Does something in the middle of Shutdown(), while the peer still runs.
class DuringShutdown : public PluginInterface2
{
public:
	std::function<void()> action;

	void OnRakPeerShutdown() override { action(); }
};

// Reaches what RakPeer keeps to itself. Never instantiated.
class PeerInspector : public RakPeer
{
public:
	static constexpr MafiaNet::Time kDifferential = 1234;

	// What Receive() subtracts from a timestamp of the only connection, while the address table names nobody.
	static MafiaNet::Time DifferentialWithoutTheTable(RakPeer *peer, const SystemAddress &remote)
	{
		for (auto &sample : (peer->*&PeerInspector::remoteSystemList)[0].pingAndClockDifferential)
		{
			sample.pingTime = 1;
			sample.clockDifferential = kDifferential;
		}
		auto &table = peer->*&PeerInspector::remoteSystemLookup;
		std::vector<RemoteSystemIndex *> empty(peer->*&PeerInspector::remoteSystemLookupSize);
		RemoteSystemIndex **const real = table;
		table = empty.data();
		const MafiaNet::Time differential = (peer->*&PeerInspector::GetBestClockDifferential)(remote);
		table = real;
		return differential;
	}
};
} // namespace raise_maximum_peers_tests_detail

using namespace raise_maximum_peers_tests_detail;

TEST(RaiseMaximumPeers, ARaisedLimitAdmitsANewcomerAndKeepsThoseConnected)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(2, 2);
	RakPeer *first = net.AddPeer(1);
	RakPeer *second = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(first, server));
	ASSERT_TRUE(net.Connect(second, server));
	RakPeer *refused = net.AddPeer(1);
	ASSERT_FALSE(net.Connect(refused, server));
	const int secondIndex = server->GetIndexFromSystemAddress(net.AddressOf(second));

	ASSERT_TRUE(server->RaiseMaximumNumberOfPeers(3));
	server->SetMaximumIncomingConnections(3);

	EXPECT_EQ(server->GetMaximumNumberOfPeers(), 3u);
	RakPeer *third = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(third, server));
	EXPECT_EQ(server->NumberOfConnections(), 3);
	EXPECT_EQ(server->GetIndexFromSystemAddress(net.AddressOf(second)), secondIndex);
	EXPECT_EQ(first->GetConnectionState(net.AddressOf(server)), IS_CONNECTED);

	RakPeer *fourth = net.AddPeer(1);
	EXPECT_FALSE(net.Connect(fourth, server));
}

TEST(RaiseMaximumPeers, AConnectionInAnAddedSlotIsReachedLikeAnyOther)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	ASSERT_TRUE(net.Connect(net.AddPeer(1), server));
	ASSERT_TRUE(server->RaiseMaximumNumberOfPeers(2));
	server->SetMaximumIncomingConnections(2);
	RakPeer *added = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(added, server));

	const int index = server->GetIndexFromSystemAddress(net.AddressOf(added));
	ASSERT_EQ(index, 1);
	EXPECT_EQ(server->GetSystemAddressFromIndex(1), net.AddressOf(added));
	EXPECT_EQ(server->GetGUIDFromIndex(1), added->GetMyGUID());
	RakNetStatistics statistics;
	EXPECT_TRUE(server->GetStatistics(1u, &statistics));

	const char message[] = {static_cast<char>(ID_USER_PACKET_ENUM), 7};
	server->Send(message, sizeof(message), Priority::Immediate, Reliability::Reliable, 0, UNASSIGNED_SYSTEM_ADDRESS, true);
	EXPECT_TRUE(net.RunUntilReceived(added, ID_USER_PACKET_ENUM, 2000));
}

TEST(RaiseMaximumPeers, ManySmallRaisesKeepEveryConnectionFound)
{
	SimulatedNetwork net;
	constexpr unsigned int kClients = 300;
	RakPeer *server = net.AddPeer(1, 1);
	std::vector<RakPeer *> clients;
	for (unsigned int i = 0; i < kClients; ++i)
	{
		ASSERT_TRUE(server->RaiseMaximumNumberOfPeers(i + 1));
		server->SetMaximumIncomingConnections(static_cast<unsigned short>(i + 1));
		clients.push_back(net.AddPeer(1));
		ASSERT_TRUE(net.Connect(clients.back(), server)) << i;
	}
	for (unsigned int i = 0; i < kClients; ++i)
	{
		EXPECT_EQ(server->GetIndexFromSystemAddress(net.AddressOf(clients[i])), static_cast<int>(i));
		EXPECT_EQ(clients[i]->GetConnectionState(net.AddressOf(server)), IS_CONNECTED);
	}
	EXPECT_EQ(server->GetLiveRemoteSystemIndexEntriesForTesting(), kClients);

	// A datagram is matched to its connection through the address table, which grew along the way.
	net.Inbox(server).clear();
	const char message[] = {static_cast<char>(ID_USER_PACKET_ENUM), 7};
	for (RakPeer *client : clients)
	{
		client->Send(message, sizeof(message), Priority::Immediate, Reliability::Reliable, 0, UNASSIGNED_SYSTEM_ADDRESS, true);
	}
	std::set<uint64_t> heardFrom;
	EXPECT_TRUE(net.RunUntil([&]
	                         {
		for (const auto &received : net.Inbox(server))
		{
			if (received.id == ID_USER_PACKET_ENUM)
			{
				heardFrom.insert(received.guid.g);
			}
		}
		return heardFrom.size() == kClients; }, 2000))
	    << "heard from " << heardFrom.size();
}

// Receive() shifts timestamps on the application's thread, while the network thread may be replacing the table.
TEST(RaiseMaximumPeers, ATimestampIsShiftedWithoutTheAddressTable)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	SystemAddress remote = server->GetSystemAddressFromIndex(0);
	const MafiaNet::Time expected = PeerInspector::kDifferential;
	EXPECT_EQ(PeerInspector::DifferentialWithoutTheTable(server, remote), expected);
	remote.systemIndex = static_cast<SystemIndex>(-1); // as in an address the application wrote itself
	EXPECT_EQ(PeerInspector::DifferentialWithoutTheTable(server, remote), expected);
}

TEST(RaiseMaximumPeers, AClientMakesMoreOutgoingConnections)
{
	SimulatedNetwork net;
	RakPeer *one = net.AddPeer(1, 1);
	RakPeer *two = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, one));
	ASSERT_TRUE(client->RaiseMaximumNumberOfPeers(2));
	EXPECT_TRUE(net.Connect(client, two));
	EXPECT_EQ(client->GetConnectionState(net.AddressOf(one)), IS_CONNECTED);
}

TEST(RaiseMaximumPeers, TheLimitIsNeverLowered)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(4);
	EXPECT_FALSE(peer->RaiseMaximumNumberOfPeers(3));
	EXPECT_FALSE(peer->RaiseMaximumNumberOfPeers(0));
	EXPECT_EQ(peer->GetMaximumNumberOfPeers(), 4u);
	EXPECT_TRUE(peer->RaiseMaximumNumberOfPeers(4));
	EXPECT_EQ(peer->GetMaximumNumberOfPeers(), 4u);
}

TEST(RaiseMaximumPeers, ATotalThatASystemIndexCannotNameIsRefused)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(1);
	EXPECT_FALSE(peer->RaiseMaximumNumberOfPeers(65536));
	EXPECT_FALSE(peer->RaiseMaximumNumberOfPeers((std::numeric_limits<unsigned int>::max)()));
	EXPECT_EQ(peer->GetMaximumNumberOfPeers(), 1u);

	RakPeer unstarted;
	SocketDescriptor descriptor;
	EXPECT_EQ(unstarted.Startup(65536, &descriptor, 1), INVALID_MAX_CONNECTIONS);
}

TEST(RaiseMaximumPeers, OnlyAnActivePeerIsRaisedAndStartupSetsItsOwnNumberAgain)
{
	RakPeer peer;
	SocketDescriptor descriptor(0, "127.0.0.1");
	EXPECT_FALSE(peer.RaiseMaximumNumberOfPeers(4));
	ASSERT_EQ(peer.Startup(1, &descriptor, 1), RAKNET_STARTED);
	EXPECT_TRUE(peer.RaiseMaximumNumberOfPeers(4));
	EXPECT_EQ(peer.GetMaximumNumberOfPeers(), 4u);

	peer.Shutdown(0);
	EXPECT_FALSE(peer.RaiseMaximumNumberOfPeers(8));
	ASSERT_EQ(peer.Startup(2, &descriptor, 1), RAKNET_STARTED);
	EXPECT_EQ(peer.GetMaximumNumberOfPeers(), 2u);
	peer.Shutdown(0);
}

// What the connection in the added slot holds (its session payload) must go with the others': a leak checker tells.
TEST(RaiseMaximumPeers, ASlotAddedDuringShutdownIsReleasedWithTheOthers)
{
	SimulatedNetwork net;
	DuringShutdown plugin;
	RakPeer *server = net.AddPeer(1, 1);
	ASSERT_TRUE(net.Connect(net.AddPeer(1), server));
	RakPeer *late = net.AddPeer(1);
	late->SetSessionConfig("payload", 7);
	bool joined = false;
	plugin.action = [&]
	{
		ASSERT_TRUE(server->RaiseMaximumNumberOfPeers(2));
		server->SetMaximumIncomingConnections(2);
		joined = net.Connect(late, server);
	};
	server->AttachPlugin(&plugin);
	server->Shutdown(0);
	EXPECT_TRUE(joined);
	EXPECT_EQ(server->GetMaximumNumberOfPeers(), 0u);
	server->DetachPlugin(&plugin);
}

TEST(RaiseMaximumPeers, WithoutTheMemoryNothingChangesAndThePeerGoesOn)
{
#if defined(__linux__) && !defined(RAISE_TESTS_SANITIZED)
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));

	rlimit before{};
	ASSERT_EQ(getrlimit(RLIMIT_AS, &before), 0);
	rlimit tight = before;
	tight.rlim_cur = 1; // what is mapped stays; nothing more can be
	ASSERT_EQ(setrlimit(RLIMIT_AS, &tight), 0);
	const bool raised = server->RaiseMaximumNumberOfPeers(20000);
	ASSERT_EQ(setrlimit(RLIMIT_AS, &before), 0);

	EXPECT_FALSE(raised);
	EXPECT_EQ(server->GetMaximumNumberOfPeers(), 1u);
	EXPECT_EQ(client->GetConnectionState(net.AddressOf(server)), IS_CONNECTED);

	ASSERT_TRUE(server->RaiseMaximumNumberOfPeers(2));
	server->SetMaximumIncomingConnections(2);
	EXPECT_TRUE(net.Connect(net.AddPeer(1), server));
#else
	GTEST_SKIP() << "needs RLIMIT_AS, and a build without a sanitizer";
#endif
}
