/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Acknowledgements between two ReliabilityLayers on simulated time: the round-trip
 *  sample an ack carries, ack ranges reaching behind the datagram history, the room a
 *  data datagram keeps to carry acks, and the ack hold against the retransmission timeout.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <random>
#include <vector>

#include "ReliabilityLayerPair.h"

#include "mafianet/message_identifiers.h"
#include "mafianet/range_list.h"
#include "mafianet/statistics.h"

using namespace MafiaNet;
using MafiaNetTest::SimulatedClockPair;

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL == 1 && INCLUDE_TIMESTAMP_WITH_DATAGRAMS == 0 && CC_TIME_TYPE_BYTES == 8

static bool IsAckDatagram(const std::vector<char> &datagram)
{
	return !datagram.empty() && (datagram[0] & 0xC0) == 0xC0;
}

static bool IsDataDatagram(const std::vector<char> &datagram)
{
	return !datagram.empty() && (datagram[0] & 0x80) != 0 && (datagram[0] & 0x60) == 0;
}

// A data datagram carrying acknowledgements (its header's hasAcks bit).
static bool CarriesAcks(const std::vector<char> &datagram)
{
	return IsDataDatagram(datagram) && (datagram[0] & 0x02) != 0;
}

static DatagramSequenceNumberType DatagramNumberOf(const std::vector<char> &datagram)
{
	BitStream bs((unsigned char *) datagram.data(), (unsigned int) datagram.size(), false);
	bs.IgnoreBytes(1);
	DatagramSequenceNumberType number;
	EXPECT_TRUE(bs.Read(number));
	return number;
}

// An ACK datagram as a peer writes it: the ack delay in 32 microsecond units and, unless it is 0xFFFF (no
// sample), the datagram it was measured for, then the ranges.
static std::vector<char> AckDatagram(uint16_t packedDelay, DatagramSequenceNumberType sampleDatagram,
                                     const std::vector<std::pair<uint32_t, uint32_t>> &ranges)
{
	BitStream bs;
	bs.Write(true); // isValid
	bs.Write(true); // isACK
	bs.Write(false); // hasBAndAS
	bs.AlignWriteToByteBoundary();
	bs.Write(packedDelay);
	if (packedDelay != 0xFFFF)
	{
		bs.Write(sampleDatagram);
	}
	RangeList<DatagramSequenceNumberType> list;
	for (const auto &range : ranges)
	{
		for (uint32_t number = range.first; number <= range.second; ++number)
		{
			list.Insert(DatagramSequenceNumberType(number));
		}
	}
	list.Serialize(&bs, BYTES_TO_BITS(MAXIMUM_MTU_SIZE), false);
	return std::vector<char>(bs.GetData(), bs.GetData() + bs.GetNumberOfBytesUsed());
}

static void SendReliable(ReliabilityLayer &layer, CCTimeType now, unsigned bytes = 100)
{
	std::vector<char> payload(bytes, 0);
	payload[0] = (char) ID_USER_PACKET_ENUM;
	ASSERT_TRUE(layer.Send(payload.data(), BYTES_TO_BITS(bytes), Priority::High, Reliability::Reliable, 0, true, MAXIMUM_MTU_SIZE, now, 0));
}

static unsigned MessagesAwaitingAck(ReliabilityLayer &layer)
{
	RakNetStatistics stats;
	return layer.GetStatistics(&stats)->messagesInResendBuffer;
}

// Only the datagram the ack delay was measured for gives a round-trip sample: the older one acknowledged with it
// waited 15 ms longer at the receiver than the delay says, which would have made the RTT, and the retransmission
// timeout, much larger than the 2 ms path.
TEST(ReliabilityLayerAcks, RttSampleComesOnlyFromTheDatagramTheDelayWasMeasuredFor)
{
	SimulatedClockPair p;
	p.UpdateA();
	p.UpdateB();
	p.now += 1000;
	SendReliable(p.a, p.now);
	p.UpdateA();
	ASSERT_EQ(p.aSock.sent.size(), 1u);
	p.now += 1000;
	p.DeliverToB(p.aSock.sent[0]);
	p.now += 14000;
	SendReliable(p.a, p.now);
	p.UpdateA();
	ASSERT_EQ(p.aSock.sent.size(), 2u);
	p.now += 1000;
	p.DeliverToB(p.aSock.sent[1]);
	// b holds both acknowledgements until the first has waited about 20 ms, then sends them alone.
	while (p.bSock.sent.empty())
	{
		p.now += 1000;
		p.UpdateB();
	}
	ASSERT_EQ(p.bSock.sent.size(), 1u);
	ASSERT_TRUE(IsAckDatagram(p.bSock.sent[0]));
	p.now += 1000;
	p.DeliverToA(p.bSock.sent[0]);
	EXPECT_EQ(MessagesAwaitingAck(p.a), 0u);
	// One sample of the 7 ms the newer one took, hold included, being the first (RFC 9002 5.3): 2 x 7 + 4 x 7 + 30 ms
	// margin + 50 ms the peer may hold an ack (20 ms, then up to one manual update interval). The older took 22 ms.
	EXPECT_LE(p.a.GetRetransmissionTimeoutForTesting(), 6 * 8000u + 30000u + 50000u);
}

// One reliable datagram a time from a, acknowledged \a rtt later by a peer that reports a delay of \a reported.
static void Exchange(SimulatedClockPair &p, CCTimeType rtt, CCTimeType reported)
{
	p.now += 1000;
	SendReliable(p.a, p.now);
	p.UpdateA();
	ASSERT_EQ(p.aSock.sent.size(), 1u);
	const DatagramSequenceNumberType number = DatagramNumberOf(p.aSock.sent[0]);
	p.aSock.sent.clear();
	p.now += rtt;
	auto ack = AckDatagram(static_cast<uint16_t>(reported >> 5), number, {{number.val, number.val}});
	p.DeliverToA(ack);
	ASSERT_EQ(MessagesAwaitingAck(p.a), 0u);
}

// A peer that always overstates its delay, by less than the datagram has been away, does not pull the estimate below
// the path's round trip: the timeout stays at least twice that, its margin and the peer's hold.
TEST(ReliabilityLayerAcks, AnOverstatedAckDelayCannotPullTheEstimateBelowThePath)
{
	for (const CCTimeType reported : {39000u, 41000u, 2'000'000u})
	{
		SCOPED_TRACE(testing::Message() << "reported delay " << reported);
		SimulatedClockPair p;
		p.UpdateA();
		for (unsigned i = 0; i < 300; ++i)
		{
			Exchange(p, 40000, reported);
		}
		EXPECT_GE(p.a.GetRetransmissionTimeoutForTesting(), 2 * 40000u + 30000u + 50000u);
	}
}

// An honest hold is taken out of the estimate: 15 ms held on a 40 ms path, once an acknowledgement that was not held
// has shown the path's round trip.
TEST(ReliabilityLayerAcks, AnHonestAckDelayIsTakenOutOfTheEstimate)
{
	SimulatedClockPair p;
	p.UpdateA();
	Exchange(p, 40000, 0);
	for (unsigned i = 0; i < 200; ++i)
	{
		Exchange(p, 55000, 15000);
	}
	EXPECT_LE(p.a.GetRetransmissionTimeoutForTesting(), 2 * 41000u + 30000u + 50000u);
}

// An acknowledgement that reports no delay (0xFFFF) gives no sample.
TEST(ReliabilityLayerAcks, AnAckWithoutADelayGivesNoSample)
{
	SimulatedClockPair p;
	p.UpdateA();
	const CCTimeType unsampled = p.a.GetRetransmissionTimeoutForTesting();
	Exchange(p, 5000, CCTimeType{0xFFFF} << 5);
	EXPECT_EQ(p.a.GetRetransmissionTimeoutForTesting(), unsampled);
}

// A range reaching back past the datagram history's start (numbers popped from it) is applied from the start,
// and the ranges after it still are.
TEST(ReliabilityLayerAcks, RangeStartingBehindTheHistoryDoesNotSkipTheRest)
{
	SimulatedClockPair p;
	p.UpdateA();
	p.UpdateB();
	// Over DATAGRAM_MESSAGE_ID_ARRAY_LENGTH datagrams, each acknowledged: the history pops its oldest.
	for (unsigned i = 0; i < DATAGRAM_MESSAGE_ID_ARRAY_LENGTH + 100; ++i)
	{
		p.now += 1000;
		SendReliable(p.a, p.now);
		p.UpdateA();
		for (auto &datagram : p.aSock.sent)
		{
			p.DeliverToB(datagram);
		}
		p.aSock.sent.clear();
		p.now += 25000;
		p.UpdateB();
		for (auto &datagram : p.bSock.sent)
		{
			p.DeliverToA(datagram);
		}
		p.bSock.sent.clear();
		ASSERT_EQ(MessagesAwaitingAck(p.a), 0u) << "datagram " << i;
	}
	p.now += 1000;
	SendReliable(p.a, p.now);
	p.UpdateA();
	ASSERT_EQ(p.aSock.sent.size(), 1u);
	const DatagramSequenceNumberType lost = DatagramNumberOf(p.aSock.sent[0]);
	ASSERT_GT(lost.val, (uint32_t) DATAGRAM_MESSAGE_ID_ARRAY_LENGTH + 10);
	ASSERT_EQ(MessagesAwaitingAck(p.a), 1u);
	p.now += 2000;
	auto ack = AckDatagram(0xFFFF, 0, {{0, 5}, {lost.val, lost.val}});
	p.DeliverToA(ack);
	EXPECT_EQ(MessagesAwaitingAck(p.a), 0u);
}

// The datagrams a ReliabilityLayer sends in one update for two messages that together fill a datagram with
// \a secondBytes, with an acknowledgement pending or not. Sets \a carried when one carried acknowledgements.
static size_t DataDatagramsForTwoMessages(unsigned secondBytes, bool ackPending, bool &carried)
{
	SimulatedClockPair p;
	p.UpdateA();
	p.UpdateB();
	p.now += 1000;
	if (ackPending)
	{
		SendReliable(p.b, p.now);
		p.UpdateB();
		for (auto &datagram : p.bSock.sent)
		{
			p.DeliverToA(datagram);
		}
	}
	p.now += 1000;
	std::vector<char> first(50, (char) ID_USER_PACKET_ENUM), second(secondBytes, (char) ID_USER_PACKET_ENUM);
	EXPECT_TRUE(p.a.Send(first.data(), BYTES_TO_BITS((BitSize_t) first.size()), Priority::High, Reliability::Unreliable, 0, true, MAXIMUM_MTU_SIZE, p.now, 0));
	EXPECT_TRUE(p.a.Send(second.data(), BYTES_TO_BITS((BitSize_t) second.size()), Priority::High, Reliability::Unreliable, 0, true, MAXIMUM_MTU_SIZE, p.now, 0));
	p.UpdateA();
	size_t data = 0;
	for (const auto &datagram : p.aSock.sent)
	{
		data += IsDataDatagram(datagram) ? 1 : 0;
		carried = carried || CarriesAcks(datagram);
	}
	return data;
}

// The room the first datagram of an update keeps for acknowledgements never costs a datagram: the message only
// the room would keep out takes it.
TEST(ReliabilityLayerAcks, CarryingAcknowledgementsAddsNoDatagram)
{
	const unsigned largest = ReliabilityLayer::MaxUnfragmentedPayload(MAXIMUM_MTU_SIZE, EncryptionMode::Plaintext, Reliability::Unreliable);
	bool carriedAny = false;
	for (unsigned secondBytes = largest - 50 - 60; secondBytes <= largest - 50; ++secondBytes)
	{
		SCOPED_TRACE(secondBytes);
		bool unused = false, carried = false;
		const size_t without = DataDatagramsForTwoMessages(secondBytes, false, unused);
		const size_t with = DataDatagramsForTwoMessages(secondBytes, true, carried);
		EXPECT_EQ(with, without);
		carriedAny = carriedAny || carried;
	}
	// The smaller second messages left the room, and the acknowledgement rode along.
	EXPECT_TRUE(carriedAny);
}

// One-way reliable traffic on a LAN, the receiver updating every 10 or 16 ms, at each phase, and the sender every
// millisecond, as a peer's network thread wakes for every datagram: the receiver holds each acknowledgement up to
// its 20 ms bound, which the sender's retransmission timeout allows for. Nothing is resent.
TEST(ReliabilityLayerAcks, OneWayTrafficOnALanIsNeverResentWhileAcksAreHeld)
{
	for (const unsigned receiverTick : {10u, 16u})
	{
		for (unsigned phase = 0; phase < receiverTick; ++phase)
		{
			SCOPED_TRACE(testing::Message() << "receiver tick " << receiverTick << " phase " << phase);
			SimulatedClockPair p;

			struct InFlight
			{
				CCTimeType due;
				bool toB;
				std::vector<char> bytes;
			};

			std::deque<InFlight> inFlight;
			constexpr CCTimeType transit = 1000;
			auto collect = [&](MafiaNetTest::CapturingSocket &socket, bool toB)
			{
				for (auto &datagram : socket.sent)
				{
					inFlight.push_back({p.now + transit, toB, std::move(datagram)});
				}
				socket.sent.clear();
			};
			unsigned acksAlone = 0, sent = 0;
			for (unsigned ms = 0; ms < 5000; ++ms)
			{
				p.now += 1000;
				while (!inFlight.empty() && inFlight.front().due <= p.now)
				{
					InFlight datagram = std::move(inFlight.front());
					inFlight.pop_front();
					if (datagram.toB)
					{
						p.DeliverToB(datagram.bytes);
					}
					else
					{
						p.DeliverToA(datagram.bytes);
					}
				}
				if (ms % 16 == 0 && ms < 4900)
				{
					SendReliable(p.a, p.now, 200);
					++sent;
				}
				p.UpdateA();
				if (ms % receiverTick == phase)
				{
					p.UpdateB();
					for (const auto &datagram : p.bSock.sent)
					{
						acksAlone += IsAckDatagram(datagram) ? 1 : 0;
					}
				}
				collect(p.aSock, true);
				collect(p.bSock, false);
			}
			RakNetStatistics stats;
			p.a.GetStatistics(&stats);
			EXPECT_GT(acksAlone, 50u);
			EXPECT_EQ(stats.runningTotal[USER_MESSAGE_BYTES_RESENT], 0u);
			EXPECT_EQ(SimulatedClockPair::Drain(p.b).size(), sent);
		}
	}
}

// A receiver its application updates only every ReliabilityLayer::kMaxManualUpdateIntervalMs, the longest interval
// RunUpdateCycle() documents, holds an acknowledgement up to 20 ms and then one whole interval: what the sender's
// retransmission timeout adds for the hold covers the longest seen, without its 30 ms margin, and nothing is resent.
TEST(ReliabilityLayerAcks, TheTimeoutCoversTheHoldAtTheDocumentedManualCadence)
{
	constexpr unsigned interval = ReliabilityLayer::kMaxManualUpdateIntervalMs;
	static_assert(interval == 30, "the interval peer_interface.h documents");
	CCTimeType longestHold = 0;
	for (unsigned phase = 0; phase < interval; ++phase)
	{
		SCOPED_TRACE(testing::Message() << "phase " << phase);
		SimulatedClockPair p;
		// 1 ms each way.
		std::vector<std::vector<char>> toA, toB;
		CCTimeType oldestHeldSince = 0;
		for (unsigned ms = 0; ms < 8000; ++ms)
		{
			p.now += 1000;
			for (auto &datagram : toB)
			{
				if (oldestHeldSince == 0)
				{
					oldestHeldSince = p.now;
				}
				p.DeliverToB(datagram);
			}
			for (auto &datagram : toA)
			{
				p.DeliverToA(datagram);
			}
			toA.clear();
			toB.clear();
			if (ms % 16 == 0 && ms < 7900)
			{
				SendReliable(p.a, p.now, 200);
			}
			p.UpdateA();
			toB.swap(p.aSock.sent);
			if (ms % interval != phase)
			{
				continue;
			}
			p.UpdateB();
			toA.swap(p.bSock.sent);
			if (!toA.empty())
			{
				ASSERT_TRUE(IsAckDatagram(toA[0]));
				longestHold = std::max(longestHold, p.now - oldestHeldSince);
				oldestHeldSince = 0;
			}
		}
		RakNetStatistics stats;
		p.a.GetStatistics(&stats);
		EXPECT_EQ(stats.runningTotal[USER_MESSAGE_BYTES_RESENT], 0u);
		EXPECT_EQ(stats.messagesInResendBuffer, 0u);
		// No sample is under the 2 ms path: the timeout is at least 2 x 2 ms, the 30 ms margin and what it allows the hold.
		EXPECT_GE(p.a.GetRetransmissionTimeoutForTesting(), 2 * 2000u + 30000u + longestHold);
	}
	EXPECT_GT(longestHold, 40000u);
}

// Acknowledgements for four full data datagrams go alone at once, for three they wait: one-way bulk traffic does not
// hold its sender's window for the whole hold. Small datagrams, which fill no window, wait whatever their number.
TEST(ReliabilityLayerAcks, FourFullDatagramsAreAcknowledgedAtOnce)
{
	const unsigned full = ReliabilityLayer::MaxUnfragmentedPayload(MAXIMUM_MTU_SIZE, EncryptionMode::Plaintext, Reliability::Reliable);

	struct Case
	{
		unsigned datagrams, bytes;
		size_t acks;
	};

	for (const Case &c : {Case{3, full, 0}, Case{4, full, 1}, Case{9, 400, 0}})
	{
		SCOPED_TRACE(testing::Message() << c.datagrams << " datagrams of " << c.bytes);
		SimulatedClockPair p;
		p.UpdateA();
		p.UpdateB();
		// Acknowledged bursts first, to open a's window over the datagrams below, and traffic from b, whose
		// round-trip samples make its congestion control hold every acknowledgement for 10 ms.
		for (unsigned ms = 0; ms < 1000; ++ms)
		{
			p.now += 1000;
			if (ms % 100 == 0)
			{
				for (unsigned i = 0; i < 12; ++i)
				{
					SendReliable(p.a, p.now, full);
				}
				SendReliable(p.b, p.now);
			}
			p.UpdateA();
			for (auto &datagram : p.aSock.sent)
			{
				p.DeliverToB(datagram);
			}
			p.aSock.sent.clear();
			p.UpdateB();
			for (auto &datagram : p.bSock.sent)
			{
				p.DeliverToA(datagram);
			}
			p.bSock.sent.clear();
		}
		ASSERT_EQ(MessagesAwaitingAck(p.a), 0u);
		// One a millisecond, each updating b, well within the hold.
		size_t acks = 0;
		for (unsigned i = 0; i < c.datagrams; ++i)
		{
			p.now += 1000;
			SendReliable(p.a, p.now, c.bytes);
			p.UpdateA();
			ASSERT_EQ(p.aSock.sent.size(), 1u);
			p.DeliverToB(p.aSock.sent[0]);
			p.aSock.sent.clear();
			p.UpdateB();
			for (const auto &datagram : p.bSock.sent)
			{
				acks += IsAckDatagram(datagram) ? 1 : 0;
			}
			p.bSock.sent.clear();
		}
		EXPECT_EQ(acks, c.acks);
	}
}

// GetDatagramStatistics counts what the socket accepted, of each kind, sent at once or held by the network simulator:
// the acknowledgements the socket refused below are not in it, nor is the data it refused.
TEST(ReliabilityLayerAcks, DatagramsTheSocketRefusesAreNotCounted)
{
	for (const TimeMS extraPing : {0u, 5u})
	{
		SCOPED_TRACE(testing::Message() << "simulated delay " << extraPing);
		SimulatedClockPair p;
		p.b.ApplyNetworkSimulator(0, extraPing, 0);
		p.UpdateA();
		p.UpdateB();
		unsigned refused = 0;
		uint64_t acks = 0, data = 0;
		for (unsigned ms = 0; ms < 2000; ++ms)
		{
			p.now += 1000;
			// One second of data from a alone, which b acknowledges alone, then data both ways.
			if (ms % 50 == 0)
			{
				SendReliable(p.a, p.now);
			}
			if (ms % 50 == 25 && ms >= 1000)
			{
				SendReliable(p.b, p.now);
			}
			// Every other half second, the socket refuses all of it.
			const bool refusing = (ms / 500) % 2 == 1;
			p.bSock.refuse = [&](const std::vector<char> &)
			{
				refused += refusing ? 1 : 0;
				return refusing;
			};
			p.UpdateA();
			for (auto &datagram : p.aSock.sent)
			{
				p.DeliverToB(datagram);
			}
			p.aSock.sent.clear();
			p.UpdateB();
			for (auto &datagram : p.bSock.sent)
			{
				++(IsAckDatagram(datagram) ? acks : data);
				p.DeliverToA(datagram);
			}
			p.bSock.sent.clear();
		}
		DatagramStatistics statistics;
		p.b.GetDatagramStatistics(&statistics);
		EXPECT_GT(refused, 10u);
		EXPECT_GT(acks, 5u);
		EXPECT_GT(data, 5u);
		EXPECT_EQ(statistics.sent, acks + data);
		EXPECT_EQ(statistics.ackOnly, acks);
		EXPECT_EQ(statistics.nakOnly, 0u);
	}
}

// Overdue acknowledgements ride on the data the same update sends, not in a datagram of their own just ahead of it.
TEST(ReliabilityLayerAcks, OverdueAcknowledgementsRideOnTheSameUpdatesData)
{
	SimulatedClockPair p;
	p.UpdateA();
	p.UpdateB();
	p.now += 1000;
	SendReliable(p.a, p.now);
	p.UpdateA();
	ASSERT_EQ(p.aSock.sent.size(), 1u);
	p.DeliverToB(p.aSock.sent[0]);
	p.now += 25000;
	SendReliable(p.b, p.now);
	p.UpdateB();
	ASSERT_EQ(p.bSock.sent.size(), 1u);
	EXPECT_TRUE(CarriesAcks(p.bSock.sent[0]));
}

// Both ends send 60 updates a second, at each phase between them, and update as a peer's network thread does:
// for each datagram sent or received, and otherwise after waiting 1 to ReliabilityLayer::kMaxUpdateWaitMs. An
// acknowledgement waits at most 16.7 ms for the next data datagram, less than its hold: hardly any goes alone.
TEST(ReliabilityLayerAcks, BidirectionalGameTrafficCarriesItsAcknowledgements)
{
	unsigned acksAlone = 0, total = 0;
	std::mt19937 random(218);
	std::uniform_int_distribution<unsigned> wait(1, ReliabilityLayer::kMaxUpdateWaitMs);
	for (unsigned phase = 0; phase < 17; ++phase)
	{
		SCOPED_TRACE(testing::Message() << "phase " << phase);
		SimulatedClockPair p;

		struct InFlight
		{
			CCTimeType due;
			bool toB;
			std::vector<char> bytes;
		};

		std::deque<InFlight> inFlight;
		constexpr CCTimeType transit = 1000;
		unsigned nextUpdateA = 0, nextUpdateB = 0;
		auto collect = [&](MafiaNetTest::CapturingSocket &socket, bool toB)
		{
			for (auto &datagram : socket.sent)
			{
				acksAlone += IsAckDatagram(datagram) ? 1 : 0;
				++total;
				inFlight.push_back({p.now + transit, toB, std::move(datagram)});
			}
			socket.sent.clear();
		};
		for (unsigned ms = 0; ms < 3000; ++ms)
		{
			p.now += 1000;
			bool wakeA = ms >= nextUpdateA, wakeB = ms >= nextUpdateB;
			while (!inFlight.empty() && inFlight.front().due <= p.now)
			{
				InFlight datagram = std::move(inFlight.front());
				inFlight.pop_front();
				if (datagram.toB)
				{
					p.DeliverToB(datagram.bytes);
				}
				else
				{
					p.DeliverToA(datagram.bytes);
				}
				(datagram.toB ? wakeB : wakeA) = true;
			}
			// Every 16 or 17 ms, 60 a second.
			if ((ms * 3) % 50 < 3)
			{
				SendReliable(p.a, p.now, 120);
				wakeA = true;
			}
			if (((ms + phase) * 3) % 50 < 3)
			{
				SendReliable(p.b, p.now, 120);
				wakeB = true;
			}
			if (wakeA)
			{
				p.UpdateA();
				nextUpdateA = ms + wait(random);
			}
			if (wakeB)
			{
				p.UpdateB();
				nextUpdateB = ms + wait(random);
			}
			collect(p.aSock, true);
			collect(p.bSock, false);
		}
		RakNetStatistics stats;
		p.a.GetStatistics(&stats);
		EXPECT_EQ(stats.runningTotal[USER_MESSAGE_BYTES_RESENT], 0u);
	}
	ASSERT_GT(total, 5000u);
	EXPECT_LT(acksAlone * 20, total) << acksAlone << " of " << total << " datagrams carried only acknowledgements";
}

#endif
