// Copyright (c) 2026, MafiaHub. MIT license.
#include <gtest/gtest.h>
#include <algorithm>
#include <cstring>
#include <set>
#include <vector>
#include "SimulatedNetwork.h"
#include "mafianet/internal_packet.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/plugin_interface2.h"

using namespace MafiaNet;

namespace datagram_fan_out_tests_detail
{
constexpr MessageID probeId = ID_USER_PACKET_ENUM + 41;
constexpr MessageID controlId = ID_USER_PACKET_ENUM + 42;
constexpr MessageID fillerId = ID_USER_PACKET_ENUM + 43;

// Seconds of reliable traffic at the probes' own priority, so a probe sent after it waits behind it.
void QueueBacklog(RakPeer *sender, const SystemAddress &to)
{
	std::vector<char> filler(1000, 'f');
	filler[0] = static_cast<char>(fillerId);
	for (unsigned i = 0; i < 300; ++i)
	{
		ASSERT_NE(sender->Send(filler.data(), static_cast<int>(filler.size()), Priority::High, Reliability::ReliableOrdered, 0, to, false), 0u);
	}
}

size_t Count(SimulatedNetwork &net, const RakPeer *peer, MessageID id)
{
	const auto &inbox = net.Inbox(peer);
	return static_cast<size_t>(std::count_if(inbox.begin(), inbox.end(), [id](const auto &message)
	                                         { return message.id == id; }));
}

uint64_t Expired(RakPeer *peer, const SystemAddress &to)
{
	RakNetStatistics stats;
	return peer->GetStatistics(to, &stats) != nullptr ? stats.expiredUnreliableMessages : ~uint64_t(0);
}

// 32 KiB/s: the 300 kB backlog above takes about nine seconds to drain.
SimulatedNetwork::LinkRule SlowLink(SimulatedBottleneck &fifo)
{
	SimulatedNetwork::LinkRule rule;
	rule.delayMs = 20;
	rule.bottleneck = &fifo;
	return rule;
}

DatagramSendOptions WithLifetime(TimeMS lifetimeMs)
{
	DatagramSendOptions options;
	options.lifetimeMs = lifetimeMs;
	return options;
}

class SharedPayloadObserver final : public PluginInterface2
{
public:
	bool UsesReliabilityLayer() const override { return true; }

	void OnInternalPacket(InternalPacket *p, unsigned, SystemAddress, TimeMS, int send) override
	{
		if (!send || p->data == nullptr || p->data[0] != probeId)
		{
			return;
		}
		++copies;
		if (p->allocationScheme == InternalPacket::REF_COUNTED && p->refCountedData != nullptr)
		{
			blocks.insert(p->refCountedData->sharedDataBlock);
		}
	}

	unsigned copies = 0;
	std::set<const unsigned char *> blocks;
};
} // namespace datagram_fan_out_tests_detail

using namespace datagram_fan_out_tests_detail;

TEST(DatagramLifetime, MessageThatOutwaitsItsLifetimeIsDroppedUnsent)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	net.SetLink(sender, receiver, SlowLink(fifo));
	const auto to = net.AddressOf(receiver);
	// Off, so only the probe's own lifetime can drop it, and the control waits as long as it takes.
	sender->SetUnreliableTimeout(0);
	QueueBacklog(sender, to);
	const char probe[] = {static_cast<char>(probeId), 'v'};
	ASSERT_EQ(sender->SendDatagram(probe, sizeof(probe), WithLifetime(100), to).status, DatagramSendStatus::Queued);
	// Without a lifetime the same send waits its turn and arrives: the backlog, not the path, is what the probe lost to.
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_EQ(sender->SendDatagram(control, sizeof(control), DatagramSendOptions{}, to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(receiver, controlId, 30000));
	EXPECT_EQ(Count(net, receiver, probeId), 0u);
	EXPECT_EQ(Expired(sender, to), 1u);
}

TEST(DatagramLifetime, ConnectionUnreliableTimeoutIsCountedAsExpiry)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	net.SetLink(sender, receiver, SlowLink(fifo));
	const auto to = net.AddressOf(receiver);
	sender->SetUnreliableTimeout(500);
	QueueBacklog(sender, to);
	const char probe[] = {static_cast<char>(probeId), 'v'};
	ASSERT_EQ(sender->SendDatagram(probe, sizeof(probe), DatagramSendOptions{}, to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return Count(net, receiver, fillerId) == 300; }, 30000));
	net.Step(200);
	EXPECT_EQ(Count(net, receiver, probeId), 0u);
	EXPECT_EQ(Expired(sender, to), 1u);
}

TEST(DatagramLifetime, MessageSentWithinItsLifetimeIsDelivered)
{
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	const auto to = net.AddressOf(receiver);
	const char probe[] = {static_cast<char>(probeId), 'v'};
	ASSERT_EQ(sender->SendDatagram(probe, sizeof(probe), WithLifetime(100), to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(receiver, probeId, 1000));
	EXPECT_EQ(Count(net, receiver, probeId), 1u);
	EXPECT_EQ(Expired(sender, to), 0u);
}

TEST(DatagramLifetime, ReceiptModeReportsAnExpiredMessageAsLost)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	net.SetLink(sender, receiver, SlowLink(fifo));
	const auto to = net.AddressOf(receiver);
	sender->SetUnreliableTimeout(0);
	QueueBacklog(sender, to);
	const char probe[] = {static_cast<char>(probeId), 'v'};
	DatagramSendOptions options = WithLifetime(100);
	options.reliability = Reliability::UnreliableWithAckReceipt;
	const auto queued = sender->SendDatagram(probe, sizeof(probe), options, to);
	ASSERT_EQ(queued.status, DatagramSendStatus::Queued);
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_EQ(sender->SendDatagram(control, sizeof(control), DatagramSendOptions{}, to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(sender, ID_SND_RECEIPT_LOSS, 30000));
	const auto *loss = net.Find(sender, ID_SND_RECEIPT_LOSS);
	ASSERT_EQ(loss->data.size(), 5u);
	uint32_t receipt;
	std::memcpy(&receipt, loss->data.data() + 1, sizeof(receipt));
	EXPECT_EQ(receipt, queued.receipt);
	// A receipt can also be lost to a slow ack: the probe must never have been sent at all.
	ASSERT_TRUE(net.RunUntilReceived(receiver, controlId, 30000));
	EXPECT_EQ(Count(net, receiver, probeId), 0u);
}

namespace datagram_fan_out_tests_detail
{
// A probe of `bytes` bytes, and the options that let it be split.
std::vector<char> Probe(size_t bytes)
{
	std::vector<char> probe(bytes, 'v');
	probe[0] = static_cast<char>(probeId);
	return probe;
}

DatagramSendOptions Splittable(TimeMS lifetimeMs)
{
	DatagramSendOptions options = WithLifetime(lifetimeMs);
	options.splitIfTooLarge = true;
	return options;
}
} // namespace datagram_fan_out_tests_detail

TEST(DatagramSplit, AMessageTooLargeForThePathIsSplitWhenAsked)
{
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	const auto to = net.AddressOf(receiver);
	const auto probe = Probe(sender->GetMaxUnfragmentedPayload(to, Reliability::Unreliable) + 200);
	EXPECT_EQ(sender->SendDatagram(probe.data(), static_cast<int>(probe.size()), WithLifetime(1000), to).status, DatagramSendStatus::TooLarge);
	ASSERT_EQ(sender->SendDatagram(probe.data(), static_cast<int>(probe.size()), Splittable(1000), to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(receiver, probeId, 1000));
	EXPECT_EQ(net.Find(receiver, probeId)->data.size(), probe.size());
	EXPECT_EQ(Expired(sender, to), 0u);
}

TEST(DatagramSplit, ASplitMessageThatOutwaitsItsLifetimeIsDroppedWhole)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	net.SetLink(sender, receiver, SlowLink(fifo));
	const auto to = net.AddressOf(receiver);
	sender->SetUnreliableTimeout(0);
	QueueBacklog(sender, to);
	const auto probe = Probe(3 * sender->GetMaxUnfragmentedPayload(to, Reliability::Unreliable));
	DatagramSendOptions options = Splittable(100);
	options.reliability = Reliability::UnreliableWithAckReceipt;
	const auto queued = sender->SendDatagram(probe.data(), static_cast<int>(probe.size()), options, to);
	ASSERT_EQ(queued.status, DatagramSendStatus::Queued);
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_EQ(sender->SendDatagram(control, sizeof(control), DatagramSendOptions{}, to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(receiver, controlId, 30000));
	net.Step(500);
	EXPECT_EQ(Count(net, receiver, probeId), 0u);
	// One message, however many parts it was queued as.
	EXPECT_EQ(Expired(sender, to), 1u);
	const auto *loss = net.Find(sender, ID_SND_RECEIPT_LOSS);
	ASSERT_NE(loss, nullptr);
	uint32_t receipt;
	std::memcpy(&receipt, loss->data.data() + 1, sizeof(receipt));
	EXPECT_EQ(receipt, queued.receipt);
}

TEST(DatagramSplit, ASplitMessageWhoseFirstPartLeftIsDeliveredWhole)
{
	// 60 kB at 32 KiB/s: the first parts leave at once, the last ones nearly two seconds after the lifetime ran out.
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	net.SetLink(sender, receiver, SlowLink(fifo));
	const auto to = net.AddressOf(receiver);
	sender->SetUnreliableTimeout(0);
	const auto probe = Probe(60000);
	ASSERT_EQ(sender->SendDatagram(probe.data(), static_cast<int>(probe.size()), Splittable(50), to).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(receiver, probeId, 10000));
	EXPECT_EQ(net.Find(receiver, probeId)->data.size(), probe.size());
	EXPECT_EQ(Expired(sender, to), 0u);
}

TEST(DatagramSplit, FanOutRefusesToSplit)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const char probe[] = {static_cast<char>(probeId), 'v'};
	const RakNetGUID targets[] = {client->GetMyGUID()};
	const auto result = server->SendDatagramToMany(probe, sizeof(probe), Splittable(100), targets, 1);
	EXPECT_EQ(result.status, DatagramSendStatus::InvalidArgument);
	EXPECT_EQ(result.queued, 0u);
}

TEST(DatagramFanOut, DeliversOneCopyToEachTarget)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(3, 3);
	std::vector<RakPeer *> clients = {net.AddPeer(1), net.AddPeer(1), net.AddPeer(1)};
	std::vector<RakNetGUID> targets;
	for (auto *client : clients)
	{
		ASSERT_TRUE(net.Connect(client, server));
		targets.push_back(client->GetMyGUID());
	}
	const char probe[] = {static_cast<char>(probeId), 'v'};
	const auto result = server->SendDatagramToMany(probe, sizeof(probe), DatagramSendOptions{}, targets.data(), static_cast<unsigned>(targets.size()));
	EXPECT_EQ(result.status, DatagramSendStatus::Queued);
	EXPECT_EQ(result.queued, 3u);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return std::all_of(clients.begin(), clients.end(), [&](const RakPeer *c)
		                                          { return Count(net, c, probeId) > 0; }); }, 1000));
	net.Step(200);
	for (auto *client : clients)
	{
		EXPECT_EQ(Count(net, client, probeId), 1u);
	}
}

TEST(DatagramFanOut, TargetsShareOnePayload)
{
	SharedPayloadObserver wire;
	SimulatedNetwork net;
	net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
	auto *server = net.AddPeer(3, 3);
	std::vector<RakNetGUID> targets;
	for (int i = 0; i < 3; ++i)
	{
		auto *client = net.AddPeer(1);
		ASSERT_TRUE(net.Connect(client, server));
		targets.push_back(client->GetMyGUID());
	}
	server->AttachPlugin(&wire);
	std::vector<char> probe(300, 'v');
	probe[0] = static_cast<char>(probeId);
	ASSERT_EQ(server->SendDatagramToMany(probe.data(), static_cast<int>(probe.size()), DatagramSendOptions{}, targets.data(), 3).queued, 3u);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return wire.copies == 3; }, 1000));
	EXPECT_EQ(wire.blocks.size(), 1u);
	server->DetachPlugin(&wire);
}

TEST(DatagramFanOut, SkipsTargetsItCannotReach)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2), *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const char probe[] = {static_cast<char>(probeId), 'v'};
	const RakNetGUID stranger(0x5eed5eed5eedull);
	const RakNetGUID targets[] = {stranger, server->GetMyGUID(), UNASSIGNED_RAKNET_GUID, client->GetMyGUID()};
	const auto result = server->SendDatagramToMany(probe, sizeof(probe), DatagramSendOptions{}, targets, 4);
	EXPECT_EQ(result.status, DatagramSendStatus::Queued);
	EXPECT_EQ(result.queued, 1u);
	ASSERT_TRUE(net.RunUntilReceived(client, probeId, 1000));
	const auto nobody = server->SendDatagramToMany(probe, sizeof(probe), DatagramSendOptions{}, targets, 3);
	EXPECT_EQ(nobody.status, DatagramSendStatus::NotConnected);
	EXPECT_EQ(nobody.queued, 0u);
}

TEST(DatagramFanOut, RejectsWhatOnePayloadCannotDescribe)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(client, server));
	const char probe[] = {static_cast<char>(probeId), 'v'};
	const RakNetGUID target = client->GetMyGUID();
	// A receipt names one delivery and a reliable message is retransmitted per connection: neither fits a shared copy.
	for (const auto mode : {Reliability::Reliable, Reliability::ReliableOrdered, Reliability::ReliableSequenced, Reliability::UnreliableWithAckReceipt})
	{
		DatagramSendOptions options;
		options.reliability = mode;
		EXPECT_EQ(server->SendDatagramToMany(probe, sizeof(probe), options, &target, 1).status, DatagramSendStatus::InvalidArgument);
	}
	EXPECT_EQ(server->SendDatagramToMany(nullptr, 2, DatagramSendOptions{}, &target, 1).status, DatagramSendStatus::InvalidArgument);
	EXPECT_EQ(server->SendDatagramToMany(probe, 0, DatagramSendOptions{}, &target, 1).status, DatagramSendStatus::InvalidArgument);
	EXPECT_EQ(server->SendDatagramToMany(probe, sizeof(probe), DatagramSendOptions{}, nullptr, 1).status, DatagramSendStatus::InvalidArgument);
	EXPECT_EQ(server->SendDatagramToMany(probe, sizeof(probe), DatagramSendOptions{}, &target, 0).status, DatagramSendStatus::InvalidArgument);
	net.Step(200);
	EXPECT_EQ(Count(net, client, probeId), 0u);
}

TEST(DatagramFanOut, SkipsATargetWhosePathCannotCarryThePayload)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2), *wide = net.AddPeer(1), *narrow = net.AddPeer(1);
	SimulatedNetwork::LinkRule narrowPath;
	narrowPath.maxDatagramBytes = 576;
	net.SetLinkBothWays(server, narrow, narrowPath);
	ASSERT_TRUE(net.Connect(wide, server));
	ASSERT_TRUE(net.Connect(narrow, server));
	const auto wideLimit = server->GetMaxUnfragmentedPayload(wide->GetMyGUID(), Reliability::Unreliable);
	const auto narrowLimit = server->GetMaxUnfragmentedPayload(narrow->GetMyGUID(), Reliability::Unreliable);
	ASSERT_GT(wideLimit, narrowLimit);
	std::vector<char> probe(wideLimit, 'v');
	probe[0] = static_cast<char>(probeId);
	const RakNetGUID targets[] = {wide->GetMyGUID(), narrow->GetMyGUID()};
	const auto result = server->SendDatagramToMany(probe.data(), static_cast<int>(probe.size()), DatagramSendOptions{}, targets, 2);
	EXPECT_EQ(result.status, DatagramSendStatus::Queued);
	EXPECT_EQ(result.queued, 1u);
	ASSERT_TRUE(net.RunUntilReceived(wide, probeId, 1000));
	EXPECT_EQ(server->SendDatagramToMany(probe.data(), static_cast<int>(probe.size()), DatagramSendOptions{}, targets + 1, 1).status, DatagramSendStatus::TooLarge);
	net.Step(200);
	EXPECT_EQ(Count(net, narrow, probeId), 0u);
}

TEST(DatagramFanOut, EachConnectionExpiresItsOwnCopy)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2), *fast = net.AddPeer(1), *slow = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(fast, server));
	ASSERT_TRUE(net.Connect(slow, server));
	net.SetLink(server, slow, SlowLink(fifo));
	const auto slowAddress = net.AddressOf(slow);
	server->SetUnreliableTimeout(0);
	QueueBacklog(server, slowAddress);
	const char probe[] = {static_cast<char>(probeId), 'v'};
	const RakNetGUID targets[] = {fast->GetMyGUID(), slow->GetMyGUID()};
	ASSERT_EQ(server->SendDatagramToMany(probe, sizeof(probe), WithLifetime(100), targets, 2).queued, 2u);
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_EQ(server->SendDatagram(control, sizeof(control), DatagramSendOptions{}, slowAddress).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(fast, probeId, 1000));
	ASSERT_TRUE(net.RunUntilReceived(slow, controlId, 30000));
	EXPECT_EQ(Count(net, slow, probeId), 0u);
	EXPECT_EQ(Expired(server, slowAddress), 1u);
	EXPECT_EQ(Expired(server, net.AddressOf(fast)), 0u);
}

TEST(DatagramFanOut, ACopyDroppedByAPathShrinkLeavesTheOthersIntact)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2), *fast = net.AddPeer(1), *slow = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(fast, server));
	ASSERT_TRUE(net.Connect(slow, server));
	net.SetLink(server, slow, SlowLink(fifo));
	const auto slowAddress = net.AddressOf(slow);
	server->SetUnreliableTimeout(0);
	QueueBacklog(server, slowAddress);
	const auto limit = server->GetMaxUnfragmentedPayload(slow->GetMyGUID(), Reliability::Unreliable);
	ASSERT_EQ(limit, server->GetMaxUnfragmentedPayload(fast->GetMyGUID(), Reliability::Unreliable));
	std::vector<char> probe(limit, 'v');
	probe[0] = static_cast<char>(probeId);
	const RakNetGUID targets[] = {fast->GetMyGUID(), slow->GetMyGUID()};
	ASSERT_EQ(server->SendDatagramToMany(probe.data(), static_cast<int>(probe.size()), DatagramSendOptions{}, targets, 2).queued, 2u);
	net.Step(10);
	// The slow copy is still queued behind the backlog and no longer fits once the path shrinks.
	ASSERT_TRUE(net.StepDownMtu(server, slowAddress));
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_EQ(server->SendDatagram(control, sizeof(control), DatagramSendOptions{}, slowAddress).status, DatagramSendStatus::Queued);
	ASSERT_TRUE(net.RunUntilReceived(fast, probeId, 1000));
	ASSERT_TRUE(net.RunUntilReceived(slow, controlId, 30000));
	EXPECT_EQ(Count(net, slow, probeId), 0u);
	EXPECT_EQ(Count(net, fast, probeId), 1u);
}

TEST(DatagramFanOut, APathThatShrinksBeforeTheNetworkThreadRunsIsSkipped)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2), *kept = net.AddPeer(1), *shrunk = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(kept, server));
	ASSERT_TRUE(net.Connect(shrunk, server));
	const auto limit = server->GetMaxUnfragmentedPayload(shrunk->GetMyGUID(), Reliability::Unreliable);
	std::vector<char> probe(limit, 'v');
	probe[0] = static_cast<char>(probeId);
	const RakNetGUID targets[] = {kept->GetMyGUID(), shrunk->GetMyGUID()};
	ASSERT_EQ(server->SendDatagramToMany(probe.data(), static_cast<int>(probe.size()), DatagramSendOptions{}, targets, 2).queued, 2u);
	// Admitted against the old size; the network thread has not taken the command yet.
	ASSERT_TRUE(net.StepDownMtu(server, net.AddressOf(shrunk)));
	ASSERT_TRUE(net.RunUntilReceived(kept, probeId, 1000));
	net.Step(500);
	EXPECT_EQ(Count(net, shrunk, probeId), 0u);
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_EQ(server->SendDatagram(control, sizeof(control), DatagramSendOptions{}, net.AddressOf(shrunk)).status, DatagramSendStatus::Queued);
	EXPECT_TRUE(net.RunUntilReceived(shrunk, controlId, 1000));
}

TEST(DatagramFanOut, FindsTargetsByGuidAlone)
{
	constexpr unsigned clientCount = 40;
	SimulatedNetwork net;
	auto *server = net.AddPeer(clientCount, clientCount);
	std::vector<RakPeer *> clients;
	std::vector<RakNetGUID> targets;
	for (unsigned i = 0; i < clientCount; ++i)
	{
		clients.push_back(net.AddPeer(1));
		ASSERT_TRUE(net.Connect(clients.back(), server));
		// The raw value only, as an application that stored it as an integer would rebuild it: no slot hint.
		targets.push_back(RakNetGUID(clients.back()->GetMyGUID().g));
	}
	const char probe[] = {static_cast<char>(probeId), 'v'};
	ASSERT_EQ(server->SendDatagramToMany(probe, sizeof(probe), DatagramSendOptions{}, targets.data(), clientCount).queued, clientCount);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return std::all_of(clients.begin(), clients.end(), [&](const RakPeer *c)
		                                          { return Count(net, c, probeId) == 1; }); }, 2000));
	for (unsigned i = 0; i < clientCount; ++i)
	{
		EXPECT_EQ(server->SendDatagram(probe, sizeof(probe), DatagramSendOptions{}, targets[i]).status, DatagramSendStatus::Queued);
	}
}

// A connection whose window admits nothing (the path went dark with a window's worth unacknowledged)
// fed short-lived unreliable messages for seconds: each one that expires leaves the send queue and its
// bytes leave bytesInSendBuffer then, not when a send loop that never runs would have reached it.
TEST(DatagramLifetime, ExpiredMessagesLeaveTheQueueOfAConnectionThatCannotSend)
{
	SimulatedNetwork net;
	auto *sender = net.AddPeer(1, 1), *receiver = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(receiver, sender));
	const auto to = net.AddressOf(receiver);
	sender->SetTimeoutTime(60000, to);
	receiver->SetTimeoutTime(60000, net.AddressOf(sender));
	sender->SetUnreliableTimeout(200);
	SimulatedNetwork::LinkRule dark;
	dark.dark = true;
	net.SetLinkBothWays(sender, receiver, dark);
	QueueBacklog(sender, to);
	net.Step(500);
	auto queued = [&](double &bytes)
	{
		RakNetStatistics stats;
		EXPECT_NE(sender->GetStatistics(to, &stats), nullptr);
		unsigned messages = 0;
		bytes = 0;
		for (unsigned i = 0; i < NUMBER_OF_PRIORITIES; ++i)
		{
			messages += stats.messageInSendBuffer[i];
			bytes += stats.bytesInSendBuffer[i];
		}
		return messages;
	};
	double backlogBytes = 0;
	const unsigned backlog = queued(backlogBytes);
	ASSERT_GT(backlog, 0u); // nothing more is admitted: the backlog waits
	std::vector<char> voice(500, 'v');
	voice[0] = static_cast<char>(probeId);
	for (int tick = 0; tick < 300; ++tick)
	{
		for (int i = 0; i < 20; ++i)
		{
			ASSERT_NE(sender->Send(voice.data(), static_cast<int>(voice.size()), Priority::Immediate, Reliability::Unreliable, 0, to, false), 0u);
		}
		net.Step(10);
	}
	net.Step(500);
	double bytes = 0;
	EXPECT_LE(queued(bytes), backlog);
	EXPECT_LE(bytes, backlogBytes + 1.0);
	EXPECT_EQ(Expired(sender, to), 6000u);

	SimulatedNetwork::LinkRule up;
	net.SetLinkBothWays(sender, receiver, up);
	const char control[] = {static_cast<char>(controlId), 'c'};
	ASSERT_NE(sender->Send(control, sizeof(control), Priority::High, Reliability::ReliableOrdered, 0, to, false), 0u);
	ASSERT_TRUE(net.RunUntilReceived(receiver, controlId, 60000));
}
