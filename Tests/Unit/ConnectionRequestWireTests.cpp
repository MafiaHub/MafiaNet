/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// The connection messages a connected system can send again, hand-made: what the peer answers with
// is read from the message, never from memory the message did not fill. Plaintext, so the tap sees
// the answers.

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace connection_request_wire_tests_detail
{
constexpr MafiaNet::Time kTimestamp = 0x1122334455667788ULL;
// An answer to a connection message carries this peer's ten internal addresses: far larger than a
// ping or an acknowledgement.
constexpr int kAnswerBytes = 80;

class ConnectionRequestWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
		server = net.AddPeer(8, 8);
		client = net.AddPeer(8, 8);
		ASSERT_NE(server, nullptr);
		ASSERT_NE(client, nullptr);
	}

	// Records what \a from sends to \a to from now on.
	void Watch(RakPeer *from, RakPeer *to)
	{
		const SystemAddress fromAddress = net.AddressOf(from), toAddress = net.AddressOf(to);
		net.SetTap([this, fromAddress, toAddress](const SystemAddress &source, const SystemAddress &target, const char *data, int length)
		           {
			           if (source == fromAddress && target == toAddress){
				           sent.emplace_back(data, data + length);
} });
	}

	bool SentTheTimestamp() const
	{
		BitStream bs;
		bs.Write(kTimestamp);
		const unsigned char *wanted = bs.GetData();
		for (const std::vector<unsigned char> &datagram : sent)
		{
			if (std::search(datagram.begin(), datagram.end(), wanted, wanted + sizeof(kTimestamp)) != datagram.end())
			{
				return true;
			}
		}
		return false;
	}

	bool SentAnAnswer() const
	{
		for (const std::vector<unsigned char> &datagram : sent)
		{
			if (datagram.size() >= static_cast<size_t>(kAnswerBytes))
			{
				return true;
			}
		}
		return false;
	}

	SimulatedNetwork net;
	RakPeer *server = nullptr;
	RakPeer *client = nullptr;
	std::vector<std::vector<unsigned char>> sent;
};
} // namespace connection_request_wire_tests_detail

using namespace connection_request_wire_tests_detail;

// A connection request from a system that is already connected is answered again (crossed
// connections). Its timestamp was read 16 bytes too far, past the end of the message, and the
// answer carried eight bytes of the stack instead.
TEST_F(ConnectionRequestWire, ARepeatedRequestIsAnsweredWithItsOwnTimestamp)
{
	ASSERT_TRUE(net.Connect(client, server));
	Watch(server, client);

	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_CONNECTION_REQUEST));
	bs.Write(client->GetMyGUID());
	bs.Write(kTimestamp);
	bs.Write(static_cast<unsigned char>(0));
	client->Send(&bs, Priority::High, Reliability::Reliable, 0, net.AddressOf(server), false);
	net.Step(300);

	EXPECT_TRUE(SentTheTimestamp());
}

TEST_F(ConnectionRequestWire, ARepeatedRequestWithNoTimestampIsNotAnswered)
{
	ASSERT_TRUE(net.Connect(client, server));
	net.Step(300);
	Watch(server, client);

	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_CONNECTION_REQUEST));
	bs.Write(client->GetMyGUID());
	client->Send(&bs, Priority::High, Reliability::Reliable, 0, net.AddressOf(server), false);
	net.Step(300);

	EXPECT_FALSE(SentAnAnswer());
}

// "Connection request accepted" is answered with the time it carries. One that ends before that time
// is not an answer to anything. (A connected system only takes a repeated one with IP migration on.)
TEST_F(ConnectionRequestWire, AnAcceptedReplyCutShortIsNotAnswered)
{
	client->AllowConnectionResponseIPMigration(true);
	ASSERT_TRUE(net.Connect(client, server));
	net.Step(300);
	Watch(client, server);

	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_CONNECTION_REQUEST_ACCEPTED));
	bs.Write(net.AddressOf(client));
	bs.Write(static_cast<SystemIndex>(0));
	for (int i = 0; i < 20; i++)
	{
		bs.Write(static_cast<unsigned char>(0));
	}
	server->Send(&bs, Priority::High, Reliability::Reliable, 0, net.AddressOf(client), false);
	net.Step(300);

	EXPECT_FALSE(SentAnAnswer());
	EXPECT_EQ(IS_CONNECTED, client->GetConnectionState(net.AddressOf(server)));
}
