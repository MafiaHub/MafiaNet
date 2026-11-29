// Copyright (c) 2026, MafiaHub. MIT license.
#include <gtest/gtest.h>
#include "SimulatedNetwork.h"
#include "mafianet/snapshot_replica.h"
#include <memory>
#include <string>
#include <vector>

using namespace MafiaNet;
namespace
{
struct Counter
{
	uint32_t value = 0;
	void Write(BitStream &out) const { out.Write(value); }
	bool Read(BitStream &in) { return in.Read(value); }
};
struct Beacon : SnapshotReplica<Counter>
{
};
constexpr ReplicaTypeId beaconType{33};

// A server whose clients all see every beacon (referenced without a scope). Every pass changes every beacon, so a
// connection is sent state exactly on the passes that serve it, which its stateBytes show as they happen.
class ReplicationSendInterval : public ::testing::Test
{
protected:
	SimulatedNetwork net;
	RakPeer *server = net.AddPeer(16, 16);
	ReplicationManager &host = server->GetReplication();
	struct Client
	{
		RakPeer *peer = nullptr;
		PeerGuid guid = UNASSIGNED_PEER_GUID;
		bool connected = true;
	};
	std::vector<Client> clients;
	std::vector<std::unique_ptr<Beacon>> beacons;
	void SetUp() override
	{
		ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
		ASSERT_TRUE(host.RegisterReplica<Beacon>(beaconType, 1));
		host.SetTickMode(ReplicationTickMode::Manual);
		host.SetSerializeInterval(0);
	}
	void TearDown() override
	{
		for (auto &beacon : beacons)
			host.Dereference(beacon.get());
	}
	// A client whose session is active, so the server has its connection.
	size_t Join()
	{
		Client client;
		client.peer = net.AddPeer(1);
		auto &replication = client.peer->GetReplication();
		EXPECT_TRUE(replication.SetRole(ReplicationRole::Client));
		EXPECT_TRUE(replication.RegisterReplica<Beacon>(beaconType, 1));
		EXPECT_TRUE(net.Connect(client.peer, server));
		client.guid = ToPeerGuid(client.peer->GetMyGUID());
		EXPECT_TRUE(net.RunUntil([&]
		                         { return host.GetPeerStatus(client.guid) == ReplicationPeerStatus::Active; }, 3000));
		clients.push_back(client);
		return clients.size() - 1;
	}
	void Leave(size_t index)
	{
		const auto before = host.GetConnectionCount();
		server->CloseConnection(clients[index].peer->GetMyGUID(), true);
		clients[index].connected = false;
		EXPECT_TRUE(net.RunUntil([&]
		                         { return host.GetConnectionCount() < before; }, 3000));
	}
	void Add()
	{
		beacons.push_back(std::make_unique<Beacon>());
		EXPECT_TRUE(host.Reference(beacons.back().get()));
	}
	// One Tick with every beacon changed: for each client, whether it was sent state.
	std::vector<bool> Pass()
	{
		std::vector<uint64_t> before;
		for (const auto &client : clients)
			before.push_back(host.GetStatistics(client.guid).stateBytes);
		for (auto &beacon : beacons)
			++beacon->state.value;
		host.Tick();
		std::vector<bool> served;
		for (size_t i = 0; i < clients.size(); ++i)
			served.push_back(clients[i].connected && host.GetStatistics(clients[i].guid).stateBytes > before[i]);
		net.Step(33);
		return served;
	}
	unsigned Count(const std::vector<bool> &served) const
	{
		unsigned count = 0;
		for (size_t i = 0; i < served.size(); ++i)
			count += served[i] && clients[i].connected ? 1u : 0u;
		return count;
	}
	unsigned Connected() const
	{
		unsigned count = 0;
		for (const auto &client : clients)
			count += client.connected ? 1u : 0u;
		return count;
	}
	// Every client still connected was served on exactly one of the two passes.
	void ExpectAlternation(const std::vector<bool> &previous, const std::vector<bool> &current, const std::string &where) const
	{
		for (size_t i = 0; i < previous.size() && i < current.size(); ++i)
		{
			if (clients[i].connected)
			{
				EXPECT_NE(previous[i], current[i]) << where << " client " << i;
			}
		}
	}
	bool Constructed(size_t client, Beacon &beacon) const { return clients[client].peer->GetReplication().FindReplica(beacon.GetNetworkID()) != nullptr; }
	// Ticks, at most limit of them, until the client has every beacon constructed; limit + 1 if it never does.
	unsigned TicksUntilConstructed(size_t client, unsigned limit)
	{
		for (unsigned tick = 1; tick <= limit; ++tick)
		{
			Pass();
			net.Step(100);
			bool all = true;
			for (const auto &beacon : beacons)
				all = all && Constructed(client, *beacon);
			if (all)
				return tick;
		}
		return limit + 1;
	}
};
} // namespace

TEST_F(ReplicationSendInterval, ZeroIsOneAndOneIsTheDefault)
{
	EXPECT_EQ(host.GetSendInterval(), 1u);
	host.SetSendInterval(0);
	EXPECT_EQ(host.GetSendInterval(), 1u);
	host.SetSendInterval(3);
	EXPECT_EQ(host.GetSendInterval(), 3u);
}

TEST_F(ReplicationSendInterval, IntervalOneServesEveryConnectionEveryTick)
{
	for (int i = 0; i < 4; ++i)
		Join();
	Add();
	for (int i = 0; i < 3; ++i)
		Pass();
	for (int i = 0; i < 6; ++i)
		EXPECT_EQ(Count(Pass()), 4u);
}

// With an interval of 2, each Tick serves half the connections (rounded either way) and each connection is served on
// every other Tick, never twice in a row and never skipped twice.
TEST_F(ReplicationSendInterval, IntervalTwoServesHalfTheConnectionsEachTickAndEachOneEveryOtherTick)
{
	host.SetSendInterval(2);
	for (int i = 0; i < 7; ++i)
		Join();
	Add();
	Add();
	for (int i = 0; i < 4; ++i)
		Pass();
	auto previous = Pass();
	for (int tick = 0; tick < 12; ++tick)
	{
		const auto current = Pass();
		const unsigned count = Count(current);
		EXPECT_TRUE(count == 3u || count == 4u) << "tick " << tick << " served " << count;
		ExpectAlternation(previous, current, "tick " + std::to_string(tick));
		previous = current;
	}
}

// Joins take the least loaded phase and leaves move nobody: the balance holds, no connection is served twice in a row
// or skipped for a whole interval, and a new connection is constructed within the interval.
TEST_F(ReplicationSendInterval, JoinsAndLeavesKeepTheBalanceWithoutSkippingOrDoubleServing)
{
	host.SetSendInterval(2);
	Add();
	for (int i = 0; i < 4; ++i)
		Join();
	for (int i = 0; i < 4; ++i)
		Pass();
	auto previous = Pass();
	for (int round = 0; round < 6; ++round)
	{
		// Two passes before the change, so the next is served by the other phase from the last one.
		const auto current = Pass();
		ExpectAlternation(previous, current, "round " + std::to_string(round));
		previous = current;
		if (round % 2 == 0)
		{
			const size_t joined = Join();
			// Balanced phases before the first join (two and two): it takes the phase the next Tick serves, and gets its
			// construction there. Otherwise it is constructed within the interval.
			const unsigned ticks = TicksUntilConstructed(joined, 2);
			EXPECT_LE(ticks, round == 0 ? 1u : 2u) << "round " << round;
			// TicksUntilConstructed ran passes: start the alternation check again from its last one.
			previous = Pass();
		}
		else
		{
			// Clients 0 and 3 of the first four leave, then client 5, which joined in round 2.
			Leave(round == 1 ? 0 : static_cast<size_t>(round));
			const auto after = Pass();
			ExpectAlternation(previous, after, "after leave " + std::to_string(round));
			previous = after;
		}
		const auto check = Pass();
		ExpectAlternation(previous, check, "check " + std::to_string(round));
		const unsigned count = Count(check), half = Connected() / 2;
		EXPECT_GE(count + 1, half) << "round " << round;
		EXPECT_LE(count, Connected() - half + 1) << "round " << round;
		previous = check;
	}
}

TEST_F(ReplicationSendInterval, ANewObjectIsConstructedWithinTheInterval)
{
	host.SetSendInterval(3);
	for (int i = 0; i < 5; ++i)
		Join();
	Add();
	for (int i = 0; i < 4; ++i)
		Pass();
	Add();
	for (int tick = 0; tick < 3; ++tick)
		Pass();
	net.Step(200);
	for (size_t i = 0; i < clients.size(); ++i)
		EXPECT_TRUE(Constructed(i, *beacons.back())) << "client " << i;
}

// State changes still arrive with an interval: once the beacons stop changing, every client ends with the latest value.
TEST_F(ReplicationSendInterval, TheLatestValueArrives)
{
	host.SetSendInterval(2);
	for (int i = 0; i < 5; ++i)
		Join();
	Add();
	Add();
	for (int i = 0; i < 9; ++i)
		Pass();
	beacons[1]->state.value += 100;
	for (int i = 0; i < 2; ++i)
	{
		host.Tick();
		net.Step(33);
	}
	net.Step(200);
	for (size_t c = 0; c < clients.size(); ++c)
	{
		for (const auto &beacon : beacons)
		{
			auto *remote = static_cast<Beacon *>(clients[c].peer->GetReplication().FindReplica(beacon->GetNetworkID()));
			ASSERT_NE(remote, nullptr);
			EXPECT_EQ(remote->state.value, beacon->state.value) << "client " << c;
		}
	}
}

TEST_F(ReplicationSendInterval, ARuntimeChangeServesEachConnectionOnceEveryNewInterval)
{
	for (int i = 0; i < 6; ++i)
		Join();
	Add();
	for (int i = 0; i < 3; ++i)
		Pass();
	host.SetSendInterval(3);
	std::vector<std::vector<bool>> history;
	for (int i = 0; i < 9; ++i)
		history.push_back(Pass());
	for (size_t tick = 0; tick < history.size(); ++tick)
		EXPECT_EQ(Count(history[tick]), 2u) << "tick " << tick;
	for (size_t c = 0; c < clients.size(); ++c)
	{
		unsigned served = 0;
		for (size_t tick = 0; tick < history.size(); ++tick)
		{
			served += history[tick][c] ? 1u : 0u;
			if (tick >= 3)
			{
				EXPECT_EQ(history[tick][c], history[tick - 3][c]) << "client " << c << " tick " << tick;
			}
		}
		EXPECT_EQ(served, 3u) << "client " << c;
	}
	host.SetSendInterval(1);
	Pass();
	EXPECT_EQ(Count(Pass()), 6u);
}

// A Tick that does not serve a connection holds nothing back for it: its deferredState and notDueState are 0 there,
// so summing them over Ticks counts each held-back replica once per pass that served the connection.
TEST_F(ReplicationSendInterval, ASkippedPassReportsNothingHeldBack)
{
	host.SetSendInterval(2);
	const size_t only = Join();
	for (int i = 0; i < 6; ++i)
		Add();
	// The first beacon is sent on every pass that serves the connection, the others once every four of its passes.
	for (size_t i = 1; i < beacons.size(); ++i)
	{
		ASSERT_TRUE(host.SetUpdateInterval(clients[only].guid, *beacons[i], 4));
	}
	for (int i = 0; i < 4; ++i)
		Pass();
	unsigned served = 0, servedWithNotDue = 0, skippedClean = 0;
	for (int i = 0; i < 8; ++i)
	{
		const bool sent = Pass()[only];
		const auto stats = host.GetStatistics(clients[only].guid);
		if (sent)
		{
			++served;
			servedWithNotDue += stats.notDueState > 0 ? 1u : 0u;
		}
		else
			skippedClean += stats.deferredState == 0 && stats.notDueState == 0 ? 1u : 0u;
	}
	EXPECT_EQ(served, 4u);
	EXPECT_GE(servedWithNotDue, 2u);
	EXPECT_EQ(skippedClean, 4u);
}

// A connection skipped on the last Tick with an interval of 2 still gets a change made on that Tick once the interval
// is back to 1, although the value then stays the same: it compares with its own baseline, not the one the served
// connection advanced.
TEST_F(ReplicationSendInterval, AChangeSkippedBeforeReturningToIntervalOneStillArrives)
{
	for (int i = 0; i < 2; ++i)
		Join();
	Add();
	for (int i = 0; i < 3; ++i)
		Pass();
	host.SetSendInterval(2);
	const auto served = Pass();
	ASSERT_EQ(Count(served), 1u);
	host.SetSendInterval(1);
	for (int i = 0; i < 2; ++i)
	{
		host.Tick();
		net.Step(33);
	}
	net.Step(200);
	for (size_t c = 0; c < clients.size(); ++c)
	{
		auto *remote = static_cast<Beacon *>(clients[c].peer->GetReplication().FindReplica(beacons[0]->GetNetworkID()));
		ASSERT_NE(remote, nullptr);
		EXPECT_EQ(remote->state.value, beacons[0]->state.value) << "client " << c << (served[c] ? " (served)" : " (skipped)");
	}
}

// A connection added on a Tick that does not serve it has had no construction pass: constructionPasses is 0, so its
// desired == constructed == 0 does not mean everything was constructed. Its first served Tick sets all of them.
TEST_F(ReplicationSendInterval, AConnectionNotYetServedReportsNoConstructionPass)
{
	host.SetSendInterval(2);
	const size_t first = Join();
	Add();
	Add();
	for (int i = 0; i < 4; ++i)
		Pass();
	// Join right after a Tick that skipped the first client: the next Tick serves the first client's phase, and the
	// new one takes the other, emptier phase.
	while (Pass()[first])
	{
	}
	const size_t late = Join();
	const auto firstPasses = host.GetStatistics(clients[first].guid).constructionPasses;
	host.Tick();
	net.Step(33);
	auto stats = host.GetStatistics(clients[late].guid);
	EXPECT_EQ(stats.constructionPasses, 0u);
	EXPECT_EQ(stats.desired, 0u);
	EXPECT_EQ(stats.constructed, 0u);
	// That Tick served the first client.
	EXPECT_EQ(host.GetStatistics(clients[first].guid).constructionPasses, firstPasses + 1);
	host.Tick();
	net.Step(33);
	stats = host.GetStatistics(clients[late].guid);
	EXPECT_EQ(stats.constructionPasses, 1u);
	EXPECT_EQ(stats.desired, 2u);
	EXPECT_EQ(stats.constructed, 2u);
	EXPECT_EQ(stats.deferred, 0u);
}

TEST_F(ReplicationSendInterval, IntervalOneRunsAConstructionPassForEveryConnectionEveryTick)
{
	for (int i = 0; i < 3; ++i)
		Join();
	Add();
	for (uint64_t tick = 1; tick <= 4; ++tick)
	{
		Pass();
		for (const auto &client : clients)
		{
			EXPECT_EQ(host.GetStatistics(client.guid).constructionPasses, tick);
		}
	}
	EXPECT_EQ(host.GetStatistics().constructionPasses, 12u);
}
