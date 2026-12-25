/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2017, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

#include "../sample_session.h"
#include "mafianet/guid_util.h"
#include "mafianet/peer_interface.h"
#include "mafianet/sleep.h"
#include <stdio.h>
#include <stdlib.h>

#include <string.h>
#include "mafianet/kbhit.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/bit_stream.h"
#include "mafianet/sleep.h"
#include "mafianet/udp_forwarder.h"
#include "mafianet/socket_layer.h"

int main()
{
	MafiaNet::RakPeerInterface *rakPeer[2];
	rakPeer[0] = MafiaNet::RakPeerInterface::GetInstance();
	rakPeer[1] = MafiaNet::RakPeerInterface::GetInstance();
	MafiaNet::SocketDescriptor sd1(50000, 0), sd2(50002, 0);
	MafiaNet::StartupResult sr;
	sd1.socketFamily = AF_INET6; // Test out IPV6
	sr = rakPeer[0]->Startup(1, &sd1, 1);
	RakAssert(sr == MafiaNet::RAKNET_STARTED);
	sd2.socketFamily = AF_INET6; // Test out IPV6
	sr = rakPeer[1]->Startup(1, &sd2, 1);
	RakAssert(sr == MafiaNet::RAKNET_STARTED);
	rakPeer[1]->SetMaximumIncomingConnections(1);
	MafiaNet::UDPForwarder udpForwarder;

	printf("Demonstrates the UDP Forwarder class\n");
	printf("It routes datagrams from system to another, at the UDP level.\n");
	printf("You probably won't use UDPForwarder directly.\n");
	printf("See UDPProxyClient, UDPProxyServer, UDPProxyCoordinator.\n");

	// Start the forwarder
	udpForwarder.Startup();

	// RakNet will send a message at least every 5 seconds. Add another second to account for thread latency
	const MafiaNet::TimeMS timeoutOnNoDataMS = 6000;

	// Address is probably 192.168.0.1. Fix it to be 127.0.0.1.
	// Only necessary to do this when connecting through the loopback on the local system. In a real system we'd stick with the external IP
	MafiaNet::SystemAddress peer0Addr = rakPeer[0]->GetMyBoundAddress();
	RakAssert(peer0Addr != MafiaNet::UNASSIGNED_SYSTEM_ADDRESS);
	MafiaNet::SystemAddress peer1Addr = rakPeer[1]->GetMyBoundAddress();
	RakAssert(peer1Addr != MafiaNet::UNASSIGNED_SYSTEM_ADDRESS);
	// 	peer0Addr.FromString("127.0.0.1");
	// 	peer1Addr.FromString("127.0.0.1");

	unsigned short fowardPort;
	SOCKET forwardingSocket;
	if (!udpForwarder.StartForwarding(peer0Addr, peer1Addr, timeoutOnNoDataMS, "127.0.0.1", sd1.socketFamily, &fowardPort, &forwardingSocket))
	{
		printf("Socket error\n");
		return 1;
	}

	MafiaNet::SystemAddress boundAddress;
	MafiaNet::SocketLayer::GetSystemAddress(forwardingSocket, &boundAddress);
	printf("UDPForwarder bound on %s\n", MafiaNet::to_string(boundAddress, false).c_str());

	// Send a connect message to the forwarder, on the port to forward to rakPeer[1]
	SLNET_VERIFY(rakPeer[0]->Connect(MafiaNet::to_string(boundAddress, false).c_str(), fowardPort, 0, 0) == MafiaNet::CONNECTION_ATTEMPT_STARTED);

	printf("'q'uit.\n");
	MafiaNet::Packet *p;
	for (;;)
	{
		for (int i = 0; i < 2; i++)
		{
			p = Sample::ReceiveAndAcceptRequests(rakPeer[i]);
			while (p)
			{
				if (p->data[0] == ID_DISCONNECTION_NOTIFICATION)
				{
					printf("%s disconnected\n", MafiaNet::to_string(p->systemAddress).c_str());
				}
				else if (p->data[0] == ID_CONNECTION_LOST)
				{
					printf("Lost connection to %s (failure)\n", MafiaNet::to_string(p->systemAddress).c_str());
				}
				else if (p->data[0] == ID_NO_FREE_INCOMING_CONNECTIONS)
				{
					printf("%s has no free incoming connections.\n", MafiaNet::to_string(p->systemAddress).c_str());
				}
				else if (p->data[0] == ID_NEW_INCOMING_CONNECTION)
				{
					printf("%s connected to us (success)\n", MafiaNet::to_string(p->systemAddress).c_str());
				}
				else if (p->data[0] == ID_CONNECTION_REQUEST_ACCEPTED)
				{
					printf("Connection request accepted from %s (success)\n", MafiaNet::to_string(p->systemAddress).c_str());
				}
				else if (p->data[0] == ID_CONNECTION_ATTEMPT_FAILED)
				{
					printf("Failed to connect to %s (failure)\n", MafiaNet::to_string(p->systemAddress).c_str());
				}

				rakPeer[i]->DeallocatePacket(p);
				p = Sample::ReceiveAndAcceptRequests(rakPeer[i]);
			}
		}

		if (_kbhit())
		{
			int ch = _getch();
			if (ch == 'q' || ch == 'Q')
			{
				break;
			}
		}

		RakSleep(30);
	}

	rakPeer[0]->Shutdown(100, 0);
	rakPeer[1]->Shutdown(100, 0);
	MafiaNet::RakPeerInterface::DestroyInstance(rakPeer[0]);
	MafiaNet::RakPeerInterface::DestroyInstance(rakPeer[1]);
	return 0;
}
