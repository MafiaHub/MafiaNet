/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  RttMinimum: which acknowledgement delay is taken out of a round trip (RFC 9002 5.3), and how the minimum that
 *  decides it follows the path.
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

#include "mafianet/rtt_minimum.h"

using Minimum = MafiaNet::RttMinimum<uint64_t>;

TEST(RttMinimum, TheFirstRoundTripIsTakenWithItsDelay)
{
	Minimum minimum(1000);
	EXPECT_FALSE(minimum.Get().has_value());
	EXPECT_EQ(minimum.Adjust(0, 50, 20), 50u);
	EXPECT_EQ(minimum.Get(), std::optional<uint64_t>(50));
}

TEST(RttMinimum, ADelayIsTakenOutOnlyDownToTheMinimum)
{
	Minimum minimum(1000);
	minimum.Adjust(0, 40, 0);
	EXPECT_EQ(minimum.Adjust(1, 60, 19), 41u);
	EXPECT_EQ(minimum.Adjust(2, 60, 20), 40u);
	EXPECT_EQ(minimum.Adjust(3, 60, 21), 60u);
	EXPECT_EQ(minimum.Adjust(4, 60, 61), 60u);
	// The minimum is of what was measured, not of what the delays made of it.
	EXPECT_EQ(minimum.Get(), std::optional<uint64_t>(40));
	EXPECT_EQ(minimum.Adjust(5, 30, 10), 30u);
	EXPECT_EQ(minimum.Get(), std::optional<uint64_t>(30));
}

TEST(RttMinimum, IsForgottenAfterOneToTwoIntervals)
{
	Minimum minimum(1000);
	minimum.Adjust(0, 40, 0);
	EXPECT_EQ(minimum.Adjust(1500, 100, 60), 40u);
	EXPECT_EQ(minimum.Adjust(1999, 100, 60), 40u);
	// Taken in the interval [0, 1000): gone at 2000, however late the samples between came.
	EXPECT_EQ(minimum.Adjust(2000, 100, 60), 100u);
	EXPECT_EQ(minimum.Get(), std::optional<uint64_t>(100));
	// A silence of two intervals forgets it at once.
	EXPECT_EQ(minimum.Adjust(4500, 200, 100), 200u);
}

// A sample late in an interval does not move the intervals' boundaries: 20 ms at 0, then 100 ms with 50 ms of delay
// at 19.9 s and 29.8 s, with 10 s intervals. The 20 ms is gone by 20 s.
TEST(RttMinimum, NeverOutlivesTwoIntervals)
{
	Minimum minimum(10'000'000);
	minimum.Adjust(0, 20000, 0);
	EXPECT_EQ(minimum.Adjust(19'900'000, 100'000, 50000), 50000u);
	EXPECT_EQ(minimum.Adjust(29'800'000, 100'000, 50000), 100'000u);
}

TEST(RttMinimum, ExpiresWithoutASample)
{
	Minimum minimum(1000);
	minimum.Adjust(0, 40, 0);
	minimum.Expire(1999);
	EXPECT_EQ(minimum.Get(), std::optional<uint64_t>(40));
	minimum.Expire(2000);
	EXPECT_FALSE(minimum.Get().has_value());
}

TEST(RttMinimum, RestartsFromTheNewestRoundTrip)
{
	Minimum minimum(1000);
	minimum.Adjust(0, 40, 0);
	minimum.Adjust(1, 90, 50);
	minimum.Restart(2);
	EXPECT_EQ(minimum.Get(), std::optional<uint64_t>(90));
	EXPECT_EQ(minimum.Adjust(3, 100, 20), 100u);
}
