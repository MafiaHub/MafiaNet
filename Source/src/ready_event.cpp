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
#if _RAKNET_SUPPORT_ReadyEvent == 1

#include "mafianet/ready_event.h"
#include "mafianet/peer_interface.h"
#include "mafianet/bit_stream.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/assert.h"

#include <algorithm>

using namespace MafiaNet;

int MafiaNet::ReadyEvent::RemoteSystemCompByGuid(const RakNetGUID &key, const RemoteSystem &data)
{
	if (key < data.rakNetGuid)
	{
		return -1;
	}
	else if (key == data.rakNetGuid)
	{
		return 0;
	}
	else
	{
		return 1;
	}
}

int MafiaNet::ReadyEvent::ReadyEventNodeComp(const int &key, ReadyEvent::ReadyEventNode *const &data)
{
	if (key < data->eventId)
	{
		return -1;
	}
	else if (key == data->eventId)
	{
		return 0;
	}
	else
	{
		return 1;
	}
}

STATIC_FACTORY_DEFINITIONS(ReadyEvent, ReadyEvent);

namespace ready_event_detail
{
// Index of key in a vector sorted by the 3-way comparator cmp, or the index it would be
// inserted at; *objectExists says which.
template <class D, class K>
unsigned SortedIndex(const std::vector<D> &list, const K &key, int (*cmp)(const K &, const D &), bool *objectExists)
{
	const auto it = std::lower_bound(list.begin(), list.end(), key, [cmp](const D &data, const K &k)
	                                 { return cmp(k, data) > 0; });
	*objectExists = it != list.end() && cmp(key, *it) == 0;
	return (unsigned) (it - list.begin());
}
} // namespace ready_event_detail

using namespace ready_event_detail;

unsigned ReadyEvent::FindEventIndex(int eventId, bool *objectExists) const
{
	return SortedIndex(readyEventNodeList, eventId, &ReadyEventNodeComp, objectExists);
}

unsigned ReadyEvent::FindSystemIndex(const std::vector<RemoteSystem> &systemList, RakNetGUID guid, bool *objectExists)
{
	return SortedIndex(systemList, guid, &RemoteSystemCompByGuid, objectExists);
}

ReadyEvent::ReadyEvent()
{
	channel = 0;
}

ReadyEvent::~ReadyEvent()
{
	Clear();
}

bool ReadyEvent::SetEvent(int eventId, bool isReady)
{
	bool objectExists;
	unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists == false)
	{
		// Totally new event
		CreateNewEvent(eventId, isReady);
	}
	else
	{
		return SetEventByIndex(eventIndex, isReady);
	}
	return true;
}

void ReadyEvent::ForceCompletion(int eventId)
{
	bool objectExists;
	unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists == false)
	{
		// Totally new event
		CreateNewEvent(eventId, true);
		eventIndex = FindEventIndex(eventId, &objectExists);
	}

	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	ren->eventStatus = ID_READY_EVENT_FORCE_ALL_SET;
	UpdateReadyStatus(eventIndex);
}

bool ReadyEvent::DeleteEvent(int eventId)
{
	bool objectExists;
	unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		delete readyEventNodeList[eventIndex];
		readyEventNodeList.erase(readyEventNodeList.begin() + eventIndex);
		return true;
	}
	return false;
}

bool ReadyEvent::IsEventSet(int eventId)
{
	bool objectExists;
	unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		return readyEventNodeList[eventIndex]->eventStatus == ID_READY_EVENT_SET || readyEventNodeList[eventIndex]->eventStatus == ID_READY_EVENT_ALL_SET;
	}
	return false;
}

bool ReadyEvent::IsEventCompletionProcessing(int eventId) const
{
	bool objectExists;
	unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		bool anyAllReady = false;
		bool allAllReady = true;
		ReadyEventNode *ren = readyEventNodeList[eventIndex];
		if (ren->eventStatus == ID_READY_EVENT_FORCE_ALL_SET)
		{
			return false;
		}
		for (unsigned i = 0; i < ren->systemList.size(); i++)
		{
			if (ren->systemList[i].lastReceivedStatus == ID_READY_EVENT_ALL_SET)
			{
				anyAllReady = true;
			}
			else
			{
				allAllReady = false;
			}
		}
		return anyAllReady == true && allAllReady == false;
	}
	return false;
}

bool ReadyEvent::IsEventCompleted(int eventId) const
{
	bool objectExists;
	unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		return IsEventCompletedByIndex(eventIndex);
	}
	return false;
}

bool ReadyEvent::HasEvent(int eventId)
{
	bool objectExists;
	FindEventIndex(eventId, &objectExists);
	return objectExists;
}

unsigned ReadyEvent::GetEventListSize(void) const
{
	return (unsigned) readyEventNodeList.size();
}

int ReadyEvent::GetEventAtIndex(unsigned index) const
{
	return readyEventNodeList[index]->eventId;
}

bool ReadyEvent::AddToWaitList(int eventId, RakNetGUID guid)
{
	bool eventExists;
	unsigned eventIndex = FindEventIndex(eventId, &eventExists);
	if (eventExists == false)
	{
		eventIndex = CreateNewEvent(eventId, false);
	}

	// Don't do this, otherwise if we are trying to start a 3 player game, it will not allow the 3rd player to hit ready if the first two players have already done so
	//if (IsLocked(eventIndex))
	//	return false; // Not in the list, but event is already completed, or is starting to complete, and adding more waiters would fail this.

	unsigned i;
	unsigned numAdded = 0;
	if (guid == UNASSIGNED_RAKNET_GUID)
	{
		for (i = 0; i < rakPeerInterface->GetMaximumNumberOfPeers(); i++)
		{
			RakNetGUID firstGuid = rakPeerInterface->GetGUIDFromIndex(i);
			if (firstGuid != UNASSIGNED_RAKNET_GUID)
			{
				numAdded += AddToWaitListInternal(eventIndex, firstGuid);
			}
		}
	}
	else
	{
		numAdded = AddToWaitListInternal(eventIndex, guid);
	}

	if (numAdded > 0)
	{
		UpdateReadyStatus(eventIndex);
	}
	return numAdded > 0;
}

bool ReadyEvent::RemoveFromWaitList(int eventId, RakNetGUID guid)
{
	bool eventExists;
	unsigned eventIndex = FindEventIndex(eventId, &eventExists);
	if (eventExists)
	{
		if (guid == UNASSIGNED_RAKNET_GUID)
		{
			// Remove all waiters
			readyEventNodeList[eventIndex]->systemList.clear();
			UpdateReadyStatus(eventIndex);
		}
		else
		{
			bool systemExists;
			unsigned systemIndex = FindSystemIndex(readyEventNodeList[eventIndex]->systemList, guid, &systemExists);
			if (systemExists)
			{
				bool isCompleted = IsEventCompletedByIndex(eventIndex);
				readyEventNodeList[eventIndex]->systemList.erase(readyEventNodeList[eventIndex]->systemList.begin() + systemIndex);

				if (isCompleted == false && IsEventCompletedByIndex(eventIndex))
				{
					PushCompletionPacket(readyEventNodeList[eventIndex]->eventId);
				}

				UpdateReadyStatus(eventIndex);

				return true;
			}
		}
	}

	return false;
}

bool ReadyEvent::IsInWaitList(int eventId, RakNetGUID guid)
{
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		bool systemExists;
		FindSystemIndex(readyEventNodeList[readyIndex]->systemList, guid, &systemExists);
		return systemExists;
	}
	return false;
}

unsigned ReadyEvent::GetRemoteWaitListSize(int eventId) const
{
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		return (unsigned) readyEventNodeList[readyIndex]->systemList.size();
	}
	return 0;
}

RakNetGUID ReadyEvent::GetFromWaitListAtIndex(int eventId, unsigned index) const
{
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		return readyEventNodeList[readyIndex]->systemList[index].rakNetGuid;
	}
	return UNASSIGNED_RAKNET_GUID;
}

ReadyEventSystemStatus ReadyEvent::GetReadyStatus(int eventId, RakNetGUID guid)
{
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		ReadyEventNode *ren = readyEventNodeList[readyIndex];
		unsigned systemIndex = FindSystemIndex(ren->systemList, guid, &objectExists);
		if (objectExists == false)
		{
			return RES_NOT_WAITING;
		}
		if (ren->systemList[systemIndex].lastReceivedStatus == ID_READY_EVENT_SET)
		{
			return RES_READY;
		}
		if (ren->systemList[systemIndex].lastReceivedStatus == ID_READY_EVENT_UNSET)
		{
			return RES_WAITING;
		}
		if (ren->systemList[systemIndex].lastReceivedStatus == ID_READY_EVENT_ALL_SET)
		{
			return RES_ALL_READY;
		}
	}

	return RES_UNKNOWN_EVENT;
}

void ReadyEvent::SetSendChannel(unsigned char newChannel)
{
	channel = newChannel;
}

PluginReceiveResult ReadyEvent::OnReceive(Packet *packet)
{
	unsigned char packetIdentifier;
	packetIdentifier = (unsigned char) packet->data[0];

	//	bool doPrint = packet->systemAddress.GetPort()==60002 || rakPeerInterface->GetInternalID(UNASSIGNED_SYSTEM_ADDRESS).GetPort()==60002;

	switch (packetIdentifier)
	{
	case ID_READY_EVENT_UNSET:
	case ID_READY_EVENT_SET:
	case ID_READY_EVENT_ALL_SET:
		//		if (doPrint) {if (packet->systemAddress.GetPort()==60002)	RAKNET_DEBUG_PRINTF("FROM 60002: "); else if (rakPeerInterface->GetInternalID(UNASSIGNED_SYSTEM_ADDRESS).port==60002)	RAKNET_DEBUG_PRINTF("TO 60002: "); RAKNET_DEBUG_PRINTF("ID_READY_EVENT_SET\n");}
		OnReadyEventPacketUpdate(packet);
		return RR_CONTINUE_PROCESSING;
	case ID_READY_EVENT_FORCE_ALL_SET:
		OnReadyEventForceAllSet(packet);
		return RR_CONTINUE_PROCESSING;
	case ID_READY_EVENT_QUERY:
		//		if (doPrint) {if (packet->systemAddress.GetPort()==60002)	RAKNET_DEBUG_PRINTF("FROM 60002: "); else if (rakPeerInterface->GetInternalID(UNASSIGNED_SYSTEM_ADDRESS).port==60002)	RAKNET_DEBUG_PRINTF("TO 60002: "); RAKNET_DEBUG_PRINTF("ID_READY_EVENT_QUERY\n");}
		OnReadyEventQuery(packet);
		return RR_STOP_PROCESSING_AND_DEALLOCATE;
	}

	return RR_CONTINUE_PROCESSING;
}

bool ReadyEvent::AddToWaitListInternal(unsigned eventIndex, RakNetGUID guid)
{
	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	bool objectExists;
	unsigned systemIndex = FindSystemIndex(ren->systemList, guid, &objectExists);
	if (objectExists == false)
	{
		RemoteSystem rs;
		rs.lastReceivedStatus = ID_READY_EVENT_UNSET;
		rs.lastSentStatus = ID_READY_EVENT_UNSET;
		rs.rakNetGuid = guid;
		ren->systemList.insert(ren->systemList.begin() + systemIndex, rs);

		SendReadyStateQuery(ren->eventId, guid);
		return true;
	}
	return false;
}

void ReadyEvent::OnReadyEventForceAllSet(Packet *packet)
{
	MafiaNet::BitStream incomingBitStream(packet->data, packet->length, false);
	incomingBitStream.IgnoreBits(8);
	int eventId;
	incomingBitStream.Read(eventId);
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		ReadyEventNode *ren = readyEventNodeList[readyIndex];
		if (ren->eventStatus != ID_READY_EVENT_FORCE_ALL_SET)
		{
			ren->eventStatus = ID_READY_EVENT_FORCE_ALL_SET;
			PushCompletionPacket(ren->eventId);
		}
	}
}

void ReadyEvent::OnReadyEventPacketUpdate(Packet *packet)
{
	MafiaNet::BitStream incomingBitStream(packet->data, packet->length, false);
	incomingBitStream.IgnoreBits(8);
	int eventId;
	incomingBitStream.Read(eventId);
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		ReadyEventNode *ren = readyEventNodeList[readyIndex];
		bool systemExists;
		unsigned systemIndex = FindSystemIndex(ren->systemList, packet->guid, &systemExists);
		if (systemExists)
		{
			// Just return if no change
			if (ren->systemList[systemIndex].lastReceivedStatus == packet->data[0])
			{
				return;
			}

			bool wasCompleted = IsEventCompletedByIndex(readyIndex);
			ren->systemList[systemIndex].lastReceivedStatus = packet->data[0];
			// If forced all set, doesn't matter what the new packet is
			if (ren->eventStatus == ID_READY_EVENT_FORCE_ALL_SET)
			{
				return;
			}
			UpdateReadyStatus(readyIndex);
			if (wasCompleted == false && IsEventCompletedByIndex(readyIndex))
			{
				PushCompletionPacket(readyIndex);
			}
		}
	}
}

void ReadyEvent::OnReadyEventQuery(Packet *packet)
{
	MafiaNet::BitStream incomingBitStream(packet->data, packet->length, false);
	incomingBitStream.IgnoreBits(8);
	int eventId;
	incomingBitStream.Read(eventId);
	bool objectExists;
	unsigned readyIndex = FindEventIndex(eventId, &objectExists);
	if (objectExists)
	{
		unsigned systemIndex = FindSystemIndex(readyEventNodeList[readyIndex]->systemList, packet->guid, &objectExists);
		// Force the non-default send, because our initial send may have arrived at a system that didn't yet create the ready event
		if (objectExists)
		{
			SendReadyUpdate(readyIndex, systemIndex, true);
		}
	}
}

void ReadyEvent::OnClosedConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, PI2_LostConnectionReason lostConnectionReason)
{
	(void) systemAddress;
	(void) rakNetGUID;
	(void) lostConnectionReason;

	RemoveFromAllLists(rakNetGUID);
}

void ReadyEvent::OnRakPeerShutdown(void)
{
	Clear();
}

bool ReadyEvent::SetEventByIndex(int eventIndex, bool isReady)
{
	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	if ((ren->eventStatus == ID_READY_EVENT_ALL_SET || ren->eventStatus == ID_READY_EVENT_SET) && isReady == true)
	{
		return false; // Success - no change
	}
	if (ren->eventStatus == ID_READY_EVENT_UNSET && isReady == false)
	{
		return false; // Success - no change
	}
	if (ren->eventStatus == ID_READY_EVENT_FORCE_ALL_SET)
	{
		return false; // Can't change
	}

	if (isReady)
	{
		ren->eventStatus = ID_READY_EVENT_SET;
	}
	else
	{
		ren->eventStatus = ID_READY_EVENT_UNSET;
	}

	UpdateReadyStatus(eventIndex);

	// Check if now completed, and if so, tell the user about it
	if (IsEventCompletedByIndex(eventIndex))
	{
		PushCompletionPacket(ren->eventId);
	}

	return true;
}

bool ReadyEvent::IsEventCompletedByIndex(unsigned eventIndex) const
{
	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	unsigned i;
	if (ren->eventStatus == ID_READY_EVENT_FORCE_ALL_SET)
	{
		return true;
	}
	if (ren->eventStatus != ID_READY_EVENT_ALL_SET)
	{
		return false;
	}
	for (i = 0; i < ren->systemList.size(); i++)
	{
		if (ren->systemList[i].lastReceivedStatus != ID_READY_EVENT_ALL_SET)
		{
			return false;
		}
	}
	return true;
}

void ReadyEvent::Clear(void)
{
	unsigned i;
	for (i = 0; i < readyEventNodeList.size(); i++)
	{
		delete readyEventNodeList[i];
	}
	readyEventNodeList.clear();
}

unsigned ReadyEvent::CreateNewEvent(int eventId, bool isReady)
{
	ReadyEventNode *ren = new ReadyEventNode;
	ren->eventId = eventId;
	if (isReady == false)
	{
		ren->eventStatus = ID_READY_EVENT_UNSET;
	}
	else
	{
		ren->eventStatus = ID_READY_EVENT_SET;
	}
	bool objectExists;
	const unsigned eventIndex = FindEventIndex(eventId, &objectExists);
	// Every caller checks the event does not exist yet.
	RakAssert(objectExists == false);
	readyEventNodeList.insert(readyEventNodeList.begin() + eventIndex, ren);
	return eventIndex;
}

void ReadyEvent::UpdateReadyStatus(unsigned eventIndex)
{
	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	bool anyUnset;
	unsigned i;
	if (ren->eventStatus == ID_READY_EVENT_SET)
	{
		// If you are set, and no other systems are ID_READY_EVENT_UNSET, then change your status to ID_READY_EVENT_ALL_SET
		anyUnset = false;
		for (i = 0; i < ren->systemList.size(); i++)
		{
			if (ren->systemList[i].lastReceivedStatus == ID_READY_EVENT_UNSET)
			{
				anyUnset = true;
				break;
			}
		}
		if (anyUnset == false)
		{
			ren->eventStatus = ID_READY_EVENT_ALL_SET;
		}
	}
	else if (ren->eventStatus == ID_READY_EVENT_ALL_SET)
	{
		// If you are all set, and any systems are ID_READY_EVENT_UNSET, then change your status to ID_READY_EVENT_SET
		anyUnset = false;
		for (i = 0; i < ren->systemList.size(); i++)
		{
			if (ren->systemList[i].lastReceivedStatus == ID_READY_EVENT_UNSET)
			{
				anyUnset = true;
				break;
			}
		}
		if (anyUnset == true)
		{
			ren->eventStatus = ID_READY_EVENT_SET;
		}
	}
	BroadcastReadyUpdate(eventIndex, false);
}

void ReadyEvent::SendReadyUpdate(unsigned eventIndex, unsigned systemIndex, bool forceIfNotDefault)
{
	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	MafiaNet::BitStream bs;
	// I do this rather than write true or false, so users that do not use BitStreams can still read the data
	if ((ren->eventStatus != ren->systemList[systemIndex].lastSentStatus) ||
	    (forceIfNotDefault && ren->eventStatus != ID_READY_EVENT_UNSET))
	{
		bs.Write(ren->eventStatus);
		bs.Write(ren->eventId);
		SendUnified(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, channel, ren->systemList[systemIndex].rakNetGuid, false);

		ren->systemList[systemIndex].lastSentStatus = ren->eventStatus;
	}
}

void ReadyEvent::BroadcastReadyUpdate(unsigned eventIndex, bool forceIfNotDefault)
{
	ReadyEventNode *ren = readyEventNodeList[eventIndex];
	unsigned systemIndex;
	for (systemIndex = 0; systemIndex < ren->systemList.size(); systemIndex++)
	{
		SendReadyUpdate(eventIndex, systemIndex, forceIfNotDefault);
	}
}

void ReadyEvent::SendReadyStateQuery(unsigned eventId, RakNetGUID guid)
{
	MafiaNet::BitStream bs;
	bs.Write((MessageID) ID_READY_EVENT_QUERY);
	bs.Write(eventId);
	SendUnified(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, channel, guid, false);
}

void ReadyEvent::RemoveFromAllLists(RakNetGUID guid)
{
	unsigned eventIndex;
	for (eventIndex = 0; eventIndex < readyEventNodeList.size(); eventIndex++)
	{
		bool isCompleted = IsEventCompletedByIndex(eventIndex);
		bool systemExists;
		unsigned systemIndex;

		systemIndex = FindSystemIndex(readyEventNodeList[eventIndex]->systemList, guid, &systemExists);
		if (systemExists)
		{
			readyEventNodeList[eventIndex]->systemList.erase(readyEventNodeList[eventIndex]->systemList.begin() + systemIndex);
		}

		UpdateReadyStatus(eventIndex);

		if (isCompleted == false && IsEventCompletedByIndex(eventIndex))
		{
			PushCompletionPacket(readyEventNodeList[eventIndex]->eventId);
		}
	}
}

void ReadyEvent::PushCompletionPacket(unsigned eventId)
{
	(void) eventId;
	// Not necessary
	/*
	// Pass a packet to the user that we are now completed, as setting ourselves to signaled was the last thing being waited on
	Packet *p = AllocatePacketUnified(sizeof(MessageID)+sizeof(int));
	MafiaNet::BitStream bs(p->data, sizeof(MessageID)+sizeof(int), false);
	bs.SetWriteOffset(0);
	bs.Write((MessageID)ID_READY_EVENT_ALL_SET);
	bs.Write(eventId);
	rakPeerInterface->PushBackPacket(p, false);
	*/
}

#endif // _RAKNET_SUPPORT_*
