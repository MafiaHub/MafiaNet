/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  The ban list as every received datagram sees it, on the SimulatedNetwork
 *  (virtual clock, so temporary bans expire deterministically). The network
 *  thread skips formatting the sender's address when the list is empty or the
 *  connected sender was already found not banned since the last AddToBanList;
 *  these scenarios pin down that a banned address is still refused exactly as
 *  before: connection attempts, a connected system banned mid-session, wildcard
 *  entries, expiry and removal.
 */

#include <gtest/gtest.h>

#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace ban_list_simulated_tests_detail
{
const MessageID ID_BAN_PAYLOAD = ID_USER_PACKET_ENUM + 12;

std::string IpOf(const SystemAddress &address)
{
	char ip[64];
	address.ToString(false, ip, sizeof(ip));
	return ip;
}

void SendPayload(RakPeer *from, const SystemAddress &to, uint32_t number)
{
	BitStream bs;
	bs.Write(ID_BAN_PAYLOAD);
	bs.Write(number);
	ASSERT_NE(0u, from->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, to, false));
}

size_t PayloadsReceived(SimulatedNetwork &net, const RakPeer *peer)
{
	size_t count = 0;
	for (const auto &message : net.Inbox(peer))
	{
		count += message.id == ID_BAN_PAYLOAD;
	}
	return count;
}

struct BanList : ::testing::Test
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(4, 4);
	RakPeer *client = net.AddPeer(1);

	// The client's connection attempt ends in ID_CONNECTION_BANNED.
	bool AttemptIsBanned()
	{
		if (net.StartConnect(client, server) != CONNECTION_ATTEMPT_STARTED)
		{
			return false;
		}
		return net.RunUntilReceived(client, ID_CONNECTION_BANNED, 5000) && client->GetConnectionState(net.AddressOf(server)) != IS_CONNECTED;
	}
};
} // namespace ban_list_simulated_tests_detail

using namespace ban_list_simulated_tests_detail;

TEST_F(BanList, EmptyListAcceptsTheConnection)
{
	EXPECT_FALSE(server->IsBanned(IpOf(net.AddressOf(client)).c_str()));
	ASSERT_TRUE(net.Connect(client, server, 5000));
	EXPECT_FALSE(net.Received(client, ID_CONNECTION_BANNED));
}

TEST_F(BanList, ExactAddressRefusesTheConnectionAttempt)
{
	server->AddToBanList(IpOf(net.AddressOf(client)).c_str());
	EXPECT_TRUE(AttemptIsBanned());
	EXPECT_FALSE(net.Received(server, ID_NEW_INCOMING_CONNECTION));
}

TEST_F(BanList, WildcardRefusesTheConnectionAttempt)
{
	server->AddToBanList("10.0.*");
	EXPECT_TRUE(AttemptIsBanned());
}

TEST_F(BanList, BanOfAnotherAddressAcceptsTheConnection)
{
	server->AddToBanList("192.168.1.*");
	ASSERT_TRUE(net.Connect(client, server, 5000));
	EXPECT_FALSE(net.Received(client, ID_CONNECTION_BANNED));
}

TEST_F(BanList, TemporaryBanExpires)
{
	server->AddToBanList(IpOf(net.AddressOf(client)).c_str(), 2000);
	EXPECT_TRUE(AttemptIsBanned());
	net.Step(2500);
	net.Inbox(client).clear();
	ASSERT_TRUE(net.Connect(client, server, 5000));
	EXPECT_FALSE(server->IsBanned(IpOf(net.AddressOf(client)).c_str()));
}

TEST_F(BanList, ConnectedSystemKeepsFlowingWhenAnotherAddressIsBanned)
{
	ASSERT_TRUE(net.Connect(client, server, 5000));
	const SystemAddress serverAddress = net.AddressOf(server);
	SendPayload(client, serverAddress, 0);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return PayloadsReceived(net, server) == 1; }, 2000));

	// A new entry invalidates every cached "not banned": the connected system is checked again, and passes.
	server->AddToBanList("192.168.*");
	for (uint32_t n = 1; n <= 10; ++n)
	{
		SendPayload(client, serverAddress, n);
		net.Step(30);
	}
	EXPECT_TRUE(net.RunUntil([&]
	                         { return PayloadsReceived(net, server) == 11; }, 2000));
	EXPECT_FALSE(net.Received(client, ID_CONNECTION_BANNED));
}

TEST_F(BanList, BanningAConnectedSystemRefusesItsDatagramsUntilRemoved)
{
	ASSERT_TRUE(net.Connect(client, server, 5000));
	const SystemAddress serverAddress = net.AddressOf(server);
	const SystemAddress clientAddress = net.AddressOf(client);
	// With an unrelated entry in the list, its datagrams are checked (and found not banned, which the
	// network thread remembers) before its own ban is added.
	server->AddToBanList("192.168.*");
	for (uint32_t n = 0; n < 5; ++n)
	{
		SendPayload(client, serverAddress, n);
		net.Step(30);
	}
	ASSERT_TRUE(net.RunUntil([&]
	                         { return PayloadsReceived(net, server) == 5; }, 2000));

	unsigned bannedReplies = 0;
	net.SetTap([&](const SystemAddress &from, const SystemAddress &to, const char *data, int length)
	           {
		           if (from == serverAddress && to == clientAddress && length > 0 && (unsigned char) data[0] == ID_CONNECTION_BANNED){
			           ++bannedReplies;
} });
	server->AddToBanList(IpOf(clientAddress).c_str());
	SendPayload(client, serverAddress, 5);
	net.Step(500);
	EXPECT_EQ(5u, PayloadsReceived(net, server)) << "a datagram from a banned connected system was processed";
	EXPECT_GT(bannedReplies, 0u) << "the banned system's datagrams were not answered with ID_CONNECTION_BANNED";

	// Removing the entry lets the next resend through.
	server->RemoveFromBanList(IpOf(clientAddress).c_str());
	EXPECT_TRUE(net.RunUntil([&]
	                         { return PayloadsReceived(net, server) == 6; }, 5000));
}

TEST_F(BanList, ClearingTheListLetsABannedConnectedSystemThrough)
{
	ASSERT_TRUE(net.Connect(client, server, 5000));
	const SystemAddress serverAddress = net.AddressOf(server);
	server->AddToBanList("10.*");
	SendPayload(client, serverAddress, 0);
	net.Step(500);
	EXPECT_EQ(0u, PayloadsReceived(net, server));
	server->ClearBanList();
	EXPECT_TRUE(net.RunUntil([&]
	                         { return PayloadsReceived(net, server) == 1; }, 5000));
}
