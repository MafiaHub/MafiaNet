/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// FullyConnectedMesh2 against a connected peer that does not follow the protocol, on the simulated
// network.

#include <gtest/gtest.h>
#include <cstdint>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/fully_connected_mesh2.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace fully_connected_mesh2_wire_tests_detail
{
class FullyConnectedMesh2Wire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		victim = net.AddPeer(8, 8);
		attacker = net.AddPeer(8, 8);
		ASSERT_NE(victim, nullptr);
		ASSERT_NE(attacker, nullptr);
		victim->AttachPlugin(&mesh);
		ASSERT_TRUE(net.Connect(attacker, victim));
	}

	void TearDown() override
	{
		if (victim)
		{
			victim->DetachPlugin(&mesh);
		}
	}

	void Send(const BitStream &bs)
	{
		ASSERT_NE(attacker->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(victim), false), 0u);
	}

	// Runs until the victim has processed everything sent so far.
	void Settle()
	{
		BitStream marker;
		marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
		Send(marker);
		const int wanted = ++markers;
		ASSERT_TRUE(net.RunUntil([&]
		                         {
			                         int seen = 0;
			                         for (const SimulatedNetwork::Message &m : net.Inbox(victim)){
				                         if (m.id == ID_USER_PACKET_ENUM){
					                         ++seen;
}}
			                         return seen >= wanted; },
		                         5000));
	}

	// One member of ID_FCM2_VERIFIED_JOIN_START, with 32 bits of user data.
	static void WriteMember(BitStream &bs, uint64_t guid)
	{
		SystemAddress address;
		ASSERT_TRUE(address.FromString("10.0.0.9|1000"));
		bs.Write(RakNetGUID(guid));
		bs.Write(address);
		bs.Write(static_cast<BitSize_t>(32));
		bs.Write(static_cast<uint32_t>(0xC0FFEE));
		bs.AlignWriteToByteBoundary();
	}

	size_t MembersToProcess()
	{
		std::vector<SystemAddress> addresses;
		std::vector<RakNetGUID> guids;
		std::vector<BitStream *> userData;
		mesh.GetVerifiedJoinRequiredProcessingList(victim->GetGuidFromSystemAddress(net.AddressOf(attacker)), addresses, guids, userData);
		return guids.size();
	}

	SimulatedNetwork net;
	RakPeer *victim = nullptr;
	RakPeer *attacker = nullptr;
	FullyConnectedMesh2 mesh;
	int markers = 0;
};
} // namespace fully_connected_mesh2_wire_tests_detail

using namespace fully_connected_mesh2_wire_tests_detail;

// A join whose member carries user data, then its failure: the user data was deleted twice.
TEST_F(FullyConnectedMesh2Wire, FailedJoinFreesMemberUserDataOnce)
{
	BitStream start;
	start.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_START));
	start.Write(static_cast<unsigned short>(1));
	WriteMember(start, 777);
	Send(start);
	Settle();
	ASSERT_EQ(MembersToProcess(), 1u);

	BitStream failed;
	failed.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_FAILED));
	Send(failed);
	Settle();

	EXPECT_EQ(MembersToProcess(), 0u);
}

// ID_REMOTE_NEW_INCOMING_CONNECTION that announces four billion systems and lists none: the victim
// called Connect once per announced system. Without the fix this test does not end.
TEST_F(FullyConnectedMesh2Wire, RemoteConnectionListStopsWhereTheMessageEnds)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_REMOTE_NEW_INCOMING_CONNECTION));
	bs.Write(static_cast<uint32_t>(0xFFFFFFFF));
	Send(bs);
	Settle();

	EXPECT_EQ(victim->NumberOfConnections(), 1u);
}

// A join start that announces 65535 members and lists none recorded 65535 of them.
TEST_F(FullyConnectedMesh2Wire, JoinStartWithoutItsMembersIsDropped)
{
	BitStream start;
	start.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_START));
	start.Write(static_cast<unsigned short>(65535));
	Send(start);
	Settle();

	EXPECT_EQ(MembersToProcess(), 0u);
}

// The same on a join already in progress: an update that is cut short changes nothing. It used to
// be applied up to the cut, which took the members after it for no longer needed and answered that
// the join was verified.
TEST_F(FullyConnectedMesh2Wire, JoinUpdateCutShortLeavesTheJoinAsItWas)
{
	BitStream start;
	start.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_START));
	start.Write(static_cast<unsigned short>(1));
	WriteMember(start, 777);
	Send(start);
	Settle();
	ASSERT_EQ(MembersToProcess(), 1u);

	// The member again, announcing user data the message does not hold.
	SystemAddress address;
	ASSERT_TRUE(address.FromString("10.0.0.9|1000"));
	BitStream update;
	update.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_START));
	update.Write(static_cast<unsigned short>(1));
	update.Write(RakNetGUID(777));
	update.Write(address);
	update.Write(static_cast<BitSize_t>(32));
	Send(update);
	Settle();

	EXPECT_EQ(MembersToProcess(), 1u);
	for (const SimulatedNetwork::Message &m : net.Inbox(attacker))
	{
		EXPECT_NE(m.id, ID_FCM2_VERIFIED_JOIN_CAPABLE);
	}
}

// A whole update replaces the list: members it adds are processed too.
TEST_F(FullyConnectedMesh2Wire, JoinUpdateAddsItsNewMembers)
{
	BitStream start;
	start.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_START));
	start.Write(static_cast<unsigned short>(1));
	WriteMember(start, 777);
	Send(start);
	Settle();
	ASSERT_EQ(MembersToProcess(), 1u);

	BitStream update;
	update.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_START));
	update.Write(static_cast<unsigned short>(2));
	WriteMember(update, 777);
	WriteMember(update, 778);
	Send(update);
	Settle();

	EXPECT_EQ(MembersToProcess(), 2u);
}

// "I can join" from a system that is already in the mesh. Not a RakAssert: it is what a peer sent.
TEST_F(FullyConnectedMesh2Wire, JoinCapableFromAParticipantIsIgnored)
{
	const RakNetGUID attackerGuid = victim->GetGuidFromSystemAddress(net.AddressOf(attacker));
	mesh.AddParticipant(attackerGuid);
	ASSERT_TRUE(mesh.HasParticipant(attackerGuid));

	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_FCM2_VERIFIED_JOIN_CAPABLE));
	bs.Write(static_cast<unsigned short>(0));
	Send(bs);
	Settle();
	EXPECT_TRUE(mesh.HasParticipant(attackerGuid));
	EXPECT_EQ(0u, MembersToProcess());
}
