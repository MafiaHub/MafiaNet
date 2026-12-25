/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// MessageFilter against a connected peer that hides a message behind a timestamp, on the simulated
// network.

#include <gtest/gtest.h>
#include <cstdint>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_filter.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace message_filter_wire_tests_detail
{
constexpr MessageID kAllowed = ID_USER_PACKET_ENUM;
constexpr MessageID kForbidden = ID_USER_PACKET_ENUM + 1;
constexpr MessageID kMarker = ID_USER_PACKET_ENUM + 2;

// A server that lets its clients send kAllowed and kMarker only.
class MessageFilterWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		server = net.AddPeer(8, 8);
		client = net.AddPeer(8, 8);
		ASSERT_NE(server, nullptr);
		ASSERT_NE(client, nullptr);
		filter.SetAllowMessageID(true, kAllowed, kAllowed, 0);
		filter.SetAllowMessageID(true, kMarker, kMarker, 0);
		filter.SetAutoAddNewConnectionsToFilter(0);
		server->AttachPlugin(&filter);
		ASSERT_TRUE(net.Connect(client, server));
	}

	void TearDown() override
	{
		if (server)
		{
			server->DetachPlugin(&filter);
		}
	}

	// Sends \a bs, then a marker, and reports whether the server's application got a timestamped message.
	bool TimestampedMessageReachesTheApplication(BitStream &bs)
	{
		client->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(server), false);
		BitStream marker;
		marker.Write(kMarker);
		client->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(server), false);
		EXPECT_TRUE(net.RunUntilReceived(server, kMarker, 2000));
		for (const SimulatedNetwork::Message &m : net.Inbox(server))
		{
			if (m.id == ID_TIMESTAMP)
			{
				return true;
			}
		}
		return false;
	}

	MessageFilter filter;
	SimulatedNetwork net; // after the plugin: its peers are destroyed first
	RakPeer *server = nullptr;
	RakPeer *client = nullptr;
};
} // namespace message_filter_wire_tests_detail

using namespace message_filter_wire_tests_detail;

TEST_F(MessageFilterWire, AnAllowedMessageBehindATimestampIsDelivered)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_TIMESTAMP));
	bs.Write(static_cast<MafiaNet::Time>(0));
	bs.Write(kAllowed);
	EXPECT_TRUE(TimestampedMessageReachesTheApplication(bs));
}

// The identifier behind a timestamp was read four bytes in, inside the eight-byte timestamp: the
// sender chose a timestamp with an allowed identifier there and sent anything after it.
TEST_F(MessageFilterWire, AForbiddenMessageBehindATimestampIsFiltered)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_TIMESTAMP));
	// Bits 24 to 31 of the timestamp are the fifth byte on the wire; the receiver shifts the low bits
	// by the clock difference, which is far smaller.
	bs.Write(static_cast<MafiaNet::Time>(static_cast<uint64_t>(kAllowed) << 24));
	bs.Write(kForbidden);
	EXPECT_FALSE(TimestampedMessageReachesTheApplication(bs));
}
