/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Whole RakPeer instances over the in-process SimulatedNetwork: real
 *  handshakes, reliability, MTU discovery and timeouts, but no sockets, no
 *  threads and a virtual clock. Every scenario is deterministic and runs in
 *  milliseconds, so it lives in the unit suite. See Tests/Support/SimulatedNetwork.h.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/mtu_size.h"
#include "mafianet/statistics.h"

using namespace MafiaNet;

namespace simulated_peer_tests_detail
{
const MessageID ID_TEST_PAYLOAD = ID_USER_PACKET_ENUM + 7;

void SendNumbered(RakPeer *from, const SystemAddress &to, uint32_t number, size_t payloadBytes,
                  Reliability reliability = Reliability::ReliableOrdered)
{
	BitStream bs;
	bs.Write(ID_TEST_PAYLOAD);
	bs.Write(number);
	for (size_t i = 0; i < payloadBytes; ++i)
	{
		bs.Write((unsigned char) (number + i));
	}
	ASSERT_NE(0u, from->Send(&bs, Priority::High, reliability, 0, to, false));
}

std::vector<uint32_t> NumbersReceived(SimulatedNetwork &net, const RakPeer *peer)
{
	std::vector<uint32_t> numbers;
	for (const auto &message : net.Inbox(peer))
	{
		if (message.id != ID_TEST_PAYLOAD)
		{
			continue;
		}
		BitStream bs(const_cast<unsigned char *>(message.data.data()), (unsigned int) message.data.size(), false);
		bs.IgnoreBytes(1);
		uint32_t number = 0;
		bs.Read(number);
		numbers.push_back(number);
	}
	return numbers;
}
} // namespace simulated_peer_tests_detail

using namespace simulated_peer_tests_detail;

TEST(SimulatedPeer, ConnectHandshakeCompletes)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(4, 4);
	RakPeer *client = net.AddPeer(1);

	ASSERT_TRUE(net.Connect(client, server, 2000));
	EXPECT_EQ(IS_CONNECTED, client->GetConnectionState(net.AddressOf(server)));
	EXPECT_EQ(IS_CONNECTED, server->GetConnectionState(net.AddressOf(client)));
	EXPECT_EQ(server->GetMyGUID(), net.Find(client, ID_CONNECTION_REQUEST_ACCEPTED)->guid);
	EXPECT_EQ(client->GetMyGUID(), net.Find(server, ID_NEW_INCOMING_CONNECTION)->guid);
	EXPECT_NE(client->GetMyGUID(), server->GetMyGUID());
}

TEST(SimulatedPeer, ConnectsOverIpv6)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeerV6(4, 4);
	RakPeer *client = net.AddPeerV6(1);

	ASSERT_TRUE(net.Connect(client, server, 2000));
	EXPECT_EQ(6, client->GetSystemAddressFromGuid(server->GetMyGUID()).GetIPVersion());
	EXPECT_EQ(6, server->GetSystemAddressFromGuid(client->GetMyGUID()).GetIPVersion());

	SendNumbered(client, net.AddressOf(server), 42, 8);
	ASSERT_TRUE(net.RunUntilReceived(server, ID_TEST_PAYLOAD, 2000));
	EXPECT_EQ(std::vector<uint32_t>{42}, NumbersReceived(net, server));
}

TEST(SimulatedPeer, ReliableOrderedSurvivesLossAndReordering)
{
	SimulatedNetwork net(42);
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));

	SimulatedNetwork::LinkRule lossy;
	lossy.lossPercent = 20;
	lossy.delayMs = 15;
	lossy.jitterMs = 40; // enough to reorder datagrams
	net.SetLinkBothWays(client, server, lossy);

	const uint32_t kMessages = 300;
	for (uint32_t i = 0; i < kMessages; ++i)
	{
		SendNumbered(client, net.AddressOf(server), i, 40);
	}

	ASSERT_TRUE(net.RunUntil([&]
	                         { return NumbersReceived(net, server).size() == kMessages; }, 60000));
	const std::vector<uint32_t> numbers = NumbersReceived(net, server);
	for (uint32_t i = 0; i < kMessages; ++i)
	{
		ASSERT_EQ(i, numbers[i]) << "out of order at " << i;
	}
	EXPECT_GT(net.DatagramsDropped(), 0u);
}

TEST(SimulatedPeer, ReliableOrderedFragmentsDrainAfterAckBlackoutOnReorderingPath)
{
	SimulatedNetwork net(42);
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto address = net.AddressOf(server);
	SimulatedNetwork::LinkRule link;
	link.delayMs = 30;
	link.reorderPerThousand = 100;
	link.reorderDelayMs = 15;
	net.SetLinkBothWays(client, server, link);
	for (unsigned i = 0; i < 32; ++i)
	{
		SendNumbered(client, address, i, 3000);
	}
	net.Step(500);

	SimulatedNetwork::LinkRule blackout;
	blackout.dark = true;
	net.SetLink(server, client, blackout);
	for (unsigned i = 32; i < 64; ++i)
	{
		SendNumbered(client, address, i, 3000);
	}
	net.Step(2000);
	ASSERT_GT(net.DatagramsDropped(), 0u);
	net.SetLink(server, client, link);
	ASSERT_TRUE(net.RunUntil([&]
	                         {
		SimulatedNetwork::SendBudget budget;
		return net.ReadSendBudget(client, address, budget) && !budget.queued && budget.inFlightBytes == 0 && NumbersReceived(net, server).size() == 64; }, 20000));
	const auto delivered = NumbersReceived(net, server);
	for (unsigned i = 0; i < delivered.size(); ++i)
	{
		EXPECT_EQ(delivered[i], i);
	}
}

TEST(SimulatedPeer, LargeMessageIsSplitAndReassembled)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));

	SendNumbered(client, net.AddressOf(server), 99, 50000);
	ASSERT_TRUE(net.RunUntilReceived(server, ID_TEST_PAYLOAD, 10000));
	const SimulatedNetwork::Message *message = net.Find(server, ID_TEST_PAYLOAD);
	ASSERT_EQ(1u + 4u + 50000u, message->data.size());
	for (size_t i = 0; i < 50000; ++i)
	{
		ASSERT_EQ((unsigned char) (99 + i), message->data[5 + i]) << "at byte " << i;
	}
}

TEST(SimulatedPeer, DisconnectNotifiesTheOtherSide)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));

	client->CloseConnection(net.AddressOf(server), true);
	ASSERT_TRUE(net.RunUntilReceived(server, ID_DISCONNECTION_NOTIFICATION, 2000));
	const ConnectionState state = server->GetConnectionState(net.AddressOf(client));
	EXPECT_TRUE(state == IS_DISCONNECTED || state == IS_NOT_CONNECTED) << "state " << state;
}

// Startup(1) is enough to move to another server right after CloseConnection(). The old connection waits
// for the ack of its disconnection notification -- for the whole connection timeout when the old server is
// gone -- and used to make the new attempt fail with ID_CONNECTION_ATTEMPT_FAILED meanwhile.
TEST(SimulatedPeer, ClosingConnectionGivesItsSlotToTheNextConnect)
{
	SimulatedNetwork net;
	RakPeer *oldServer = net.AddPeer(1, 1);
	RakPeer *newServer = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	client->SetTimeoutTime(60000, UNASSIGNED_SYSTEM_ADDRESS);
	ASSERT_TRUE(net.Connect(client, oldServer));
	net.Inbox(client).clear();

	SimulatedNetwork::LinkRule dark;
	dark.dark = true;
	net.SetLinkBothWays(client, oldServer, dark);
	client->CloseConnection(net.AddressOf(oldServer), true);
	net.Step(100);
	ASSERT_NE(IS_DISCONNECTED, client->GetConnectionState(net.AddressOf(oldServer)));
	ASSERT_NE(IS_NOT_CONNECTED, client->GetConnectionState(net.AddressOf(oldServer)));

	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(client, newServer));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return net.Received(client, ID_CONNECTION_REQUEST_ACCEPTED) || net.Received(client, ID_CONNECTION_ATTEMPT_FAILED); }, 5000));
	ASSERT_TRUE(net.Received(client, ID_CONNECTION_REQUEST_ACCEPTED)) << "the closing connection kept the only slot";
	EXPECT_EQ(net.AddressOf(newServer), net.Find(client, ID_CONNECTION_REQUEST_ACCEPTED)->systemAddress);

	// The old connection still reported its end, once.
	net.Step(2000);
	const auto &inbox = net.Inbox(client);
	EXPECT_EQ(1, std::count_if(inbox.begin(), inbox.end(), [&](const SimulatedNetwork::Message &message)
	                           { return message.id == ID_DISCONNECTION_NOTIFICATION && message.systemAddress == net.AddressOf(oldServer); }));
	EXPECT_EQ(1u, client->NumberOfConnections());
}

// The slot goes to a new connection only when the old one is closing: an open connection keeps it.
TEST(SimulatedPeer, OpenConnectionKeepsTheOnlySlot)
{
	SimulatedNetwork net;
	RakPeer *firstServer = net.AddPeer(1, 1);
	RakPeer *secondServer = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, firstServer));

	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(client, secondServer));
	ASSERT_TRUE(net.RunUntilReceived(client, ID_CONNECTION_ATTEMPT_FAILED, 5000));
	EXPECT_FALSE(net.Received(client, ID_DISCONNECTION_NOTIFICATION));
	EXPECT_EQ(IS_CONNECTED, client->GetConnectionState(net.AddressOf(firstServer)));
}

TEST(SimulatedPeer, ConnectionTimesOutWhenTheLinkGoesDark)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	server->SetTimeoutTime(2000, UNASSIGNED_SYSTEM_ADDRESS);
	client->SetTimeoutTime(2000, UNASSIGNED_SYSTEM_ADDRESS);
	ASSERT_TRUE(net.Connect(client, server));

	SimulatedNetwork::LinkRule dark;
	dark.dark = true;
	net.SetLinkBothWays(client, server, dark);
	// Reliable traffic gives the timeout something to detect.
	SendNumbered(client, net.AddressOf(server), 1, 8);

	const TimeUS wentDark = net.Now();
	ASSERT_TRUE(net.RunUntilReceived(client, ID_CONNECTION_LOST, 20000));
	const TimeUS lostAfterMs = (net.Now() - wentDark) / 1000;
	EXPECT_GE(lostAfterMs, 2000u);
	EXPECT_LE(lostAfterMs, 6000u);
	ASSERT_TRUE(net.RunUntilReceived(server, ID_CONNECTION_LOST, 20000));
}

TEST(SimulatedPeer, MtuDiscoveryStopsBelowAPathCeiling)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);

	SimulatedNetwork::LinkRule narrow;
	narrow.maxDatagramBytes = 1200;
	net.SetLinkBothWays(client, server, narrow);
	ASSERT_TRUE(net.Connect(client, server, 20000));

	EXPECT_LE(client->GetMTUSize(net.AddressOf(server)), 1200 + UDP_HEADER_SIZE);
	SendNumbered(client, net.AddressOf(server), 5, 10 * 1200);
	EXPECT_TRUE(net.RunUntilReceived(server, ID_TEST_PAYLOAD, 10000));
}

TEST(SimulatedPeer, DroppingLoneReliableSendCountsAnRtoRetry)
{
	SimulatedNetwork net(92);
	auto *receiver = net.AddPeer(1, 1);
	auto *sender = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(sender, receiver));
	net.Step(200);
	const auto address = net.AddressOf(receiver);
	SimulatedNetwork::LinkRule dark;
	dark.dark = true;
	net.SetLink(sender, receiver, dark);
	SendNumbered(sender, address, 0, 100);
	net.Step(10);
	net.SetLink(sender, receiver, {});
	ASSERT_TRUE(net.RunUntilReceived(receiver, ID_TEST_PAYLOAD, 30000));
	SimulatedNetwork::SendBudget budget;
	ASSERT_TRUE(net.ReadSendBudget(sender, address, budget));
	EXPECT_GT(budget.rtoRetryBytes, 0u);
}

TEST(SimulatedPeer, SplitRetryCausesAccountForEveryRetransmittedPayloadByte)
{
	SimulatedNetwork net(17);
	auto *receiver = net.AddPeer(1, 1);
	auto *sender = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(sender, receiver));
	SimulatedNetwork::LinkRule rule;
	rule.lossPercent = 2;
	rule.delayMs = 50;
	rule.reorderPerThousand = 100;
	rule.reorderDelayMs = 60;
	net.SetLinkBothWays(sender, receiver, rule);
	const auto address = net.AddressOf(receiver);
	for (unsigned i = 0; i < 100; ++i)
	{
		SendNumbered(sender, address, i, 1500);
	}
	ASSERT_TRUE(net.RunUntil([&]
	                         { return NumbersReceived(net, receiver).size() == 100; }, 60000));
	SimulatedNetwork::SendBudget budget;
	ASSERT_TRUE(net.ReadSendBudget(sender, address, budget));
	RakNetStatistics stats;
	ASSERT_TRUE(sender->GetStatistics(address, &stats));
	EXPECT_EQ(budget.nakRetryBytes + budget.rtoRetryBytes, stats.runningTotal[USER_MESSAGE_BYTES_RESENT]);
	EXPECT_GT(budget.nakRetryBytes, 0u);
#if USE_SLIDING_WINDOW_CONGESTION_CONTROL == 1
	EXPECT_GT(budget.nakRetryWindowCuts + budget.rtoRetryWindowCuts, 0u);
#endif
}

TEST(SimulatedPeer, UnreliableStreamKeepsUpAtOneHundredMillisecondRtt)
{
	SimulatedNetwork net;
	SimulatedNetwork::LinkRule path;
	path.delayMs = 50;
	net.SetDefaultLink(path);
	auto *sender = net.AddPeer(1, 1);
	auto *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	const auto address = net.AddressOf(receiver);
	// Establish a representative RTT before starting the unreliable-only stream.
	SendNumbered(sender, address, 0, 1800);
	ASSERT_TRUE(net.RunUntilReceived(receiver, ID_TEST_PAYLOAD, 1000));
	net.Step(300);
	net.Inbox(receiver).clear();
	path.reorderPerThousand = 5;
	path.reorderDelayMs = 25;
	net.SetLinkBothWays(sender, receiver, path);
	// Two datagrams per frame offer 109 kB/s at 60 Hz, below the 256 KiB/s cap.
	sender->SetPerConnectionOutgoingBandwidthLimit(256 * 1024 * 8);
	for (unsigned frame = 0; frame < 720; ++frame)
	{
		SendNumbered(sender, address, 2 * frame, 1310, Reliability::Unreliable);
		SendNumbered(sender, address, 2 * frame + 1, 490, Reliability::Unreliable);
		net.Step((frame + 1) * 1000 / 60 - frame * 1000 / 60);
	}
	// Allow two RTTs for the last in-flight messages.
	net.Step(200);
	auto delivered = NumbersReceived(net, receiver);
	ASSERT_EQ(delivered.size(), 1440u);
	std::sort(delivered.begin(), delivered.end());
	for (uint32_t i = 0; i < delivered.size(); ++i)
	{
		EXPECT_EQ(delivered[i], i);
	}
}

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL == 1
TEST(SimulatedPeer, AcknowledgedDatagramsGrowTheWindowOnlyOnce)
{
	for (const auto reliability : {Reliability::Unreliable, Reliability::ReliableOrdered})
	{
		SCOPED_TRACE(static_cast<int>(reliability));
		std::vector<std::vector<unsigned char>> replies;
		SimulatedNetwork net;
		// Plaintext lets repeated feedback reach the reliability layer.
		net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
		auto *sender = net.AddPeer(1);
		auto *receiver = net.AddPeer(1, 1);
		ASSERT_TRUE(net.Connect(sender, receiver));
		net.Step(300);
		const auto address = net.AddressOf(receiver);
		SimulatedNetwork::LinkRule hold;
		hold.dark = true;
		net.SetLink(receiver, sender, hold);
		net.SetTap([&](const SystemAddress &from, const SystemAddress &, const char *data, int size)
		           {
			if (from == address){
				replies.emplace_back(data, data + size);
} });
		for (unsigned i = 0; i < 96; ++i)
		{
			SendNumbered(sender, address, i, 900, reliability);
		}
		ASSERT_TRUE(net.RunUntil([&]
		                         { return !replies.empty(); }, 150, 1));
		net.SetTap({});
		SimulatedNetwork::SendBudget initial, credited, repeated;
		ASSERT_TRUE(net.ReadSendBudget(sender, address, initial));
		ASSERT_TRUE(initial.queued);
		auto deliverReplies = [&]
		{
			for (const auto &reply : replies)
			{
				net.InjectDatagram(address, sender, reply.data(), static_cast<int>(reply.size()));
			}
			net.Step(1);
		};
		deliverReplies();
		ASSERT_TRUE(net.ReadSendBudget(sender, address, credited));
		EXPECT_GT(credited.windowBytes, initial.windowBytes);
		deliverReplies();
		ASSERT_TRUE(net.ReadSendBudget(sender, address, repeated));
		EXPECT_EQ(repeated.windowBytes, credited.windowBytes);
	}
}
#endif

TEST(SimulatedPeer, ReliableAndUnreliableSendersShareOneBusyLink)
{
	SimulatedBottleneck fifo(32 * 1024, {{0, 128 * 1024}});
	SimulatedNetwork net;
	SimulatedNetwork::LinkRule path;
	path.delayMs = 50;
	net.SetDefaultLink(path);
	auto *receiver = net.AddPeer(2, 2);
	auto *reliable = net.AddPeer(1);
	auto *unreliable = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(reliable, receiver));
	ASSERT_TRUE(net.Connect(unreliable, receiver));
	path.bottleneck = &fifo;
	net.SetLink(reliable, receiver, path);
	net.SetLink(unreliable, receiver, path);
	const auto address = net.AddressOf(receiver);
	constexpr unsigned offersPerFlow = 600;
	for (unsigned i = 0; i < offersPerFlow; ++i)
	{
		SendNumbered(reliable, address, i, 900, Reliability::ReliableOrdered);
		SendNumbered(unreliable, address, i, 900, Reliability::Unreliable);
		net.Step(10);
	}
	const auto delivered = [&](const RakPeer *source)
	{
		const auto origin = net.AddressOf(source);
		const auto &inbox = net.Inbox(receiver);
		return std::count_if(inbox.begin(), inbox.end(), [&](const auto &message)
		                     { return message.id == ID_TEST_PAYLOAD && message.systemAddress == origin; });
	};
	// Each offers 90 kB/s against one 128 KiB/s link. Both should get at least a quarter.
	EXPECT_GT(delivered(reliable) * 900, 6 * 128 * 1024 / 4);
	EXPECT_GT(delivered(unreliable) * 900, 6 * 128 * 1024 / 4);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return delivered(reliable) == offersPerFlow; }, 15000));
}

TEST(SimulatedPeer, TwoSendersRecoverWhenSharingOneFullLinkQueue)
{
	SimulatedBottleneck path(1800, {{0, 256 * 1024}});
	SimulatedNetwork net;
	auto *receiver = net.AddPeer(2, 2);
	auto *first = net.AddPeer(1);
	auto *second = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(first, receiver));
	ASSERT_TRUE(net.Connect(second, receiver));
	net.Step(200);
	SimulatedNetwork::LinkRule rule;
	rule.bottleneck = &path;
	net.SetLink(first, receiver, rule);
	net.SetLink(second, receiver, rule);
	const auto address = net.AddressOf(receiver);
	SendNumbered(first, address, 0, 1100);
	SendNumbered(second, address, 1, 1100);
	net.Step(1);
	EXPECT_GT(path.drops, 0u);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return NumbersReceived(net, receiver).size() == 2; }, 10000));
	auto delivered = NumbersReceived(net, receiver);
	std::sort(delivered.begin(), delivered.end());
	EXPECT_EQ(delivered, (std::vector<uint32_t>{0, 1}));
	EXPECT_LE(path.peakBytes, 1800u);
}

TEST(SimulatedPeer, ServerRefusesConnectionsBeyondItsLimit)
{
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(2, 2);
	RakPeer *first = net.AddPeer(1);
	RakPeer *second = net.AddPeer(1);
	RakPeer *third = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(first, server));
	ASSERT_TRUE(net.Connect(second, server));

	const SystemAddress target = net.AddressOf(server);
	char host[64];
	target.ToString(false, host, sizeof(host));
	ASSERT_EQ(CONNECTION_ATTEMPT_STARTED, third->Connect(host, target.GetPort(), nullptr, 0));
	EXPECT_TRUE(net.RunUntilReceived(third, ID_NO_FREE_INCOMING_CONNECTIONS, 5000));
}

TEST(SimulatedPeer, SameSeedGivesTheSameTraffic)
{
	// Determinism is the point of the harness: identical runs, identical wire.
	uint64_t sent[2], dropped[2];
	for (int run = 0; run < 2; ++run)
	{
		SimulatedNetwork net(7);
		RakPeer *server = net.AddPeer(1, 1);
		RakPeer *client = net.AddPeer(1);
		ASSERT_TRUE(net.Connect(client, server));
		SimulatedNetwork::LinkRule lossy;
		lossy.lossPercent = 30;
		lossy.jitterMs = 20;
		net.SetLinkBothWays(client, server, lossy);
		for (uint32_t i = 0; i < 50; ++i)
		{
			SendNumbered(client, net.AddressOf(server), i, 100);
		}
		net.Step(5000);
		sent[run] = net.DatagramsSent();
		dropped[run] = net.DatagramsDropped();
	}
	EXPECT_EQ(sent[0], sent[1]);
	EXPECT_EQ(dropped[0], dropped[1]);
}

TEST(SimulatedPeer, InternalOnlyMessageIdFromARemoteIsDroppedAndTheQueueContinues)
{
	// ID_CONNECTION_ATTEMPT_FAILED is generated locally only. A connected peer
	// sending it used to trip a RakAssert (Debug), leak the message and stop
	// the receive loop for that update (found by the peer_datagram fuzzer).
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));

	BitStream forged;
	forged.Write((MessageID) ID_CONNECTION_ATTEMPT_FAILED);
	ASSERT_NE(0u, client->Send(&forged, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(server), false));
	SendNumbered(client, net.AddressOf(server), 7, 4);

	ASSERT_TRUE(net.RunUntilReceived(server, ID_TEST_PAYLOAD, 2000));
	EXPECT_FALSE(net.Received(server, ID_CONNECTION_ATTEMPT_FAILED));
	EXPECT_EQ(IS_CONNECTED, server->GetConnectionState(net.AddressOf(client)));
}

TEST(SimulatedPeer, TooShortConnectionRequestAcceptedIsDropped)
{
	// A connected peer sending a truncated ID_CONNECTION_REQUEST_ACCEPTED used to hit
	// RakAssert(0) ("Version mismatch error?"), aborting a Debug build.
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	net.Inbox(client).clear(); // the real accept from the handshake

	BitStream forged;
	forged.Write((MessageID) ID_CONNECTION_REQUEST_ACCEPTED);
	forged.Write((unsigned short) 0);
	ASSERT_NE(0u, server->Send(&forged, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(client), false));
	SendNumbered(server, net.AddressOf(client), 9, 4);

	ASSERT_TRUE(net.RunUntilReceived(client, ID_TEST_PAYLOAD, 2000));
	EXPECT_FALSE(net.Received(client, ID_CONNECTION_REQUEST_ACCEPTED));
	EXPECT_EQ(IS_CONNECTED, client->GetConnectionState(net.AddressOf(server)));
}

TEST(SimulatedPeer, OutgoingLimitPacesBackloggedMessagesAcrossTheSecond)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	net.Step(100);
	client->SetPerConnectionOutgoingBandwidthLimit(16000); // 2,000 payload bytes/s.
	for (unsigned i = 0; i < 16; ++i)
	{
		SendNumbered(client, net.AddressOf(server), i, 195); // 200 bytes with ID and sequence.
	}

	for (unsigned quarter = 1; quarter <= 4; ++quarter)
	{
		net.Step(250);
		const auto delivered = NumbersReceived(net, server).size();
		EXPECT_GE(delivered, 5 * quarter / 2);
		EXPECT_LE(delivered, (5 * quarter + 1) / 2);
	}
	client->SetPerConnectionOutgoingBandwidthLimit(0);
	net.Step(100);
	EXPECT_EQ(NumbersReceived(net, server).size(), 16u);
}

TEST(SimulatedPeer, OutgoingLimitCarriesSubByteCreditAndRespondsToRateChanges)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	net.Step(100);
	const auto address = net.AddressOf(server);
	const char message = static_cast<char>(ID_TEST_PAYLOAD);
	client->SetPerConnectionOutgoingBandwidthLimit(5); // 1.6 seconds per byte
	for (int i = 0; i < 3; ++i)
	{
		ASSERT_NE(client->Send(&message, 1, Priority::High, Reliability::ReliableOrdered, 0, address, false), 0u);
	}
	auto &inbox = net.Inbox(server);
	auto count = [&]
	{ return std::count_if(inbox.begin(), inbox.end(), [](const SimulatedNetwork::Message &m)
		                   { return m.id == ID_TEST_PAYLOAD; }); };
	net.Step(1500);
	EXPECT_EQ(count(), 1);
	net.Step(200);
	EXPECT_EQ(count(), 2);
	client->SetPerConnectionOutgoingBandwidthLimit(UINT32_MAX);
	net.Step(50);
	EXPECT_EQ(count(), 3);
	RakNetStatistics stats;
	ASSERT_TRUE(client->GetStatistics(address, &stats));
	EXPECT_EQ(stats.BPSLimitByOutgoingBandwidthLimit, 536'870'912u);
}

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL == 1
TEST(SimulatedPeer, SendBudgetSeparatesWindowPressureFromApplicationPacing)
{
	SimulatedNetwork net;
	auto *client = net.AddPeer(1);
	auto *server = net.AddPeer(1, 1);
	const auto address = net.AddressOf(server);
	SimulatedNetwork::SendBudget budget;
	EXPECT_FALSE(net.ReadSendBudget(client, address, budget));
	ASSERT_TRUE(net.Connect(client, server));
	net.Step(100);
	ASSERT_TRUE(net.ReadSendBudget(client, address, budget));
	EXPECT_FALSE(budget.queued);
	EXPECT_GT(budget.windowBytes, 0u);

	client->SetPerConnectionOutgoingBandwidthLimit(8000);
	for (unsigned i = 0; i < 100; ++i)
	{
		SendNumbered(client, address, i, 195);
	}
	ASSERT_TRUE(net.RunUntil([&]
	                         { return net.ReadSendBudget(client, address, budget) && budget.queued && budget.capBlocked && budget.inFlightBytes < budget.windowBytes; }, 100, 1));

	// With acknowledgements delayed and the application cap lifted, the same
	// backlog can run out of congestion window before the peer hears back.
	SimulatedNetwork::LinkRule slow;
	slow.delayMs = 80;
	net.SetLink(server, client, slow);
	client->SetPerConnectionOutgoingBandwidthLimit(0);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return net.ReadSendBudget(client, address, budget) && budget.queued && !budget.capBlocked && budget.inFlightBytes >= budget.windowBytes; }, 500, 1));
}
#endif

TEST(SimulatedPeer, BudgetQueueVisitorOmitsExpiredUnreliablePayloads)
{
	SimulatedNetwork net;
	auto *client = net.AddPeer(1);
	auto *server = net.AddPeer(1, 1);
	ASSERT_TRUE(net.Connect(client, server));
	net.Step(100);
	const auto address = net.AddressOf(server);
	client->SetUnreliableTimeout(10);
	client->SetPerConnectionOutgoingBandwidthLimit(8);
	for (unsigned i = 0; i < 8; ++i)
	{
		SendNumbered(client, address, i, 64, Reliability::Unreliable);
	}

	SimulatedNetwork::SendBudget budget;
	auto queuedUserBytes = [&]
	{
		unsigned bytes = 0;
		EXPECT_TRUE(net.ReadSendBudget(client, address, budget, [&](const InternalPacket &p)
		                               {
			if (p.data[0] == ID_TEST_PAYLOAD){
				bytes += BITS_TO_BYTES(p.dataBitLength);
} }));
		return bytes;
	};
	net.Step(1);
	const auto queued = queuedUserBytes();
	ASSERT_GT(queued, 0u);
	ASSERT_TRUE(budget.queued);
	net.Step(600); // includes the first periodic cull after changing the timeout
	EXPECT_EQ(queuedUserBytes(), 0u);
}

// Two seconds of state updates at 60 Hz from \a a to \a b, and from \a b to \a a when \a both.
static void StreamUpdates(SimulatedNetwork &net, RakPeer *a, RakPeer *b, bool both)
{
	const auto toA = net.AddressOf(a), toB = net.AddressOf(b);
	char payload[200] = {(char) ID_USER_PACKET_ENUM};
	for (int t = 0; t < 2000; t += 16)
	{
		a->Send(payload, sizeof(payload), Priority::High, Reliability::Unreliable, 0, toB, false);
		if (both)
		{
			b->Send(payload, sizeof(payload), Priority::High, Reliability::Unreliable, 0, toA, false);
		}
		net.Step(16);
	}
}

// Acknowledgements ride on the data datagrams going the other way (PiggybackAcks), as ENet's do, so a game
// sending both ways sends almost no datagram of acknowledgements alone: about half its datagrams were.
TEST(SimulatedPeer, AcknowledgementsRideOnDataGoingTheOtherWay)
{
	SimulatedNetwork net(3);
	auto *a = net.AddPeer(1, 1);
	auto *b = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(b, a));
	net.Step(200);
	DatagramStatistics before, after;
	ASSERT_TRUE(a->GetDatagramStatistics(net.AddressOf(b), &before));
	StreamUpdates(net, a, b, true);
	ASSERT_TRUE(a->GetDatagramStatistics(net.AddressOf(b), &after));
	const uint64_t datagrams = after.sent - before.sent;
	const uint64_t acks = after.ackOnly - before.ackOnly;
	EXPECT_GT(datagrams, 100u);
	EXPECT_LT(acks * 20, datagrams) << acks << " of " << datagrams << " datagrams carried only acknowledgements";
}

// With nothing to carry them, acknowledgements still go alone, after kStandaloneAckDelay at most.
TEST(SimulatedPeer, AcknowledgementsGoAloneWhenNoDataGoesBack)
{
	SimulatedNetwork net(4);
	auto *a = net.AddPeer(1, 1);
	auto *b = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(b, a));
	net.Step(200);
	DatagramStatistics before, after;
	ASSERT_TRUE(b->GetDatagramStatistics(net.AddressOf(a), &before));
	StreamUpdates(net, a, b, false);
	ASSERT_TRUE(b->GetDatagramStatistics(net.AddressOf(a), &after));
	EXPECT_GT(after.ackOnly - before.ackOnly, 40u);
}

// A datagram the network simulator holds back is counted when it leaves, not dropped from the count.
TEST(SimulatedPeer, DatagramsHeldByTheSimulatorAreCountedWhenTheyLeave)
{
	SimulatedNetwork net(6);
	auto *a = net.AddPeer(1, 1);
	auto *b = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(b, a));
	net.Step(200);
	a->ApplyNetworkSimulator(0.0f, 30, 0);
	DatagramStatistics before, after;
	ASSERT_TRUE(a->GetDatagramStatistics(net.AddressOf(b), &before));
	StreamUpdates(net, a, b, true);
	net.Step(200);
	ASSERT_TRUE(a->GetDatagramStatistics(net.AddressOf(b), &after));
	EXPECT_GT(after.sent - before.sent, 100u);
	EXPECT_FALSE(a->GetDatagramStatistics(SystemAddress("10.9.9.9", 1), &after));
}

// A closed connection's slot keeps its counters until it is reused: they are not reported as a connection's.
TEST(SimulatedPeer, DatagramStatisticsAreOnlyThoseOfAConnection)
{
	SimulatedNetwork net(7);
	auto *a = net.AddPeer(1, 1);
	auto *b = net.AddPeer(1);
	const SystemAddress toA = net.AddressOf(a), toB = net.AddressOf(b);
	DatagramStatistics statistics;
	EXPECT_FALSE(b->GetDatagramStatistics(toA, &statistics));
	ASSERT_TRUE(net.Connect(b, a));
	EXPECT_TRUE(a->GetDatagramStatistics(toB, &statistics));
	EXPECT_TRUE(b->GetDatagramStatistics(toA, &statistics));
	EXPECT_GT(statistics.sent, 0u);
	b->CloseConnection(toA, true);
	ASSERT_TRUE(net.RunUntilReceived(a, ID_DISCONNECTION_NOTIFICATION, 5000));
	net.Step(1000);
	EXPECT_FALSE(a->GetDatagramStatistics(toB, &statistics));
	EXPECT_FALSE(b->GetDatagramStatistics(toA, &statistics));
}

namespace simulated_peer_tests_detail
{
struct DatagramStatisticsPeer : RakPeer
{
	using RakPeer::ReadPublishedDatagramStatistics;
	using RakPeer::SlotReader;

	bool SlotsReadable() const { return slotsReadable.load(); }

	bool ShutdownHeldBySlotReader() const { return shutdownHeldBySlotReader.load(); }

	ConnectedSystem Published(const RakNetGUID guid) const { return FindDatagramTarget(guid); }
};
} // namespace simulated_peer_tests_detail

using namespace simulated_peer_tests_detail;

// A thread that found a connection in the published list just before it ended reads a slot that may be another
// connection's by then, even one of the same peer: refused.
TEST(SimulatedPeer, DatagramStatisticsOfAConnectionThatEndedWhileBeingReadAreRefused)
{
	SimulatedNetwork net(8);
	auto owned = std::make_unique<DatagramStatisticsPeer>();
	DatagramStatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto found = server->Published(client->GetMyGUID());
	DatagramStatistics statistics;
	ASSERT_TRUE(server->ReadPublishedDatagramStatistics(found, statistics));
	EXPECT_GT(statistics.sent, 0u);

	client->CloseConnection(net.AddressOf(server), true);
	ASSERT_TRUE(net.RunUntilReceived(server, ID_DISCONNECTION_NOTIFICATION, 5000));
	statistics = {};
	EXPECT_FALSE(server->ReadPublishedDatagramStatistics(found, statistics));

	net.Step(1000);
	net.Inbox(client).clear();
	net.Inbox(server).clear();
	ASSERT_TRUE(net.Connect(client, server));
	const auto again = server->Published(client->GetMyGUID());
	ASSERT_EQ(again.guid.systemIndex, found.guid.systemIndex);
	EXPECT_FALSE(server->ReadPublishedDatagramStatistics(found, statistics));
	EXPECT_EQ(statistics.sent, 0u) << "left alone when refused";
	EXPECT_TRUE(server->ReadPublishedDatagramStatistics(again, statistics));
}

// A thread that found the connection just before the peer shut down reads nothing: the slots are gone.
TEST(SimulatedPeer, DatagramStatisticsOfAPeerThatShutDownWhileBeingReadAreRefused)
{
	SimulatedNetwork net(9);
	auto owned = std::make_unique<DatagramStatisticsPeer>();
	DatagramStatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const auto found = server->Published(client->GetMyGUID());
	ASSERT_NE(found.mtu, 0);
	server->Shutdown(0);
	DatagramStatistics statistics;
	EXPECT_FALSE(server->ReadPublishedDatagramStatistics(found, statistics));
}

// A connection found before a Shutdown and a Startup with fewer slots names a slot of the old list, possibly past
// the end of the new one: refused before the slot is touched.
TEST(SimulatedPeer, AConnectionFromBeforeARestartIsRefusedBeforeItsSlotIsRead)
{
	SimulatedNetwork net(10);
	auto owned = std::make_unique<DatagramStatisticsPeer>();
	DatagramStatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	auto stale = server->Published(client->GetMyGUID());
	ASSERT_NE(stale.mtu, 0);
	// A connection of a previous run with far more slots: its slot is so far past the end of this run's list that
	// reading it faults on any build, not only under a sanitizer, whose guard zones a slot this size would skip.
	stale.guid.systemIndex = 65000;
	stale.generation += 1000;
	DatagramStatistics statistics;
	EXPECT_FALSE(server->ReadPublishedDatagramStatistics(stale, statistics));
}

// Shutdown does not free the slots while a thread reads them: it waits for the reader to leave.
TEST(SimulatedPeer, ShutdownWaitsForAReaderOfTheSlots)
{
	SimulatedNetwork net(10);
	auto owned = std::make_unique<DatagramStatisticsPeer>();
	DatagramStatisticsPeer *server = owned.get();
	net.AddCustomPeer(std::move(owned), 1, 1);
	RakPeer *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	std::atomic<bool> shutDown{false};
	std::thread closing;
	{
		const DatagramStatisticsPeer::SlotReader reader(*server);
		ASSERT_TRUE(static_cast<bool>(reader));
		closing = std::thread([&]
		                      {
			server->Shutdown(0);
			shutDown.store(true); });
		// Waited for, not slept on: Shutdown says when this reader is what holds it up, so a closing thread the
		// scheduler has not run yet proves nothing either way. Without the wait it never says so, and is done.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!server->ShutdownHeldBySlotReader() && !shutDown.load() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}
		EXPECT_TRUE(server->ShutdownHeldBySlotReader());
		EXPECT_FALSE(shutDown.load());
	}
	closing.join();
	EXPECT_TRUE(shutDown.load());
	const DatagramStatisticsPeer::SlotReader late(*server);
	EXPECT_FALSE(static_cast<bool>(late));
}
