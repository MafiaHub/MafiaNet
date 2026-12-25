/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2016-2017, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

#include "../sample_session.h"
#include <cstdio>
#include "mafianet/format_string.h"
#include <cstring>
#include <stdlib.h>
#include "mafianet/get_time.h"
#include "mafianet/peer_interface.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/types.h"
#include "mafianet/sleep.h"
#include "mafianet/fully_connected_mesh2.h"
#include "mafianet/connection_graph2.h"
#include <assert.h>
#include "mafianet/socket_layer.h"
#include "mafianet/kbhit.h"
#include "mafianet/packet_logger.h"
#include "mafianet/bit_stream.h"
#include "mafianet/guid_util.h"

using namespace MafiaNet;

MafiaNet::RakPeerInterface *rakPeer;

int main()
{
	FullyConnectedMesh2 fcm2;
	ConnectionGraph2 cg2;
	rakPeer = MafiaNet::RakPeerInterface::GetInstance();
	rakPeer->AttachPlugin(&fcm2);
	rakPeer->AttachPlugin(&cg2);
	fcm2.SetAutoparticipateConnections(true);
	MafiaNet::SocketDescriptor sd;
	sd.socketFamily = AF_INET; // Only IPV4 supports broadcast on 255.255.255.255
	sd.port = 60000;
	while (IRNS2_Berkley::IsPortInUse(sd.port, sd.hostAddress, sd.socketFamily, SOCK_DGRAM) == true)
	{
		sd.port++;
	}
	SLNET_VERIFY(rakPeer->Startup(8, &sd, 1) == RAKNET_STARTED);
	rakPeer->SetMaximumIncomingConnections(8);
	rakPeer->SetTimeoutTime(1000, MafiaNet::UNASSIGNED_SYSTEM_ADDRESS);
	printf("Our guid is %s\n", MafiaNet::to_string(rakPeer->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS)).c_str());
	printf("Started on %s\n", MafiaNet::to_string(rakPeer->GetMyBoundAddress()).c_str());
	// 	BitStream contextBs;
	// 	contextBs.Write(MafiaNet::FormatText("Our guid is %s\n", rakPeer->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS).ToString()));
	// 	fcm2.SetMyContext(&contextBs);

	//	PacketLogger packetLogger;
	//	rakPeer->AttachPlugin(&packetLogger);
	//	packetLogger.SetLogDirectMessages(false);

	bool quit = false;
	MafiaNet::Packet *packet;
	int ch;
	while (!quit)
	{
		for (packet = Sample::ReceiveAndAcceptRequests(rakPeer); packet; rakPeer->DeallocatePacket(packet), packet = Sample::ReceiveAndAcceptRequests(rakPeer))
		{
			switch (packet->data[0])
			{
			case ID_DISCONNECTION_NOTIFICATION:
				// Connection lost normally
				printf("ID_DISCONNECTION_NOTIFICATION\n");
				break;


			case ID_NEW_INCOMING_CONNECTION:
				// Somebody connected.  We have their IP now
				printf("ID_NEW_INCOMING_CONNECTION from %s. guid=%s.\n", MafiaNet::to_string(packet->systemAddress).c_str(), MafiaNet::to_string(packet->guid).c_str());
				break;

			case ID_CONNECTION_REQUEST_ACCEPTED:
				// Somebody connected.  We have their IP now
				printf("ID_CONNECTION_REQUEST_ACCEPTED from %s. guid=%s.\n", MafiaNet::to_string(packet->systemAddress).c_str(), MafiaNet::to_string(packet->guid).c_str());
				break;


			case ID_CONNECTION_LOST:
				// Couldn't deliver a reliable packet - i.e. the other system was abnormally
				// terminated
				printf("ID_CONNECTION_LOST\n");
				break;

			case ID_ADVERTISE_SYSTEM:
				if (packet->guid != rakPeer->GetMyGUID())
				{
					rakPeer->Connect(MafiaNet::to_string(packet->systemAddress, false).c_str(), packet->systemAddress.GetPort(), 0, 0);
				}
				break;

			case ID_FCM2_NEW_HOST:
			{
				if (packet->guid == rakPeer->GetMyGUID())
				{
					printf("Got new host (ourselves)");
				}
				else
				{
					printf("Got new host %s, GUID=%s", MafiaNet::to_string(packet->systemAddress).c_str(), MafiaNet::to_string(packet->guid).c_str());
				}
				MafiaNet::BitStream bs(packet->data, packet->length, false);
				bs.IgnoreBytes(1);
				RakNetGUID oldHost;
				bs.Read(oldHost);
				// If oldHost is different then the current host, then we lost connection to the host
				if (oldHost != UNASSIGNED_RAKNET_GUID)
				{
					printf(". Oldhost Guid=%s\n", MafiaNet::to_string(oldHost).c_str());
				}
				else
				{
					printf(". (First reported host)\n");
				}
			}
			break;

				// 			case ID_REMOTE_NEW_INCOMING_CONNECTION:
				// 				{
				// 					uint32_t count;
				// 					MafiaNet::BitStream bsIn(packet->data, packet->length,false);
				// 					bsIn.IgnoreBytes(1);
				// 					bsIn.Read(count);
				// 					SystemAddress sa;
				// 					RakNetGUID guid;
				// 					printf("ID_REMOTE_NEW_INCOMING_CONNECTION from %s\n", MafiaNet::to_string(packet->systemAddress).c_str());
				// 					for (uint32_t i=0; i < count; i++)
				// 					{
				// 						bsIn.Read(sa);
				// 						bsIn.Read(guid);
				//
				// 						printf("%s ", MafiaNet::to_string(sa).c_str());
				// 					}
				// 					printf("\n");
				// 				}
			}
		}

		if (_kbhit())
		{
			ch = _getch();
			if (ch == ' ')
			{

				std::vector<RakNetGUID> participantList;
				fcm2.GetParticipantList(participantList);
				printf("%i participants\n", (int) participantList.size());
				// 				for (unsigned i=0; i < participantList.size(); i++)
				// 				{
				// 					BitStream userContext;
				// 					fcm2.GetParticipantContext(participantList[i], &userContext);
				// 					std::string str;
				// 					userContext.Read(str);
				// 					printf("%u. %s: %s", i+1, MafiaNet::to_string(participantList[i]).c_str(), str.c_str());
				// 				}
			}
			if (ch == 'q' || ch == 'Q')
			{
				printf("Quitting.\n");
				quit = true;
			}
		}

		RakSleep(30);
		for (unsigned short i = 0; i < 32; i++)
		{
			if (rakPeer->GetInternalID(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS, 0).GetPort() != 60000 + i)
			{
				rakPeer->AdvertiseSystem("255.255.255.255", 60000 + i, 0, 0, 0);
			}
		}
	}

	MafiaNet::RakPeerInterface::DestroyInstance(rakPeer);
	return 0;
}
