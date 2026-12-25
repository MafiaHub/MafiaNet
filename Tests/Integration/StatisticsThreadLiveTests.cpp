/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  RakPeer::GetStatistics on the application's thread while the peer's network
 *  thread sends and receives: what ServerConfig::adaptiveTierScaleMax
 *  does for every client. The data race it guards against shows under
 *  ThreadSanitizer (the tsan CI job), which must need no suppression for it.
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

TEST(StatisticsThreadLive, ReadsWhileTheNetworkThreadUpdatesThem)
{
	Peer server, client;
	// Less than what is sent below, so messages wait in the send queue. Set before the network thread runs.
	client->SetPerConnectionOutgoingBandwidthLimit(4 * 1000 * 1000);
	const unsigned short port = TestHelpers::StartOnLoopback(server.get(), 1, 1);
	ASSERT_NE(port, 0);
	ASSERT_NE(TestHelpers::StartOnLoopback(client.get(), 1), 0);
	ASSERT_TRUE(TestHelpers::WaitAndConnectTwoPeersLocally(client.get(), server.get(), 10000));
	SystemAddress toServer;
	toServer.FromStringExplicitPort("127.0.0.1", port);

	std::vector<char> payload(900, 0);
	payload[0] = (char) ID_USER_PACKET_ENUM;
	RakNetStatistics statistics;
	uint64_t pushed = 0, expired = 0, received = 0, mostPushed = 0;
	double mostQueued = 0;
	const TimeMS start = GetTimeMS();
	while (GetTimeMS() - start < 1500)
	{
		for (int i = 0; i < 4; ++i)
		{
			client->Send(payload.data(), (int) payload.size(), Priority::Medium, i % 2 ? Reliability::Reliable : Reliability::Unreliable, 0, toServer, false);
			mostPushed += payload.size();
		}
		for (int i = 0; i < 50; ++i)
		{
			ASSERT_NE(client->GetStatistics(toServer, &statistics), nullptr);
			double queued = 0;
			for (const double bytes : statistics.bytesInSendBuffer)
			{
				ASSERT_GE(bytes, 0.0);
				queued += bytes;
			}
			mostQueued = std::max(mostQueued, queued);
			// Counters only grow.
			ASSERT_GE(statistics.runningTotal[USER_MESSAGE_BYTES_PUSHED], pushed);
			ASSERT_GE(statistics.expiredUnreliableMessages, expired);
			pushed = statistics.runningTotal[USER_MESSAGE_BYTES_PUSHED];
			expired = statistics.expiredUnreliableMessages;
			ASSERT_TRUE(client->GetStatistics(0u, &statistics));
			ASSERT_TRUE(server->GetStatistics(0u, &statistics));
			ASSERT_GE(statistics.runningTotal[ACTUAL_BYTES_RECEIVED], received);
			received = statistics.runningTotal[ACTUAL_BYTES_RECEIVED];
		}
		for (auto packet : server.incoming())
		{
			(void) packet;
		}
		for (auto packet : client.incoming())
		{
			(void) packet;
		}
		RakSleep(5);
	}
	EXPECT_GT(pushed, 0u);
	EXPECT_GT(received, 0u);

	// Everything was pushed, and once acknowledged nothing is left counted as queued.
	const TimeMS drain = GetTimeMS();
	bool empty = false;
	while (!empty && GetTimeMS() - drain < 20000)
	{
		for (auto packet : server.incoming())
		{
			(void) packet;
		}
		ASSERT_NE(client->GetStatistics(toServer, &statistics), nullptr);
		empty = statistics.runningTotal[USER_MESSAGE_BYTES_PUSHED] >= mostPushed && statistics.messagesInResendBuffer == 0 && statistics.bytesInSendBuffer[(int) Priority::Medium] == 0;
		RakSleep(10);
	}
	EXPECT_TRUE(empty) << statistics.runningTotal[USER_MESSAGE_BYTES_PUSHED] << " of " << mostPushed << " pushed, " << statistics.messagesInResendBuffer << " awaiting acknowledgement";
	EXPECT_GT(mostQueued, 0.0);
}

// The list and a connected system's statistics are read from the published list of connections, so another
// connection coming and going does not disturb them.
TEST(StatisticsThreadLive, ReadsWhileAnotherConnectionComesAndGoes)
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
	toChurns.FromStringExplicitPort("127.0.0.1", churnsPort);
	toStays.FromStringExplicitPort("127.0.0.1", staysPort);
	toServer.FromStringExplicitPort("127.0.0.1", port);

	// What tells its statistics from the other's.
	std::vector<char> payload(1000, 0);
	payload[0] = (char) ID_USER_PACKET_ENUM;
	constexpr uint64_t sentToStays = 200 * 1000;
	for (int i = 0; i < 200; ++i)
	{
		server->Send(payload.data(), (int) payload.size(), Priority::Medium, Reliability::Reliable, 0, toStays, false);
	}

	std::vector<SystemAddress> addresses;
	std::vector<RakNetGUID> guids;
	std::vector<RakNetStatistics> list;
	RakNetStatistics statistics;
	uint64_t received = 0;
	unsigned rounds = 0, sawBoth = 0;
	bool connecting = false;
	const TimeMS start = GetTimeMS();
	while (rounds < 5 && GetTimeMS() - start < 30000)
	{
		const ConnectionState state = churns->GetConnectionState(toServer);
		if (state == IS_CONNECTED && guids.size() == 2)
		{
			churns->CloseConnection(toServer, true);
			++rounds;
			connecting = false;
		}
		else if ((state == IS_NOT_CONNECTED || state == IS_DISCONNECTED) && !connecting)
		{
			connecting = churns->Connect("127.0.0.1", port, nullptr, 0) == CONNECTION_ATTEMPT_STARTED;
		}
		for (int i = 0; i < 100; ++i)
		{
			ASSERT_NE(server->GetStatistics(toStays, &statistics), nullptr);
			ASSERT_GE(statistics.runningTotal[ACTUAL_BYTES_RECEIVED], received);
			received = statistics.runningTotal[ACTUAL_BYTES_RECEIVED];
			// The one that comes and goes, by address: found or not, never another connection's.
			RakNetStatistics closing;
			if (server->GetStatistics(toChurns, &closing) != nullptr)
			{
				ASSERT_LT(closing.runningTotal[USER_MESSAGE_BYTES_PUSHED], sentToStays);
			}
			server->GetStatisticsList(addresses, guids, list);
			ASSERT_EQ(addresses.size(), guids.size());
			ASSERT_EQ(addresses.size(), list.size());
			ASSERT_EQ(std::count(guids.begin(), guids.end(), stays->GetMyGUID()), 1);
			sawBoth += guids.size() == 2 ? 1 : 0;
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
	EXPECT_GT(sawBoth, 0u);
}

// Threads that keep asking for a connection's statistics, alone and in the list, while the peer shuts down get
// nothing, never memory Shutdown freed: it waits for them to leave the slots. Under ASan, a read of the freed slots
// is reported.
// A stress guard for the sanitizers, not proof of the wait: ShutdownWaitsForAReaderOfTheSlots is that.
TEST(StatisticsThreadLive, ReadsWhileThePeerShutsDown)
{
	Peer server, client;
	const unsigned threads = std::max(4u, std::thread::hardware_concurrency());
	uint64_t found = 0;
	for (int round = 0; round < 20; ++round)
	{
		SCOPED_TRACE(round);
		ASSERT_NE(TestHelpers::StartOnLoopback(server.get(), 256, 256), 0);
		ASSERT_NE(TestHelpers::StartOnLoopback(client.get(), 1), 0);
		ASSERT_TRUE(TestHelpers::WaitAndConnectTwoPeersLocally(client.get(), server.get(), 10000));
		const SystemAddress toClient = client->GetMyBoundAddress();
		RakNetStatistics probe;
		ASSERT_NE(server->GetStatistics(toClient, &probe), nullptr);
		std::atomic<bool> stop{false};
		std::atomic<uint64_t> reads{0};
		std::atomic<uint64_t> calls{0};
		std::vector<std::thread> pollers;
		for (unsigned i = 0; i < threads; ++i)
		{
			pollers.emplace_back([&, i]
			                     {
				RakNetStatistics statistics;
				std::vector<SystemAddress> addresses;
				std::vector<RakNetGUID> guids;
				std::vector<RakNetStatistics> list;
				while (!stop.load())
				{
					calls.fetch_add(1);
					if (i % 2 == 0)
					{
						if (server->GetStatistics(toClient, &statistics) != nullptr){
							reads.fetch_add(1);
}
					}
					else
					{
						server->GetStatisticsList(addresses, guids, list);
						reads.fetch_add(list.size());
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
		EXPECT_GT(readBefore, 0u);
		EXPECT_GE(callsAfter, threads);
		found += reads.load();
		client->Shutdown(0);
	}
	EXPECT_GT(found, 0u);
}
