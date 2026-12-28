/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// RakPeerInterface::SetMinimumUpdateInterval on the real network thread: how often it updates while datagrams
// keep waking it. The upper bounds hold on a machine of any speed, as a wait is never shorter than asked.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "mafianet/peer_handle.h"
#include "mafianet/peer_interface.h"
#include "mafianet/plugin_interface2.h"

using namespace MafiaNet;

namespace update_interval_live_tests_detail
{
using Clock = std::chrono::steady_clock;

class UpdateCounter final : public PluginInterface2
{
public:
	void UpdateNetworkThread(void) override { ++updates; }

	std::atomic<unsigned> updates{0};
};

struct Measured
{
	unsigned updates;
	double ms;
};
} // namespace update_interval_live_tests_detail

using namespace update_interval_live_tests_detail;

class UpdateIntervalLive : public ::testing::Test
{
protected:
	void SetUp() override
	{
		SocketDescriptor sd(0, "127.0.0.1");
		ASSERT_EQ(server->Startup(1, &sd, 1), RAKNET_STARTED);
		ASSERT_EQ(sender->Startup(1, &sd, 1), RAKNET_STARTED);
		port = server->GetInternalID().GetPort();
		server->AttachPlugin(&counter);
	}

	void TearDown() override { server->DetachPlugin(&counter); }

	// The server's updates over \a duration, with a datagram about every 100 us when \a flood is set. Paced by the
	// clock: a sleep that short lasts 15.6 ms with Windows' default timer resolution, which is no flood.
	Measured Run(std::chrono::milliseconds duration, bool flood)
	{
		const auto start = Clock::now();
		const unsigned before = counter.updates;
		if (!flood)
		{
			std::this_thread::sleep_for(duration);
		}
		for (auto next = start; Clock::now() - start < duration;)
		{
			if (Clock::now() < next)
			{
				std::this_thread::yield();
				continue;
			}
			sender->Ping("127.0.0.1", port, false); // sent at once, by this thread
			next = Clock::now() + std::chrono::microseconds(100);
		}
		const unsigned updates = counter.updates - before;
		return {updates, std::chrono::duration<double, std::milli>(Clock::now() - start).count()};
	}

	UpdateCounter counter;
	Peer server, sender;
	unsigned short port = 0;
};

#if !defined(_WIN32)
TEST_F(UpdateIntervalLive, ByDefaultDatagramsDoNotUpdateMoreThanOnceAMillisecond)
{
	EXPECT_EQ(server->GetMinimumUpdateInterval(), 1000u);
	const Measured flood = Run(std::chrono::milliseconds(500), true);
	EXPECT_GT(flood.updates, 0u);
	EXPECT_LE(flood.updates, flood.ms + 2);
}
#endif

TEST_F(UpdateIntervalLive, TheIntervalCanBeChangedWhileRunning)
{
	server->SetMinimumUpdateInterval(10000);
	Run(std::chrono::milliseconds(50), true);
	const Measured slow = Run(std::chrono::milliseconds(500), true);
	EXPECT_LE(slow.updates, slow.ms / 10 + 2);

	server->SetMinimumUpdateInterval(0);
	EXPECT_EQ(server->GetMinimumUpdateInterval(), 0u);
	Run(std::chrono::milliseconds(50), true);
	const Measured none = Run(std::chrono::milliseconds(500), true);
	EXPECT_GT(none.updates, 2 * slow.updates);
}

TEST_F(UpdateIntervalLive, AnIntervalNeverExceedsTheLongestWait)
{
	server->SetMinimumUpdateInterval(0);
	const Measured none = Run(std::chrono::milliseconds(500), false);
	server->SetMinimumUpdateInterval(1'000'000);
	EXPECT_EQ(server->GetMinimumUpdateInterval(), 10000u);
	// The idle wait counts from the same start: an idle peer updates as often as with no interval, not after 10 ms of
	// interval and then 10 ms of waiting. Compared on this machine, whose timers may turn 10 ms into 15.6 ms.
	const Measured idle = Run(std::chrono::milliseconds(500), false);
	EXPECT_GT(idle.updates, none.updates * 0.7);
}
