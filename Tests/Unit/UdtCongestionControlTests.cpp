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
	udt.OnAck(110000, 30000, 40000, false, 0, 0, 2000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	udt.OnAck(110000, std::nullopt, 60000, false, 0, 0, 3000, true, udt.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(udt.lastRttOnIncreaseSendRate, 30000u);
	EXPECT_EQ(udt.lastRtt, std::optional<CCTimeType>(30000));
}

#endif
