/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// The UDP proxy plugins against connected peers that do not follow the protocol, on the simulated
// network.

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/udp_forwarder.h"
#include "mafianet/udp_proxy_client.h"
#include "mafianet/udp_proxy_common.h"
#include "mafianet/udp_proxy_coordinator.h"
#include "mafianet/udp_proxy_server.h"

using namespace MafiaNet;

namespace udp_proxy_wire_tests_detail
{
static SystemAddress Address(const char *text)
{
	SystemAddress address;
	EXPECT_TRUE(address.FromString(text));
	return address;
}
} // namespace udp_proxy_wire_tests_detail

using namespace udp_proxy_wire_tests_detail;

// "Ping these servers" that announces 65535 servers and lists one: the client pinged that one
// 65535 times, and reported as many back.
TEST(UdpProxyClientWire, PingRequestListsServersOnlyAsFarAsItsMessage)
{
	UDPProxyClient client;
	SimulatedNetwork net;
	RakPeer *victim = net.AddPeer(8, 8);
	RakPeer *sender = net.AddPeer(8, 8);
	ASSERT_NE(victim, nullptr);
	ASSERT_NE(sender, nullptr);
	victim->AttachPlugin(&client);
	ASSERT_TRUE(net.Connect(sender, victim));

	const SystemAddress pinged = Address("10.9.9.9|7777");
	int pings = 0;
	net.SetTap([&](const SystemAddress &, const SystemAddress &to, const char *, int)
	           { pings += to == pinged; });

	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_GENERAL));
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_PING_SERVERS_FROM_COORDINATOR_TO_CLIENT));
	bs.Write(net.AddressOf(victim));
	bs.Write(Address("10.8.8.8|6666"));
	bs.Write(RakNetGUID(42));
	bs.Write(static_cast<unsigned short>(65535));
	bs.Write(pinged);
	ASSERT_NE(sender->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(victim), false), 0u);
	net.RunUntil([]
	             { return false; },
	             500);

	EXPECT_GE(pings, 1);
	EXPECT_LE(pings, 4);
	victim->DetachPlugin(&client);
}

namespace udp_proxy_wire_tests_detail
{
// Opens the coordinator's requests in progress to the tests.
class OpenCoordinator : public UDPProxyCoordinator
{
public:
	size_t Requests() const { return forwardingRequestList.size(); }

	size_t LargestPingList() const
	{
		size_t largest = 0;
		for (const ForwardingRequest *request : forwardingRequestList)
		{
			largest = std::max({largest, request->sourceServerPings.size(), request->targetServerPings.size()});
		}
		return largest;
	}
};

struct Results : UDPProxyClientResultHandler
{
	void OnForwardingSuccess(const char *serverIp, unsigned short, SystemAddress, SystemAddress, SystemAddress, RakNetGUID, UDPProxyClient *) override
	{
		events.push_back(std::string("success ") + serverIp);
	}

	void OnForwardingNotification(const char *serverIp, unsigned short, SystemAddress, SystemAddress, SystemAddress, RakNetGUID, UDPProxyClient *) override
	{
		events.push_back(std::string("notification ") + serverIp);
	}

	void OnNoServersOnline(SystemAddress, SystemAddress, SystemAddress, RakNetGUID, UDPProxyClient *) override { events.push_back("noservers"); }

	void OnRecipientNotConnected(SystemAddress, SystemAddress, SystemAddress, RakNetGUID, UDPProxyClient *) override { events.push_back("notconnected"); }

	void OnAllServersBusy(SystemAddress, SystemAddress, SystemAddress, RakNetGUID, UDPProxyClient *) override { events.push_back("allbusy"); }

	void OnForwardingInProgress(const char *, unsigned short, SystemAddress, SystemAddress, SystemAddress, RakNetGUID, UDPProxyClient *) override { events.push_back("inprogress"); }

	std::vector<std::string> events;
};

// A coordinator with two proxy servers logged in and two clients connected to it.
class UdpProxyCoordinatorWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		coordinatorPeer = net.AddPeer(8, 8);
		ASSERT_NE(coordinatorPeer, nullptr);
		coordinator.SetRemoteLoginPassword("pw");
		coordinatorPeer->AttachPlugin(&coordinator);
		for (int i = 0; i < 2; i++)
		{
			serverPeers[i] = net.AddPeer(8, 8);
			ASSERT_NE(serverPeers[i], nullptr);
			serverPeers[i]->AttachPlugin(&servers[i]);
			ASSERT_TRUE(net.Connect(serverPeers[i], coordinatorPeer));
			ASSERT_TRUE(servers[i].LoginToCoordinator("pw", net.AddressOf(coordinatorPeer)));

			clientPeers[i] = net.AddPeer(8, 8);
			ASSERT_NE(clientPeers[i], nullptr);
			clients[i].SetResultHandler(&results[i]);
			clientPeers[i]->AttachPlugin(&clients[i]);
			ASSERT_TRUE(net.Connect(clientPeers[i], coordinatorPeer));
		}
		net.RunUntil([]
		             { return false; },
		             500); // the logins
	}

	void TearDown() override
	{
		for (int i = 0; i < 2; i++)
		{
			if (clientPeers[i])
			{
				clientPeers[i]->DetachPlugin(&clients[i]);
			}
			if (serverPeers[i])
			{
				serverPeers[i]->DetachPlugin(&servers[i]);
			}
		}
		if (coordinatorPeer)
		{
			coordinatorPeer->DetachPlugin(&coordinator);
		}
	}

	Results results[2];
	OpenCoordinator coordinator;
	UDPProxyServer servers[2];
	UDPProxyClient clients[2];
	SimulatedNetwork net; // after the plugins: its peers are destroyed first
	RakPeer *coordinatorPeer = nullptr;
	RakPeer *serverPeers[2] = {nullptr, nullptr};
	RakPeer *clientPeers[2] = {nullptr, nullptr};
};
} // namespace udp_proxy_wire_tests_detail

// A client answers "ping these servers" with a list that announces 65535 servers and holds none:
// each was inserted, with whatever the last read left, at the front of the request's list.
TEST_F(UdpProxyCoordinatorWire, PingReplyListsServersOnlyAsFarAsItsMessage)
{
	ASSERT_TRUE(clients[0].RequestForwarding(net.AddressOf(coordinatorPeer), UNASSIGNED_SYSTEM_ADDRESS, clientPeers[1]->GetMyGUID(), 1000));
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_GENERAL));
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_PING_SERVERS_REPLY_FROM_CLIENT_TO_COORDINATOR));
	bs.Write(coordinatorPeer->GetSystemAddressFromGuid(clientPeers[0]->GetMyGUID()));
	bs.Write(coordinatorPeer->GetSystemAddressFromGuid(clientPeers[1]->GetMyGUID()));
	bs.Write(static_cast<unsigned short>(65535));
	ASSERT_NE(clientPeers[0]->Send(&bs, Priority::Medium, Reliability::ReliableOrdered, 0, net.AddressOf(coordinatorPeer), false), 0u);

	size_t largest = 0;
	bool requested = false;
	for (int i = 0; i < 100; i++)
	{
		net.Step();
		requested = requested || coordinator.Requests() != 0;
		largest = std::max(largest, coordinator.LargestPingList());
	}

	EXPECT_TRUE(requested);
	EXPECT_LE(largest, 4u);
}

// The same with every announced server in the message: a request has no use for more ping entries
// than its two clients can report for the servers logged in.
TEST_F(UdpProxyCoordinatorWire, PingReplyCannotGrowARequestPastTheServersLoggedIn)
{
	ASSERT_TRUE(clients[0].RequestForwarding(net.AddressOf(coordinatorPeer), UNASSIGNED_SYSTEM_ADDRESS, clientPeers[1]->GetMyGUID(), 1000));
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_GENERAL));
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_PING_SERVERS_REPLY_FROM_CLIENT_TO_COORDINATOR));
	bs.Write(coordinatorPeer->GetSystemAddressFromGuid(clientPeers[0]->GetMyGUID()));
	bs.Write(coordinatorPeer->GetSystemAddressFromGuid(clientPeers[1]->GetMyGUID()));
	bs.Write(static_cast<unsigned short>(1000));
	for (unsigned short i = 0; i < 1000; i++)
	{
		bs.Write(Address("10.9.9.9|7777"));
		bs.Write(static_cast<unsigned short>(10));
	}
	ASSERT_NE(clientPeers[0]->Send(&bs, Priority::Medium, Reliability::ReliableOrdered, 0, net.AddressOf(coordinatorPeer), false), 0u);

	size_t largest = 0;
	for (int i = 0; i < 100; i++)
	{
		net.Step();
		largest = std::max(largest, coordinator.LargestPingList());
	}

	EXPECT_LE(largest, 4u);
}

// "Forwarding succeeded" for a client's request, from a peer that is not a proxy server: both clients
// were told to relay through the address it named.
TEST_F(UdpProxyCoordinatorWire, ForwardingReplyFromAPeerThatIsNotAServerIsIgnored)
{
	RakPeer *intruder = net.AddPeer(8, 8);
	ASSERT_NE(intruder, nullptr);
	ASSERT_TRUE(net.Connect(intruder, coordinatorPeer));

	ASSERT_TRUE(clients[0].RequestForwarding(net.AddressOf(coordinatorPeer), UNASSIGNED_SYSTEM_ADDRESS, clientPeers[1]->GetMyGUID(), 1000));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return coordinator.Requests() == 1; },
	                         1000, 1));
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_GENERAL));
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_FORWARDING_REPLY_FROM_SERVER_TO_COORDINATOR));
	bs.Write(coordinatorPeer->GetSystemAddressFromGuid(clientPeers[0]->GetMyGUID()));
	bs.Write(coordinatorPeer->GetSystemAddressFromGuid(clientPeers[1]->GetMyGUID()));
	bs.Write(std::string("6.6.6.6"));
	bs.Write(static_cast<unsigned char>(UDPFORWARDER_SUCCESS));
	bs.Write(static_cast<unsigned short>(9999));
	ASSERT_NE(intruder->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(coordinatorPeer), false), 0u);
	net.RunUntil([]
	             { return false; },
	             200);

	for (const Results &result : results)
	{
		for (const std::string &event : result.events)
		{
			EXPECT_EQ(event.find("6.6.6.6"), std::string::npos) << event;
		}
	}
}

// A forwarding request whose timeout is out of range is refused by the forwarder; it was a
// RakAssert first, on a value the coordinator sends.
TEST_F(UdpProxyCoordinatorWire, AForwardingRequestWithNoTimeoutDoesNotStopTheServer)
{
	for (bool whole : {true, false})
	{
		BitStream bs;
		bs.Write(static_cast<MessageID>(ID_UDP_PROXY_GENERAL));
		bs.Write(static_cast<MessageID>(ID_UDP_PROXY_FORWARDING_REQUEST_FROM_COORDINATOR_TO_SERVER));
		bs.Write(Address("10.9.9.9|7777"));
		if (whole)
		{
			bs.Write(Address("10.8.8.8|6666"));
			bs.Write(static_cast<MafiaNet::TimeMS>(0));
		}
		ASSERT_NE(coordinatorPeer->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(serverPeers[0]), false), 0u);
	}
	BitStream marker;
	marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
	coordinatorPeer->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(serverPeers[0]), false);
	EXPECT_TRUE(net.RunUntilReceived(serverPeers[0], ID_USER_PACKET_ENUM, 2000));
}
