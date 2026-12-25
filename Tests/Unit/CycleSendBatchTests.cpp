/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  RakPeer's update cycle sends the ACKs, NAKs and data datagrams of every
 *  connection through one send batch. These scenarios run whole peers on the
 *  SimulatedNetwork (whose sockets inherit the portable SendBatch, a Send()
 *  loop) and check that each connection's datagrams still reach it, that ACKs
 *  still stop resends, and that loss is still repaired.
 */

#include <gtest/gtest.h>

#include <map>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/statistics.h"

using namespace MafiaNet;

namespace cycle_send_batch_tests_detail
{
const MessageID ID_BATCH_PAYLOAD = ID_USER_PACKET_ENUM + 11;

void SendNumbered(RakPeer *from, const SystemAddress &to, uint32_t number)
{
	BitStream bs;
	bs.Write(ID_BATCH_PAYLOAD);
	bs.Write(number);
	ASSERT_NE(0u, from->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, to, false));
}

// The numbers \a peer received, per sender.
std::map<SystemAddress, std::vector<uint32_t>> NumbersBySender(SimulatedNetwork &net, const RakPeer *peer)
{
	std::map<SystemAddress, std::vector<uint32_t>> numbers;
	for (const auto &message : net.Inbox(peer))
	{
		if (message.id != ID_BATCH_PAYLOAD)
		{
			continue;
		}
		BitStream bs(const_cast<unsigned char *>(message.data.data()), (unsigned int) message.data.size(), false);
		bs.IgnoreBytes(1);
		uint32_t number = 0;
		bs.Read(number);
		numbers[message.systemAddress].push_back(number);
	}
	return numbers;
}

std::vector<uint32_t> Sequence(uint32_t count)
{
	std::vector<uint32_t> numbers;
	for (uint32_t i = 0; i < count; ++i)
	{
		numbers.push_back(i);
	}
	return numbers;
}

unsigned InResendBuffer(RakPeer *peer, const SystemAddress &to)
{
	RakNetStatistics stats;
	return peer->GetStatistics(to, &stats) != nullptr ? stats.messagesInResendBuffer : ~0u;
}

uint64_t BytesResent(RakPeer *peer, const SystemAddress &to)
{
	RakNetStatistics stats;
	return peer->GetStatistics(to, &stats) != nullptr ? stats.runningTotal[USER_MESSAGE_BYTES_RESENT] : 0;
}
} // namespace cycle_send_batch_tests_detail

using namespace cycle_send_batch_tests_detail;

TEST(CycleSendBatch, EachConnectionReceivesItsOwnDatagramsInOrderUnderLoss)
{
	SimulatedNetwork net(7);
	constexpr unsigned kClients = 6;
	constexpr uint32_t kMessages = 150;
	RakPeer *server = net.AddPeer(kClients, kClients);
	std::vector<RakPeer *> clients;
	for (unsigned i = 0; i < kClients; ++i)
	{
		clients.push_back(net.AddPeer(1));
		ASSERT_TRUE(net.Connect(clients.back(), server, 5000));
	}
	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 5;
	for (RakPeer *client : clients)
	{
		net.SetLinkBothWays(client, server, lossy);
	}

	// Every datagram the server sends goes to one of its clients: the batch keeps each datagram's destination.
	std::map<SystemAddress, uint64_t> serverDatagramsTo;
	const SystemAddress serverAddress = net.AddressOf(server);
	net.SetTap([&](const SystemAddress &from, const SystemAddress &to, const char *, int)
	           {
		           if (from == serverAddress){
			           ++serverDatagramsTo[to];
} });

	for (uint32_t n = 0; n < kMessages; ++n)
	{
		for (RakPeer *client : clients)
		{
			SendNumbered(client, serverAddress, n);
			SendNumbered(server, net.AddressOf(client), n);
		}
		net.Step(10);
	}

	auto everythingDelivered = [&]
	{
		if (NumbersBySender(net, server).size() != kClients)
		{
			return false;
		}
		for (const auto &sender : NumbersBySender(net, server))
		{
			if (sender.second.size() != kMessages)
			{
				return false;
			}
		}
		for (RakPeer *client : clients)
		{
			if (NumbersBySender(net, client)[serverAddress].size() != kMessages)
			{
				return false;
			}
		}
		return true;
	};
	ASSERT_TRUE(net.RunUntil(everythingDelivered, 60000));

	const auto atServer = NumbersBySender(net, server);
	for (RakPeer *client : clients)
	{
		const SystemAddress clientAddress = net.AddressOf(client);
		ASSERT_EQ(1u, atServer.count(clientAddress));
		EXPECT_EQ(Sequence(kMessages), atServer.at(clientAddress));
		EXPECT_EQ(Sequence(kMessages), NumbersBySender(net, client)[serverAddress]);
		EXPECT_GT(serverDatagramsTo[clientAddress], 0u);
		// At 20% loss each way, some messages or their acks were lost and repaired by resends.
		EXPECT_GT(BytesResent(server, clientAddress), 0u);
		EXPECT_GT(BytesResent(client, serverAddress), 0u);
	}
	EXPECT_EQ(kClients, serverDatagramsTo.size()) << "a server datagram went to an address it is not connected to";

	// The acks of the batched cycle drain every resend buffer once the links are clean again.
	SimulatedNetwork::LinkRule clean;
	for (RakPeer *client : clients)
	{
		net.SetLinkBothWays(client, server, clean);
	}
	auto resendBuffersEmpty = [&]
	{
		for (RakPeer *client : clients)
		{
			if (InResendBuffer(server, net.AddressOf(client)) != 0 || InResendBuffer(client, serverAddress) != 0)
			{
				return false;
			}
		}
		return true;
	};
	EXPECT_TRUE(net.RunUntil(resendBuffersEmpty, 10000));
}

TEST(CycleSendBatch, AcksOnALosslessLinkPreventEveryResend)
{
	SimulatedNetwork net(3);
	RakPeer *server = net.AddPeer(4, 4);
	std::vector<RakPeer *> clients;
	for (unsigned i = 0; i < 4; ++i)
	{
		clients.push_back(net.AddPeer(1));
		ASSERT_TRUE(net.Connect(clients.back(), server, 5000));
	}
	const SystemAddress serverAddress = net.AddressOf(server);
	for (uint32_t n = 0; n < 100; ++n)
	{
		for (RakPeer *client : clients)
		{
			SendNumbered(client, serverAddress, n);
			SendNumbered(server, net.AddressOf(client), n);
		}
		net.Step(33);
	}
	net.Step(500);

	for (RakPeer *client : clients)
	{
		const SystemAddress clientAddress = net.AddressOf(client);
		EXPECT_EQ(Sequence(100), NumbersBySender(net, server)[clientAddress]);
		EXPECT_EQ(Sequence(100), NumbersBySender(net, client)[serverAddress]);
		// Every ack arrived before its message's resend timer: nothing was sent twice either way.
		EXPECT_EQ(0u, BytesResent(server, clientAddress));
		EXPECT_EQ(0u, BytesResent(client, serverAddress));
		EXPECT_EQ(0u, InResendBuffer(server, clientAddress));
		EXPECT_EQ(0u, InResendBuffer(client, serverAddress));
	}
}
