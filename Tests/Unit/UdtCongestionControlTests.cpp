/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  The round-trip samples the UDT congestion control takes from acknowledgements. Built only with
 *  USE_SLIDING_WINDOW_CONGESTION_CONTROL=0, which no CI job builds.
 */

#include "mafianet/reliability_layer.h"

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL != 1

#include <gtest/gtest.h>

#include <optional>

namespace udt_congestion_control_tests_detail
{
struct Udt : MafiaNet::CCRakNetUDT
{
	using CCRakNetUDT::lastRtt;
	using CCRakNetUDT::lastRttOnIncreaseSendRate;
};
}
using namespace udt_congestion_control_tests_detail;

// An acknowledgement without a sample, as most carry none (ReliabilityLayer::ApplyIncomingAcks), leaves the
// round trip the retransmission timeout comes from as the last sample set it.
TEST(UdtCongestionControl, AcknowledgementWithoutASampleKeepsTheRoundTrip)
{
	Udt udt;
	udt.Init(0, 1000);
	const CCTimeType initial = udt.lastRttOnIncreaseSendRate;
	udt.OnAck(100000, std::nullopt, 40000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRttOnIncreaseSendRate, initial);
	EXPECT_FALSE(udt.lastRtt.has_value());
	udt.OnAck(110000, 0, 30000, false, 0, 0, 2000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	udt.OnAck(110000, std::nullopt, 60000, false, 0, 0, 3000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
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
	for (const Case &c : {Case{40000, 39000, 40000}, Case{40000, 500000, 40000}, Case{55000, 15000, 40000}, Case{340000, 300000, 290000}})
	{
		SCOPED_TRACE(testing::Message() << c.roundTrip << " less " << c.reported);
		Udt udt;
		udt.Init(0, 1000);
		udt.SetPeerMaxAckDelay(50000);
		udt.OnAck(100000, 0, 40000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
		udt.OnAck(200000, c.reported, c.roundTrip, false, 0, 0, 2000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
		EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(c.expected));
		EXPECT_EQ(udt.lastRttOnIncreaseSendRate, c.expected);
	}
}

TEST(UdtCongestionControl, TheLowestRoundTripExpiresWhenThePathGetsLonger)
{
	Udt udt;
	udt.Init(0, 1000);
	udt.SetPeerMaxAckDelay(50000);
	udt.OnAck(100000, 0, 20000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	udt.OnAck(200000, 50000, 100000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(50000));
	udt.OnAck(21000000, 50000, 100000, false, 0, 0, 1000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(100000));
}

#endif
