/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Hostile split-packet fragments against a connected ReliabilityLayer.
 *
 *  Every field of a fragment header (fragment count, index, id, bit length)
 *  comes from the remote. These tests hand-build datagrams in the wire format
 *  so they can send what an honest sender never would. The overflow cases are
 *  only guaranteed to fail loudly under the asan preset; in a plain build they
 *  check that the message is still reassembled exactly and the layer keeps
 *  working.
 */

#include <gtest/gtest.h>
#include <cstdlib>

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include "mafianet/bit_stream.h"
#include "mafianet/get_time.h"
#include "mafianet/mtu_size.h"
#include "mafianet/packet_priority.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/rand.h"
#include "mafianet/reliability_layer.h"
#include "mafianet/socket2.h"

#include "ReliabilityLayerPair.h"

using namespace MafiaNet;

namespace reliability_layer_split_packet_tests_detail
{
struct NullSocket : public RakNetSocket2
{
	RNS2SendResult Send(RNS2_SendParameters *sendParameters) override
	{
		return sendParameters->length;
	}
};

struct Fragment
{
	uint32_t count;
	uint16_t id;
	uint32_t index;
	std::vector<unsigned char> data;
	uint16_t bitLength; // 0 means data.size() * 8
};

class SplitPacketFixture : public ::testing::Test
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

	void SetUp() override
	{
		// ReliabilityLayer stamps arrivals with the real clock; anchor to it
		// (see ReliabilityLayerBlackHoleTests).
		now = GetTimeUS();
		// The datagrams below are written in clear: mode Plaintext, or the layer
		// (mode Required, no keys) would drop them all.
		layer.SetEncryptionMode(EncryptionMode::Plaintext);
		layer.Reset(true, MAXIMUM_MTU_SIZE);
		layer.SetTimeoutTime(1'000'000);
	}

	// One unreliable split fragment in one datagram, in the layer's wire
	// format (DatagramHeaderFormat::Serialize, WriteToBitStreamFromInternalPacket).
	void Deliver(const Fragment &f)
	{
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
		const unsigned char reliability = (unsigned char) MafiaNet::Reliability::Unreliable;
		b.WriteBits(&reliability, 3, true);
		b.Write(true); // hasSplitPacket
		b.AlignWriteToByteBoundary();
		const uint16_t bits = f.bitLength ? f.bitLength : (uint16_t) (f.data.size() * 8);
		b.WriteAlignedVar16((const char *) &bits);
		b.AlignWriteToByteBoundary();
		b.WriteAlignedVar32((const char *) &f.count);
		b.WriteAlignedVar16((const char *) &f.id);
		b.WriteAlignedVar32((const char *) &f.index);
		b.WriteAlignedBytes(f.data.data(), (unsigned int) f.data.size());

		std::vector<char> datagram(b.GetData(), b.GetData() + b.GetNumberOfBytesUsed());
		layer.HandleSocketReceiveFromConnectedPlayer(datagram.data(), (unsigned int) datagram.size(),
		                                             remote, handlers, MAXIMUM_MTU_SIZE, &socket, &rnr, now, updateBitStream);
		now += 10000;
		layer.Update(&socket, remote, MAXIMUM_MTU_SIZE, now, 0, handlers, &rnr, updateBitStream);
	}

	std::vector<std::vector<unsigned char>> Drain()
	{
		std::vector<std::vector<unsigned char>> messages;
		unsigned char *data;
		BitSize_t bits;
		while ((bits = layer.Receive(&data)) > 0)
		{
			messages.emplace_back(data, data + BITS_TO_BYTES(bits));
			std::free(data);
		}
		return messages;
	}

	static std::vector<unsigned char> Bytes(unsigned char seed, size_t n)
	{
		std::vector<unsigned char> v(n);
		v[0] = 200; // clear of internal message ids
		for (size_t i = 1; i < n; ++i)
		{
			v[i] = (unsigned char) (seed + i);
		}
		return v;
	}

	static std::vector<unsigned char> Concat(const std::vector<unsigned char> &a, const std::vector<unsigned char> &b)
	{
		std::vector<unsigned char> out(a);
		out.insert(out.end(), b.begin(), b.end());
		return out;
	}

	// An honest two-fragment message; proves the layer still works.
	void ExpectHonestMessageDelivered(uint16_t id)
	{
		const std::vector<unsigned char> first = Bytes(1, 8), second = Bytes(50, 8);
		Deliver({2, id, 0, first, 0});
		Deliver({2, id, 1, second, 0});
		const auto messages = Drain();
		ASSERT_EQ(1u, messages.size());
		EXPECT_EQ(Concat(first, second), messages[0]);
	}
};
} // namespace reliability_layer_split_packet_tests_detail

using namespace reliability_layer_split_packet_tests_detail;

TEST_F(SplitPacketFixture, HonestFragmentsReassembleInAnyOrder)
{
	// Harness check: the hand-built format is what the layer parses.
	const std::vector<unsigned char> a = Bytes(1, 8), b = Bytes(2, 8), c = Bytes(3, 5);
	Deliver({3, 4, 2, c, 0});
	Deliver({3, 4, 0, a, 0});
	EXPECT_TRUE(Drain().empty());
	Deliver({3, 4, 1, b, 0});
	const auto messages = Drain();
	ASSERT_EQ(1u, messages.size());
	EXPECT_EQ(Concat(Concat(a, b), c), messages[0]);
}

namespace reliability_layer_split_packet_tests_detail
{
// Built over memory holding 1 in every word, as a reused heap block or stack frame may: any member the
// layer leaves uninitialised reads 1.
class SplitPacketOverUsedMemory : public SplitPacketFixture
{
public:
	static void *operator new(std::size_t size)
	{
		void *p = ::operator new(size);
		std::fill_n(static_cast<unsigned int *>(p), size / sizeof(unsigned int), 1u);
		return p;
	}

	static void operator delete(void *p) { ::operator delete(p); }
};
} // namespace reliability_layer_split_packet_tests_detail

using namespace reliability_layer_split_packet_tests_detail;

// ID_DOWNLOAD_PROGRESS is off until SetSplitMessageProgressInterval() asks for it. The interval was left
// uninitialised, so a layer whose memory held 1 there sent a progress message after every fragment, and
// the receiver got that message ahead of the one it was sent.
TEST_F(SplitPacketOverUsedMemory, ReportsNoDownloadProgressUnlessAskedTo)
{
	const std::vector<unsigned char> a = Bytes(1, 8), b = Bytes(2, 8), c = Bytes(3, 5);
	Deliver({3, 13, 0, a, 0});
	Deliver({3, 13, 1, b, 0});
	Deliver({3, 13, 2, c, 0});
	const auto messages = Drain();
	ASSERT_EQ(1u, messages.size()) << "first byte " << (messages.empty() ? 0u : (unsigned) messages[0][0]);
	EXPECT_EQ(Concat(Concat(a, b), c), messages[0]);
}

TEST_F(SplitPacketFixture, HugeClaimedFragmentCountAllocatesNothingUpFront)
{
	// Used to preallocate one pointer per claimed fragment: 32 GB here.
	Deliver({0xFFFFFFFFu, 1, 0, Bytes(9, 8), 0});
	EXPECT_TRUE(Drain().empty());
	ExpectHonestMessageDelivered(2);
}

TEST_F(SplitPacketFixture, FragmentDisagreeingWithTheFirstOnCountIsRejected)
{
	// Index 999 is valid for the count this fragment claims, but not for the
	// message's real count of 2: it used to be written past the fragment table.
	const std::vector<unsigned char> first = Bytes(1, 8), second = Bytes(50, 8);
	Deliver({2, 7, 0, first, 0});
	Deliver({1000, 7, 999, Bytes(99, 8), 0});
	EXPECT_TRUE(Drain().empty());
	Deliver({2, 7, 1, second, 0});
	const auto messages = Drain();
	ASSERT_EQ(1u, messages.size());
	EXPECT_EQ(Concat(first, second), messages[0]);
}

TEST_F(SplitPacketFixture, NonFinalFragmentThatIsNotWholeBytesIsRejected)
{
	// Reassembly copies fragments at byte offsets; a 12-bit first fragment
	// made the copies run a byte past the buffer sized from the bit total.
	Deliver({2, 9, 0, Bytes(1, 2), 12});
	Deliver({2, 9, 1, Bytes(2, 1), 0});
	EXPECT_TRUE(Drain().empty());
	ExpectHonestMessageDelivered(10);
}

TEST_F(SplitPacketFixture, FinalFragmentMayEndMidByte)
{
	const std::vector<unsigned char> first = Bytes(1, 8);
	const std::vector<unsigned char> last = {0xA0};
	Deliver({2, 11, 0, first, 0});
	Deliver({2, 11, 1, last, 3}); // 3 bits
	const auto messages = Drain();
	ASSERT_EQ(1u, messages.size());
	ASSERT_EQ(9u, messages[0].size());
	EXPECT_TRUE(std::equal(first.begin(), first.end(), messages[0].begin()));
	EXPECT_EQ(0xA0 & 0xE0, messages[0][8] & 0xE0);
}

TEST_F(SplitPacketFixture, DuplicateFragmentIsIgnored)
{
	const std::vector<unsigned char> first = Bytes(1, 8), second = Bytes(50, 8);
	Deliver({2, 12, 0, first, 0});
	Deliver({2, 12, 0, Bytes(77, 8), 0});
	Deliver({2, 12, 1, second, 0});
	const auto messages = Drain();
	ASSERT_EQ(1u, messages.size());
	EXPECT_EQ(Concat(first, second), messages[0]);
}

// The sender splits into one fragment per datagram-sized slice and holds one pointer per fragment while it
// does. The layer has no fixed cap on the fragment count, so this uses a message of tens of thousands of
// fragments (about 24,000), far more than a small stack buffer would have been sized for.
TEST(ReliabilityLayerSplitPacket, ReassemblesMessageOfTensOfThousandsOfFragments)
{
	MafiaNetTest::ReliabilityLayerPair p; // a sends, b receives

	const size_t kMessageBytes = 32 * 1024 * 1024;
	std::vector<unsigned char> message(kMessageBytes);
	message[0] = 200; // clear of internal message ids
	for (size_t i = 1; i < message.size(); ++i)
	{
		message[i] = (unsigned char) (i * 31 + 7);
	}
	ASSERT_TRUE(p.a.Send((char *) message.data(), BYTES_TO_BITS((BitSize_t) message.size()), MafiaNet::Priority::Medium,
	                     MafiaNet::Reliability::ReliableOrdered, 0, true, MAXIMUM_MTU_SIZE, p.now, 0));

	std::vector<unsigned char> received;
	for (int tick = 0; tick < 200'000 && received.empty(); ++tick)
	{
		p.now += 10000;
		p.UpdateA();
		p.UpdateB();
		for (std::vector<char> &datagram : p.aSock.sent)
		{
			p.DeliverToB(datagram);
		}
		p.aSock.sent.clear();
		for (std::vector<char> &datagram : p.bSock.sent)
		{
			p.DeliverToA(datagram);
		}
		p.bSock.sent.clear();

		for (std::vector<unsigned char> &m : MafiaNetTest::ReliabilityLayerPair::Drain(p.b))
		{
			received = std::move(m);
		}
	}
	ASSERT_EQ(message.size(), received.size());
	EXPECT_TRUE(message == received);
}

// Three split messages are open in the receiver at once: their datagrams arrive interleaved, in
// reverse, and each one twice. Each message must still come out exactly once and intact. The second
// copy of a datagram is dropped by the reliable-message-number check (hasReceivedPacketQueue) before
// it reaches the split-channel map; SplitPacketSort::Add's own duplicate rejection is covered by
// SplitPacketFixture.DuplicateFragmentIsIgnored.
TEST(ReliabilityLayerSplitPacket, ReassemblesInterleavedSplitsWithReorderedAndDuplicatedDatagrams)
{
	MafiaNetTest::ReliabilityLayerPair p; // a sends, b receives

	const size_t kSizes[3] = {5000, 7000, 9000};
	std::vector<std::vector<unsigned char>> messages;
	for (size_t m = 0; m < 3; ++m)
	{
		std::vector<unsigned char> message(kSizes[m]);
		message[0] = 200; // clear of internal message ids
		for (size_t i = 1; i < message.size(); ++i)
		{
			message[i] = (unsigned char) (m * 101 + i * 13 + (i >> 8));
		}
		messages.push_back(message);
	}

	// Capture each message's datagrams on their own. The sender's window is one datagram until it
	// is acked, so b plays the acking receiver here; it is reset before the real delivery below.
	std::vector<std::vector<std::vector<char>>> datagramsOf(3);
	for (size_t m = 0; m < 3; ++m)
	{
		ASSERT_TRUE(p.a.Send((char *) messages[m].data(), BYTES_TO_BITS((BitSize_t) messages[m].size()), MafiaNet::Priority::Medium,
		                     MafiaNet::Reliability::Reliable, 0, true, MAXIMUM_MTU_SIZE, p.now, 0));
		size_t got = 0;
		for (int tick = 0; tick < 1000 && got == 0; ++tick)
		{
			p.now += 10000;
			p.UpdateA();
			p.UpdateB();
			for (std::vector<char> &datagram : p.aSock.sent)
			{
				datagramsOf[m].push_back(datagram);
				p.DeliverToB(datagram);
			}
			p.aSock.sent.clear();
			for (std::vector<char> &datagram : p.bSock.sent)
			{
				p.DeliverToA(datagram);
			}
			p.bSock.sent.clear();
			got = MafiaNetTest::ReliabilityLayerPair::Drain(p.b).size();
		}
		ASSERT_EQ(1u, got) << "message " << m;
		ASSERT_GE(datagramsOf[m].size(), 3u) << "message " << m << " should span several fragments";
	}

	// Interleave the three messages' datagrams round-robin, then reverse.
	std::vector<std::vector<char>> order;
	for (size_t i = 0;; ++i)
	{
		bool any = false;
		for (size_t m = 0; m < 3; ++m)
		{
			if (i < datagramsOf[m].size())
			{
				order.push_back(datagramsOf[m][i]);
				any = true;
			}
		}
		if (!any)
		{
			break;
		}
	}
	std::reverse(order.begin(), order.end());

	// A fresh receiver: every fragment is new to it.
	p.ResetB();
	std::vector<std::vector<unsigned char>> received;
	for (std::vector<char> &datagram : order)
	{
		for (int copy = 0; copy < 2; ++copy)
		{
			std::vector<char> bytes = datagram;
			p.DeliverToB(bytes);
		}
		for (std::vector<unsigned char> &m : MafiaNetTest::ReliabilityLayerPair::Drain(p.b))
		{
			received.push_back(std::move(m));
		}
	}
	for (int tick = 0; tick < 10; ++tick)
	{
		p.now += 10000;
		p.UpdateB();
		for (std::vector<unsigned char> &m : MafiaNetTest::ReliabilityLayerPair::Drain(p.b))
		{
			received.push_back(std::move(m));
		}
	}

	ASSERT_EQ(3u, received.size());
	std::sort(received.begin(), received.end(), [](const std::vector<unsigned char> &l, const std::vector<unsigned char> &r)
	          { return l.size() < r.size(); });
	for (size_t m = 0; m < 3; ++m)
	{
		EXPECT_TRUE(messages[m] == received[m]) << "message " << m;
	}
}

// Fragments of messages that never complete are held for as long as the connection lasts, and the
// remote decides how many there are. Past the limit the connection ends.
TEST_F(SplitPacketFixture, FragmentsOfMessagesNeverCompletedEndTheConnectionAtTheLimit)
{
	layer.SetReceiveBacklogLimit(64 * 1024);
	const std::vector<unsigned char> part = Bytes(1, 1000);
	for (uint16_t id = 0; id < 200 && !layer.IsDeadConnection(); ++id)
	{
		Deliver({2, id, 0, part, 0}); // the first half, never the second
		EXPECT_LE(layer.GetReceiveBacklogBytes(), 64u * 1024);
	}
	EXPECT_TRUE(layer.IsDeadConnection());
	EXPECT_GT(layer.GetReceiveBacklogBytes(), 32u * 1024) << "ended long before the limit";
}

// A fragment of one byte is kept in far more than a byte: that is counted too, or the limit would
// stop a megabyte of fragments at a hundred megabytes of memory.
TEST_F(SplitPacketFixture, TheBacklogCountsWhatAFragmentIsKeptIn)
{
	layer.SetReceiveBacklogLimit(64 * 1024);
	const std::vector<unsigned char> part(1, 200);
	for (uint16_t id = 0; id < 100; ++id)
	{
		Deliver({2, id, 0, part, 0});
	}
	EXPECT_GE(layer.GetReceiveBacklogBytes(), 100u * 64);

	for (uint16_t id = 100; id < 4000 && !layer.IsDeadConnection(); ++id)
	{
		Deliver({2, id, 0, part, 0});
	}
	EXPECT_TRUE(layer.IsDeadConnection());
}

TEST_F(SplitPacketFixture, MessagesThatCompleteLeaveNoBacklog)
{
	layer.SetReceiveBacklogLimit(64 * 1024);
	const std::vector<unsigned char> part = Bytes(1, 1000);
	size_t delivered = 0;
	for (uint16_t id = 0; id < 200; ++id)
	{
		Deliver({2, id, 0, part, 0});
		Deliver({2, id, 1, part, 0});
		delivered += Drain().size();
	}
	EXPECT_EQ(200u, delivered);
	EXPECT_EQ(0u, layer.GetReceiveBacklogBytes());
	EXPECT_FALSE(layer.IsDeadConnection());
}

TEST_F(SplitPacketFixture, NoLimitHoldsWhateverArrives)
{
	layer.SetReceiveBacklogLimit(0);
	const std::vector<unsigned char> part = Bytes(1, 1000);
	for (uint16_t id = 0; id < 200; ++id)
	{
		Deliver({2, id, 0, part, 0});
	}
	EXPECT_FALSE(layer.IsDeadConnection());
	EXPECT_GE(layer.GetReceiveBacklogBytes(), 200u * 1000);
}

TEST_F(SplitPacketFixture, AResetLayerStartsWithNoBacklogAndItsLimit)
{
	EXPECT_EQ(ReliabilityLayer::DEFAULT_RECEIVE_BACKLOG_LIMIT, layer.GetReceiveBacklogLimit());
	EXPECT_EQ(64u * 1024 * 1024, layer.GetReceiveBacklogLimit());
	layer.SetReceiveBacklogLimit(64 * 1024);
	Deliver({2, 1, 0, Bytes(1, 1000), 0});
	EXPECT_GT(layer.GetReceiveBacklogBytes(), 0u);
	layer.Reset(true, MAXIMUM_MTU_SIZE);
	EXPECT_EQ(0u, layer.GetReceiveBacklogBytes());
	EXPECT_EQ(64u * 1024, layer.GetReceiveBacklogLimit());
}
