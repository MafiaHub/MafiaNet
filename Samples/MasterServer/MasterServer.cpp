/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2024, MafiaHub
 *
 *  This source code was modified by MafiaHub. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

#include "mafianet/guid_util.h"
#include "MasterServer.h"
#include "MasterServerMessageIDs.h"
#include "mafianet/peer_interface.h"
#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/string_compressor.h"
#include "mafianet/get_time.h"
#include "mafianet/statistics.h"
#include "mafianet/packet_priority.h"
using namespace MafiaNet;

// Uncomment this define for debugging printfs
#define _SHOW_MASTER_SERVER_PRINTF
#ifdef _SHOW_MASTER_SERVER_PRINTF
#include <algorithm>
#include <cstdio>
#endif

MasterServer::MasterServer()
{
}

MasterServer::~MasterServer()
{
	ClearServerList();
}

void MasterServer::Update(RakPeerInterface *peer)
{
	unsigned serverIndex;
	Time time;
	// TODO - should have multiple listing security

	time = MafiaNet::GetTime();

	serverIndex = 0;
	while (serverIndex < gameServerList.serverList.size())
	{
		if (time >= gameServerList.serverList[serverIndex]->nextPingTime)
		{
			if (gameServerList.serverList[serverIndex]->failedPingResponses >= NUMBER_OF_MISSED_PINGS_TO_DROP)
			{
#ifdef _SHOW_MASTER_SERVER_PRINTF
				printf("Deleting %s for lack of ping response.\n", MafiaNet::to_string(gameServerList.serverList[serverIndex]->connectionIdentifier, false).c_str());
#endif
				gameServerList.serverList[serverIndex]->Clear();
				delete gameServerList.serverList[serverIndex];
				gameServerList.serverList.erase(gameServerList.serverList.begin() + serverIndex);
			}
			else
			{
				gameServerList.serverList[serverIndex]->nextPingTime = time + KEEP_ALIVE_PING_FREQUENCY;

				if (rakPeer->GetIndexFromSystemAddress(gameServerList.serverList[serverIndex]->connectionIdentifier) == -1)
				{
					rakPeer->Ping(MafiaNet::to_string(gameServerList.serverList[serverIndex]->connectionIdentifier, false).c_str(),
					              gameServerList.serverList[serverIndex]->connectionIdentifier.GetPort(), false);

					gameServerList.serverList[serverIndex]->failedPingResponses++;
#ifdef _SHOW_MASTER_SERVER_PRINTF
					printf("Pinging %s. Waiting on %i repl(ies) so far.\n", MafiaNet::to_string(gameServerList.serverList[serverIndex]->connectionIdentifier, false).c_str(), gameServerList.serverList[serverIndex]->failedPingResponses);
#endif
				}
				else
				{
#ifdef _SHOW_MASTER_SERVER_PRINTF
					printf("Not pinging %s since they are currently connected.\n", MafiaNet::to_string(gameServerList.serverList[serverIndex]->connectionIdentifier, false).c_str());
#endif
				}
				serverIndex++;
			}
		}
		else
		{
			serverIndex++;
		}
	}
}

bool MasterServer::OnReceive(RakPeerInterface *peer, Packet *packet)
{

	RakNetStatistics *rss;
	Time connectionTime;
	Time time;
	unsigned serverIndex;
	time = MafiaNet::GetTime();

	// Quick and dirty flood attack security:
	// If a client has been connected for more than 5 seconds,
	// and has sent more than 1000 bytes per second on average then ban them
	rss = rakPeer->GetStatistics(packet->systemAddress);
	if (rss)
	{
		connectionTime = time - rss->connectionStartTime;
		if (connectionTime > FLOOD_ATTACK_CHECK_DELAY &&
		    (float) (rss->runningTotal[ACTUAL_BYTES_RECEIVED]) / (float) connectionTime > FLOOD_ATTACK_BYTES_PER_MS)
		{
			rakPeer->CloseConnection(packet->systemAddress, true, 0);
#ifdef _SHOW_MASTER_SERVER_PRINTF
			printf("%s banned for session due to for flood attack\n", MafiaNet::to_string(packet->systemAddress, false).c_str());
#endif
			rakPeer->AddToBanList(MafiaNet::to_string(packet->systemAddress, false).c_str());

			// Find all servers with this IP and kill them.
			serverIndex = 0;
			while (serverIndex < gameServerList.serverList.size())
			{
				if (gameServerList.serverList[serverIndex]->connectionIdentifier.address.addr4.sin_addr.s_addr == packet->systemAddress.address.addr4.sin_addr.s_addr)
				{
					delete gameServerList.serverList[serverIndex];
					gameServerList.serverList.erase(gameServerList.serverList.begin() + serverIndex);
				}
				else
				{
					serverIndex++;
				}
			}
		}
	}

	switch (packet->data[0])
	{
	case ID_QUERY_MASTER_SERVER:
		HandleQuery(packet);
		return true;
	case ID_MASTER_SERVER_DELIST_SERVER:
		HandleDelistServer(packet);
		return true;
	case ID_MASTER_SERVER_SET_SERVER:
		HandleUpdateServer(packet);
		return true;
	case ID_PONG:
		HandlePong(packet);
		return false;
	case ID_RELAYED_CONNECTION_NOTIFICATION:
		HandleRelayedConnectionNotification(packet);
		return true;
	}

	return false; // Absorb packet
}

bool MasterServer::PropagateToGame(Packet *packet) const
{
	unsigned char packetIdentifier = packet->data[0];

	return packetIdentifier != ID_QUERY_MASTER_SERVER &&
	       packetIdentifier != ID_MASTER_SERVER_DELIST_SERVER &&
	       packetIdentifier != ID_MASTER_SERVER_SET_SERVER &&
	       packetIdentifier != ID_RELAYED_CONNECTION_NOTIFICATION;
}

void MasterServer::HandleDelistServer(Packet *packet)
{
	SystemAddress serverSystemAddress;
	int existingServerIndex;
	BitStream bitStream(packet->data, packet->length, false);

	bitStream.IgnoreBits(sizeof(unsigned char) * 8); // Ignore the packet type enum
	unsigned short port;
	bitStream.Read(port);
	serverSystemAddress.address.addr4.sin_addr.s_addr = packet->systemAddress.address.addr4.sin_addr.s_addr;
	serverSystemAddress.SetPortHostOrder(port);

	existingServerIndex = gameServerList.GetIndexBySystemAddress(serverSystemAddress);
	if (existingServerIndex >= 0)
	{
		gameServerList.serverList[existingServerIndex]->Clear();
		delete gameServerList.serverList[existingServerIndex];
		gameServerList.serverList.erase(gameServerList.serverList.begin() + existingServerIndex);
	}
	//else
	// Server does not already exist

#ifdef _SHOW_MASTER_SERVER_PRINTF
	printf("%zu servers on the list\n", gameServerList.serverList.size());
#endif
}

void MasterServer::HandleQuery(Packet *packet)
{
	std::vector<GameServer *> serversWithKeysList;
	char ruleIdentifier[256];
	unsigned index;
	int key;
	bool queryAll;
	BitStream outputBitStream;
	BitStream compressedString(packet->data, packet->length, false);
	compressedString.IgnoreBits(8 * sizeof(unsigned char));

	queryAll = true;

	while (compressedString.GetNumberOfUnreadBits() > 0)
	{
		// Generate a list of the indices of the servers that have one or more of the specified keys.
		StringCompressor::Instance()->DecodeString(ruleIdentifier, 256, &compressedString);
		if (ruleIdentifier[0] == 0)
		{
			// If we fail to read the first string, queryAll remains true.
			break;
		}

		queryAll = false;

		if (IsReservedRuleIdentifier(ruleIdentifier))
		{
			continue;
		}

		for (index = 0; index < gameServerList.serverList.size(); index++)
		{
			if (gameServerList.serverList[index]->connectionIdentifier == UNASSIGNED_SYSTEM_ADDRESS)
			{
				continue;
			}

			if (gameServerList.serverList[index]->FindKey(ruleIdentifier))
			{
				auto serverWithKeys = std::find(serversWithKeysList.begin(), serversWithKeysList.end(), gameServerList.serverList[index]);
				if (serverWithKeys == serversWithKeysList.end())
				{
					gameServerList.serverList[index]->numberOfKeysFound = 1;
					serversWithKeysList.push_back(gameServerList.serverList[index]);
				}
				else
				{
					(*serverWithKeys)->numberOfKeysFound++;
				}
			}
		}
	}

	// Write the packet id
	if (queryAll)
	{
		outputBitStream.Write((unsigned char) ID_MASTER_SERVER_SET_SERVER);
	}
	else
	{
		outputBitStream.Write((unsigned char) ID_MASTER_SERVER_UPDATE_SERVER);
	}
	if (queryAll)
	{
		// Write the number of servers
		outputBitStream.WriteCompressed((unsigned short) gameServerList.serverList.size());

		for (index = 0; index < gameServerList.serverList.size(); index++)
		{
			// Write the whole server
			SerializeServer(gameServerList.serverList[index], &outputBitStream);
		}
	}
	else
	{
		compressedString.ResetReadPointer();
		compressedString.IgnoreBits(8 * sizeof(unsigned char));

		// Write the number of servers with requested keys
		outputBitStream.WriteCompressed((unsigned short) serversWithKeysList.size());

		// For each server, write the header which consists of the IP/PORT.
		// Then go through the list of requested keys and write those
		for (index = 0; index < serversWithKeysList.size(); index++)
		{
			SerializeSystemAddress(&(serversWithKeysList[index]->connectionIdentifier), &outputBitStream);

			outputBitStream.WriteCompressed((unsigned short) serversWithKeysList[index]->numberOfKeysFound);
			while (compressedString.GetNumberOfUnreadBits() > 0)
			{
				// Generate a list of the indices of the servers that have one or more of the specified keys.
				StringCompressor::Instance()->DecodeString(ruleIdentifier, 256, &compressedString);
				if (ruleIdentifier[0] == 0)
				{
					break;
				}
				if (IsReservedRuleIdentifier(ruleIdentifier))
				{
					continue;
				}

				serversWithKeysList[index]->FindKey(ruleIdentifier);
				key = serversWithKeysList[index]->keyIndex;
				if (key >= 0)
				{
					SerializeRule(serversWithKeysList[index]->serverRules[key], &outputBitStream);
				}
			}
		}
	}

	rakPeer->Send(&outputBitStream, MafiaNet::Priority::Medium, MafiaNet::Reliability::Reliable, 0, packet->systemAddress, false);
}

void MasterServer::HandleUpdateServer(Packet *packet)
{
	GameServer *gameServer;
	bool newServerAdded;
	BitStream incomingBitStream(packet->data, packet->length, false);
	incomingBitStream.IgnoreBits(8 * sizeof(unsigned char));

	gameServer = DeserializeServer(&incomingBitStream);
	gameServer->connectionIdentifier.address.addr4.sin_addr.s_addr = packet->systemAddress.address.addr4.sin_addr.s_addr;

	UpdateServerList(gameServer, true, &newServerAdded);

	if (newServerAdded)
	{
#ifdef _SHOW_MASTER_SERVER_PRINTF
		printf("Server added. %zu servers on the list\n", gameServerList.serverList.size());
#endif
		gameServer->originationId = packet->systemAddress;
	}
#ifdef _SHOW_MASTER_SERVER_PRINTF
	else
	{
		printf("Server updated. %zu servers on the list\n", gameServerList.serverList.size());
	}
#endif
}

void MasterServer::OnModifiedPacket(void)
{
#ifdef _SHOW_MASTER_SERVER_PRINTF
	printf("Modified packet.\n");
#endif
}

void MasterServer::HandleRelayedConnectionNotification(Packet *packet)
{
	char str[22];
	unsigned short clientGamePort, serverGamePort;
	BitStream incomingBitStream(packet->data, packet->length, false);
	incomingBitStream.IgnoreBits(8 * sizeof(unsigned char));
	incomingBitStream.Read(clientGamePort);
	incomingBitStream.Read(serverGamePort);
	if (!StringCompressor::Instance()->DecodeString(str, 22, &incomingBitStream))
	{
		return;
	}

	if (str[0] == 0)
	{
		return;
	}

	BitStream outgoingBitStream;
	outgoingBitStream.Write((unsigned char) ID_RELAYED_CONNECTION_NOTIFICATION);
	// Assumes the game client is on the same computer as the master client
	outgoingBitStream.Write(packet->systemAddress.address.addr4.sin_addr.s_addr); // This is the public IP, which the sender doesn't necessarily know
	outgoingBitStream.Write(clientGamePort);

	SystemAddress targetID;
	targetID.SetBinaryAddress(str);
	targetID.SetPortHostOrder(serverGamePort);

	// Given the IP and port of the game system, give me the index into the game server list
	int serverIndex = gameServerList.GetIndexBySystemAddress(targetID);

	if (serverIndex >= 0)
	{
#ifdef _SHOW_MASTER_SERVER_PRINTF
		printf("ID_RELAYED_CONNECTION_NOTIFICATION sent to %s:%i from %s:%i\n", str, serverGamePort, MafiaNet::to_string(packet->systemAddress, false).c_str(), packet->systemAddress.GetPort());
#endif
		rakPeer->Send(&outgoingBitStream, MafiaNet::Priority::High, MafiaNet::Reliability::Reliable, 0, gameServerList.serverList[serverIndex]->originationId, false);
	}
	else
	{
#ifdef _SHOW_MASTER_SERVER_PRINTF
		printf("ID_RELAYED_CONNECTION_NOTIFICATION not sent to %s:%i from %s:%i.\nMaster server does not know about target system.\n", str, serverGamePort, MafiaNet::to_string(packet->systemAddress, false).c_str(), packet->systemAddress.GetPort());
#endif
	}
}
