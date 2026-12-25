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
#include "mafianet/peer_interface.h"

#include "mafianet/bit_stream.h"
#include <stdlib.h> // For atoi
#include <cstring>  // For strlen
#include <stdio.h>
#include "mafianet/message_identifiers.h"
#include "mafianet/get_time.h"
#include "mafianet/gets.h"
#include "mafianet/guid_util.h"

#ifdef _WIN32
#include "mafianet/windows_includes.h" // Sleep
#else
#include <unistd.h> // usleep
#include <cstdio>
#endif

int nextTest;

MafiaNet::RakPeerInterface *peer1 = MafiaNet::RakPeerInterface::GetInstance();
MafiaNet::RakPeerInterface *peer2 = MafiaNet::RakPeerInterface::GetInstance();

int main(void)
{
	char text[1024];
	nextTest = 0;

	printf("This project tests the advertise system and offline ping messages.\n");
	printf("Difficulty: Beginner\n\n");

	peer1->SetMaximumIncomingConnections(1);
	MafiaNet::SocketDescriptor socketDescriptor(60001, 0);
	peer1->Startup(1, &socketDescriptor, 1);
	socketDescriptor.port = 60002;
	peer2->Startup(1, &socketDescriptor, 1);
	peer1->SetOfflinePingResponse("Offline Ping Data", (int) strlen("Offline Ping Data") + 1);

	printf("Peer 1 guid = %s\n", MafiaNet::to_string(peer1->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS)).c_str());
	printf("Peer 2 guid = %s\n", MafiaNet::to_string(peer2->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS)).c_str());
	printf("Systems started.  Waiting for advertise system packet\n");

	// Wait for connection to complete
#ifdef _WIN32
	Sleep(300);
#else
	usleep(300 * 1000);
#endif

	printf("Sending advertise system from %s\n", MafiaNet::to_string(peer1->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS)).c_str());
	peer1->AdvertiseSystem("127.0.0.1", 60002, "hello world", (int) strlen("hello world") + 1);

	while (nextTest != 2)
	{
		peer1->DeallocatePacket(Sample::ReceiveAndAcceptRequests(peer1));
		MafiaNet::Packet *packet = peer2->Receive();
		if (packet)
		{
			if (packet->data[0] == ID_ADVERTISE_SYSTEM)
			{
				if (packet->length > 1)
				{
					printf("Got Advertise system with data: %s\n", packet->data + 1);
				}
				else
				{
					printf("Got Advertise system with no data\n");
				}
				printf("Was sent from GUID %s\n", MafiaNet::to_string(packet->guid).c_str());

				printf("Sending ping from %s\n", MafiaNet::to_string(peer2->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS)).c_str());
				peer2->Ping("127.0.0.1", 60001, false);
				nextTest++;
			}
			else if (packet->data[0] == ID_UNCONNECTED_PONG)
			{
				// Peer or client. Response from a ping for an unconnected system.
				MafiaNet::TimeMS packetTime, dataLength;
				MafiaNet::TimeMS curTime = MafiaNet::GetTimeMS();
				MafiaNet::BitStream bsIn(packet->data, packet->length, false);
				bsIn.IgnoreBytes(1);
				bsIn.Read(packetTime);
				dataLength = packet->length - sizeof(unsigned char) - sizeof(MafiaNet::TimeMS);
				if (peer2->IsLocalIP(MafiaNet::to_string(packet->systemAddress, false).c_str()))
				{
					printf("ID_UNCONNECTED_PONG from our own");
				}
				else
				{
					printf("ID_UNCONNECTED_PONG from");
				}
				printf(" %s on %p.\nPing is %i\nData is %i bytes long.\n", MafiaNet::to_string(packet->systemAddress).c_str(), peer2, curTime - packetTime, dataLength);
				printf("Was sent from GUID %s\n", MafiaNet::to_string(packet->guid).c_str());

				if (dataLength > 0)
				{
					printf("Data is %s\n", packet->data + sizeof(unsigned char) + sizeof(MafiaNet::TimeMS));
					RakAssert(strlen("Offline Ping Data") + 1 == packet->length - (sizeof(unsigned char) + sizeof(MafiaNet::TimeMS)));
				}

				nextTest++;
				// ProcessUnhandledPacket(packet, ID_UNCONNECTED_PONG,interfaceType);
			}
			peer2->DeallocatePacket(packet);
		}

#ifdef _WIN32
		Sleep(30);
#else
		usleep(30 * 1000);
#endif
	}

	printf("Test complete. Press enter to quit\n");
	Gets(text, sizeof(text));

	MafiaNet::RakPeerInterface::DestroyInstance(peer1);
	MafiaNet::RakPeerInterface::DestroyInstance(peer2);

	return 0;
}
