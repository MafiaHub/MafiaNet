/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// RelayPlugin against a participant that does not follow the protocol, on the simulated network: the
// send parameters of a relayed message are bytes the participant wrote.

#include <gtest/gtest.h>
#include <cstdint>
#include <string>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/relay_plugin.h"

using namespace MafiaNet;

namespace relay_plugin_wire_tests_detail
{
class RelayPluginWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		server = net.AddPeer(8, 8);
		participant = net.AddPeer(8, 8);
		ASSERT_NE(server, nullptr);
		ASSERT_NE(participant, nullptr);
		server->AttachPlugin(&relay);
		ASSERT_TRUE(net.Connect(participant, server));
		ASSERT_EQ(relay.AddParticipantOnServer("alice", server->GetGuidFromSystemAddress(net.AddressOf(participant))), RPE_ADD_CLIENT_SUCCESS);
	}

	void TearDown() override
	{
		if (server)
		{
			server->DetachPlugin(&relay);
		}
	}

	// The participant asks the server to relay a message to itself with these send parameters.
	void RelayToSelf(unsigned char priority, unsigned char reliability, char channel)
	{
		BitStream payload;
		payload.Write(static_cast<uint32_t>(0xC0FFEE));
		BitStream bs;
		bs.Write(static_cast<MessageID>(ID_RELAY_PLUGIN));
		bs.Write(static_cast<MessageID>(RPE_MESSAGE_TO_SERVER_FROM_CLIENT));
		bs.Write(priority);
		bs.Write(reliability);
		bs.Write(channel);
		bs.WriteCompressed(std::string("alice"));
		bs.Write(&payload);
		ASSERT_NE(participant->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(server), false), 0u);
		net.RunUntil([]
		             { return false; },
		             500);
	}

	size_t Relayed()
	{
		size_t n = 0;
		for (const SimulatedNetwork::Message &m : net.Inbox(participant))
		{
			n += m.data.size() >= 2 && m.data[0] == ID_RELAY_PLUGIN && m.data[1] == RPE_MESSAGE_TO_CLIENT_FROM_SERVER;
		}
		return n;
	}

	SimulatedNetwork net;
	RakPeer *server = nullptr;
	RakPeer *participant = nullptr;
	RelayPlugin relay;
};
} // namespace relay_plugin_wire_tests_detail

using namespace relay_plugin_wire_tests_detail;

TEST_F(RelayPluginWire, MessageWithValidSendParametersIsRelayed)
{
	RelayToSelf(static_cast<unsigned char>(Priority::Low), static_cast<unsigned char>(Reliability::ReliableOrdered), 3);

	EXPECT_EQ(Relayed(), 1u);
}

// One past the last priority: the reliability layer indexes its per-priority arrays with it.
TEST_F(RelayPluginWire, MessageWithAnOutOfRangePriorityIsDropped)
{
	RelayToSelf(static_cast<unsigned char>(NUMBER_OF_PRIORITIES), static_cast<unsigned char>(Reliability::ReliableOrdered), 0);

	EXPECT_EQ(Relayed(), 0u);
}

TEST_F(RelayPluginWire, MessageWithAnOutOfRangeReliabilityIsDropped)
{
	RelayToSelf(static_cast<unsigned char>(Priority::High), 200, 0);

	EXPECT_EQ(Relayed(), 0u);
}

TEST_F(RelayPluginWire, MessageWithAnOutOfRangeChannelIsDropped)
{
	RelayToSelf(static_cast<unsigned char>(Priority::High), static_cast<unsigned char>(Reliability::ReliableOrdered), 40);

	EXPECT_EQ(Relayed(), 0u);
}

// The plugin's identifier with nothing behind it: the sub-identifier was read past the message.
TEST_F(RelayPluginWire, AMessageWithNoSubIdentifierIsIgnored)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_RELAY_PLUGIN));
	ASSERT_NE(participant->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(server), false), 0u);
	net.RunUntil([]
	             { return false; },
	             300);
	EXPECT_EQ(0u, Relayed());
}
