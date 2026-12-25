/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Ordered messages that arrive ahead of their turn, against a connected
 *  ReliabilityLayer. The datagrams are hand-built in the wire format, so they
 *  can leave out the message an honest sender would resend.
 */

#include <gtest/gtest.h>
#include <cstdlib>

#include <vector>

#include "mafianet/bit_stream.h"
#include "mafianet/get_time.h"
#include "mafianet/mtu_size.h"
#include "mafianet/packet_priority.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/rand.h"
#include "mafianet/reliability_layer.h"
#include "mafianet/socket2.h"

using namespace MafiaNet;

namespace reliability_layer_ordering_backlog_tests_detail
{
struct NullSocket : public RakNetSocket2
{
	RNS2SendResult Send(RNS2_SendParameters *sendParameters) override
	{
		return sendParameters->length;
	}
};

class OrderingBacklogFixture : public ::testing::Test
{
protected:
	ReliabilityLayer layer;
	NullSocket socket;
	SystemAddress remote{"127.0.0.1", 40001};
	std::vector<PluginInterface2 *> handlers;
	RakNetRandom rnr;
	BitStream updateBitStream{MAXIMUM_MTU_SIZE};
	CCTimeType now = 0;
	uint32_t nextDatagramNumber = 0;
	uint32_t nextMessageNumber = 0;

	void SetUp() override
	{
		// ReliabilityLayer stamps arrivals with the real clock; anchor to it
		// (see ReliabilityLayerBlackHoleTests).
		now = GetTimeUS();
		layer.SetEncryptionMode(EncryptionMode::Plaintext);
		layer.Reset(true, MAXIMUM_MTU_SIZE);
		layer.SetTimeoutTime(1'000'000);
	}

	// One reliable ordered message on channel 0 in one datagram, in the layer's wire format
	// (DatagramHeaderFormat::Serialize, WriteToBitStreamFromInternalPacket).
	void Deliver(uint32_t orderingIndex, size_t bytes)
	{
		std::vector<unsigned char> data(bytes, 0x5A);
		data[0] = 200; // clear of internal message ids

		BitStream b;
		b.Write(true); // isValid
		b.Write(false); // isACK
		b.Write(false); // isNAK
		b.Write(false); // isPacketPair
		b.Write(false); // isContinuousSend
		b.Write(false); // needsBAndAs
		b.AlignWriteToByteBoundary();
#if INCLUDE_TIMESTAMP_WITH_DATAGRAMS == 1
		b.Write((MafiaNet::TimeMS) 0);
#endif
		b.Write(DatagramSequenceNumberType(nextDatagramNumber++));

		b.AlignWriteToByteBoundary();
		const unsigned char wireReliability = (unsigned char) Reliability::ReliableOrdered;
		b.WriteBits(&wireReliability, 3, true);
		b.Write(false); // hasSplitPacket
		b.Write(false); // resplitCopy
		b.AlignWriteToByteBoundary();
		const uint16_t bits = (uint16_t) (data.size() * 8);
		b.WriteAlignedVar16((const char *) &bits);
		b.Write(uint24_t(nextMessageNumber++));
		b.AlignWriteToByteBoundary();
		b.Write(uint24_t(orderingIndex));
		const unsigned char channel = 0;
		b.WriteAlignedVar8((const char *) &channel);
		b.WriteAlignedBytes(data.data(), (unsigned int) data.size());

		std::vector<char> datagram(b.GetData(), b.GetData() + b.GetNumberOfBytesUsed());
		layer.HandleSocketReceiveFromConnectedPlayer(datagram.data(), (unsigned int) datagram.size(),
		                                             remote, handlers, MAXIMUM_MTU_SIZE, &socket, &rnr, now, updateBitStream);
		now += 10000;
		layer.Update(&socket, remote, MAXIMUM_MTU_SIZE, now, 0, handlers, &rnr, updateBitStream);
	}

	size_t Drain()
	{
		size_t messages = 0;
		unsigned char *data;
		while (layer.Receive(&data) > 0)
		{
			++messages;
			std::free(data);
		}
		return messages;
	}
};
} // namespace reliability_layer_ordering_backlog_tests_detail

using namespace reliability_layer_ordering_backlog_tests_detail;

TEST_F(OrderingBacklogFixture, MessagesInOrderAreDeliveredAndLeaveNoBacklog)
{
	// Harness check: the hand-built format is what the layer parses.
	for (uint32_t index = 0; index < 5; ++index)
	{
		Deliver(index, 100);
	}
	EXPECT_EQ(5u, Drain());
	EXPECT_EQ(0u, layer.GetReceiveBacklogBytes());
}

// An ordered message is held until every one before it arrived, and the remote decides whether one
// ever does. Past the limit the connection ends.
TEST_F(OrderingBacklogFixture, MessagesWaitingForOneThatNeverArrivesEndTheConnectionAtTheLimit)
{
	layer.SetReceiveBacklogLimit(64 * 1024);
	for (uint32_t index = 1; index < 200 && !layer.IsDeadConnection(); ++index)
	{
		Deliver(index, 1000); // never index 0
		EXPECT_LE(layer.GetReceiveBacklogBytes(), 64u * 1024);
	}
	EXPECT_TRUE(layer.IsDeadConnection());
	EXPECT_EQ(0u, Drain());
	EXPECT_GT(layer.GetReceiveBacklogBytes(), 32u * 1024) << "ended long before the limit";
}

TEST_F(OrderingBacklogFixture, TheBacklogIsReleasedWhenTheMissingMessageArrives)
{
	for (uint32_t index = 1; index <= 5; ++index)
	{
		Deliver(index, 1000);
	}
	EXPECT_EQ(0u, Drain());
	EXPECT_GE(layer.GetReceiveBacklogBytes(), 5u * 1000);

	Deliver(0, 1000);
	EXPECT_EQ(6u, Drain());
	EXPECT_EQ(0u, layer.GetReceiveBacklogBytes());
	EXPECT_FALSE(layer.IsDeadConnection());
}

// Two messages with one ordering index are both held; the second is dropped when the first is
// delivered, and leaves the backlog too.
TEST_F(OrderingBacklogFixture, AHeldMessageDroppedAsAlreadyDeliveredLeavesTheBacklog)
{
	Deliver(1, 1000);
	Deliver(1, 1000);
	Deliver(2, 1000);
	EXPECT_EQ(0u, Drain());

	Deliver(0, 1000);
	EXPECT_EQ(3u, Drain());
	EXPECT_EQ(0u, layer.GetReceiveBacklogBytes());
}
