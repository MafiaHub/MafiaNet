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
#include "TestHelpers.h"
#include "CommonFunctions.h"
#include "RakTimer.h"

using namespace MafiaNet;

/*
Description:
virtual bool RakPeerInterface::ConnectWithSocket  	(  	const char *   	 host, 		unsigned short  	remotePort, 		const char *  	passwordData, 		int  	passwordDataLength, 		RakNetSocket2 *  	socket, 		unsigned  	sendConnectionAttemptCount = 7, 		unsigned  	timeBetweenSendConnectionAttemptsMS = 500, 		TimeMS  	timeoutTime = 0	  	)

virtual void RakPeerInterface::GetSockets  	(  	std::vector< RakNetSocket2* > &   	 sockets  	 )
virtual RakNetSocket2* RakPeerInterface::GetSocket  	(  	const SystemAddress   	 target  	 )   	 [pure virtual]

Success conditions:

Failure conditions:

RakPeerInterface Functions used, tested indirectly by its use:
Startup
SetMaximumIncomingConnections
Receive
DeallocatePacket
Send
IsConnected

RakPeerInterface Functions Explicitly Tested:
ConnectWithSocket
GetSockets
GetSocket

*/
class ConnectWithSocket : public ::testing::Test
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

TEST_F(ConnectWithSocket, ConnectWithSocketFromGetSocketsAndGetSocket)
{
	RakPeerInterface *server, *client;

	std::vector<RakNetSocket2 *> sockets;
	TestHelpers::StandardClientPrep(client, destroyList);
	TestHelpers::StandardServerPrep(server, destroyList);
	const unsigned short serverPort = TestHelpers::BoundPort(server);
	ASSERT_NE(serverPort, 0) << "Server failed to start";

	SystemAddress serverAddress;

	serverAddress.SetBinaryAddress("127.0.0.1");
	serverAddress.SetPortHostOrder(serverPort);

	char loopbackIp[] = "127.0.0.1";

	// Testing normal connect before test
	ASSERT_TRUE(TestHelpers::WaitAndConnectTwoPeersLocally(client, server, 5000)) << "Client did not connect after 5 seconds";

	TestHelpers::BroadCastTestPacket(client);

	ASSERT_TRUE(TestHelpers::WaitForTestPacket(server, 5000)) << "Control test send didn't work";

	// Disconnecting client
	CommonFunctions::DisconnectAndWait(client, loopbackIp, serverPort);

	RakNetSocket2 *theSocket;

	client->GetSockets(sockets);

	theSocket = sockets[0];

	RakTimer timer2(5000);

	// Testing ConnectWithSocket using socket from GetSockets
	while (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true) && !timer2.IsExpired())
	{

		if (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true, true, true, true))
		{
			client->ConnectWithSocket("127.0.0.1", serverAddress.GetPort(), 0, 0, theSocket);
		}

		SessionTestHelpers::DrainAndAcceptRequests(server);
		RakSleep(100);
	}

	ASSERT_TRUE(CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true)) << "Client did not connect after 5 secods Using ConnectWithSocket, could be GetSockets or ConnectWithSocket problem";

	TestHelpers::BroadCastTestPacket(client);

	ASSERT_TRUE(TestHelpers::WaitForTestPacket(server, 5000)) << "Server did not recieve test packet from client";

	// Disconnecting client
	CommonFunctions::DisconnectAndWait(client, loopbackIp, serverPort);

	// Testing ConnectWithSocket using socket from GetSocket
	theSocket = client->GetSocket(UNASSIGNED_SYSTEM_ADDRESS); //Get open Socket

	timer2.Start();

	while (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true) && !timer2.IsExpired())
	{

		if (!CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true, true, true, true))
		{
			client->ConnectWithSocket("127.0.0.1", serverAddress.GetPort(), 0, 0, theSocket);
		}

		SessionTestHelpers::DrainAndAcceptRequests(server);
		RakSleep(100);
	}

	ASSERT_TRUE(CommonFunctions::ConnectionStateMatchesOptions(client, serverAddress, true)) << "Client did not connect after 5 secods Using ConnectWithSocket, could be GetSocket or ConnectWithSocket problem";

	TestHelpers::BroadCastTestPacket(client);

	ASSERT_TRUE(TestHelpers::WaitForTestPacket(server, 5000)) << "Server did not recieve test packet from client";
}
