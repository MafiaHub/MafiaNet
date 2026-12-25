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

#include "mafianet/native_feature_includes.h"
#include <cstdlib>
#if _RAKNET_SUPPORT_TelnetTransport == 1

#include "mafianet/transport2.h"

#include "mafianet/peer_interface.h"
#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "mafianet/linux_strings.h"
#include "mafianet/linux_adapter.h"
#include "mafianet/osx_adapter.h"

using namespace MafiaNet;

STATIC_FACTORY_DEFINITIONS(RakNetTransport2, RakNetTransport2);

RakNetTransport2::RakNetTransport2()
{
}

RakNetTransport2::~RakNetTransport2()
{
	Stop();
}

bool RakNetTransport2::Start(unsigned short port, bool serverMode)
{
	(void) port;
	(void) serverMode;
	return true;
}

void RakNetTransport2::Stop(void)
{
	newConnections.clear();
	lostConnections.clear();
	for (unsigned int i = 0; i < packetQueue.size(); i++)
	{
		std::free(packetQueue[i]->data);
		delete packetQueue[i];
	}
	packetQueue.clear();
}

void RakNetTransport2::Send(SystemAddress systemAddress, const char *data, ...)
{
	if (data == 0 || data[0] == 0)
	{
		return;
	}

	char text[REMOTE_MAX_TEXT_INPUT];
	va_list ap;
	va_start(ap, data);
	vsnprintf_s(text, REMOTE_MAX_TEXT_INPUT - 1, data, ap);
	va_end(ap);

	MafiaNet::BitStream str;
	str.Write((MessageID) ID_TRANSPORT_STRING);
	str.Write(text, (int) strlen(text));
	str.Write((unsigned char) 0); // Null terminate the string
	rakPeerInterface->Send(&str, MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered, 0, systemAddress, (systemAddress == UNASSIGNED_SYSTEM_ADDRESS) != 0);
}

void RakNetTransport2::CloseConnection(SystemAddress systemAddress)
{
	rakPeerInterface->CloseConnection(systemAddress, true, 0);
}

Packet *RakNetTransport2::Receive(void)
{
	if (packetQueue.empty())
	{
		return 0;
	}
	Packet *packet = packetQueue.front();
	packetQueue.pop_front();
	return packet;
}

SystemAddress RakNetTransport2::HasNewIncomingConnection(void)
{
	if (!newConnections.empty())
	{
		const SystemAddress systemAddress = newConnections.front();
		newConnections.pop_front();
		return systemAddress;
	}
	return UNASSIGNED_SYSTEM_ADDRESS;
}

SystemAddress RakNetTransport2::HasLostConnection(void)
{
	if (!lostConnections.empty())
	{
		const SystemAddress systemAddress = lostConnections.front();
		lostConnections.pop_front();
		return systemAddress;
	}
	return UNASSIGNED_SYSTEM_ADDRESS;
}

void RakNetTransport2::DeallocatePacket(Packet *packet)
{
	std::free(packet->data);
	delete packet;
}

PluginReceiveResult RakNetTransport2::OnReceive(Packet *packet)
{
	switch (packet->data[0])
	{
	case ID_TRANSPORT_STRING:
	{
		if (packet->length == sizeof(MessageID))
		{
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}

		Packet *p = new Packet;
		*p = *packet;
		p->bitSize -= 8;
		p->length--;
		// Terminated, as TelnetTransport's lines are: the text is handed to string functions.
		p->data = (unsigned char *) std::malloc(p->length + 1);
		memcpy(p->data, packet->data + 1, p->length);
		p->data[p->length] = 0;
		packetQueue.push_back(p);
	}
		return RR_STOP_PROCESSING_AND_DEALLOCATE;
	}
	return RR_CONTINUE_PROCESSING;
}

void RakNetTransport2::OnClosedConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, PI2_LostConnectionReason lostConnectionReason)
{
	(void) rakNetGUID;
	(void) lostConnectionReason;
	lostConnections.push_back(systemAddress);
}

void RakNetTransport2::OnNewConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, bool isIncoming)
{
	(void) rakNetGUID;
	(void) isIncoming;
	newConnections.push_back(systemAddress);
}

#endif // _RAKNET_SUPPORT_*
