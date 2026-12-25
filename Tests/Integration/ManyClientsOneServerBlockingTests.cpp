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

using namespace MafiaNet;

class ManyClientsOneServerBlocking : public ::testing::Test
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

	void WaitForConnectionRequestsToComplete(RakPeerInterface **clientList, int clientNum, RakPeerInterface *server)
	{
		SystemAddress currentSystem;
		bool msgWasPrinted = false;

		for (int i = 0; i < clientNum; i++)
		{

			currentSystem.SetBinaryAddress("127.0.0.1");
			currentSystem.SetPortHostOrder(serverPort);

			while (CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, false, true, true))
			{
				if (msgWasPrinted == false)
				{
					printf("Waiting for connection requests to complete.\n");
					msgWasPrinted = true;
				}

				SessionTestHelpers::DrainAndAcceptRequests(server);
				RakSleep(30);
			}
		}
	}

	void WaitAndPrintResults(RakPeerInterface **clientList, int clientNum, RakPeerInterface *server)
	{
		WaitForConnectionRequestsToComplete(clientList, clientNum, server);

		Packet *packet;

		// Drain all events for the server
		for (packet = server->Receive(); packet; server->DeallocatePacket(packet), packet = server->Receive())
		{
		}

		// Drain all events per peer
		for (int i = 0; i < clientNum; i++) //Receive for all peers
		{
			for (packet = clientList[i]->Receive(); packet; clientList[i]->DeallocatePacket(packet), packet = clientList[i]->Receive())
			{
			}
		}
	}

	std::vector<RakPeerInterface *> destroyList;
	unsigned short serverPort = 0;
};

/*
What is being done here is having 256 clients connect to a server, disconnect, connect again.

Do this for about 10 seconds. Then allow them all to connect for one last time.

This version waits for connect and such in a loop, blocking execution so it is a blocking test.

Good ideas for changes:
After the last check run a eightpeers like test an add the conditions
of that test as well.

Make sure that if we initiate the connection we get a proper message
and if not we get a proper message. Add proper conditions.

Randomize sending the disconnect notes

Success conditions:
All connected normally.

Failure conditions:
Doesn't reconnect normally.

During the very first connect loop any connect returns false.

Connect function returns false and peer is not connected to anything and does not have anything pending.

*/
TEST_F(ManyClientsOneServerBlocking, ClientsSurviveRepeatedDisconnectReconnectCycles)
{
	const int clientNum = 32;
	const int testDurationMs = 10000;

	RakPeerInterface *clientList[clientNum]; //A list of clients
	RakPeerInterface *server;

	SystemAddress currentSystem;

	destroyList.clear();

	//Initializations of the arrays
	for (int i = 0; i < clientNum; i++)
	{

		clientList[i] = RakPeerInterface::GetInstance();
		destroyList.push_back(clientList[i]);

		SocketDescriptor clientSd;
		StartupResult result = clientList[i]->Startup(1, &clientSd, 1);
		ASSERT_EQ(result, RAKNET_STARTED) << "Client " << i << " failed to start (error " << result << ")";
	}

	server = RakPeerInterface::GetInstance();
	destroyList.push_back(server);
	serverPort = TestHelpers::StartOnLoopback(server, clientNum, clientNum);
	ASSERT_NE(serverPort, 0) << "Server failed to start";

	//Connect all the clients to the server

	for (int i = 0; i < clientNum; i++)
	{

		//This fails the test, don't bother going on.
		ASSERT_EQ(clientList[i]->Connect("127.0.0.1", serverPort, 0, 0), CONNECTION_ATTEMPT_STARTED) << "The connect function failed.";
	}

	TimeMS entryTime = GetTimeMS(); //Loop entry time

	std::vector<SystemAddress> systemList;
	std::vector<RakNetGUID> guidList;

	printf("Entering disconnect loop \n");

	while (GetTimeMS() - entryTime < testDurationMs) //Run for testDurationMs
	{

		//Disconnect all clients IF connected to any from client side
		for (int i = 0; i < clientNum; i++)
		{

			clientList[i]->GetSystemList(systemList, guidList); //Get connectionlist
			const std::size_t len = systemList.size();

			for (std::size_t j = 0; j < len; j++) //Disconnect them all
			{

				clientList[i]->CloseConnection(systemList[j], true, 0, MafiaNet::Priority::Low);
			}
		}

		RakSleep(100);

		//Connect

		for (int i = 0; i < clientNum; i++)
		{

			currentSystem.SetBinaryAddress("127.0.0.1");
			currentSystem.SetPortHostOrder(serverPort);
			if (!CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, true, true, true, true)) //Are we connected or is there a pending operation ?
			{

				//This fails the test, don't bother going on.
				ASSERT_EQ(clientList[i]->Connect("127.0.0.1", serverPort, 0, 0), CONNECTION_ATTEMPT_STARTED) << "The connect function failed.";
			}
		}

		WaitAndPrintResults(clientList, clientNum, server);
	}

	WaitAndPrintResults(clientList, clientNum, server);

	printf("Connecting clients\n");

	//Connect

	for (int i = 0; i < clientNum; i++)
	{

		currentSystem.SetBinaryAddress("127.0.0.1");
		currentSystem.SetPortHostOrder(serverPort);

		if (!CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, true, true, true, true)) //Are we connected or is there a pending operation ?
		{
			printf("Calling Connect() for client %i.\n", i);

			if (clientList[i]->Connect("127.0.0.1", serverPort, 0, 0) != CONNECTION_ATTEMPT_STARTED)
			{
				clientList[i]->GetSystemList(systemList, guidList); //Get connectionlist

				//This fails the test, don't bother going on.
				FAIL() << "The connect function failed.";
			}
		}
		else
		{
			if (CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, false, false, false, true) == false)
			{
				printf("Not calling Connect() for client %i because it is disconnecting.\n", i);
			}
			else if (CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, false, true, true) == false)
			{
				printf("Not calling Connect() for client %i  because it is connecting.\n", i);
			}
			else if (CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, true) == false)
			{
				printf("Not calling Connect() for client %i because it is connected).\n", i);
			}
		}
	}

	WaitAndPrintResults(clientList, clientNum, server);

	for (int i = 0; i < clientNum; i++)
	{

		clientList[i]->GetSystemList(systemList, guidList);
		const std::size_t connNum = guidList.size(); //Get the number of connections for the current peer
		//Did we connect all?
		ASSERT_EQ(connNum, 1u) << "Peers did not connect normally. Not all clients reconnected normally. Failed on client number " << i;
	}
}
