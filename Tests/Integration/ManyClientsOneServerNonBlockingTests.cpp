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

class ManyClientsOneServerNonBlocking : public ::testing::Test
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
	unsigned short serverPort = 0;
};

/*
What is being done here is having 256 clients connect to one server, disconnect, connect again.

Do this for about 10 seconds. Then allow them all to connect for one last time.

This one has a nonblocking recieve so doesn't wait for connects or anything.
Just rapid connecting disconnecting.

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

Connect function returns false and peer is not connected to anything.

*/
TEST_F(ManyClientsOneServerNonBlocking, ClientsSurviveRapidDisconnectReconnectCycles)
{
	const int clientNum = 32;
	const int testDurationMs = 10000;

	RakPeerInterface *clientList[clientNum]; //A list of clients
	RakPeerInterface *server;                //The server
	SystemAddress currentSystem;

	Packet *packet;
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

		//RakSleep(100);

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

		//Server receive, drain all packets

		for (packet = SessionTestHelpers::ReceiveAndAcceptRequests(server); packet; server->DeallocatePacket(packet), packet = SessionTestHelpers::ReceiveAndAcceptRequests(server))
		{
		}

		for (int i = 0; i < clientNum; i++) //Receive for all peers, drain all packets
		{

			for (packet = clientList[i]->Receive(); packet; clientList[i]->DeallocatePacket(packet), packet = clientList[i]->Receive())
			{
			}
		}
		RakSleep(0); //If needed for testing
	}

	entryTime = GetTimeMS();

	while (GetTimeMS() - entryTime < 2000) //Run for 2 Secoonds to process incoming disconnects
	{

		//Server receive, drain all packets

		for (packet = SessionTestHelpers::ReceiveAndAcceptRequests(server); packet; server->DeallocatePacket(packet), packet = SessionTestHelpers::ReceiveAndAcceptRequests(server))
		{
		}

		for (int i = 0; i < clientNum; i++) //Receive for all peers, drain all packets
		{

			for (packet = clientList[i]->Receive(); packet; clientList[i]->DeallocatePacket(packet), packet = clientList[i]->Receive())
			{
			}
		}
		RakSleep(0); //If needed for testing
	}

	//Connect

	for (int i = 0; i < clientNum; i++)
	{

		currentSystem.SetBinaryAddress("127.0.0.1");
		currentSystem.SetPortHostOrder(serverPort);

		if (!CommonFunctions::ConnectionStateMatchesOptions(clientList[i], currentSystem, true, true, true, true)) //Are we connected or is there a pending operation ?
		{

			if (clientList[i]->Connect("127.0.0.1", serverPort, 0, 0) != CONNECTION_ATTEMPT_STARTED)
			{

				clientList[i]->GetSystemList(systemList, guidList); //Get connectionlist

				//This fails the test, don't bother going on.
				FAIL() << "The connect function failed.";
			}
		}
	}

	entryTime = GetTimeMS();

	while (GetTimeMS() - entryTime < 5000) //Run for 5 Secoonds
	{

		//Server receive, drain all packets

		for (packet = SessionTestHelpers::ReceiveAndAcceptRequests(server); packet; server->DeallocatePacket(packet), packet = SessionTestHelpers::ReceiveAndAcceptRequests(server))
		{
		}

		for (int i = 0; i < clientNum; i++) //Receive for all clients, drain all packets
		{

			for (packet = clientList[i]->Receive(); packet; clientList[i]->DeallocatePacket(packet), packet = clientList[i]->Receive())
			{
			}
		}
		RakSleep(0); //If needed for testing
	}

	for (int i = 0; i < clientNum; i++)
	{

		clientList[i]->GetSystemList(systemList, guidList);
		const std::size_t connNum = guidList.size(); //Get the number of connections for the current peer
		//Did we connect to all?
		ASSERT_EQ(connNum, 1u) << "Peers did not connect normally. Not all clients reconnected normally. Failed on clients number " << i;
	}
}
