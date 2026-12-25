/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// RakPeerInterface::SetReceiveBacklogLimit between whole peers, on the simulated network.

#include <gtest/gtest.h>
#include <cstdint>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/reliability_layer.h"

using namespace MafiaNet;

namespace receive_backlog_limit_tests_detail
{
constexpr MessageID kLarge = ID_USER_PACKET_ENUM;

static bool Received(SimulatedNetwork &net, const RakPeer *peer, MessageID id)
{
	for (const SimulatedNetwork::Message &m : net.Inbox(peer))
	{
		if (m.id == id)
		{
			return true;
		}
	}
	return false;
}

static void SendLarge(RakPeer *from, const SystemAddress &to, size_t bytes)
{
	std::vector<unsigned char> data(bytes, 0x5A);
	data[0] = kLarge;
	from->Send(reinterpret_cast<const char *>(data.data()), static_cast<int>(data.size()), Priority::High, Reliability::Reliable, 0, to, false);
}
} // namespace receive_backlog_limit_tests_detail

using namespace receive_backlog_limit_tests_detail;

TEST(ReceiveBacklogLimit, DefaultsToSixtyFourMebibytes)
{
	SimulatedNetwork net;
	RakPeer *peer = net.AddPeer(8, 8);
	ASSERT_NE(peer, nullptr);
	EXPECT_EQ(64u * 1024 * 1024, peer->GetReceiveBacklogLimit());
	peer->SetReceiveBacklogLimit(1234);
	EXPECT_EQ(1234u, peer->GetReceiveBacklogLimit());
}

// The limit is also the largest message a connection can receive: one past it ends the connection,
// and never reaches the application.
TEST(ReceiveBacklogLimit, AMessageLargerThanTheLimitEndsTheConnection)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(8, 8);
	RakPeer *client = net.AddPeer(8, 8);
	ASSERT_NE(server, nullptr);
	ASSERT_NE(client, nullptr);
	server->SetReceiveBacklogLimit(64 * 1024); // before the connection: applies to the ones to come
	ASSERT_TRUE(net.Connect(client, server));

	SendLarge(client, net.AddressOf(server), 512 * 1024);
	EXPECT_TRUE(net.RunUntilReceived(server, ID_CONNECTION_LOST, 30000));
	EXPECT_FALSE(Received(net, server, kLarge));
}

TEST(ReceiveBacklogLimit, AppliesToConnectionsAlreadyMade)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(8, 8);
	RakPeer *client = net.AddPeer(8, 8);
	ASSERT_NE(server, nullptr);
	ASSERT_NE(client, nullptr);
	ASSERT_TRUE(net.Connect(client, server));
	server->SetReceiveBacklogLimit(64 * 1024);

	SendLarge(client, net.AddressOf(server), 512 * 1024);
	EXPECT_TRUE(net.RunUntilReceived(server, ID_CONNECTION_LOST, 30000));
	EXPECT_FALSE(Received(net, server, kLarge));
}

TEST(ReceiveBacklogLimit, AMessageWithinTheLimitArrives)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(8, 8);
	RakPeer *client = net.AddPeer(8, 8);
	ASSERT_NE(server, nullptr);
	ASSERT_NE(client, nullptr);
	server->SetReceiveBacklogLimit(1024 * 1024);
	ASSERT_TRUE(net.Connect(client, server));

	SendLarge(client, net.AddressOf(server), 512 * 1024);
	EXPECT_TRUE(net.RunUntilReceived(server, kLarge, 30000));
	EXPECT_FALSE(Received(net, server, ID_CONNECTION_LOST));
}

// A peer is usually configured before it starts, when it has no connection to apply the limit to.
TEST(ReceiveBacklogLimit, SetBeforeStartupAppliesToTheConnectionsMadeLater)
{
	SimulatedNetwork net;
	net.SetNewPeerReceiveBacklogLimit(64 * 1024);
	RakPeer *server = net.AddPeer(8, 8);
	RakPeer *client = net.AddPeer(8, 8);
	ASSERT_NE(server, nullptr);
	ASSERT_NE(client, nullptr);
	ASSERT_TRUE(net.Connect(client, server));

	SendLarge(client, net.AddressOf(server), 512 * 1024);
	EXPECT_TRUE(net.RunUntilReceived(server, ID_CONNECTION_LOST, 30000));
	EXPECT_FALSE(Received(net, server, kLarge));
}
