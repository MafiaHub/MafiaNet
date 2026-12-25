/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// Router2 on the simulated network, driven by hand-made replies from relays that run no Router2:
// what a sender does with the ping and load figures relays report.

#include <gtest/gtest.h>
#include <string>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/router2.h"

using namespace MafiaNet;

namespace router2_tests_detail
{
// Router2's internal sub-identifiers (router2.cpp).
constexpr unsigned char kQueryForwarding = 0;
constexpr unsigned char kReplyForwarding = 1;
constexpr unsigned char kRequestForwarding = 2;

class Router2Sender : public ::testing::Test
{
protected:
	void SetUp() override
	{
		sender = net.AddPeer(8, 8);
		ASSERT_NE(sender, nullptr);
		sender->AttachPlugin(&router);
		for (RakPeer *&relay : relays)
		{
			relay = net.AddPeer(8, 8);
			ASSERT_NE(relay, nullptr);
			ASSERT_TRUE(net.Connect(relay, sender));
		}
	}

	void TearDown() override
	{
		if (sender)
		{
			sender->DetachPlugin(&router);
		}
	}

	bool ReceivedInternal(const RakPeer *peer, unsigned char subId)
	{
		for (const SimulatedNetwork::Message &m : net.Inbox(peer))
		{
			if (m.id == ID_ROUTER_2_INTERNAL && m.data.size() >= 2 && m.data[1] == subId)
			{
				return true;
			}
		}
		return false;
	}

	void ReplyCanForward(RakPeer *relay, RakNetGUID endpoint, unsigned short ping, unsigned short usedEntries)
	{
		BitStream bs;
		bs.Write((MessageID) ID_ROUTER_2_INTERNAL);
		bs.Write(kReplyForwarding);
		bs.Write(endpoint);
		bs.Write(true);
		bs.Write(ping);
		bs.Write(usedEntries);
		relay->Send(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	}

	Router2 router;
	SimulatedNetwork net; // after the plugin: its peers are destroyed first
	RakPeer *sender = nullptr;
	RakPeer *relays[2] = {nullptr, nullptr};
};
} // namespace router2_tests_detail

using namespace router2_tests_detail;

TEST_F(Router2Sender, DebugCallbacksReceiveTheFullUnsignedEndpointGuid)
{
	struct Messages : Router2DebugInterface
	{
		std::string diagnostic;
		std::string failure;

		void ShowDiagnostic(const char *message) override { diagnostic = message; }

		void ShowFailure(const char *message) override { failure = message; }
	} messages;

	const RakNetGUID endpoint(0xf123456789abcdefULL);
	router.SetDebugInterface(&messages);
	router.EstablishRouting(endpoint);
	router.EstablishRouting(endpoint); // Already pending.
	router.SetDebugInterface(nullptr);
	const std::string guid = std::to_string(endpoint.g);
	EXPECT_NE(messages.diagnostic.find("QUERY_FORWARDING to " + guid + " at "), std::string::npos);
	EXPECT_NE(messages.failure.find("ConnectInternal(" + guid + ") failed"), std::string::npos);
}

TEST_F(Router2Sender, LoadWeightedPingDoesNotOverflowWithMaximalRelayFigures)
{
	// The weight ping * (usedEntries + 1) was an int product of peer-supplied 16-bit values: signed
	// overflow (UBSan reports it). Relay 0 reports a ping that, added to the sender's own ping to
	// it, is exactly 65536, with 65535 entries in use: the int product wrapped to 0 and made the
	// busiest relay look the best. Relay 1 is the real best choice.
	RakNetGUID endpoint;
	endpoint.g = 0x5eed5eed5eedull;
	router.EstablishRouting(endpoint);
	ASSERT_TRUE(net.RunUntil([this]
	                         { return ReceivedInternal(relays[0], kQueryForwarding) && ReceivedInternal(relays[1], kQueryForwarding); },
	                         2000));

	const int pingToRelay0 = sender->GetAveragePing(relays[0]->GetMyGUID());
	ASSERT_GE(pingToRelay0, 1);
	ASSERT_LE(pingToRelay0, 1000);
	ReplyCanForward(relays[0], endpoint, static_cast<unsigned short>(65536 - pingToRelay0), 65535);
	ReplyCanForward(relays[1], endpoint, 100, 0);

	ASSERT_TRUE(net.RunUntil([this]
	                         { return ReceivedInternal(relays[0], kRequestForwarding) || ReceivedInternal(relays[1], kRequestForwarding); },
	                         2000));
	EXPECT_TRUE(ReceivedInternal(relays[1], kRequestForwarding));
	EXPECT_FALSE(ReceivedInternal(relays[0], kRequestForwarding));
}

TEST_F(Router2Sender, ForwardingSuccessRemovesOnlyTheCompletedRequest)
{
	const RakNetGUID first(101);
	const RakNetGUID second(102);
	router.EstablishRouting(first);
	router.EstablishRouting(second);
	ASSERT_EQ(0u, router.GetConnectionRequestIndex(first));
	ASSERT_EQ(1u, router.GetConnectionRequestIndex(second));
	// Relay 0 is asked to forward to the first endpoint.
	ASSERT_TRUE(net.RunUntil([this]
	                         { return ReceivedInternal(relays[0], kQueryForwarding) && ReceivedInternal(relays[1], kQueryForwarding); },
	                         2000));
	ReplyCanForward(relays[0], first, 10, 0);
	ReplyCanForward(relays[1], first, 5000, 0);
	ASSERT_TRUE(net.RunUntil([this]
	                         { return ReceivedInternal(relays[0], kRequestForwarding); },
	                         2000));

	BitStream reply;
	reply.Write(static_cast<MessageID>(ID_ROUTER_2_FORWARDING_ESTABLISHED));
	reply.Write(first);
	reply.Write(static_cast<unsigned short>(31000));
	relays[0]->Send(&reply, Priority::High, Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	ASSERT_TRUE(net.RunUntilReceived(sender, ID_ROUTER_2_FORWARDING_ESTABLISHED, 2000));
	EXPECT_EQ(static_cast<unsigned int>(-1), router.GetConnectionRequestIndex(first));
	EXPECT_EQ(0u, router.GetConnectionRequestIndex(second));

	router.OnRakPeerShutdown();
	EXPECT_EQ(static_cast<unsigned int>(-1), router.GetConnectionRequestIndex(second));
}

// "Forwarding established" is the answer of the relay this peer asked: from any other system, or
// before anything was asked, it started a forwarded connection through whoever sent it.
TEST_F(Router2Sender, ForwardingEstablishedFromARelayThatWasNotAskedIsIgnored)
{
	const RakNetGUID endpoint(101);
	router.EstablishRouting(endpoint);
	ASSERT_EQ(0u, router.GetConnectionRequestIndex(endpoint));

	BitStream reply;
	reply.Write(static_cast<MessageID>(ID_ROUTER_2_FORWARDING_ESTABLISHED));
	reply.Write(endpoint);
	reply.Write(static_cast<unsigned short>(31000));
	relays[0]->Send(&reply, Priority::High, Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	BitStream marker;
	marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
	relays[0]->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	ASSERT_TRUE(net.RunUntilReceived(sender, ID_USER_PACKET_ENUM, 2000));

	EXPECT_EQ(0u, router.GetConnectionRequestIndex(endpoint));
	for (const SimulatedNetwork::Message &m : net.Inbox(sender))
	{
		EXPECT_NE(m.id, ID_ROUTER_2_FORWARDING_ESTABLISHED);
	}
}

namespace router2_tests_detail
{
// The peer a reroute is sent to, with three systems that can connect to it.
class Router2Endpoint : public ::testing::Test
{
protected:
	void SetUp() override
	{
		endpoint = net.AddPeer(8, 8);
		ASSERT_NE(endpoint, nullptr);
		endpoint->AttachPlugin(&router);
		for (RakPeer *&peer : others)
		{
			peer = net.AddPeer(8, 8);
			ASSERT_NE(peer, nullptr);
		}
	}

	void TearDown() override
	{
		if (endpoint)
		{
			endpoint->DetachPlugin(&router);
		}
	}

	// \a from tells the endpoint that \a moved is now reached through it, at \a port.
	void Reroute(RakPeer *from, RakPeer *moved, unsigned short port)
	{
		BitStream bs;
		bs.Write(static_cast<MessageID>(ID_ROUTER_2_REROUTED));
		bs.Write(moved->GetMyGUID());
		bs.Write(port);
		from->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, endpoint->GetMyGUID(), false);
		for (int i = 0; i < 40; i++)
		{
			net.Step();
		}
	}

	unsigned short PortOf(RakPeer *peer) { return endpoint->GetSystemAddressFromGuid(peer->GetMyGUID()).GetPort(); }

	Router2 router;
	SimulatedNetwork net; // after the plugin: its peers are destroyed first
	RakPeer *endpoint = nullptr;
	RakPeer *others[3] = {nullptr, nullptr, nullptr};
};
} // namespace router2_tests_detail

// "Rerouted" changes the address a connected system is reached at. Any connected peer could send it
// for any other: the endpoint then sent that system's traffic to the sender.
TEST_F(Router2Endpoint, RerouteDoesNotMoveADirectConnection)
{
	ASSERT_TRUE(net.Connect(others[0], endpoint));
	ASSERT_TRUE(net.Connect(others[1], endpoint));
	const SystemAddress before = endpoint->GetSystemAddressFromGuid(others[0]->GetMyGUID());

	Reroute(others[1], others[0], 4444);

	EXPECT_EQ(before, endpoint->GetSystemAddressFromGuid(others[0]->GetMyGUID()));
	for (const SimulatedNetwork::Message &m : net.Inbox(endpoint))
	{
		EXPECT_NE(m.id, ID_ROUTER_2_REROUTED);
	}
}

// A connection that was made through a relay is moved by that relay, and by nobody else while the
// relay is connected.
TEST_F(Router2Endpoint, AForwardedConnectionIsMovedOnlyByItsRelayWhileTheRelayIsConnected)
{
	RakPeer *relay = others[1];
	RakPeer *moved = others[0];
	RakPeer *third = others[2];
	ASSERT_TRUE(net.Connect(relay, endpoint));
	ASSERT_TRUE(net.Connect(third, endpoint));
	Reroute(relay, moved, 4000); // before the forwarded connection arrives, as the relay sends it
	ASSERT_TRUE(net.Connect(moved, endpoint));

	Reroute(third, moved, 4444);
	EXPECT_NE(4444, PortOf(moved));

	Reroute(relay, moved, 4555);
	EXPECT_EQ(4555, PortOf(moved));
}

// When the relay is gone, another one takes over.
TEST_F(Router2Endpoint, AForwardedConnectionIsMovedByAnotherRelayOnceItsRelayIsGone)
{
	RakPeer *relay = others[1];
	RakPeer *moved = others[0];
	RakPeer *third = others[2];
	ASSERT_TRUE(net.Connect(relay, endpoint));
	ASSERT_TRUE(net.Connect(third, endpoint));
	Reroute(relay, moved, 4000);
	ASSERT_TRUE(net.Connect(moved, endpoint));
	relay->CloseConnection(endpoint->GetMyGUID(), true);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return endpoint->GetConnectionState(relay->GetMyGUID()) != IS_CONNECTED; },
	                         2000));

	Reroute(third, moved, 4444);
	EXPECT_EQ(4444, PortOf(moved));
}

// The plugin's identifier with nothing behind it: the sub-identifier was read past the message.
TEST_F(Router2Sender, AnInternalMessageWithNoSubIdentifierIsIgnored)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_ROUTER_2_INTERNAL));
	relays[0]->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	BitStream marker;
	marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
	relays[0]->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	EXPECT_TRUE(net.RunUntilReceived(sender, ID_USER_PACKET_ENUM, 2000));
}

// "Reply to this port" is unconnected: anyone can send it, with port 0. Not a RakAssert.
TEST_F(Router2Sender, AReplyRequestForPortZeroIsIgnored)
{
	BitStream bs;
	bs.Write(static_cast<unsigned char>(ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT));
	bs.Write(static_cast<unsigned short>(0));
	const SystemAddress target = net.AddressOf(sender);
	ASSERT_TRUE(relays[0]->SendOutOfBand(target.ToString(false).c_str(), target.GetPort(), reinterpret_cast<const char *>(bs.GetData()), bs.GetNumberOfBytesUsed()));
	BitStream marker;
	marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
	relays[0]->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, sender->GetMyGUID(), false);
	EXPECT_TRUE(net.RunUntilReceived(sender, ID_USER_PACKET_ENUM, 2000));
	net.RunUntil([]
	             { return false; },
	             200);
}

TEST(Router2Requests, EmptyPeerListLeavesNoPendingRequest)
{
	Router2 router;
	RakPeer peer;
	peer.AttachPlugin(&router);
	const RakNetGUID endpoint(103);
	router.EstablishRouting(endpoint);
	EXPECT_EQ(static_cast<unsigned int>(-1), router.GetConnectionRequestIndex(endpoint));
	peer.DetachPlugin(&router);
}
