/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2016-2018, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

#include "../sample_session.h"
#include "mafianet/peer_interface.h"
#include "mafianet/sleep.h"
#include "mafianet/relay_plugin.h"
#include "mafianet/gets.h"
#include "mafianet/kbhit.h"
#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/linux_adapter.h"
#include "mafianet/osx_adapter.h"
#include <limits> // used for std::numeric_limits

using namespace MafiaNet;

int main(void)
{
	printf("Tests the RelayPlugin as a server.\n");
	printf("Difficulty: Beginner\n\n");

	char str[64], str2[64];

	MafiaNet::RakPeerInterface *peer = MafiaNet::RakPeerInterface::GetInstance();
	RelayPlugin *relayPlugin = RelayPlugin::GetInstance();
	peer->AttachPlugin(relayPlugin);

	// Get our input
	char ip[64], serverPort[30], listenPort[30];
	puts("Enter the port to listen on");
	Gets(listenPort, sizeof(listenPort));
	if (listenPort[0] == 0)
	{
		strcpy_s(listenPort, "1234");
	}
	const int intListenPort = atoi(listenPort);
	if ((intListenPort < 0) || (intListenPort > std::numeric_limits<unsigned short>::max()))
	{
		printf("Specified listen port %d is outside valid bounds [0, %u]", intListenPort, std::numeric_limits<unsigned short>::max());
		return 2;
	}

	relayPlugin->SetAcceptAddParticipantRequests(true);

	// Connecting the client is very simple.  0 means we don't care about
	// a connectionValidationInteger, and false for low priority threads
	MafiaNet::SocketDescriptor socketDescriptor(static_cast<unsigned short>(intListenPort), 0);
	socketDescriptor.socketFamily = AF_INET;
	peer->Startup(8, &socketDescriptor, 1);
	peer->SetMaximumIncomingConnections(8);
	peer->SetOccasionalPing(true);

	puts("Enter IP to connect to, or enter for none");
	Gets(ip, sizeof(ip));
	peer->AllowConnectionResponseIPMigration(false);
	if (ip[0])
	{
		puts("Enter the port to connect to");
		Gets(serverPort, sizeof(serverPort));
		if (serverPort[0] == 0)
		{
			strcpy_s(serverPort, "1234");
		}
		const int intServerPort = atoi(serverPort);
		if ((intServerPort < 0) || (intServerPort > std::numeric_limits<unsigned short>::max()))
		{
			printf("Specified server port %d is outside valid bounds [0, %u]", intServerPort, std::numeric_limits<unsigned short>::max());
			return 3;
		}

		SLNET_VERIFY(peer->Connect(ip, static_cast<unsigned short>(intServerPort), 0, 0) == MafiaNet::CONNECTION_ATTEMPT_STARTED);
	}

	peer->SetTimeoutTime(30000, UNASSIGNED_SYSTEM_ADDRESS);
	peer->GetGuidFromSystemAddress(UNASSIGNED_SYSTEM_ADDRESS).ToString(str, 64);
	printf("My GUID is %s\n", str);

	printf("(A)ddParticipantRequestFromClient\n");
	printf("(R)emoveParticipantRequestFromClient\n");
	printf("SendTo(P)articipant\n");
	printf("(S)endGroupMessage\n");
	printf("(J)oinGroupRequest\n");
	printf("(L)eaveGroup\n");
	printf("(G)etGroupList\n");
	printf("(Q)uit\n");

	char name[128];
	for (;;)
	{
		if (_kbhit())
		{
			int ch = _getch();
			if (ch == 'a' || ch == 'A')
			{
				printf("Enter name of participant: ");
				Gets(name, sizeof(name));
				if (name[0])
				{
					relayPlugin->AddParticipantRequestFromClient(name, peer->GetGUIDFromIndex(0));
					printf("Done\n");
				}
				else
				{
					printf("Operation aborted\n");
				}
			}
			else if (ch == 'r' || ch == 'R')
			{
				relayPlugin->RemoveParticipantRequestFromClient(peer->GetGUIDFromIndex(0));
				printf("Done\n");
			}
			else if (ch == 'p' || ch == 'P')
			{
				printf("Enter name of participant: ");
				Gets(name, sizeof(name));
				if (name[0])
				{
					printf("Enter message to send: ");
					char msg[256];
					Gets(msg, sizeof(msg));
					std::string msgRs = msg;
					BitStream msgBs;
					msgBs.WriteCompressed(msgRs);
					relayPlugin->SendToParticipant(peer->GetGUIDFromIndex(0), name, &msgBs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 0);
					printf("Done\n");
				}
				else
				{
					printf("Operation aborted\n");
				}
			}
			else if (ch == 's' || ch == 'S')
			{
				printf("Enter message to send: ");
				char msg[256];
				Gets(msg, sizeof(msg));
				std::string msgRs = msg;
				BitStream msgBs;
				msgBs.Write(msgRs);
				relayPlugin->SendGroupMessage(peer->GetGUIDFromIndex(0), &msgBs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 0);
				printf("Done\n");
			}
			else if (ch == 'j' || ch == 'J')
			{
				printf("Enter group name to join: ");
				char msg[256];
				Gets(msg, sizeof(msg));
				relayPlugin->JoinGroupRequest(peer->GetGUIDFromIndex(0), msg);
				printf("Done\n");
			}
			else if (ch == 'l' || ch == 'l')
			{
				relayPlugin->LeaveGroup(peer->GetGUIDFromIndex(0));
				printf("Done\n");
			}
			else if (ch == 'g' || ch == 'G')
			{
				relayPlugin->GetGroupList(peer->GetGUIDFromIndex(0));
				printf("Done\n");
			}
			else if (ch == 'q')
			{
				break;
			}
		}

		Packet *packet;
		for (packet = Sample::ReceiveAndAcceptRequests(peer); packet; peer->DeallocatePacket(packet), packet = Sample::ReceiveAndAcceptRequests(peer))
		{
			packet->guid.ToString(str, 64);
			packet->systemAddress.ToString(true, str2, static_cast<size_t>(64));
			if (packet->data[0] == ID_NEW_INCOMING_CONNECTION)
			{
				printf("ID_NEW_INCOMING_CONNECTION from %s on %s\n", str, str2);
			}
			else if (packet->data[0] == ID_CONNECTION_REQUEST_ACCEPTED)
			{
				printf("ID_CONNECTION_REQUEST_ACCEPTED from %s on %s\n", str, str2);
			}
			else if (packet->data[0] == ID_CONNECTION_LOST)
			{
				printf("ID_CONNECTION_LOST from %s on %s\n", str, str2);
			}
			else if (packet->data[0] == ID_RELAY_PLUGIN)
			{
				BitStream msgRs;
				std::string senderRs;
				BitStream bsIn(packet->data, packet->length, false);
				bsIn.IgnoreBytes(sizeof(MessageID));
				RelayPluginEnums rpe;
				bsIn.ReadCasted<MessageID>(rpe);
				switch (rpe)
				{
				case RPE_MESSAGE_TO_CLIENT_FROM_SERVER:
				{
					std::string senderName;
					bsIn.ReadCompressed(senderName);
					bsIn.AlignReadToByteBoundary();
					std::string dataInAsStr;
					bsIn.ReadCompressed(dataInAsStr);
					printf("RPE_MESSAGE_TO_CLIENT_FROM_SERVER from %s, data=%s\n", senderName.c_str(), dataInAsStr.c_str());
				}
				break;
				case RPE_ADD_CLIENT_NOT_ALLOWED:
				{
					std::string senderName;
					bsIn.ReadCompressed(senderName);
					printf("RPE_ADD_CLIENT_NOT_ALLOWED for %s\n", senderName.c_str());
				}
				break;
				case RPE_ADD_CLIENT_TARGET_NOT_CONNECTED:
				{
					std::string senderName;
					bsIn.ReadCompressed(senderName);
					printf("RPE_ADD_CLIENT_TARGET_NOT_CONNECTED for %s\n", senderName.c_str());
				}
				break;
				case RPE_ADD_CLIENT_NAME_ALREADY_IN_USE:
				{
					std::string senderName;
					bsIn.ReadCompressed(senderName);
					printf("RPE_ADD_CLIENT_NAME_ALREADY_IN_USE for %s\n", senderName.c_str());
				}
				break;
				case RPE_ADD_CLIENT_SUCCESS:
				{
					std::string senderName;
					bsIn.ReadCompressed(senderName);
					printf("RPE_ADD_CLIENT_SUCCESS for %s\n", senderName.c_str());
				}
				break;
				case RPE_USER_ENTERED_ROOM:
				{
					std::string whichUser;
					bsIn.ReadCompressed(whichUser);
					printf("RPE_USER_ENTERED_ROOM user=%s\n", whichUser.c_str());
				}
				break;
				case RPE_USER_LEFT_ROOM:
				{
					std::string whichUser;
					bsIn.ReadCompressed(whichUser);
					printf("RPE_USER_LEFT_ROOM user=%s\n", whichUser.c_str());
				}
				break;
				case RPE_GROUP_MSG_FROM_SERVER:
				{
					std::string senderName;
					bsIn.ReadCompressed(senderName);
					bsIn.AlignReadToByteBoundary();
					std::string dataInAsStr;
					bsIn.Read(dataInAsStr);
					printf("RPE_GROUP_MSG_FROM_SERVER from %s, data=%s\n", senderName.c_str(), dataInAsStr.c_str());
				}
				break;
				case RPE_GET_GROUP_LIST_REPLY_FROM_SERVER:
				{
					uint16_t chatRoomsSize, usersInRoomSize;
					bsIn.Read(chatRoomsSize);
					std::string roomName;
					printf("RPE_GET_GROUP_LIST_REPLY_FROM_SERVER %i rooms\n", chatRoomsSize);
					for (uint16_t chatRoomsIdx = 0; chatRoomsIdx < chatRoomsSize; chatRoomsIdx++)
					{
						bsIn.ReadCompressed(roomName);
						bsIn.Read(usersInRoomSize);
						printf("%i. %s %i users\n", chatRoomsIdx + 1, roomName.c_str(), usersInRoomSize);
					}
				}
				break;
				default:
				{
					RakAssert(0);
				}
				}
			}
		}

		RakSleep(30);
	}


	return 1;
}
