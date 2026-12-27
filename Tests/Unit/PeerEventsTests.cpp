// Copyright (c) 2026, MafiaHub. MIT license.
//
// What the transport refuses, drops or measures, as Server and Client callbacks (peer_events.h).

#include "mafianet/peer_events.h"
#include "mafianet/client.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/server.h"
#include "mafianet/version.h"
#include "SimulatedNetwork.h"
#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace MafiaNet;

namespace peer_events_tests_detail
{
constexpr TimeUS kSecond = 1'000'000;
constexpr MessageID kKnownId = ID_USER_PACKET_ENUM;
constexpr MessageID kUnknownId = ID_USER_PACKET_ENUM + 1;

struct Pair
{
	uint32_t a = 0, b = 0;

	template <class Archive>
	void serialize(Archive &ar) { ar & a & b; }
};

SystemAddress Address(unsigned short port)
{
	return SystemAddress("127.0.0.1", port);
}

ConnectionQualitySample Ping(int ms, int mtu = 1400)
{
	ConnectionQualitySample sample;
	sample.pingMs = ms;
	sample.mtu = mtu;
	return sample;
}

RakPeer *Host(Server &server)
{
	return static_cast<RakPeer *>(&server.transport());
}

// A server that accepts everybody, one client session, and both polled together.
class SessionEvents : public ::testing::Test
{
protected:
	SimulatedNetwork net;
	Server *server = nullptr;
	Client *client = nullptr;

	void Pump()
	{
		server->poll();
		client->poll();
	}

	void Run(uint32_t ms)
	{
		net.RunUntil([&]
		             { Pump(); return false; }, ms);
	}

	void SetUp() override
	{
		server = &net.AddServer({4});
		server->on<ConnectionRequested>([](const ConnectionRequest &request)
		                                { request.accept(); });
	}

	void ConnectClient()
	{
		client = &net.AddClient(Host(*server));
		ASSERT_TRUE(net.RunUntil([&]
		                         { Pump(); return client->connected(); }, 5000));
		Run(100);
	}

	void SendRaw(RakPeerInterface &from, const RakPeer *to, MessageID id, unsigned bodyBytes, unsigned count = 1)
	{
		std::vector<char> bytes(1 + bodyBytes, 1);
		bytes[0] = static_cast<char>(id);
		for (unsigned i = 0; i < count; ++i)
		{
			ASSERT_NE(from.Send(bytes.data(), static_cast<int>(bytes.size()), Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(to), false), 0u);
		}
	}

	RakPeer *ClientPeer() { return static_cast<RakPeer *>(&client->transport()); }
};
} // namespace peer_events_tests_detail

using namespace peer_events_tests_detail;

// -------------------------------------------------------------------------------------------
// The pure parts
// -------------------------------------------------------------------------------------------

TEST(RefusalReporter, ReportsAnAddressAndReasonOnceASecond)
{
	RefusalReporter reporter;
	uint32_t suppressed = 0;
	EXPECT_TRUE(reporter.OnRefusal(Address(1), RefusalReason::Banned, 1, suppressed));
	EXPECT_EQ(suppressed, 0u);
	EXPECT_FALSE(reporter.OnRefusal(Address(1), RefusalReason::Banned, 2, suppressed));
	EXPECT_FALSE(reporter.OnRefusal(Address(1), RefusalReason::Banned, 3, suppressed));
	EXPECT_TRUE(reporter.OnRefusal(Address(1), RefusalReason::ServerFull, 4, suppressed)) << "another reason";
	EXPECT_EQ(suppressed, 2u);
	EXPECT_TRUE(reporter.OnRefusal(Address(2), RefusalReason::Banned, 5, suppressed)) << "another address";
	EXPECT_EQ(suppressed, 0u);
	EXPECT_TRUE(reporter.OnRefusal(Address(1), RefusalReason::Banned, 1 + kSecond, suppressed)) << "another second";
}

TEST(RefusalReporter, ReportsAtMostAWindowfulASecondWhateverTheAddresses)
{
	RefusalReporter reporter;
	uint32_t suppressed = 0;
	unsigned reported = 0;
	for (unsigned short port = 1; port <= 1000; ++port)
	{
		reported += reporter.OnRefusal(Address(port), RefusalReason::Banned, port, suppressed) ? 1 : 0;
	}
	EXPECT_EQ(reported, RefusalReporter::kPerWindow);
	EXPECT_TRUE(reporter.OnRefusal(Address(1), RefusalReason::Banned, 2 * kSecond, suppressed));
	EXPECT_EQ(suppressed, 1000 - RefusalReporter::kPerWindow);
}

TEST(ConnectionQualityTracker, LevelsFollowPingResendsAndCongestion)
{
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(Ping(-1)), ConnectionQuality::Good);
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(Ping(149)), ConnectionQuality::Good);
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(Ping(150)), ConnectionQuality::Fair);
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(Ping(300)), ConnectionQuality::Poor);
	ConnectionQualitySample sample;
	sample.resent = 0.03f;
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(sample), ConnectionQuality::Fair);
	sample.resent = 0.1f;
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(sample), ConnectionQuality::Poor);
	sample.resent = 0;
	sample.congested = true;
	EXPECT_EQ(ConnectionQualityTracker::LevelOf(sample), ConnectionQuality::Fair);
}

TEST(ConnectionQualityTracker, OneBadSampleIsNotReportedTwoAre)
{
	ConnectionQualityTracker tracker;
	EXPECT_FALSE(tracker.OnSample(Ping(20)));
	EXPECT_FALSE(tracker.OnSample(Ping(400)));
	EXPECT_FALSE(tracker.OnSample(Ping(20)));
	EXPECT_FALSE(tracker.OnSample(Ping(400)));
	const auto report = tracker.OnSample(Ping(410));
	ASSERT_TRUE(report);
	EXPECT_EQ(report->quality, ConnectionQuality::Poor);
	EXPECT_EQ(report->previous, ConnectionQuality::Good);
	EXPECT_EQ(report->sample.pingMs, 410);
	EXPECT_FALSE(report->mtuReduced);
	EXPECT_FALSE(tracker.OnSample(Ping(400))) << "reported once";
}

TEST(ConnectionQualityTracker, RecoversOnlyAfterFiveBetterSamplesInARow)
{
	ConnectionQualityTracker tracker;
	tracker.OnSample(Ping(400));
	ASSERT_TRUE(tracker.OnSample(Ping(400)));
	for (int i = 0; i < 4; ++i)
	{
		EXPECT_FALSE(tracker.OnSample(Ping(20)));
	}
	EXPECT_FALSE(tracker.OnSample(Ping(400)));
	for (int i = 0; i < 4; ++i)
	{
		EXPECT_FALSE(tracker.OnSample(Ping(20)));
	}
	const auto report = tracker.OnSample(Ping(200));
	ASSERT_TRUE(report) << "five in a row better than Poor";
	EXPECT_EQ(report->quality, ConnectionQuality::Fair) << "the worst of the five";
	EXPECT_EQ(report->previous, ConnectionQuality::Poor);
}

TEST(ConnectionQualityTracker, AnMtuStepDownIsReportedAtOnce)
{
	ConnectionQualityTracker tracker;
	EXPECT_FALSE(tracker.OnSample(Ping(20, 1492)));
	const auto report = tracker.OnSample(Ping(20, 1280));
	ASSERT_TRUE(report);
	EXPECT_TRUE(report->mtuReduced);
	EXPECT_EQ(report->quality, ConnectionQuality::Good);
	EXPECT_EQ(report->sample.mtu, 1280);
	EXPECT_FALSE(tracker.OnSample(Ping(20, 1280)));
}

// -------------------------------------------------------------------------------------------
// Unhandled messages
// -------------------------------------------------------------------------------------------

TEST_F(SessionEvents, ServerReportsMessagesNoHandlerTook)
{
	std::vector<UnhandledMessage> unhandled;
	int handled = 0;
	server->on<UnhandledMessage>([&](const UnhandledMessage &event)
	                             { unhandled.push_back(event); });
	server->messages().on<Pair>(kKnownId, [&](const Pair &, const Sender &)
	                            { ++handled; });
	ConnectClient();
	SendRaw(client->transport(), Host(*server), kUnknownId, 3);
	SendRaw(client->transport(), Host(*server), kKnownId, 5);
	SendRaw(client->transport(), Host(*server), kKnownId, 8);
	Run(100);
	EXPECT_EQ(handled, 1);
	ASSERT_EQ(unhandled.size(), 2u);
	EXPECT_EQ(unhandled[0].id, kUnknownId);
	EXPECT_EQ(unhandled[0].result, DispatchResult::Unhandled);
	EXPECT_EQ(unhandled[0].length, 4u);
	EXPECT_EQ(unhandled[0].connection.guid, ToPeerGuid(ClientPeer()->GetMyGUID()));
	EXPECT_NE(unhandled[0].connection.generation, 0u);
	EXPECT_EQ(unhandled[1].id, kKnownId);
	EXPECT_EQ(unhandled[1].result, DispatchResult::Malformed);
}

TEST_F(SessionEvents, UnhandledMessageNamesTheIdBehindATimestamp)
{
	std::vector<UnhandledMessage> unhandled;
	server->on<UnhandledMessage>([&](const UnhandledMessage &event)
	                             { unhandled.push_back(event); });
	ConnectClient();
	BitStream out;
	out.Write(MessageID(ID_TIMESTAMP));
	out.Write(GetTime());
	out.Write(kUnknownId);
	client->transport().Send(&out, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(Host(*server)), false);
	Run(100);
	ASSERT_EQ(unhandled.size(), 1u);
	EXPECT_EQ(unhandled[0].id, kUnknownId);
}

TEST_F(SessionEvents, ClientReportsMessagesNoHandlerTookAndNotTheLibrarysOwn)
{
	std::vector<UnhandledMessage> unhandled;
	ConnectClient();
	client->on<UnhandledMessage>([&](const UnhandledMessage &event)
	                             { unhandled.push_back(event); });
	// The receipt of this one is a packet no handler takes, and is not the application's.
	const char bytes[] = {static_cast<char>(kKnownId)};
	client->transport().Send(bytes, 1, Priority::High, Reliability::ReliableWithAckReceipt, 0, net.AddressOf(Host(*server)), false);
	SendRaw(server->transport(), ClientPeer(), kUnknownId, 0);
	Run(200);
	ASSERT_EQ(unhandled.size(), 1u);
	EXPECT_EQ(unhandled[0].id, kUnknownId);
	EXPECT_EQ(unhandled[0].connection.guid, ToPeerGuid(Host(*server)->GetMyGUID()));
	EXPECT_EQ(unhandled[0].connection.generation, 0u);
}

// A type registered for one of the library's ids, and too long for it: not an application message.
TEST_F(SessionEvents, AMalformedMessageOfTheLibraryIsNotReported)
{
	int unhandled = 0, handled = 0;
	ConnectClient();
	const auto count = [&](const UnhandledMessage &)
	{ ++unhandled; };
	server->on<UnhandledMessage>(count);
	client->on<UnhandledMessage>(count);
	const auto take = [&](const Pair &, const Sender &)
	{ ++handled; };
	server->messages().on<Pair>(ID_SND_RECEIPT_ACKED, take);
	client->messages().on<Pair>(ID_SND_RECEIPT_ACKED, take);
	server->messages().on(kKnownId, [](const Sender &) {});
	client->messages().on(kKnownId, [](const Sender &) {});
	const char bytes[] = {static_cast<char>(kKnownId)};
	client->transport().Send(bytes, 1, Priority::High, Reliability::ReliableWithAckReceipt, 0, net.AddressOf(Host(*server)), false);
	server->transport().Send(bytes, 1, Priority::High, Reliability::ReliableWithAckReceipt, 0, net.AddressOf(ClientPeer()), false);
	Run(200);
	EXPECT_EQ(unhandled, 0);
	EXPECT_EQ(handled, 0);
}

// -------------------------------------------------------------------------------------------
// Floods
// -------------------------------------------------------------------------------------------

TEST_F(SessionEvents, ADroppedFloodIsReportedOncePerWindow)
{
	InboundRateLimit limit;
	limit.flood_per_second = 10;
	ASSERT_TRUE(server->transport().SetInboundRateLimit(limit));
	std::vector<InboundFlood> floods;
	server->on<InboundFlood>([&](const InboundFlood &event)
	                         { floods.push_back(event); });
	ConnectClient();
	SendRaw(client->transport(), Host(*server), kKnownId, 1, 40);
	Run(200);
	ASSERT_EQ(floods.size(), 1u);
	EXPECT_EQ(floods[0].connection.guid, ToPeerGuid(ClientPeer()->GetMyGUID()));
	Run(1100);
	SendRaw(client->transport(), Host(*server), kKnownId, 1, 40);
	Run(200);
	EXPECT_EQ(floods.size(), 2u);
}

TEST_F(SessionEvents, AFloodThatClosesTheConnectionIsReportedByTheCloseOnly)
{
	InboundRateLimit limit;
	limit.flood_per_second = 10;
	limit.flood_action = FloodAction::Disconnect;
	ASSERT_TRUE(server->transport().SetInboundRateLimit(limit));
	int floods = 0;
	std::vector<LeaveReason> left;
	server->on<InboundFlood>([&](const InboundFlood &)
	                         { ++floods; });
	server->on<ClientDisconnected>([&](const ClientDisconnected &event)
	                               { left.push_back(event.reason); });
	ConnectClient();
	SendRaw(client->transport(), Host(*server), kKnownId, 1, 40);
	Run(2000);
	EXPECT_EQ(floods, 0);
	EXPECT_EQ(left, std::vector<LeaveReason>{LeaveReason::InboundFlood});
}

// -------------------------------------------------------------------------------------------
// Refusals
// -------------------------------------------------------------------------------------------

TEST_F(SessionEvents, ARefusedRemoteIsReportedWithItsAddressAndReason)
{
	std::vector<ConnectionRefused> refused;
	server->on<ConnectionRefused>([&](const ConnectionRefused &event)
	                              { refused.push_back(event); });
	server->poll(); // takes up the callback
	auto attempt = [&](RakPeer *peer, MessageID answer)
	{
		refused.clear();
		EXPECT_EQ(net.StartConnect(peer, Host(*server)), CONNECTION_ATTEMPT_STARTED);
		EXPECT_TRUE(net.RunUntilReceived(peer, answer, 5000));
		server->poll();
		ASSERT_FALSE(refused.empty());
		EXPECT_EQ(refused.front().address, net.AddressOf(peer));
	};

	Host(*server)->SetIncomingPassword("secret", 6);
	attempt(net.AddPeer(1), ID_INVALID_PASSWORD);
	EXPECT_EQ(refused.front().reason, RefusalReason::InvalidPassword);
	Host(*server)->SetIncomingPassword(nullptr, 0);

	auto *banned = net.AddPeer(1);
	char ip[64];
	net.AddressOf(banned).ToString(false, ip, sizeof(ip));
	Host(*server)->AddToBanList(ip);
	attempt(banned, ID_CONNECTION_BANNED);
	EXPECT_EQ(refused.front().reason, RefusalReason::Banned);
	Host(*server)->ClearBanList();

	Host(*server)->SetMaximumIncomingConnections(0);
	attempt(net.AddPeer(1), ID_NO_FREE_INCOMING_CONNECTIONS);
	EXPECT_EQ(refused.front().reason, RefusalReason::ServerFull);
}

TEST_F(SessionEvents, AnEncryptionMismatchIsReported)
{
	std::vector<RefusalReason> refused;
	server->on<ConnectionRefused>([&](const ConnectionRefused &event)
	                              { refused.push_back(event.reason); });
	server->poll();
	net.SetNewPeerEncryptionMode(Host(*server)->GetEncryptionMode() == EncryptionMode::Required ? EncryptionMode::Plaintext : EncryptionMode::Required);
	auto *peer = net.AddPeer(1);
	ASSERT_EQ(net.StartConnect(peer, Host(*server)), CONNECTION_ATTEMPT_STARTED);
	net.Step(500);
	server->poll();
	EXPECT_EQ(refused, std::vector<RefusalReason>{RefusalReason::EncryptionMismatch});
}

// -------------------------------------------------------------------------------------------
// Quality
// -------------------------------------------------------------------------------------------

TEST_F(SessionEvents, BothEndsReportAConnectionThatGotSlow)
{
	std::vector<ConnectionQualityChanged> onServer, onClient;
	server->on<ConnectionQualityChanged>([&](const ConnectionQualityChanged &event)
	                                     { onServer.push_back(event); });
	ConnectClient();
	client->on<ConnectionQualityChanged>([&](const ConnectionQualityChanged &event)
	                                     { onClient.push_back(event); });
	Run(6000);
	EXPECT_TRUE(onServer.empty() && onClient.empty()) << "a good connection says nothing";
	SimulatedNetwork::LinkRule slow;
	slow.delayMs = 250;
	net.SetLinkBothWays(Host(*server), ClientPeer(), slow);
	Run(40000);
	ASSERT_FALSE(onServer.empty());
	EXPECT_GT(onServer.back().report.quality, ConnectionQuality::Good);
	EXPECT_GT(onServer.back().report.sample.pingMs, 149);
	EXPECT_EQ(onServer.back().connection.guid, ToPeerGuid(ClientPeer()->GetMyGUID()));
	ASSERT_FALSE(onClient.empty());
	EXPECT_EQ(onClient.back().connection.guid, ToPeerGuid(Host(*server)->GetMyGUID()));
}

TEST_F(SessionEvents, AnMtuStepDownIsReported)
{
	std::vector<ConnectionQualityChanged> changes;
	server->on<ConnectionQualityChanged>([&](const ConnectionQualityChanged &event)
	                                     { changes.push_back(event); });
	ConnectClient();
	Run(1500);
	const int before = Host(*server)->GetMTUSize(net.AddressOf(ClientPeer()));
	ASSERT_TRUE(net.StepDownMtu(Host(*server), net.AddressOf(ClientPeer())));
	Run(1500);
	ASSERT_EQ(changes.size(), 1u);
	EXPECT_TRUE(changes[0].report.mtuReduced);
	EXPECT_LT(changes[0].report.sample.mtu, before);
}

// -------------------------------------------------------------------------------------------
// The raw interface
// -------------------------------------------------------------------------------------------

TEST(PeerEvents, NothingIsCollectedUnlessAskedForAndTurningOffEmptiesTheQueue)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2);
	server->SetIncomingPassword("secret", 6);
	auto refuse = [&]
	{
		auto *peer = net.AddPeer(1);
		EXPECT_EQ(net.StartConnect(peer, server), CONNECTION_ATTEMPT_STARTED);
		EXPECT_TRUE(net.RunUntilReceived(peer, ID_INVALID_PASSWORD, 5000));
	};
	std::vector<PeerEvent> events(3);
	refuse();
	EXPECT_FALSE(server->TakePeerEvents(events));
	EXPECT_TRUE(events.empty());

	server->SetPeerEvents(PEER_EVENT_INBOUND_FLOOD | PEER_EVENT_QUALITY_CHANGED);
	refuse();
	EXPECT_FALSE(server->TakePeerEvents(events)) << "another kind";

	server->SetPeerEvents(PEER_EVENT_CONNECTION_REFUSED);
	refuse();
	ASSERT_TRUE(server->TakePeerEvents(events));
	ASSERT_EQ(events.size(), 1u);
	EXPECT_EQ(events[0].kind, PEER_EVENT_CONNECTION_REFUSED);
	EXPECT_EQ(events[0].refusal, RefusalReason::InvalidPassword);
	EXPECT_FALSE(server->TakePeerEvents(events)) << "taken once";

	refuse();
	server->SetPeerEvents(PEER_EVENT_NONE);
	server->SetPeerEvents(PEER_EVENT_CONNECTION_REFUSED);
	EXPECT_FALSE(server->TakePeerEvents(events));
}

TEST_F(SessionEvents, ACallbackThatIsRemovedStopsTheCollection)
{
	int refused = 0;
	server->on<ConnectionRefused>([&](const ConnectionRefused &)
	                              { ++refused; });
	server->poll();
	server->on<ConnectionRefused>(nullptr);
	server->poll();
	Host(*server)->SetIncomingPassword("secret", 6);
	auto *peer = net.AddPeer(1);
	ASSERT_EQ(net.StartConnect(peer, Host(*server)), CONNECTION_ATTEMPT_STARTED);
	ASSERT_TRUE(net.RunUntilReceived(peer, ID_INVALID_PASSWORD, 5000));
	std::vector<PeerEvent> events;
	EXPECT_FALSE(Host(*server)->TakePeerEvents(events));
	EXPECT_EQ(refused, 0);
}

TEST(PeerEvents, WaitingEventsAreBounded)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2);
	server->SetPeerEvents(PEER_EVENT_CONNECTION_REFUSED);
	BitStream request;
	request.Write(MessageID(ID_OPEN_CONNECTION_REQUEST_1));
	request.WriteAlignedBytes(RakPeer::GetOfflineMessageDataIdForTesting(), RakPeer::kOfflineMessageDataIdBytes);
	request.Write(static_cast<unsigned char>(RAKNET_PROTOCOL_VERSION + 1));
	request.PadWithZeroToByteLength(64);
	unsigned refused = 0;
	for (; refused < MAX_QUEUED_PEER_EVENTS + 2 * RefusalReporter::kPerWindow; ++refused)
	{
		net.InjectDatagram(Address(static_cast<unsigned short>(1000 + refused)), server, request.GetData(), static_cast<int>(request.GetNumberOfBytesUsed()));
		if (refused % RefusalReporter::kPerWindow == RefusalReporter::kPerWindow - 1)
		{
			net.Step(1100);
		}
	}
	std::vector<PeerEvent> events;
	ASSERT_TRUE(server->TakePeerEvents(events));
	EXPECT_EQ(events.size(), MAX_QUEUED_PEER_EVENTS);
	EXPECT_EQ(events[0].refusal, RefusalReason::IncompatibleProtocol);
	EXPECT_EQ(events[0].address, Address(1000));
	EXPECT_EQ(events[0].connection.guid, UNASSIGNED_PEER_GUID);
	EXPECT_EQ(events.back().lost, 0u);
	// The next one tells how many did not fit, and counts them as refusals not reported.
	for (unsigned i = 0; i < 2; ++i)
	{
		net.InjectDatagram(Address(static_cast<unsigned short>(1000 + refused + i)), server, request.GetData(), static_cast<int>(request.GetNumberOfBytesUsed()));
	}
	net.Step(100);
	ASSERT_TRUE(server->TakePeerEvents(events));
	ASSERT_EQ(events.size(), 2u);
	EXPECT_EQ(events[0].lost, 2 * RefusalReporter::kPerWindow);
	EXPECT_EQ(events[0].suppressed, 2 * RefusalReporter::kPerWindow);
	EXPECT_EQ(events[1].lost, 0u);
	EXPECT_EQ(events[1].suppressed, 0u);
}

// A Client on a peer that collected something else before must not take it for a change of quality.
TEST(PeerEvents, AKindNoLongerCollectedLeavesTheQueue)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2);
	server->SetIncomingPassword("secret", 6);
	server->SetPeerEvents(PEER_EVENT_CONNECTION_REFUSED | PEER_EVENT_QUALITY_CHANGED);
	auto *peer = net.AddPeer(1);
	ASSERT_EQ(net.StartConnect(peer, server), CONNECTION_ATTEMPT_STARTED);
	ASSERT_TRUE(net.RunUntilReceived(peer, ID_INVALID_PASSWORD, 5000));
	server->SetPeerEvents(PEER_EVENT_QUALITY_CHANGED);
	std::vector<PeerEvent> events;
	EXPECT_FALSE(server->TakePeerEvents(events));
	EXPECT_TRUE(events.empty());
}

// Two polls apart, a flood and the leave come together: the application hears of the leave only.
TEST_F(SessionEvents, NothingIsReportedOfAConnectionThatLeft)
{
	InboundRateLimit limit;
	limit.flood_per_second = 10;
	ASSERT_TRUE(server->transport().SetInboundRateLimit(limit));
	int floods = 0, left = 0;
	server->on<InboundFlood>([&](const InboundFlood &)
	                         { ++floods; });
	server->on<ClientDisconnected>([&](const ClientDisconnected &)
	                               { ++left; });
	ConnectClient();
	SendRaw(client->transport(), Host(*server), kKnownId, 1, 40);
	net.Step(100);
	ClientPeer()->CloseConnection(net.AddressOf(Host(*server)), true);
	net.Step(500);
	server->poll();
	EXPECT_EQ(left, 1);
	EXPECT_EQ(floods, 0);
}

TEST(PeerEvents, AConnectionInAReusedSlotStartsWithAGoodQuality)
{
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1); // one slot
	server->SetPeerEvents(PEER_EVENT_QUALITY_CHANGED);
	auto *slow = net.AddPeer(1);
	SimulatedNetwork::LinkRule rule;
	rule.delayMs = 250;
	net.SetLinkBothWays(server, slow, rule);
	ASSERT_TRUE(net.Connect(slow, server, 30000));
	net.Step(5000);
	std::vector<PeerEvent> events;
	ASSERT_TRUE(server->TakePeerEvents(events));
	EXPECT_EQ(events[0].quality.quality, ConnectionQuality::Poor);
	slow->CloseConnection(net.AddressOf(server), true);
	net.Step(2000);
	auto *fine = net.AddPeer(1);
	ASSERT_TRUE(net.Connect(fine, server, 30000));
	net.Step(12000);
	EXPECT_FALSE(server->TakePeerEvents(events)) << "nothing got better: it never was bad";
}
