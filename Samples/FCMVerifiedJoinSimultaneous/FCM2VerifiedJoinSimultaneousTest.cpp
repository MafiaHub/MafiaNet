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
#include "mafianet/gets.h"
#include "mafianet/bit_stream.h"
#include "mafianet/guid_util.h"

using namespace MafiaNet;

#define NUM_PEERS 4
MafiaNet::RakPeerInterface *rakPeer[NUM_PEERS];

class FullyConnectedMesh2_UserData : public FullyConnectedMesh2
{
	virtual void WriteVJCUserData(MafiaNet::BitStream *bsOut) { bsOut->Write(std::string("WriteVJCUserData test")); }
	virtual void WriteVJSUserData(MafiaNet::BitStream *bsOut, RakNetGUID userGuid) { bsOut->Write(MafiaNet::FormatText("WriteVJSUserData test, userGuid=%s", MafiaNet::to_string(userGuid).c_str())); }
};

int main()
{
	FullyConnectedMesh2_UserData fcm2[NUM_PEERS];

	for (unsigned short i = 0; i < NUM_PEERS; i++)
	{
		rakPeer[i] = MafiaNet::RakPeerInterface::GetInstance();
		rakPeer[i]->AttachPlugin(&fcm2[i]);
		fcm2[i].SetAutoparticipateConnections(false);
		fcm2[i].SetConnectOnNewRemoteConnection(false, "");
		MafiaNet::SocketDescriptor sd;
		sd.port = 60000 + i;
		SLNET_VERIFY(rakPeer[i]->Startup(NUM_PEERS, &sd, 1) == RAKNET_STARTED);
		rakPeer[i]->SetMaximumIncomingConnections(NUM_PEERS);
		rakPeer[i]->SetTimeoutTime(1000, MafiaNet::UNASSIGNED_SYSTEM_ADDRESS);
		printf("%i. Our guid is %s\n", i, MafiaNet::to_string(rakPeer[i]->GetGuidFromSystemAddress(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS)).c_str());
	}

	RakSleep(100);

	for (int i = 1; i < NUM_PEERS; i++)
	{
		SLNET_VERIFY(rakPeer[i]->Connect("127.0.0.1", 60000, 0, 0) == CONNECTION_ATTEMPT_STARTED);
	}

	RakSleep(100);

	for (int i = 1; i < NUM_PEERS; i++)
	{
		fcm2[0].StartVerifiedJoin(rakPeer[i]->GetMyGUID());
	}


	bool quit = false;
	MafiaNet::Packet *packet;
	int ch;
	while (!quit)
	{
		for (int peerIndex = 0; peerIndex < NUM_PEERS; peerIndex++)
		{
			for (packet = Sample::ReceiveAndAcceptRequests(rakPeer[peerIndex]); packet; rakPeer[peerIndex]->DeallocatePacket(packet), packet = Sample::ReceiveAndAcceptRequests(rakPeer[peerIndex]))
			{
				switch (packet->data[0])
				{
				case ID_FCM2_VERIFIED_JOIN_START:
				{
					printf("%s: Got ID_FCM2_VERIFIED_JOIN_START from %s. address=", MafiaNet::to_string(rakPeer[peerIndex]->GetMyGUID()).c_str(), MafiaNet::to_string(packet->guid).c_str());
					std::vector<SystemAddress> addresses;
					std::vector<RakNetGUID> guids;
					std::vector<BitStream *> userData;
					fcm2[peerIndex].GetVerifiedJoinRequiredProcessingList(packet->guid, addresses, guids, userData);
					for (unsigned int i = 0; i < guids.size(); i++)
					{
						printf("%s:", MafiaNet::to_string(guids[i]).c_str());
						ConnectionAttemptResult car = rakPeer[peerIndex]->Connect(MafiaNet::to_string(addresses[i], false).c_str(), addresses[i].GetPort(), 0, 0);
						switch (car)
						{
						case CONNECTION_ATTEMPT_STARTED:
							printf("CONNECTION_ATTEMPT_STARTED");
							break;
						case ALREADY_CONNECTED_TO_ENDPOINT:
							printf("ALREADY_CONNECTED_TO_ENDPOINT");
							break;
						case CONNECTION_ATTEMPT_ALREADY_IN_PROGRESS:
							printf("CONNECTION_ATTEMPT_ALREADY_IN_PROGRESS");
							break;
						default:
							printf("Other");
						}
						printf(" ");

						std::string userDataAsStr;
						userData[i]->Read(userDataAsStr);
						printf(userDataAsStr.c_str());
					}
					printf("\n");
				}
				break;

				case ID_FCM2_VERIFIED_JOIN_FAILED:
					printf("%s: ID_FCM2_VERIFIED_JOIN_FAILED from %s\n", MafiaNet::to_string(rakPeer[peerIndex]->GetMyGUID()).c_str(), MafiaNet::to_string(packet->guid).c_str());
					break;

				case ID_FCM2_VERIFIED_JOIN_CAPABLE:
				{
					MafiaNet::BitStream bs(packet->data, packet->length, false);
					FullyConnectedMesh2::SkipToVJCUserData(&bs);
					std::string testStr;
					bs.Read(testStr);

					printf("%s: ID_FCM2_VERIFIED_JOIN_CAPABLE from %s\n", MafiaNet::to_string(rakPeer[peerIndex]->GetMyGUID()).c_str(), MafiaNet::to_string(packet->guid).c_str());
					printf("STR: %s\n", testStr.c_str());
					fcm2[peerIndex].RespondOnVerifiedJoinCapable(packet, true, 0);
				}
				break;

				case ID_FCM2_VERIFIED_JOIN_ACCEPTED:
				{
					bool thisSystemAccepted;
					std::vector<RakNetGUID> systemsAccepted;
					MafiaNet::BitStream additionalData;
					fcm2[peerIndex].GetVerifiedJoinAcceptedAdditionalData(packet, &thisSystemAccepted, systemsAccepted, &additionalData);
					if (thisSystemAccepted)
					{
						printf("%s: ID_FCM2_VERIFIED_JOIN_ACCEPTED from %s. systemsAccepted=", MafiaNet::to_string(rakPeer[peerIndex]->GetMyGUID()).c_str(), MafiaNet::to_string(packet->guid).c_str());
						for (unsigned int i = 0; i < systemsAccepted.size(); i++)
						{
							printf("%s ", MafiaNet::to_string(systemsAccepted[i]).c_str());
						}
						printf("\n");
					}
					break;
				}

				case ID_FCM2_VERIFIED_JOIN_REJECTED:
					printf("%s: ID_FCM2_VERIFIED_JOIN_REJECTED from %s\n", MafiaNet::to_string(rakPeer[peerIndex]->GetMyGUID()).c_str(), MafiaNet::to_string(packet->guid).c_str());
					rakPeer[peerIndex]->CloseConnection(packet->guid, true);
					break;

				default:
					printf("%s: %s from %s\n", MafiaNet::to_string(rakPeer[peerIndex]->GetMyGUID()).c_str(), PacketLogger::BaseIDTOString(packet->data[0]), MafiaNet::to_string(packet->guid).c_str());
				}
			}
		}

		if (_kbhit())
		{
			ch = _getch();
			if (ch == 'q' || ch == 'Q')
			{
				printf("Quitting.\n");
				quit = true;
			}
		}


		RakSleep(30);
	}

	for (int i = 0; i < NUM_PEERS; i++)
	{
		MafiaNet::RakPeerInterface::DestroyInstance(rakPeer[i]);
	}
	return 0;
}
