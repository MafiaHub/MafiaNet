#include "mafianet/cc_sliding_window.h"

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL == 1
#include <gtest/gtest.h>

TEST(SlidingWindow, RetryAndNewPayloadSpendTheSameCredit)
{
	MafiaNet::CCRakNetSlidingWindow window;
	window.Init(0, 1000);
	window.OnAck(100'000, 0, 100'000, false, 0, 0, 0, true, 0);
	window.Update(100'000, false);
	ASSERT_EQ(window.GetRetransmissionBandwidth(100'000, 0, 5000, true), 1000);
	window.OnSendBytes(100'000, 1200);
	EXPECT_EQ(window.GetTransmissionBandwidth(100'000, 0, 0, true), 0);
	EXPECT_EQ(window.GetRetransmissionBandwidth(100'000, 0, 5000, true), 0);
	window.Update(101'000, true);
	EXPECT_EQ(window.GetTransmissionBandwidth(101'000, 1000, 0, true), 0);
	window.Update(111'000, true);
	EXPECT_GT(window.GetTransmissionBandwidth(111'000, 10000, 0, true), 0);
	window.Update(900'000, false);
	EXPECT_EQ(window.GetTransmissionBandwidth(900'000, 789'000, 0, false), 1000);
}

TEST(SlidingWindow, IsolatedRetryKeepsTheWindowWhileAckBlackoutRestartsSlowStart)
{
	MafiaNet::CCRakNetSlidingWindow window;
	window.Init(0, 1000);
	for (unsigned i = 0; i < 10; ++i)
	{
		window.OnAck(100'000, 0, 100'000, false, 0, 0, 0, true, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	const auto before = window.GetCWNDLimit();
	ASSERT_GT(before, 2000u);
	window.OnNAK(101'000, 5);
	window.OnResend(102'000, 102'000);
	EXPECT_EQ(window.GetCWNDLimit(), before);
	window.OnResend(600'000, 600'000);
	EXPECT_EQ(window.GetCWNDLimit(), 1000u);
}

namespace sliding_window_pacing_tests_detail
{
void ReportFrequentGaps(MafiaNet::CCRakNetSlidingWindow &window)
{
	window.Init(0, 1000);
	for (unsigned i = 0; i < 10; ++i)
	{
		window.OnAck(100'000, 0, 100'000, false, 0, 0, 0, true, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	for (unsigned gap = 0; gap < 3; ++gap)
	{
		window.OnNAK(110'000, gap);
	}
	window.OnAck(130'000, 0, 100'000, false, 0, 0, 0, true, window.GetAndIncrementNextDatagramSequenceNumber());
}
} // namespace sliding_window_pacing_tests_detail

using namespace sliding_window_pacing_tests_detail;

TEST(SlidingWindow, FrequentGapsWithRecentAcksHalveTheWindowOncePerFlight)
{
	MafiaNet::CCRakNetSlidingWindow window;
	ReportFrequentGaps(window);
	const auto before = window.GetCWNDLimit();
	ASSERT_GT(before, 2000u);
	window.OnResend(131'000, 131'000);
	EXPECT_EQ(window.GetCWNDLimit(), before / 2);
	window.OnResend(132'000, 132'000);
	EXPECT_EQ(window.GetCWNDLimit(), before / 2);
}

TEST(SlidingWindow, AckBlackoutAfterGapBackoffRestartsTheNextFlightAtOneDatagram)
{
	MafiaNet::CCRakNetSlidingWindow window;
	ReportFrequentGaps(window);
	window.OnResend(131'000, 131'000);
	ASSERT_GT(window.GetCWNDLimit(), 1000u);
	// A later flight has made progress, then ACK feedback stops entirely.
	window.GetAndIncrementNextDatagramSequenceNumber();
	window.OnAck(140'000, 0, 100'000, false, 0, 0, 0, true, window.GetAndIncrementNextDatagramSequenceNumber());
	window.OnResend(600'000, 600'000);
	EXPECT_EQ(window.GetCWNDLimit(), 1000u);
}

TEST(SlidingWindow, TimeoutRecoveryCreditsFreshDatagramBytesUpToHalfThePreviousWindow)
{
	MafiaNet::CCRakNetSlidingWindow window;
	window.Init(0, 1000);
	for (unsigned i = 0; i < 10; ++i)
	{
		window.OnAck(100'000, 0, 100'000, false, 0, 0, 1000, true, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	const auto oldDatagram = window.GetAndIncrementNextDatagramSequenceNumber();
	const auto probe = window.GetAndIncrementNextDatagramSequenceNumber();
	const auto ceiling = window.GetCWNDLimit() / 2;
	window.OnResend(400'000, 400'000);
	ASSERT_EQ(window.GetCWNDLimit(), 1000u);
	window.OnAck(410'000, 0, 320'000, false, 0, 0, 1000, true, oldDatagram);
	EXPECT_EQ(window.GetCWNDLimit(), 1000u);

	// A probe sent during the silence supplies its own bytes of credit.
	window.OnAck(420'000, 0, 100'000, false, 0, 0, 200, true, probe);
	ASSERT_EQ(window.GetCWNDLimit(), 1200u);
	for (unsigned i = 0; i < 3; ++i)
	{
		window.OnNAK(430'000, oldDatagram);
	}
	for (unsigned i = 0; i < 4; ++i)
	{
		window.OnAck(440'000, 0, 100'000, false, 0, 0, 1500, true, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	ASSERT_EQ(window.GetCWNDLimit(), 5200u);
	window.OnAck(445'000, 0, 100'000, false, 0, 0, 300, true, window.GetAndIncrementNextDatagramSequenceNumber());
	EXPECT_EQ(window.GetCWNDLimit(), ceiling);
}

TEST(SlidingWindow, FreshLossDuringTimeoutRecoveryStillReducesTheWindow)
{
	MafiaNet::CCRakNetSlidingWindow window;
	window.Init(0, 1000);
	for (unsigned i = 0; i < 20; ++i)
	{
		window.OnAck(100'000, 0, 100'000, false, 0, 0, 1000, true, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	window.OnResend(400'000, 400'000);
	for (unsigned i = 0; i < 5; ++i)
	{
		window.OnAck(510'000, 0, 100'000, false, 0, 0, 1000, true, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	for (unsigned i = 0; i < 3; ++i)
	{
		window.OnNAK(515'000, window.GetAndIncrementNextDatagramSequenceNumber());
	}
	window.OnAck(530'000, 0, 100'000, false, 0, 0, 1000, true, window.GetAndIncrementNextDatagramSequenceNumber());
	const auto before = window.GetCWNDLimit();
	window.OnResend(531'000, 531'000);
	EXPECT_EQ(window.GetCWNDLimit(), before / 2);
}

TEST(SlidingWindow, StandingDelayReducesTheWindowAndItGrowsAfterTheQueueDrains)
{
	MafiaNet::CCRakNetSlidingWindow window;
	window.Init(0, 1000);
	auto ack = [&](CCTimeType time, CCTimeType rtt)
	{ window.OnAck(time, 0, rtt, false, 0, 0, 0, true, window.GetAndIncrementNextDatagramSequenceNumber()); };
	for (unsigned i = 0; i < 15; ++i)
	{
		ack(100'000, 100'000);
	}
	// End slow start, then present two complete observation windows of inflated RTT.
	window.OnNAK(110'000, 3);
	ack(120'000, 180'000);
	ack(180'000, 180'000);
	const auto before = window.GetCWNDLimit();
	ack(240'000, 180'000);
	ack(241'000, 180'000);
	EXPECT_LT(window.GetCWNDLimit(), before);
	const auto reduced = window.GetCWNDLimit();
	for (unsigned i = 0; i < 10; ++i)
	{
		ack(300'000 + i * 30000, 100'000);
	}
	EXPECT_GT(window.GetCWNDLimit(), reduced);
}
#endif
