// Copyright (c) 2026, MafiaHub. MIT license.

// The server's grant pass (UpdateGrants) visits only the grants something can have changed for: the ones not yet
// published, with feedback requested, whose holder lost its replica, and every grant when eligibility may have
// changed. These tests pin the tick on which each outcome happens, which is the one a pass over every grant gives.

#include <gtest/gtest.h>

#include "mafianet/replication_manager.h"
#include "mafianet/snapshot_replica.h"
#include "SimulatedNetwork.h"

#include <vector>

using namespace MafiaNet;

namespace
{
constexpr ReplicaTypeId kCrateType{41};

struct CrateState
{
	uint8_t value = 0;
	void Write(BitStream &out) const { out.Write(value); }
	bool Read(BitStream &in) { return in.Read(value); }
};
struct CrateInput
{
	uint8_t value = 0;
	void Write(BitStream &out) const { out.Write(value); }
	bool Read(BitStream &in) { return in.Read(value); }
};
struct Crate : SnapshotReplica<CrateState>
{
	bool Apply(PeerGuid, const CrateInput &input)
	{
		state.value = input.value;
		return true;
	}
	// Taken out of, and kept off, every connection, even its holder's, which the grid keeps it visible to.
	bool withdrawn = false;
	RM3DestructionState QueryDestruction(Connection_RM3 *, ReplicaManager3 *) override { return withdrawn ? RM3DS_SEND_DESTRUCTION : RM3DS_DO_NOT_QUERY_DESTRUCTION; }
	RM3ConstructionState QueryConstruction(Connection_RM3 *, ReplicaManager3 *) override { return withdrawn ? RM3CS_NO_ACTION : RM3CS_SEND_CONSTRUCTION; }
};

// A server ticked by hand and one client that holds authority over `crates`, all at the middle of a 100 x 100 grid
// and within the client's radius.
class ReplicationGrantChecks : public ::testing::Test
{
protected:
	static constexpr size_t kCrates = 3;
	SimulatedNetwork net{57};
	RakPeer *server = net.AddPeer(1, 1);
	RakPeer *client = net.AddPeer(1);
	std::vector<Crate> crates = std::vector<Crate>(kCrates);
	PeerGuid driver = ToPeerGuid(client->GetMyGUID());
	std::vector<ReplicaEvent> events;

	ReplicationManager &Host() { return server->GetReplication(); }
	InterestGrid &Grid() { return Host().GetInterestGrid(); }
	Crate *Copy(size_t i) { return static_cast<Crate *>(client->GetReplication().FindReplica(crates[i].GetNetworkID())); }
	bool Holds(size_t i) { return Copy(i) && client->GetReplication().HasLocalAuthority(*Copy(i)); }

	void SetUp() override
	{
		for (auto *peer : {server, client})
		{
			auto &replication = peer->GetReplication();
			ASSERT_TRUE(replication.SetRole(peer == server ? ReplicationRole::Server : ReplicationRole::Client));
			ASSERT_TRUE(replication.RegisterReplica<Crate>(kCrateType, 1));
			ASSERT_TRUE((replication.RegisterOwnerUpdate<Crate, CrateInput>(1, &Crate::Apply)));
		}
		client->GetReplication().SetReplicaCallback([this](const ReplicaEvent &event)
		                                            { events.push_back(event); });
		ASSERT_TRUE(Grid().Configure({{0, 0}, {100, 100}, 10}));
		for (auto &crate : crates)
			ASSERT_TRUE(Host().Reference(&crate, SpatialScope{{50, 50}}));
		ASSERT_TRUE(net.Connect(client, server));
		ASSERT_TRUE(net.RunUntil([&]
		                         { return Host().GetPeerStatus(driver) == ReplicationPeerStatus::Active; }, 5000));
		ASSERT_TRUE(Grid().SetObserverRadius(driver, {50, 50}, 20, 30));
		Host().SetTickMode(ReplicationTickMode::Manual);
		for (auto &crate : crates)
			ASSERT_TRUE(Host().SetAuthority(crate, driver));
		for (int i = 0; i < 100 && !(Holds(0) && Holds(1) && Holds(2)); ++i)
			Tick();
		ASSERT_TRUE(Holds(0) && Holds(1) && Holds(2));
		// Published and idle: from here only a change brings a grant back into the pass.
		for (int i = 0; i < 3; ++i)
			Tick();
		events.clear();
	}
	void TearDown() override { client->GetReplication().SetReplicaCallback({}); }

	// One server tick, then the network delivers what it sent (no server tick in between).
	void Tick()
	{
		Host().Tick();
		net.Step(30);
	}
	// What the network delivers without a server tick.
	void Deliver() { net.Step(30); }
	// With SetSendInterval(2), ticks until one serves the client's connection: the next one does not, so whatever
	// that tick takes from the client is the grant pass's doing, not its construction pass's.
	void TickUntilServed()
	{
		const auto before = Host().GetStatistics(driver).constructionPasses;
		while (Host().GetStatistics(driver).constructionPasses == before)
			Tick();
		events.clear();
	}
	size_t Count(ReplicaEventKind kind) const
	{
		size_t count = 0;
		for (const auto &event : events)
			count += event.kind == kind;
		return count;
	}
};
} // namespace

// A holder moved to another world is revoked by the next tick, every grant at once, and not before it: before the
// replicas leave it, on a tick that does not serve its connection.
TEST_F(ReplicationGrantChecks, HolderInAnotherWorldIsRevokedOnTheNextTick)
{
	Host().SetSendInterval(2);
	TickUntilServed();
	Grid().SetObserverWorld(driver, 1, VIRTUAL_WORLD_DEFAULT);
	Deliver();
	EXPECT_TRUE(Holds(0) && Holds(1) && Holds(2));
	Tick();
	EXPECT_FALSE(Holds(0) || Holds(1) || Holds(2));
	EXPECT_EQ(Count(ReplicaEventKind::AuthorityLost), kCrates);
	EXPECT_EQ(Count(ReplicaEventKind::LeftScope), 0u);
	Tick();
	EXPECT_EQ(Count(ReplicaEventKind::LeftScope), kCrates);
}

// So is the grant of one replica moved to another world, and only that one.
TEST_F(ReplicationGrantChecks, ReplicaInAnotherWorldIsRevokedOnTheNextTick)
{
	Host().SetSendInterval(2);
	TickUntilServed();
	ASSERT_TRUE(Grid().SetScope(crates[1].GetNetworkID(), SpatialScope{{50, 50}, 1}));
	Deliver();
	EXPECT_TRUE(Holds(1));
	Tick();
	EXPECT_TRUE(Holds(0));
	EXPECT_FALSE(Holds(1));
	EXPECT_NE(Copy(1), nullptr);
	EXPECT_TRUE(Holds(2));
	EXPECT_EQ(Count(ReplicaEventKind::AuthorityLost), 1u);
	Tick();
	EXPECT_EQ(Copy(1), nullptr);
}

// An audience predicate can change its answer without telling the grid: every tick asks it again.
TEST_F(ReplicationGrantChecks, AudienceThatTurnsAgainstTheHolderRevokesOnTheNextTick)
{
	bool allowed = true;
	const NetworkID barred = crates[2].GetNetworkID();
	Grid().SetAudience([&](PeerGuid, NetworkID id)
	                   { return allowed || id != barred; });
	for (int i = 0; i < 3; ++i)
		Tick();
	ASSERT_TRUE(Holds(2));
	allowed = false;
	Deliver();
	EXPECT_TRUE(Holds(2));
	Tick();
	EXPECT_TRUE(Holds(0));
	EXPECT_TRUE(Holds(1));
	EXPECT_FALSE(Holds(2));
	Grid().SetAudience({});
}

// A holder whose replica is taken out of its connection loses the grant on the tick the replica leaves.
TEST_F(ReplicationGrantChecks, HolderThatLosesTheReplicaIsRevokedOnTheTickItLeaves)
{
	crates[0].withdrawn = true;
	Deliver();
	EXPECT_TRUE(Holds(0));
	Tick();
	EXPECT_EQ(Copy(0), nullptr);
	EXPECT_EQ(Count(ReplicaEventKind::AuthorityLost), 1u);
	EXPECT_EQ(Count(ReplicaEventKind::LeftScope), 1u);
	// The server dropped the grant on that tick: there is none left to revoke.
	EXPECT_FALSE(Host().RevokeAuthority(crates[0]));
	// Back on the connection: in scope again, without authority.
	crates[0].withdrawn = false;
	Tick();
	ASSERT_NE(Copy(0), nullptr);
	EXPECT_FALSE(Holds(0));
	EXPECT_TRUE(Holds(1));
}

// A new grant, a correction and a reassignment are each published on the next tick.
TEST_F(ReplicationGrantChecks, GrantsAndCorrectionsArePublishedOnTheNextTick)
{
	ASSERT_TRUE(Host().CorrectAuthority(crates[1]));
	Deliver();
	EXPECT_EQ(Count(ReplicaEventKind::AuthorityCorrected), 0u);
	Tick();
	EXPECT_EQ(Count(ReplicaEventKind::AuthorityCorrected), 1u);
	ASSERT_TRUE(Host().RevokeAuthority(crates[2]));
	Tick();
	EXPECT_FALSE(Holds(2));
	ASSERT_TRUE(Host().SetAuthority(crates[2], driver));
	Deliver();
	EXPECT_FALSE(Holds(2));
	Tick();
	EXPECT_TRUE(Holds(2));
}

// With feedback requested, a correction follows each report, and each state change the server makes afterwards.
TEST_F(ReplicationGrantChecks, FeedbackIsPublishedOnEveryTickThatChangesState)
{
	OwnerInputStamp sent;
	ASSERT_TRUE(client->GetReplication().SendOwnerUpdate(*Copy(0), CrateInput{7}, sent));
	Deliver();
	ASSERT_EQ(crates[0].state.value, 7u);
	EXPECT_EQ(Count(ReplicaEventKind::InputProcessed), 0u);
	Tick();
	ASSERT_EQ(Count(ReplicaEventKind::InputProcessed), 1u);
	EXPECT_EQ(events.back().input.sequence, sent.sequence);
	// Nothing changed: no correction.
	Tick();
	EXPECT_EQ(Count(ReplicaEventKind::InputProcessed), 1u);
	// The server changes the state: its owner is corrected on that tick.
	crates[0].state.value = 9;
	Tick();
	EXPECT_EQ(Count(ReplicaEventKind::InputProcessed), 2u);
	EXPECT_EQ(Copy(0)->state.value, 9u);
	Tick();
	EXPECT_EQ(Count(ReplicaEventKind::InputProcessed), 2u);
}

// A grant made while its holder does not have the replica is published on the tick the replica reaches it.
TEST_F(ReplicationGrantChecks, GrantWaitsForTheHoldersReplica)
{
	crates[1].withdrawn = true;
	Tick();
	ASSERT_EQ(Copy(1), nullptr);
	ASSERT_TRUE(Host().SetAuthority(crates[1], driver));
	Tick();
	EXPECT_FALSE(Holds(1));
	crates[1].withdrawn = false;
	Tick();
	EXPECT_TRUE(Holds(1));
	EXPECT_TRUE(Holds(0));
}
