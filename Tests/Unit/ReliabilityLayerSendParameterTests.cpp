/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// What ReliabilityLayer::Send does with send parameters that are out of range. In Debug a RakAssert
// stops them first; Release, which ships, repairs them.

#include <gtest/gtest.h>

#include "ReliabilityLayerPair.h"

#include "mafianet/message_identifiers.h"
#include "mafianet/packet_priority.h"
#include "mafianet/statistics.h"

using namespace MafiaNet;

// One past the last priority passed the repair and indexed the per-priority arrays.
TEST(ReliabilityLayerSendParameters, PriorityOnePastTheLastIsSentAsHigh)
{
#ifdef _DEBUG
	GTEST_SKIP() << "RakAssert refuses the priority in Debug";
#else
	MafiaNetTest::ReliabilityLayerPair pair;
	char payload[] = {static_cast<char>(ID_USER_PACKET_ENUM), 1, 2, 3};
	ASSERT_TRUE(pair.a.Send(payload, BYTES_TO_BITS(sizeof(payload)), static_cast<Priority>(NUMBER_OF_PRIORITIES), Reliability::Reliable, 0, true,
	                        MAXIMUM_MTU_SIZE, pair.now, 0));

	RakNetStatistics statistics;
	pair.a.GetStatistics(&statistics);
	EXPECT_EQ(statistics.messageInSendBuffer[static_cast<int>(Priority::High)], 1u);
#endif
}
