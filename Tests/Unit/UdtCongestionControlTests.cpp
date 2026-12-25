/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  What the UDT congestion control takes from acknowledgements: round-trip samples and the peer's arrival rate.
 *  Built only with USE_SLIDING_WINDOW_CONGESTION_CONTROL=0, which no CI job builds.
 */

#include "mafianet/reliability_layer.h"

#include "ReliabilityLayerPair.h"

#include "mafianet/message_identifiers.h"
#include "mafianet/statistics.h"

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL != 1

#include <gtest/gtest.h>

#include <deque>
#include <optional>
#include <utility>
#include <vector>

namespace udt_congestion_control_tests_detail
{
struct Udt : MafiaNet::CCRakNetUDT
{
	using CCRakNetUDT::lastRtt;
	using CCRakNetUDT::lastRttOnIncreaseSendRate;
};
} // namespace udt_congestion_control_tests_detail

using namespace udt_congestion_control_tests_detail;

// An acknowledgement without a sample, as most carry none (ReliabilityLayer::ApplyIncomingAcks), leaves the
// round trip the retransmission timeout comes from as the last sample set it.
TEST(UdtCongestionControl, AcknowledgementWithoutASampleKeepsTheRoundTrip)
{
	Udt udt;
	udt.Init(0, 1000);
	const CCTimeType initial = udt.lastRttOnIncreaseSendRate;
	udt.OnAck(100'000, std::nullopt, 40000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRttOnIncreaseSendRate, initial);
	EXPECT_FALSE(udt.lastRtt.has_value());
	udt.OnAck(110'000, 0, 30000, false, 0, 0, 2000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	udt.OnAck(110'000, std::nullopt, 60000, false, 0, 0, 3000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRttOnIncreaseSendRate, 30000u);
	EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(30000));
}

// As the sliding window (ReportedAckDelayIsTakenOutDownToTheLowestRoundTrip): RFC 9002 5.3.
TEST(UdtCongestionControl, ReportedAckDelayIsTakenOutDownToTheLowestRoundTrip)
{
	struct Case
	{
		CCTimeType roundTrip, reported, expected;
	};

	for (const Case &c : {Case{40000, 39000, 40000}, Case{40000, 500'000, 40000}, Case{55000, 15000, 40000}, Case{340'000, 300'000, 290'000}})
	{
		SCOPED_TRACE(testing::Message() << c.roundTrip << " less " << c.reported);
		Udt udt;
		udt.Init(0, 1000);
		udt.SetPeerMaxAckDelay(50000);
		udt.OnAck(100'000, 0, 40000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
		udt.OnAck(200'000, c.reported, c.roundTrip, false, 0, 0, 2000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
		EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(c.expected));
		EXPECT_EQ(udt.lastRttOnIncreaseSendRate, c.expected);
	}
}

TEST(UdtCongestionControl, TheLowestRoundTripExpiresWhenThePathGetsLonger)
{
	Udt udt;
	udt.Init(0, 1000);
	udt.SetPeerMaxAckDelay(50000);
	udt.OnAck(100'000, 0, 20000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	udt.OnAck(200'000, 50000, 100'000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(50000));
	udt.OnAck(21'000'000, 50000, 100'000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(100'000));
}

// Both ends always have more to send than their bandwidth limit lets out, in messages that leave a datagram room for
// acknowledgements, so that hardly any goes alone: they carry the arrival rate UDT waits for, and it leaves slow start
// at the first loss.
TEST(UdtCongestionControl, SustainedTrafficBothWaysLeavesSlowStartOnLoss)
{
	MafiaNetTest::SimulatedClockPair p;

	struct InFlight
	{
		CCTimeType due;
		bool toB;
		std::vector<char> bytes;
	};

	std::deque<InFlight> inFlight;
	std::vector<char> payload(1000, (char) ID_USER_PACKET_ENUM);
	unsigned acksAlone = 0, datagrams = 0, lost = 0;
	bool asksForRate[2] = {}; // needsBAndAs in the header of a's and b's last data datagram: it is in slow start
	auto queued = [](MafiaNet::ReliabilityLayer &layer)
	{
		MafiaNet::RakNetStatistics statistics;
		return layer.GetStatistics(&statistics)->messageInSendBuffer[(int) MafiaNet::Priority::High];
	};
	auto run = [&](unsigned ms, bool lossy)
	{
		for (unsigned t = 0; t < ms; ++t)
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
			MafiaNetTest::SimulatedClockPair::Drain(p.a);
			MafiaNetTest::SimulatedClockPair::Drain(p.b);
			for (auto *layer : {&p.a, &p.b})
			{
				while (queued(*layer) < 20)
				{
					ASSERT_TRUE(layer->Send(payload.data(), BYTES_TO_BITS((MafiaNet::BitSize_t) payload.size()), MafiaNet::Priority::High, MafiaNet::Reliability::Reliable, 0, true, MAXIMUM_MTU_SIZE, p.now, 0));
				}
			}
			constexpr unsigned bitsPerSecond = 8 * 1000 * 1000; // about a datagram a millisecond
			p.a.Update(&p.aSock, p.bAddr, MAXIMUM_MTU_SIZE, p.now, bitsPerSecond, p.handlers, &p.rnr, p.updateBitStream);
			p.b.Update(&p.bSock, p.aAddr, MAXIMUM_MTU_SIZE, p.now, bitsPerSecond, p.handlers, &p.rnr, p.updateBitStream);
			for (const bool toB : {true, false})
			{
				auto &sent = toB ? p.aSock.sent : p.bSock.sent;
				for (auto &datagram : sent)
				{
					if ((datagram[0] & 0xC0) == 0xC0)
					{
						++acksAlone;
					}
					else if ((datagram[0] & 0x20) == 0)
					{
						asksForRate[toB ? 0 : 1] = (datagram[0] & 0x04) != 0;
					}
					++datagrams;
					if (lossy && t % 19 == 0)
					{
						++lost;
					}
					else
					{
						inFlight.push_back({p.now + 5000, toB, std::move(datagram)});
					}
				}
				sent.clear();
			}
		}
	};
	run(300, false);
	EXPECT_TRUE(asksForRate[0]);
	EXPECT_TRUE(asksForRate[1]);
	EXPECT_LT(acksAlone * 50, datagrams) << acksAlone << " of " << datagrams;
	run(100, true);
	EXPECT_GT(lost, 0u);
	EXPECT_FALSE(asksForRate[0]);
	EXPECT_FALSE(asksForRate[1]);
}

#endif
