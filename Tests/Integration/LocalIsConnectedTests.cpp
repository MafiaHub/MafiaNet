/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

#include "SessionTestHelpers.h"
#include <gtest/gtest.h>

#include "mafianet/peer_interface.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/bit_stream.h"
#include "mafianet/peer.h"
#include "mafianet/sleep.h"
#include "mafianet/time.h"
#include "mafianet/get_time.h"
#include "CommonFunctions.h"
#include "TestHelpers.h"

#include <string.h>

using namespace MafiaNet;

/*
Description:
Tests

IsLocalIP
SendLoopback
GetConnectionState
GetLocalIP
GetInternalID

Success conditions:
All tests pass

Failure conditions:
Any test fails

RakPeerInterface Functions used, tested indirectly by its use:
Startup
SetMaximumIncomingConnections
Receive
DeallocatePacket
Send

RakPeerInterface Functions Explicitly Tested:
IsLocalIP
SendLoopback
GetConnectionState
GetLocalIP
GetInternalID
*/
class LocalIsConnected : public ::testing::Test
{
protected:
	void TearDown() override
	{
		const std::size_t theSize = destroyList.size();

		// Shutdown all peers before destroying to let threads clean up
		for (std::size_t i = 0; i < theSize; i++)
		{
			destroyList[i]->Shutdown(100);
		}

		for (std::size_t i = 0; i < theSize; i++)
		{
			RakPeerInterface::DestroyInstance(destroyList[i]);
		}
	}

	std::vector<RakPeerInterface *> destroyList;
};

TEST_F(LocalIsConnected, ConnectionStateAndLocalAddressQueries)
{
	RakPeerInterface *server, *client;

	server = RakPeerInterface::GetInstance();
	destroyList.push_back(server);
	client = RakPeerInterface::GetInstance();
	destroyList.push_back(client);

	// The client keeps binding all interfaces (port 0): the GetLocalIP/IsLocalIP/
	// GetInternalID checks below are about its local addresses.
	SocketDescriptor clientSd;
	ASSERT_EQ(client->Startup(1, &clientSd, 1), RAKNET_STARTED);
	const unsigned short serverPort = TestHelpers::StartOnLoopback(server, 1, 1);
	ASSERT_NE(serverPort, 0) << "Server failed to start";

	SystemAddress serverAddress;

	serverAddress.SetBinaryAddress("127.0.0.1");
	serverAddress.SetPortHostOrder(serverPort);
	TimeMS entryTime = GetTimeMS();
	bool lastConnect = false;

	// Testing GetConnectionState
	while (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true) && GetTimeMS() - entryTime < 5000)
	{

		if (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true, true, true, true))
		{
			lastConnect = client->Connect("127.0.0.1", serverAddress.GetPort(), 0, 0) == CONNECTION_ATTEMPT_STARTED;
		}

		SessionTestHelpers::DrainAndAcceptRequests(server);
		RakSleep(100);
	}

	//Use thise method to only check if the connect function fails, detecting connected client is done next
	ASSERT_TRUE(lastConnect) << "Client could not connect after 5 seconds";

	ASSERT_TRUE(CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true)) << "IsConnected did not detect connected client";

	client->CloseConnection(serverAddress, true, 0, MafiaNet::Priority::Low);

	ASSERT_TRUE(CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true, false, false, true)) << "IsConnected did not detect disconnecting client";

	RakSleep(1000);
	client->Connect("127.0.0.1", serverAddress.GetPort(), 0, 0);

	ASSERT_TRUE(CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true, true, true)) << "IsConnected did not detect connecting client";

	entryTime = GetTimeMS();

	while (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true) && GetTimeMS() - entryTime < 5000)
	{

		if (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true, true, true, true))
		{
			client->Connect("127.0.0.1", serverAddress.GetPort(), 0, 0);
		}

		SessionTestHelpers::DrainAndAcceptRequests(server);
		RakSleep(100);
	}

	ASSERT_TRUE(CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true)) << "Client could not connect after 5 seconds";

	// Testing IsLocalIP
	ASSERT_TRUE(client->IsLocalIP("127.0.0.1")) << "IsLocalIP failed test";

	// Testing SendLoopback
	char str[] = "AAAAAAAAAA";
	str[0] = (char) (unsigned char) (ID_USER_PACKET_ENUM + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);
	client->SendLoopback(str, (int) strlen(str) + 1);

	bool recievedPacket = false;
	Packet *packet;

	TimeMS stopWaiting = GetTimeMS() + 1000;
	while (GetTimeMS() < stopWaiting)
	{

		for (packet = client->Receive(); packet; client->DeallocatePacket(packet), packet = client->Receive())
		{

			if (packet->data[0] == ID_USER_PACKET_ENUM + 1)
			{

				recievedPacket = true;
			}
		}
	}

	ASSERT_TRUE(recievedPacket) << "SendLoopback failed test";

	// Testing GetLocalIP
	const char *localIp = client->GetLocalIP(0);

	ASSERT_TRUE(client->IsLocalIP(localIp)) << "GetLocalIP failed test";

	// Testing GetInternalID
	SystemAddress localAddress = client->GetInternalID();

	char convertedIp[65];
	localAddress.ToString(false, convertedIp);

	ASSERT_TRUE(client->IsLocalIP(convertedIp)) << "GetInternalID failed test, GetInternalID returned " << convertedIp;
}
