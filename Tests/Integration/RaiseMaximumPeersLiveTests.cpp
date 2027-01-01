// RaiseMaximumNumberOfPeers() against the real network thread, with other threads reading and sending meanwhile.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "TestHelpers.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer.h"
#include "mafianet/peer_handle.h"
#include "mafianet/statistics.h"

using namespace MafiaNet;

TEST(RaiseMaximumPeersLive, EveryoneJoinsAsTheLimitRisesUnderLoad)
{
	constexpr unsigned int kClients = 40;
	Peer server;
	const unsigned short port = TestHelpers::StartOnLoopback(server.get(), 1, 1);
	ASSERT_NE(port, 0);

	std::atomic<bool> stop{false};
	std::atomic<unsigned int> refusedRaises{0};
	// One more connection at a time, each raise made while the last one's client is joining.
	std::thread raiser([&]
	                   {
		for (unsigned int total = 2; total <= kClients && !stop; ++total)
		{
			if (!server->RaiseMaximumNumberOfPeers(total))
			{
				++refusedRaises;
			}
			server->SetMaximumIncomingConnections(static_cast<unsigned short>(total));
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		} });
	std::thread reader([&]
	                   {
		const char message[] = {static_cast<char>(ID_USER_PACKET_ENUM), 1};
		RakNetStatistics statistics;
		while (!stop)
		{
			const unsigned int count = server->GetMaximumNumberOfPeers();
			for (unsigned int i = 0; i < count; ++i)
			{
				server->GetStatistics(i, &statistics);
				server->GetSystemAddressFromIndex(i);
				server->GetGUIDFromIndex(i);
			}
			server->Send(message, sizeof(message), Priority::High, Reliability::ReliableOrdered, 0, UNASSIGNED_SYSTEM_ADDRESS, true);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		} });

	struct Joining
	{
		Peer peer;
		bool joined = false;
		bool reached = false; // got a broadcast
	};

	std::vector<Joining> clients(kClients);
	for (Joining &client : clients)
	{
		EXPECT_NE(TestHelpers::StartOnLoopback(client.peer.get(), 1, 0), 0);
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	unsigned int done = 0;
	while (done < kClients && std::chrono::steady_clock::now() < deadline)
	{
		while (PacketPtr packet = server.receive())
		{
			if (packet->data[0] == ID_SESSION_CONFIG_REQUEST)
			{
				server->AcceptSession(packet->guid, nullptr, 0);
			}
		}
		done = 0;
		for (Joining &client : clients)
		{
			while (PacketPtr packet = client.peer.receive())
			{
				client.joined |= packet->data[0] == ID_CONNECTION_REQUEST_ACCEPTED;
				client.reached |= packet->data[0] == ID_USER_PACKET_ENUM;
			}
			if (!client.joined)
			{
				// Refused while the server was full, or not asked yet; ignored while an attempt is under way.
				client.peer->Connect("127.0.0.1", port, nullptr, 0);
			}
			done += client.joined && client.reached ? 1 : 0;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	stop = true;
	raiser.join();
	reader.join();

	EXPECT_EQ(refusedRaises.load(), 0u);
	EXPECT_EQ(done, kClients);
	EXPECT_EQ(server->NumberOfConnections(), kClients);
	EXPECT_EQ(server->GetMaximumNumberOfPeers(), kClients);
}

// Fails only under ThreadSanitizer. Nobody is connected: the simulator's own fields are not guarded.
TEST(RaiseMaximumPeersLive, TheNetworkSimulatorIsSetWhileAnotherThreadRaises)
{
	Peer peer;
	ASSERT_NE(TestHelpers::StartOnLoopback(peer.get(), 1, 1), 0);
	std::thread raiser([&]
	                   {
		for (unsigned int total = 2; total <= 500; ++total)
		{
			peer->RaiseMaximumNumberOfPeers(total);
		} });
	for (int i = 0; i < 500; ++i)
	{
		peer->ApplyNetworkSimulator(0, static_cast<unsigned short>(i % 2), 0);
	}
	raiser.join();
	EXPECT_EQ(peer->GetMaximumNumberOfPeers(), 500u);
}

// The raise is large, so that it is still adding slots when Shutdown() comes to free them.
TEST(RaiseMaximumPeersLive, ShutdownWhileAnotherThreadRaises)
{
	for (int round = 0; round < 5; ++round)
	{
		Peer peer;
		ASSERT_NE(TestHelpers::StartOnLoopback(peer.get(), 1, 1), 0);
		std::atomic<bool> raising{false};
		std::thread raiser([&]
		                   {
			raising = true;
			peer->RaiseMaximumNumberOfPeers(16000); });
		while (!raising)
		{
			std::this_thread::yield();
		}
		peer->Shutdown(0);
		raiser.join();
		EXPECT_EQ(peer->GetMaximumNumberOfPeers(), 0u);
		EXPECT_FALSE(peer->RaiseMaximumNumberOfPeers(2));
	}
}
