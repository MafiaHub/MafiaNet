/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// The UDP proxy plugins against connected peers that do not follow the protocol, on the simulated
// network.

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/udp_proxy_client.h"
#include "mafianet/udp_proxy_common.h"
#include "mafianet/udp_proxy_coordinator.h"
#include "mafianet/udp_proxy_server.h"

using namespace MafiaNet;

namespace udp_proxy_wire_tests_detail
{
static SystemAddress Address(const char *text)
{
	SystemAddress address;
	EXPECT_TRUE(address.FromString(text));
	return address;
}
}
using namespace udp_proxy_wire_tests_detail;

// "Ping these servers" that announces 65535 servers and lists one: the client pinged that one
// 65535 times, and reported as many back.
TEST(UdpProxyClientWire, PingRequestListsServersOnlyAsFarAsItsMessage)
{
	UDPProxyClient client;
	SimulatedNetwork net;
	RakPeer *victim = net.AddPeer(8, 8);
	RakPeer *sender = net.AddPeer(8, 8);
	ASSERT_NE(victim, nullptr);
	ASSERT_NE(sender, nullptr);
	victim->AttachPlugin(&client);
	ASSERT_TRUE(net.Connect(sender, victim));

	const SystemAddress pinged = Address("10.9.9.9|7777");
	int pings = 0;
	net.SetTap([&](const SystemAddress &, const SystemAddress &to, const char *, int)
	           { pings += to == pinged; });

	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_GENERAL));
	bs.Write(static_cast<MessageID>(ID_UDP_PROXY_PING_SERVERS_FROM_COORDINATOR_TO_CLIENT));
	bs.Write(net.AddressOf(victim));
	bs.Write(Address("10.8.8.8|6666"));
	bs.Write(RakNetGUID(42));
	bs.Write(static_cast<unsigned short>(65535));
	bs.Write(pinged);
	ASSERT_NE(sender->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(victim), false), 0u);
	net.RunUntil([]
	             { return false; },
	             500);

	EXPECT_GE(pings, 1);
	EXPECT_LE(pings, 4);
	victim->DetachPlugin(&client);
}
