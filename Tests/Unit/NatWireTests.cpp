/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// The NAT plugins against what the other side chooses to send. Each case was a RakAssert, which
// stops a Debug build; the handlers are called directly, on peers that are not started.

#include <gtest/gtest.h>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/nat_punchthrough_client.h"
#include "mafianet/nat_type_detection_common.h"
#include "mafianet/nat_type_detection_server.h"
#include "mafianet/peer.h"
#include "mafianet/socket2.h"

using namespace MafiaNet;

namespace nat_wire_tests_detail
{
// A peer whose facilitator reports the external address the test chooses, and that records what
// the plugin sends instead of sending it.
class PeerSeenFromOutside : public RakPeer
{
public:
	SystemAddress GetExternalID(const SystemAddress) const override { return external; }

	uint32_t Send(const BitStream *bitStream, Priority, Reliability, char, const AddressOrGUID, bool, uint32_t) override
	{
		sent.emplace_back(bitStream->GetData(), bitStream->GetData() + bitStream->GetNumberOfBytesUsed());
		return 1;
	}

	SystemAddress external;
	std::vector<std::vector<unsigned char>> sent;
};

// Hands the client the facilitator's "what is your most recent port" and returns the port answered.
static unsigned short AskMostRecentPort(NatPunchthroughClient &client, PeerSeenFromOutside &peer, const SystemAddress &facilitator)
{
	BitStream request;
	request.Write(static_cast<MessageID>(ID_NAT_GET_MOST_RECENT_PORT));
	request.Write(static_cast<uint16_t>(7));
	Packet packet;
	packet.systemAddress = facilitator;
	packet.data = request.GetData();
	packet.length = request.GetNumberOfBytesUsed();
	packet.bitSize = request.GetNumberOfBitsUsed();
	packet.wasGeneratedLocally = false;
	peer.sent.clear();
	client.OnReceive(&packet);

	// The answer, among whatever else the client sends.
	unsigned short port = 0xFFFF;
	for (std::vector<unsigned char> &message : peer.sent)
	{
		if (!message.empty() && message[0] == ID_NAT_GET_MOST_RECENT_PORT)
		{
			BitStream reply(message.data(), static_cast<unsigned int>(message.size()), false);
			reply.IgnoreBytes(sizeof(MessageID) + sizeof(uint16_t));
			reply.Read(port);
		}
	}
	return port;
}
} // namespace nat_wire_tests_detail

using namespace nat_wire_tests_detail;

// The external address is what the facilitator said it sees this system at: a port of zero is its
// to send. It is answered as it is, and replaced once the facilitator reports a port.
TEST(NatWire, AnExternalPortOfZeroIsAnsweredThenReplaced)
{
	PeerSeenFromOutside peer;
	NatPunchthroughClient client;
	peer.AttachPlugin(&client);
	SystemAddress facilitator;
	ASSERT_TRUE(facilitator.FromString("10.0.0.1|61111"));
	ASSERT_TRUE(peer.external.FromString("10.0.0.2|0"));

	EXPECT_EQ(0, AskMostRecentPort(client, peer, facilitator));

	ASSERT_TRUE(peer.external.FromString("10.0.0.2|4000"));
	EXPECT_EQ(4000, AskMostRecentPort(client, peer, facilitator));

	peer.DetachPlugin(&client);
}

// Anyone can send a datagram to the detection socket. One that ends inside the sender's GUID is
// let go, like one from a sender no detection is running for.
TEST(NatWire, ADetectionDatagramCutShortIsIgnored)
{
	NatTypeDetectionServer server;
	for (int bytes : {1, 3, static_cast<int>(sizeof(MessageID) + RakNetGUID::size())})
	{
		RNS2RecvStruct *datagram = server.AllocRNS2RecvStruct();
		memset(datagram->data, 0, sizeof(datagram->data));
		datagram->data[0] = static_cast<char>(NAT_TYPE_PORT_RESTRICTED);
		datagram->bytesRead = bytes;
		datagram->socket = nullptr; // the server is not started: its sockets are null as well
		ASSERT_TRUE(datagram->systemAddress.FromString("10.0.0.3|5000"));
		server.OnRNS2Recv(datagram);
	}

	server.Update(); // frees them

	SUCCEED();
}
