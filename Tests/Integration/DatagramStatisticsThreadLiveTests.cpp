/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  RakPeer::GetDatagramStatistics on the application's thread while the peer's
 *  network thread sends, and gives slots from one connection to the next. Its
 *  data races show under ThreadSanitizer (the tsan CI job).
 */

#include "TestHelpers.h"
#include <gtest/gtest.h>

#include "mafianet/get_time.h"
#include "mafianet/peer_handle.h"
#include "mafianet/statistics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

// One connection stays and has been sent much; another, sent little, comes and goes. The counts asked for by address
// are never the other's.
TEST(DatagramStatisticsThreadLive, ReadsWhileAnotherConnectionComesAndGoes)
{
	Peer server, stays, churns;
	const unsigned short port = TestHelpers::StartOnLoopback(server.get(), 4, 4);
	ASSERT_NE(port, 0);
	const unsigned short staysPort = TestHelpers::StartOnLoopback(stays.get(), 1);
	ASSERT_NE(staysPort, 0);
	const unsigned short churnsPort = TestHelpers::StartOnLoopback(churns.get(), 1);
	ASSERT_NE(churnsPort, 0);
	ASSERT_TRUE(TestHelpers::WaitAndConnectTwoPeersLocally(stays.get(), server.get(), 10000));
	SystemAddress toStays, toChurns, toServer;
	toStays.FromStringExplicitPort("127.0.0.1", staysPort);
	toChurns.FromStringExplicitPort("127.0.0.1", churnsPort);
	toServer.FromStringExplicitPort("127.0.0.1", port);

	// At least a datagram each.
	std::vector<char> payload(1000, 0);
	payload[0] = (char) ID_USER_PACKET_ENUM;
	constexpr uint64_t sentToStays = 2000;
	for (uint64_t i = 0; i < sentToStays; ++i)
	{
		server->Send(payload.data(), (int) payload.size(), Priority::Medium, Reliability::Reliable, 0, toStays, false);
	}
	DatagramStatistics statistics;
	const TimeMS sending = GetTimeMS();
	while (GetTimeMS() - sending < 20000 && !(server->GetDatagramStatistics(toStays, &statistics) && statistics.sent >= sentToStays))
	{
		for (Peer *peer : {&server, &stays})
		{
			for (auto packet : peer->incoming())
			{
				(void) packet;
			}
		}
		RakSleep(5);
	}
	ASSERT_GE(statistics.sent, sentToStays);

	uint64_t sent = statistics.sent;
	unsigned rounds = 0, found = 0, refused = 0;
	bool connecting = false, seen = false;
	const TimeMS start = GetTimeMS();
	while (rounds < 5 && GetTimeMS() - start < 30000)
	{
		const ConnectionState state = churns->GetConnectionState(toServer);
		if (state == IS_CONNECTED && seen)
		{
			churns->CloseConnection(toServer, true);
			++rounds;
			connecting = seen = false;
		}
		else if ((state == IS_NOT_CONNECTED || state == IS_DISCONNECTED) && !connecting)
		{
			connecting = churns->Connect("127.0.0.1", port, nullptr, 0) == CONNECTION_ATTEMPT_STARTED;
		}
		for (int i = 0; i < 200; ++i)
		{
			ASSERT_TRUE(server->GetDatagramStatistics(toStays, &statistics));
			ASSERT_GE(statistics.sent, sent);
			ASSERT_GE(statistics.sent, statistics.ackOnly + statistics.nakOnly);
			sent = statistics.sent;
			if (server->GetDatagramStatistics(toChurns, &statistics))
			{
				ASSERT_LT(statistics.sent, sentToStays);
				++found;
				seen = true;
			}
			else
			{
				++refused;
			}
		}
		for (Peer *peer : {&server, &stays, &churns})
		{
			for (auto packet : peer->incoming())
			{
				if (packet->data[0] == ID_SESSION_CONFIG_REQUEST)
				{
					(*peer)->AcceptSession(packet->guid, nullptr, 0);
				}
				else if (packet->data[0] == ID_CONNECTION_ATTEMPT_FAILED)
				{
					connecting = false;
				}
			}
		}
		RakSleep(5);
	}
	EXPECT_EQ(rounds, 5u);
	EXPECT_GT(found, 0u);
	EXPECT_GT(refused, 0u);
}

// Threads that keep asking for a connection's counts while the peer shuts down get false, never memory Shutdown
// freed: it waits for them to leave the slots. Under ASan, a read of the freed slots is reported.
// A stress guard for the sanitizers, not proof of the wait: ShutdownWaitsForAReaderOfTheSlots is that.
TEST(DatagramStatisticsThreadLive, ReadsWhileThePeerShutsDown)
{
	Peer server, client;
	const unsigned threads = std::max(4u, std::thread::hardware_concurrency());
	uint64_t found = 0;
	for (int round = 0; round < 20; ++round)
	{
		SCOPED_TRACE(round);
		const unsigned short port = TestHelpers::StartOnLoopback(server.get(), 256, 256);
		ASSERT_NE(port, 0);
		ASSERT_NE(TestHelpers::StartOnLoopback(client.get(), 1), 0);
		ASSERT_TRUE(TestHelpers::WaitAndConnectTwoPeersLocally(client.get(), server.get(), 10000));
		SystemAddress toClient = client->GetMyBoundAddress();
		ASSERT_TRUE(server->GetDatagramStatistics(toClient, nullptr) == false);
		DatagramStatistics probe;
		ASSERT_TRUE(server->GetDatagramStatistics(toClient, &probe));
		std::atomic<bool> stop{false};
		std::atomic<uint64_t> reads{0};
		std::atomic<uint64_t> calls{0};
		std::vector<std::thread> pollers;
		for (unsigned i = 0; i < threads; ++i)
		{
			pollers.emplace_back([&]
			                     {
				DatagramStatistics statistics;
				while (!stop.load())
				{
					calls.fetch_add(1);
					if (server->GetDatagramStatistics(toClient, &statistics)){
						reads.fetch_add(1);
}
				} });
		}
		// Each round reads before the shutdown and asks again after it, waited for rather than slept on, so no round
		// passes without having overlapped it.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (reads.load() == 0 && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}
		const uint64_t readBefore = reads.load();
		server->Shutdown(0);
		const uint64_t callsAtShutdown = calls.load();
		while (calls.load() < callsAtShutdown + threads && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}
		const uint64_t callsAfter = calls.load() - callsAtShutdown;
		stop.store(true);
		for (auto &poller : pollers)
		{
			poller.join();
		}
		EXPECT_FALSE(server->GetDatagramStatistics(toClient, &probe));
		EXPECT_GT(readBefore, 0u);
		EXPECT_GE(callsAfter, threads);
		found += reads.load();
		client->Shutdown(0);
	}
	EXPECT_GT(found, 0u);
}
