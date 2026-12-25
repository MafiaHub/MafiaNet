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

#include "mafianet/native_feature_includes.h"
#if _RAKNET_SUPPORT_Router2 == 1 && _RAKNET_SUPPORT_UDPForwarder == 1

#include "mafianet/router2.h"
#include "mafianet/guid_util.h"
#include "mafianet/peer_interface.h"
#include "mafianet/bit_stream.h"
#include "mafianet/time.h"
#include "mafianet/get_time.h"
#include "mafianet/vector_util.h"
#include "mafianet/socket_layer.h"
#include "mafianet/format_string.h"
#include "mafianet/socket_defines.h"
#include "mafianet/sockaddr_convert.h"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <utility>

using namespace MafiaNet;

#ifndef INVALID_SOCKET
#define INVALID_SOCKET -1
#endif

/*
Algorithm:

1. Sender calls ConnectInternal(). A ConnnectRequest structure is allocated and stored in the connectionRequests list, containing a list of every system we are connected to. ID_ROUTER_2_QUERY_FORWARDING is sent to all connected systems.

2. Upon the router getting ID_ROUTER_2_QUERY_FORWARDING, ID_ROUTER_2_REPLY_FORWARDING is sent to the sender indicating if that router is connected to the endpoint, along with the ping from the router to the endpoint.

3. Upon the sender getting ID_ROUTER_2_REPLY_FORWARDING, the connection request structure is looked up in Router2::UpdateForwarding. The ping is stored in that structure. Once all systems have replied, the system continues to the next state. If every system in step 1 has been exhausted, and routing has occured at least once, then ID_CONNECTION_LOST is returned. If every system in step 1 has been exhausted and routing has never occured, then ID_ROUTER_2_FORWARDING_NO_PATH is returned. Otherwise, the router with the lowest ping is chosen, and RequestForwarding() is called with that system, which sends ID_ROUTER_2_REQUEST_FORWARDING to the router.

4. When the router gets ID_ROUTER_2_REQUEST_FORWARDING, a MiniPunchRequest structure is allocated and stored in the miniPunchesInProgress list. The function SendOOBMessages() sends ID_ROUTER_2_REPLY_TO_SENDER_PORT from the routing sockets to both the sender and endpoint. It also sends ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT through the regular RakNet connection.

5. The sender and endpoint should get ID_ROUTER_2_REPLY_TO_SENDER_PORT and/or ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT depending on what type of router they have. If ID_ROUTER_2_REPLY_TO_SENDER_PORT arrives, then this will reply back to the routing socket directly. If ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT arrives, then the reply port is modified to be the port specified by the router system. In both cases, ID_ROUTER_2_MINI_PUNCH_REPLY is sent. As the router has already setup the forwarding, ID_ROUTER_2_MINI_PUNCH_REPLY will actually arrive to the endpoint from the sender, and from the sender to the endpoint.

6. When ID_ROUTER_2_MINI_PUNCH_REPLY arrives, ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE will be sent to the router. This is to tell the router that the forwarding has succeeded.

7. When ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE arrives on the router, the router will find the two systems in the miniPunchesInProgress list, which was added in step 4 (See OnMiniPunchReplyBounce()). gotReplyFromSource or gotReplyFromEndpoint will be set to true, depending on the sender. When both gotReplyFromSource and gotReplyFromEndpoint have replied, then ID_ROUTER_2_REROUTE is sent to the endpoint, and ID_ROUTER_2_FORWARDING_ESTABLISHED is sent to the sender.

8. When the endpoint gets ID_ROUTER_2_REROUTE, the system address is updated for the guid of the sender using RakPeer::ChangeSystemAddress(). This happens in OnRerouted().

9. When the sender gets ID_ROUTER_2_FORWARDING_ESTABLISHED, then in OnForwardingSuccess() the endpoint is removed from the connectionRequest list and moved to the forwardedConnectionList.

10. In OnClosedConnection(), for the sender, if the closed connection is the endpoint, then the endpoint is removed from the forwardedConnectionList (this is a graceful disconnect). If the connection was instead lost to the router, then ConnectInternal() gets called, which goes back to step 1. If instead this was a connection requset in progress, then UpdateForwarding() gets called, which goes back to step 3.

11. When the user connects the endpoint and sender, then the sender will get ID_CONNECTION_REQUEST_ACCEPTED. The sender will look up the endpoint in the forwardedConnectionList, and send ID_ROUTER_2_INCREASE_TIMEOUT to the endpoint. This message will call SetTimeoutTime() on the endpoint, so that if the router disconnects, enough time is available for the reroute to complete.
*/

#define MIN_MINIPUNCH_TIMEOUT 5000


void Router2DebugInterface::ShowFailure(const char *message)
{
	printf("%s", message);
}
void Router2DebugInterface::ShowDiagnostic(const char *message)
{
	printf("%s", message);
}

enum Router2MessageIdentifiers
{
	ID_ROUTER_2_QUERY_FORWARDING,
	ID_ROUTER_2_REPLY_FORWARDING,
	ID_ROUTER_2_REQUEST_FORWARDING,
	ID_ROUTER_2_INCREASE_TIMEOUT,
};
Router2::ConnnectRequest::ConnnectRequest()
{
}
Router2::ConnnectRequest::~ConnnectRequest()
{
}

STATIC_FACTORY_DEFINITIONS(Router2, Router2);

Router2::Router2()
{
	udpForwarder = 0;
	maximumForwardingRequests = 0;
	debugInterface = 0;
	socketFamily = AF_INET;
}
Router2::~Router2()
{
	ClearAll();

	if (udpForwarder)
	{
		udpForwarder->Shutdown();
		delete udpForwarder;
	}
}
void Router2::ClearMinipunches(void)
{
	miniPunchesInProgressMutex.Lock();
	miniPunchesInProgress.clear();
	miniPunchesInProgressMutex.Unlock();
}
void Router2::ClearConnectionRequests(void)
{
	connectionRequestsMutex.Lock();
	connectionRequests.clear();
	connectionRequestsMutex.Unlock();
}
bool Router2::ConnectInternal(RakNetGUID endpointGuid, bool returnConnectionLostOnFailure)
{
	int largestPing = GetLargestPingAmongConnectedSystems();
	if (largestPing < 0)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2: ConnectInternal(%" PRIu64 ") failed at %s:%i\n", endpointGuid.g, __FILE__, __LINE__).c_str());
		}

		// Not connected to anyone
		return false;
	}

	// ALready in progress?
	connectionRequestsMutex.Lock();
	if (GetConnectionRequestIndex(endpointGuid) != (unsigned int) -1)
	{
		connectionRequestsMutex.Unlock();
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2: ConnectInternal(%" PRIu64 ") failed at %s:%i\n", endpointGuid.g, __FILE__, __LINE__).c_str());
		}

		return false;
	}
	connectionRequestsMutex.Unlock();

	// StoreRequest(endpointGuid, Largest(ping*2), systemsSentTo). Set state REQUEST_STATE_QUERY_FORWARDING
	std::vector<SystemAddress> addresses;
	std::vector<RakNetGUID> guids;
	rakPeerInterface->GetSystemList(addresses, guids);
	if (guids.size() == 0)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i\n", __FILE__, __LINE__).c_str());
		}

		return false;
	}
	auto cr = std::make_unique<ConnnectRequest>();
	cr->requestState = R2RS_REQUEST_STATE_QUERY_FORWARDING;
	cr->pingTimeout = MafiaNet::GetTimeMS() + largestPing * 2 + 1000;
	cr->endpointGuid = endpointGuid;
	cr->returnConnectionLostOnFailure = returnConnectionLostOnFailure;
	for (unsigned int i = 0; i < guids.size(); i++)
	{
		ConnectionRequestSystem crs;
		if (guids[i] != endpointGuid)
		{
			crs.guid = guids[i];
			crs.pingToEndpoint = -1;
			cr->connectionRequestSystemsMutex.Lock();
			cr->connectionRequestSystems.push_back(crs);
			cr->connectionRequestSystemsMutex.Unlock();

			// Broadcast(ID_ROUTER_2_QUERY_FORWARDING, endpointGuid);
			MafiaNet::BitStream bsOut;
			bsOut.Write((MessageID) ID_ROUTER_2_INTERNAL);
			bsOut.Write((unsigned char) ID_ROUTER_2_QUERY_FORWARDING);
			bsOut.Write(endpointGuid);
			uint32_t pack_id = rakPeerInterface->Send(&bsOut, MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered, 0, crs.guid, false);

			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Router2::ConnectInternal: at %s:%i, pack_id = %" PRIu32, __FILE__, __LINE__, pack_id).c_str());
			}
		}
		else
		{
			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Router2::ConnectInternal: at %s:%i [else ..].: %" PRIu64 "==%" PRIu64, __FILE__, __LINE__,
				                                          guids[i].g, endpointGuid.g)
				                                   .c_str());
			}
		}
	}
	connectionRequestsMutex.Lock();
	connectionRequests.push_back(std::move(cr));
	connectionRequestsMutex.Unlock();

	if (debugInterface)
	{
		debugInterface->ShowDiagnostic(FormatText("Broadcasting ID_ROUTER_2_QUERY_FORWARDING to %" PRIu64 " at %s:%i\n", endpointGuid.g, __FILE__, __LINE__).c_str());
	}

	return true;
}
void Router2::SetSocketFamily(unsigned short _socketFamily)
{
	socketFamily = _socketFamily;
}
void Router2::EstablishRouting(RakNetGUID endpointGuid)
{
	ConnectionState cs = rakPeerInterface->GetConnectionState(endpointGuid);
	if (cs != IS_DISCONNECTED && cs != IS_NOT_CONNECTED)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i "
			                                       "(already connected to the %" PRIu64 ")\n",
			                                       __FILE__, __LINE__, endpointGuid.g)
			                                .c_str());
		}
		return;
	}

	ConnectInternal(endpointGuid, false);
}
void Router2::SetMaximumForwardingRequests(int max)
{
	if (max > 0 && maximumForwardingRequests <= 0)
	{
		udpForwarder = new UDPForwarder;
		udpForwarder->Startup();
	}
	else if (max <= 0 && maximumForwardingRequests > 0)
	{
		udpForwarder->Shutdown();
		delete udpForwarder;
		udpForwarder = 0;
	}

	maximumForwardingRequests = max;
}
PluginReceiveResult Router2::OnReceive(Packet *packet)
{
	SystemAddress sa;
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	if (packet->data[0] == ID_ROUTER_2_INTERNAL && packet->length >= sizeof(MessageID) * 2)
	{
		switch (packet->data[1])
		{
		case ID_ROUTER_2_QUERY_FORWARDING:
		{
			OnQueryForwarding(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		case ID_ROUTER_2_REPLY_FORWARDING:
		{
			OnQueryForwardingReply(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		case ID_ROUTER_2_REQUEST_FORWARDING:
		{

			if (debugInterface)
			{
				char buff2[64];
				packet->systemAddress.ToString(true, buff2, static_cast<size_t>(64));
				debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REQUEST_FORWARDING on ip %s from %" PRIu64 ", ",
				                                          buff2, packet->guid.g)
				                                   .c_str());
			}

			OnRequestForwarding(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		case ID_ROUTER_2_INCREASE_TIMEOUT:
		{
			/// The routed system wants more time to stay alive on no communication, in case the router drops or crashes
			rakPeerInterface->SetTimeoutTime(rakPeerInterface->GetTimeoutTime(packet->systemAddress) + 10000, packet->systemAddress);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		}
	}
	else if (packet->data[0] == ID_OUT_OF_BAND_INTERNAL && packet->length >= 2)
	{
		switch (packet->data[1])
		{
		case ID_ROUTER_2_REPLY_TO_SENDER_PORT:
		{
			MafiaNet::BitStream bsOut;
			bsOut.Write(packet->guid);
			SendOOBFromRakNetPort(ID_ROUTER_2_MINI_PUNCH_REPLY, &bsOut, packet->systemAddress);

			if (debugInterface)
			{
				char buff2[64];
				sa.ToString(false, buff2, static_cast<size_t>(64));
				debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REPLY_TO_SENDER_PORT %i on address %s, replying with ID_ROUTER_2_MINI_PUNCH_REPLY at %s:%i\n", sa.GetPort(), buff2, __FILE__, __LINE__).c_str());
			}

			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		case ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT:
		{
			MafiaNet::BitStream bsOut;
			bsOut.Write(packet->guid);
			bs.IgnoreBytes(2);
			sa = packet->systemAddress;
			unsigned short port;
			// Unconnected: anyone can send it. Without a port there is nowhere to reply.
			if (!bs.Read(port) || port == 0)
			{
				return RR_STOP_PROCESSING_AND_DEALLOCATE;
			}
			sa.SetPortHostOrder(port);
			SendOOBFromRakNetPort(ID_ROUTER_2_MINI_PUNCH_REPLY, &bsOut, sa);

			if (debugInterface)
			{
				char buff2[64];
				sa.ToString(false, buff2, static_cast<size_t>(64));
				debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT %i on address %s, "
				                                          "replying with ID_ROUTER_2_MINI_PUNCH_REPLY at %s:%i\n",
				                                          sa.GetPort(), buff2, __FILE__, __LINE__)
				                                   .c_str());
			}

			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		case ID_ROUTER_2_MINI_PUNCH_REPLY:
			OnMiniPunchReply(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		case ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE:
			OnMiniPunchReplyBounce(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
	}
	else if (packet->data[0] == ID_ROUTER_2_FORWARDING_ESTABLISHED)
	{
		//		printf("Got ID_ROUTER_2_FORWARDING_ESTABLISHED\n");
		if (OnForwardingSuccess(packet) == false)
		{
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
	}
	else if (packet->data[0] == ID_ROUTER_2_REROUTED)
	{
		if (OnRerouted(packet) == false)
		{
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
	}
	else if (packet->data[0] == ID_CONNECTION_REQUEST_ACCEPTED)
	{
		unsigned int forwardingIndex;
		forwardedConnectionListMutex.Lock();
		for (forwardingIndex = 0; forwardingIndex < forwardedConnectionList.size(); forwardingIndex++)
		{
			if (forwardedConnectionList[forwardingIndex].endpointGuid == packet->guid && forwardedConnectionList[forwardingIndex].weInitiatedForwarding)
			{
				break;
			}
		}

		if (forwardingIndex < forwardedConnectionList.size())
		{
			forwardedConnectionListMutex.Unlock();

			// We connected to this system through a forwarding system
			// Have the endpoint take longer to drop us, in case the intermediary system drops
			MafiaNet::BitStream bsOut;
			bsOut.Write((MessageID) ID_ROUTER_2_INTERNAL);
			bsOut.Write((unsigned char) ID_ROUTER_2_INCREASE_TIMEOUT);
			rakPeerInterface->Send(&bsOut, MafiaNet::Priority::High, MafiaNet::Reliability::Reliable, 0, packet->guid, false);

			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Got ID_CONNECTION_REQUEST_ACCEPTED, "
				                                          "sending ID_ROUTER_2_INCREASE_TIMEOUT to the %" PRIu64 " at %s:%i\n",
				                                          packet->guid.g, __FILE__, __LINE__)
				                                   .c_str());
			}

			// Also take longer ourselves
			rakPeerInterface->SetTimeoutTime(rakPeerInterface->GetTimeoutTime(packet->systemAddress) + 10000, packet->systemAddress);
		}
		else
		{
			// ~Gwynn: Fix for Receive hanging up problem on Windows XP
			// See http://blog.delphi-jedi.net/2008/04/23/the-case-of-the-unexplained-dead-lock-in-a-single-thread/ for details
			forwardedConnectionListMutex.Unlock();
		}
	}
	else if (packet->data[0] == ID_ROUTER_2_FORWARDING_NO_PATH)
	{
		if (packet->wasGeneratedLocally == false)
		{
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
	}

	return RR_CONTINUE_PROCESSING;
}
void Router2::Update(void)
{
	MafiaNet::TimeMS curTime = MafiaNet::GetTimeMS();
	unsigned int connectionRequestIndex = 0;
	connectionRequestsMutex.Lock();
	while (connectionRequestIndex < connectionRequests.size())
	{
		ConnnectRequest *connectionRequest = connectionRequests[connectionRequestIndex].get();

		// pingTimeout is only used with R2RS_REQUEST_STATE_QUERY_FORWARDING
		if (connectionRequest->requestState == R2RS_REQUEST_STATE_QUERY_FORWARDING &&
		    connectionRequest->pingTimeout < curTime)
		{
			bool anyRemoved = false;
			unsigned int connectionRequestGuidIndex = 0;
			connectionRequest->connectionRequestSystemsMutex.Lock();
			while (connectionRequestGuidIndex < connectionRequest->connectionRequestSystems.size())
			{
				if (connectionRequest->connectionRequestSystems[connectionRequestGuidIndex].pingToEndpoint < 0)
				{
					anyRemoved = true;
					SwapRemove(connectionRequest->connectionRequestSystems, connectionRequestGuidIndex);
				}
				else
				{
					connectionRequestGuidIndex++;
				}
			}
			connectionRequest->connectionRequestSystemsMutex.Unlock();

			if (anyRemoved)
			{
				if (connectionRequestIndex != (unsigned int) -1)
				{
					// connectionRequestsMutex should be locked before calling this function
					if (UpdateForwarding(connectionRequest) == false)
					{
						RemoveConnectionRequest(connectionRequestIndex);
					}
					else
					{
						connectionRequestIndex++;
					}
				}
				else
				{
					connectionRequestIndex++;
				}
			}
			else
			{
				connectionRequestIndex++;
			}
		}
		else
		{
			connectionRequestIndex++;
		}
	}
	connectionRequestsMutex.Unlock();

	unsigned int i = 0;
	miniPunchesInProgressMutex.Lock();
	while (i < miniPunchesInProgress.size())
	{
		if (miniPunchesInProgress[i].timeout < curTime)
		{
			SendFailureOnCannotForward(miniPunchesInProgress[i].sourceGuid, miniPunchesInProgress[i].endpointGuid);
			SwapRemove(miniPunchesInProgress, i);
		}
		else if (curTime > miniPunchesInProgress[i].nextAction)
		{
			miniPunchesInProgress[i].nextAction = curTime + 100;
			SendOOBMessages(&miniPunchesInProgress[i]);
		}
		else
		{
			i++;
		}
	}
	miniPunchesInProgressMutex.Unlock();
}
void Router2::OnClosedConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, PI2_LostConnectionReason lostConnectionReason)
{
	(void) lostConnectionReason;
	(void) systemAddress;


	unsigned int forwardedConnectionIndex = 0;
	forwardedConnectionListMutex.Lock();
	while (forwardedConnectionIndex < forwardedConnectionList.size())
	{
		if (forwardedConnectionList[forwardedConnectionIndex].endpointGuid == rakNetGUID)
		{
			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Closed connection to the %" PRIu64 ", removing forwarding from list at %s:%i\n", rakNetGUID.g, __FILE__, __LINE__).c_str());
			}

			// No longer need forwarding
			SwapRemove(forwardedConnectionList, forwardedConnectionIndex);
		}
		else if (forwardedConnectionList[forwardedConnectionIndex].intermediaryGuid == rakNetGUID && forwardedConnectionList[forwardedConnectionIndex].weInitiatedForwarding)
		{
			// Lost connection to intermediary. Restart process to connect to endpoint. If failed, push ID_CONNECTION_LOST. Also remove connection request if it already is in the list, to restart it
			connectionRequestsMutex.Lock();
			unsigned int pos = GetConnectionRequestIndex(forwardedConnectionList[forwardedConnectionIndex].endpointGuid);
			if ((unsigned int) -1 != pos)
			{
				RemoveConnectionRequest(pos);
			}
			connectionRequestsMutex.Unlock();

			ConnectInternal(forwardedConnectionList[forwardedConnectionIndex].endpointGuid, true);

			forwardedConnectionIndex++;

			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Closed connection %" PRIu64 ", restarting forwarding at %s:%i\n", rakNetGUID.g, __FILE__, __LINE__).c_str());
			}

			// This should not be removed - the connection is still forwarded, but perhaps through another system
			//			SwapRemove(forwardedConnectionList, forwardedConnectionIndex);
		}
		else
		{
			forwardedConnectionIndex++;
		}
	}
	forwardedConnectionListMutex.Unlock();

	unsigned int connectionRequestIndex = 0;
	connectionRequestsMutex.Lock();
	while (connectionRequestIndex < connectionRequests.size())
	{
		ConnnectRequest *cr = connectionRequests[connectionRequestIndex].get();
		cr->connectionRequestSystemsMutex.Lock();
		unsigned int connectionRequestGuidIndex = cr->GetGuidIndex(rakNetGUID);
		if (connectionRequestGuidIndex != (unsigned int) -1)
		{
			SwapRemove(cr->connectionRequestSystems, connectionRequestGuidIndex);
			cr->connectionRequestSystemsMutex.Unlock();
			if (UpdateForwarding(cr) == false) // If returns false, no connection request systems left
			{
				if (debugInterface)
				{
					debugInterface->ShowDiagnostic(FormatText("Aborted connection to the %" PRIu64 ", aborted forwarding at %s:%i\n", rakNetGUID.g, __FILE__, __LINE__).c_str());
				}

				RemoveConnectionRequest(connectionRequestIndex);
			}
			else // Else a system in the connection request list dropped. If cr->requestState==R2RS_REQUEST_STATE_QUERY_FORWARDING then we are still waiting for other systems to respond.
			{
				if (debugInterface)
				{
					debugInterface->ShowDiagnostic(FormatText("Aborted connection attempt to %" PRIu64 ", restarting forwarding to %" PRIu64 " at %s:%i\n", rakNetGUID.g, cr->endpointGuid.g, __FILE__, __LINE__).c_str());
				}

				connectionRequestIndex++;
			}
		}
		else
		{
			cr->connectionRequestSystemsMutex.Unlock();
			connectionRequestIndex++;
		}
	}
	connectionRequestsMutex.Unlock();


	unsigned int i = 0;
	miniPunchesInProgressMutex.Lock();
	while (i < miniPunchesInProgress.size())
	{
		if (miniPunchesInProgress[i].sourceGuid == rakNetGUID || miniPunchesInProgress[i].endpointGuid == rakNetGUID)
		{
			if (miniPunchesInProgress[i].sourceGuid != rakNetGUID)
			{
				SendFailureOnCannotForward(miniPunchesInProgress[i].sourceGuid, miniPunchesInProgress[i].endpointGuid);
			}
			SwapRemove(miniPunchesInProgress, i);
		}
		else
		{
			i++;
		}
	}
	miniPunchesInProgressMutex.Unlock();
}
void Router2::OnFailedConnectionAttempt(Packet *packet, PI2_FailedConnectionAttemptReason failedConnectionAttemptReason)
{
	(void) failedConnectionAttemptReason;
	(void) packet;

	unsigned int forwardedConnectionIndex = 0;
	forwardedConnectionListMutex.Lock();
	while (forwardedConnectionIndex < forwardedConnectionList.size())
	{
		if (forwardedConnectionList[forwardedConnectionIndex].intermediaryAddress == packet->systemAddress)
		{
			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Failed connection attempt to forwarded system (%" PRIu64 " : %s) at %s:%i\n",
				                                          forwardedConnectionList[forwardedConnectionIndex].endpointGuid.g, MafiaNet::to_string(packet->systemAddress).c_str(), __FILE__, __LINE__)
				                                   .c_str());
			}

			packet->guid = forwardedConnectionList[forwardedConnectionIndex].endpointGuid;
			SwapRemove(forwardedConnectionList, forwardedConnectionIndex);
		}
		else
		{
			forwardedConnectionIndex++;
		}
	}
	forwardedConnectionListMutex.Unlock();
}
void Router2::OnRakPeerShutdown(void)
{
	ClearAll();
}
// connectionRequestsMutex should already be locked
bool Router2::UpdateForwarding(ConnnectRequest *connectionRequest)
{
	connectionRequest->connectionRequestSystemsMutex.Lock();

	//   RAKNET_DEBUG_PRINTF(__FUNCTION__": connectionRequest->connectionRequestSystems.Size = %d", connectionRequest->connectionRequestSystems.size());

	if (connectionRequest->connectionRequestSystems.size() == 0)
	{
		connectionRequest->connectionRequestSystemsMutex.Unlock();

		//	printf("Router2 failed at %s:%i\n", __FILE__, __LINE__);
		if (connectionRequest->returnConnectionLostOnFailure)
		{
			ReturnToUser(ID_CONNECTION_LOST, connectionRequest->endpointGuid, UNASSIGNED_SYSTEM_ADDRESS, true); // This is a connection which was previously established. Rerouting is not possible.
			                                                                                                    //             bool sendDisconnectionNotification = false;
			                                                                                                    //             rakPeerInterface->CloseConnection(rakPeerInterface->GetSystemAddressFromGuid(connectionRequest->endpointGuid), sendDisconnectionNotification);
			                                                                                                    //             RAKNET_DEBUG_PRINTF(__FUNCTION__": call rakPeerInterface->CloseConnection(%" PRIu64 ")" , connectionRequest->endpointGuid.g);
		}
		else
		{
			ReturnToUser(ID_ROUTER_2_FORWARDING_NO_PATH, connectionRequest->endpointGuid, UNASSIGNED_SYSTEM_ADDRESS, false);
		}

		if (debugInterface)
		{
			debugInterface->ShowDiagnostic(FormatText("Forwarding failed, no remaining systems at %s:%i\n", __FILE__, __LINE__).c_str());
		}

		forwardedConnectionListMutex.Lock();

		for (unsigned int forwardedConnectionIndex = 0; forwardedConnectionIndex < forwardedConnectionList.size(); forwardedConnectionIndex++)
		{
			if (forwardedConnectionList[forwardedConnectionIndex].endpointGuid == connectionRequest->endpointGuid && forwardedConnectionList[forwardedConnectionIndex].weInitiatedForwarding)
			{
				SwapRemove(forwardedConnectionList, forwardedConnectionIndex);
				break;
			}
		}
		forwardedConnectionListMutex.Unlock();

		return false;
	}
	connectionRequest->connectionRequestSystemsMutex.Unlock();

	if (connectionRequest->requestState == R2RS_REQUEST_STATE_QUERY_FORWARDING)
	{
		connectionRequest->connectionRequestSystemsMutex.Lock();

		for (unsigned int i = 0; i < connectionRequest->connectionRequestSystems.size(); i++)
		{
			if (connectionRequest->connectionRequestSystems[i].pingToEndpoint < 0)
			{
				connectionRequest->connectionRequestSystemsMutex.Unlock();
				return true; // Forward query still in progress, just return
			}
		}
		connectionRequest->connectionRequestSystemsMutex.Unlock();

		RequestForwarding(connectionRequest);
	}
	// 	else if (connectionRequest->requestState==REQUEST_STATE_REQUEST_FORWARDING)
	// 	{
	// 		RequestForwarding(connectionRequestIndex);
	// 	}

	return true;
}
// connectionRequestsMutex should already be locked
void Router2::RemoveConnectionRequest(unsigned int connectionRequestIndex)
{
	SwapRemove(connectionRequests, connectionRequestIndex);
}
// Forwarding preference: lowest ping weighted by the forwarding entries already in use, then lowest guid.
static bool ConnectionRequestSystemLess(const Router2::ConnectionRequestSystem &a, const Router2::ConnectionRequestSystem &b)
{
	// In 64 bits: both factors come from a relay's reply (16-bit ping and entry count) and their
	// product overflows int.
	const int64_t weightA = static_cast<int64_t>(a.pingToEndpoint) * (static_cast<int64_t>(a.usedForwardingEntries) + 1);
	const int64_t weightB = static_cast<int64_t>(b.pingToEndpoint) * (static_cast<int64_t>(b.usedForwardingEntries) + 1);
	if (weightA != weightB)
	{
		return weightA < weightB;
	}
	return a.guid < b.guid;
}
// connectionRequestsMutex should already be locked
void Router2::RequestForwarding(ConnnectRequest *connectionRequest)
{
	RakAssert(connectionRequest->requestState == R2RS_REQUEST_STATE_QUERY_FORWARDING);
	connectionRequest->requestState = REQUEST_STATE_REQUEST_FORWARDING;

	if (connectionRequest->GetGuidIndex(connectionRequest->lastRequestedForwardingSystem) != (unsigned int) -1)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i\n", __FILE__, __LINE__).c_str());
		}
		return;
	}

	// Request forwarding from the most preferred system
	connectionRequest->connectionRequestSystemsMutex.Lock();
	const std::vector<ConnectionRequestSystem> &systems = connectionRequest->connectionRequestSystems;
	if (systems.empty())
	{
		// UpdateForwarding() only calls this with at least one system left.
		connectionRequest->connectionRequestSystemsMutex.Unlock();
		RakAssert(0);
		return;
	}
	for (const ConnectionRequestSystem &system : systems)
	{
		(void) system;
		RakAssert(system.pingToEndpoint >= 0);
	}
	connectionRequest->lastRequestedForwardingSystem = std::min_element(systems.begin(), systems.end(), ConnectionRequestSystemLess)->guid;
	connectionRequest->connectionRequestSystemsMutex.Unlock();

	MafiaNet::BitStream bsOut;
	bsOut.Write((MessageID) ID_ROUTER_2_INTERNAL);
	bsOut.Write((unsigned char) ID_ROUTER_2_REQUEST_FORWARDING);
	bsOut.Write(connectionRequest->endpointGuid);
	rakPeerInterface->Send(&bsOut, MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered, 0, connectionRequest->lastRequestedForwardingSystem, false);

	if (debugInterface)
	{
		debugInterface->ShowDiagnostic(FormatText("Sending ID_ROUTER_2_REQUEST_FORWARDING "
		                                          "(connectionRequest->lastRequestedForwardingSystem = %" PRIu64 ", connectionRequest->endpointGuid = %" PRIu64 ") at %s:%i\n",
		                                          connectionRequest->lastRequestedForwardingSystem.g, connectionRequest->endpointGuid.g, __FILE__, __LINE__)
		                                   .c_str());
	}
}
void Router2::SendFailureOnCannotForward(RakNetGUID sourceGuid, RakNetGUID endpointGuid)
{
	MafiaNet::BitStream bsOut;
	bsOut.Write((MessageID) ID_ROUTER_2_INTERNAL);
	bsOut.Write((unsigned char) ID_ROUTER_2_REPLY_FORWARDING);
	bsOut.Write(endpointGuid);
	bsOut.Write(false);
	rakPeerInterface->Send(&bsOut, MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered, 0, sourceGuid, false);
}
int Router2::ReturnFailureOnCannotForward(RakNetGUID sourceGuid, RakNetGUID endpointGuid)
{
	// If the number of systems we are currently forwarding>=maxForwarding, return ID_ROUTER_2_REPLY_FORWARDING,endpointGuid,false
	if (udpForwarder == 0 || udpForwarder->GetUsedForwardEntries() / 2 > maximumForwardingRequests)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed (%" PRIu64 " -> %" PRIu64 ") at %s:%i\n",
			                                       sourceGuid.g, endpointGuid.g, __FILE__, __LINE__)
			                                .c_str());
		}
		SendFailureOnCannotForward(sourceGuid, endpointGuid);
		return -1;
	}

	// We cannot forward connections which are themselves forwarded. Return fail in that case
	forwardedConnectionListMutex.Lock();
	for (unsigned int i = 0; i < forwardedConnectionList.size(); i++)
	{
		if ((forwardedConnectionList[i].endpointGuid == endpointGuid) || (forwardedConnectionList[i].endpointGuid == sourceGuid)) // sourceGuid is here so you do not respond to routing requests from systems you are already routing through.
		{
			forwardedConnectionListMutex.Unlock();

			if (debugInterface)
			{
				debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i\n", __FILE__, __LINE__).c_str());
			}
			SendFailureOnCannotForward(sourceGuid, endpointGuid);
			return -1;
		}
	}
	forwardedConnectionListMutex.Unlock();

	int pingToEndpoint;
	pingToEndpoint = rakPeerInterface->GetAveragePing(endpointGuid);
	if (pingToEndpoint == -1)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed (%" PRIu64 " -> %" PRIu64 ")  at %s:%i\n",
			                                       sourceGuid.g, endpointGuid.g, __FILE__, __LINE__)
			                                .c_str());
		}

		SendFailureOnCannotForward(sourceGuid, endpointGuid);
		return -1;
	}
	return pingToEndpoint;
}
void Router2::OnQueryForwarding(Packet *packet)
{
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	bs.IgnoreBytes(sizeof(MessageID) + sizeof(unsigned char));
	RakNetGUID endpointGuid;
	// Read endpointGuid
	bs.Read(endpointGuid);

	int pingToEndpoint = ReturnFailureOnCannotForward(packet->guid, endpointGuid);
	if (pingToEndpoint == -1)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed (%" PRIu64 ") at %s:%i\n", packet->guid.g, __FILE__, __LINE__).c_str());
		}
		return;
	}

	// If we are connected to endpointGuid, reply ID_ROUTER_2_REPLY_FORWARDING,endpointGuid,true,ping,numCurrentlyForwarding
	MafiaNet::BitStream bsOut;
	bsOut.Write((MessageID) ID_ROUTER_2_INTERNAL);
	bsOut.Write((unsigned char) ID_ROUTER_2_REPLY_FORWARDING);
	bsOut.Write(endpointGuid);
	bsOut.Write(true);
	bsOut.Write((unsigned short) pingToEndpoint);
	bsOut.Write((unsigned short) udpForwarder->GetUsedForwardEntries() / 2);
	rakPeerInterface->Send(&bsOut, MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered, 0, packet->guid, false);

	if (debugInterface)
	{
		debugInterface->ShowDiagnostic(FormatText("Sending ID_ROUTER_2_REPLY_FORWARDING to the %" PRIu64 " at %s:%i\n", packet->guid.g, __FILE__, __LINE__).c_str());
	}
}
void Router2::OnQueryForwardingReply(Packet *packet)
{
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	bs.IgnoreBytes(sizeof(MessageID) + sizeof(unsigned char));
	RakNetGUID endpointGuid;
	bs.Read(endpointGuid);
	// Find endpointGuid among stored requests
	bool canForward = false;
	bs.Read(canForward);


	connectionRequestsMutex.Lock();
	unsigned int connectionRequestIndex = GetConnectionRequestIndex(endpointGuid);
	if (connectionRequestIndex == (unsigned int) -1)
	{
		connectionRequestsMutex.Unlock();
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed (%" PRIu64 ") at %s:%i\n", endpointGuid.g, __FILE__, __LINE__).c_str());
		}
		return;
	}

	connectionRequests[connectionRequestIndex]->connectionRequestSystemsMutex.Lock();
	unsigned int connectionRequestGuidIndex = connectionRequests[connectionRequestIndex]->GetGuidIndex(packet->guid);
	if (connectionRequestGuidIndex == (unsigned int) -1)
	{
		connectionRequests[connectionRequestIndex]->connectionRequestSystemsMutex.Unlock();
		connectionRequestsMutex.Unlock();
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed (%" PRIu64 ") at %s:%i\n", endpointGuid.g, __FILE__, __LINE__).c_str());
		}
		return;
	}

	if (debugInterface)
	{
		char buff2[512];
		packet->systemAddress.ToString(true, buff2, static_cast<size_t>(512));
		debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REPLY_FORWARDING on address %s(%" PRIu64 " -> %" PRIu64 ") canForward=%i at %s:%i\n",
		                                          buff2, packet->guid.g, endpointGuid.g, canForward, __FILE__, __LINE__)
		                                   .c_str());
	}

	if (canForward)
	{
		unsigned short pingToEndpoint;
		unsigned short usedEntries;
		bs.Read(pingToEndpoint);
		bs.Read(usedEntries);
		connectionRequests[connectionRequestIndex]->connectionRequestSystems[connectionRequestGuidIndex].usedForwardingEntries = usedEntries;
		connectionRequests[connectionRequestIndex]->connectionRequestSystems[connectionRequestGuidIndex].pingToEndpoint = rakPeerInterface->GetAveragePing(packet->guid) + pingToEndpoint;
	}
	else
	{
		connectionRequests[connectionRequestIndex]->connectionRequestSystems.erase(connectionRequests[connectionRequestIndex]->connectionRequestSystems.begin() + connectionRequestGuidIndex);
	}
	connectionRequests[connectionRequestIndex]->connectionRequestSystemsMutex.Unlock();

	if (UpdateForwarding(connectionRequests[connectionRequestIndex].get()) == false)
	{
		RemoveConnectionRequest(connectionRequestIndex);
	}
	connectionRequestsMutex.Unlock();
}
void Router2::SendForwardingSuccess(MessageID messageId, RakNetGUID sourceGuid, RakNetGUID endpointGuid, unsigned short sourceToDstPort)
{
	MafiaNet::BitStream bsOut;
	bsOut.Write(messageId);
	bsOut.Write(endpointGuid);
	bsOut.Write(sourceToDstPort);
	rakPeerInterface->Send(&bsOut, MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered, 0, sourceGuid, false);

	if (debugInterface)
	{
		if (messageId == ID_ROUTER_2_FORWARDING_ESTABLISHED)
		{
			debugInterface->ShowDiagnostic(FormatText("Sending ID_ROUTER_2_FORWARDING_ESTABLISHED at %s:%i\n", __FILE__, __LINE__).c_str());
		}
		else
		{
			debugInterface->ShowDiagnostic(FormatText("Sending ID_ROUTER_2_REROUTED at %s:%i\n", __FILE__, __LINE__).c_str());
		}
	}
}
void Router2::SendOOBFromRakNetPort(OutOfBandIdentifiers oob, BitStream *extraData, SystemAddress sa)
{
	MafiaNet::BitStream oobBs;
	oobBs.Write((unsigned char) oob);
	if (extraData)
	{
		extraData->ResetReadPointer();
		oobBs.Write(*extraData);
	}
	char ipAddressString[64];
	sa.ToString(false, ipAddressString, static_cast<size_t>(64));
	rakPeerInterface->SendOutOfBand((const char *) ipAddressString, sa.GetPort(), (const char *) oobBs.GetData(), oobBs.GetNumberOfBytesUsed());
}
void Router2::SendOOBFromSpecifiedSocket(OutOfBandIdentifiers oob, SystemAddress sa, __UDPSOCKET__ socket)
{
	MafiaNet::BitStream bs;
	rakPeerInterface->WriteOutOfBandHeader(&bs);
	bs.Write((unsigned char) oob);

	// The forwarding socket comes from UDPForwarder and may be IPv4, IPv6-only or dual-stack: ask it which, and
	// address the target in the form it can send to (an IPv4 target is mapped on a dual-stack socket).
	int forwardingFamily = AF_UNSPEC;
	bool forwardingDualStack = false;
	sockaddr_storage local;
	memset(&local, 0, sizeof(local));
	socklen_t localLength = sizeof(local);
	if (getsockname__(socket, (sockaddr *) &local, &localLength) == 0)
	{
		forwardingFamily = local.ss_family;
		if (forwardingFamily == AF_INET6)
		{
			int v6only = 1;
			socklen_t optionLength = sizeof(v6only);
			if (getsockopt__(socket, IPPROTO_IPV6, IPV6_V6ONLY, (char *) &v6only, &optionLength) == 0)
			{
				forwardingDualStack = v6only == 0;
			}
		}
	}
	sockaddr_storage target;
	const socklen_t targetLength = SystemAddressToSockaddr(sa, forwardingDualStack, &target, forwardingFamily);
	if (targetLength == 0)
	{
		return; // this socket cannot reach that family
	}
	sendto__(socket, (const char *) bs.GetData(), bs.GetNumberOfBytesUsed(), 0, (const sockaddr *) &target, targetLength);
}
void Router2::SendOOBMessages(Router2::MiniPunchRequest *mpr)
{
	// Mini NAT punch
	// Send from srcToDestPort to packet->systemAddress (source). If the message arrives, the remote system should reply.
	SendOOBFromSpecifiedSocket(ID_ROUTER_2_REPLY_TO_SENDER_PORT, mpr->sourceAddress, mpr->forwardingSocket);

	// Send from destToSourcePort to endpointSystemAddress (destination). If the message arrives, the remote system should reply.
	SendOOBFromSpecifiedSocket(ID_ROUTER_2_REPLY_TO_SENDER_PORT, mpr->endpointAddress, mpr->forwardingSocket);


	if (debugInterface)
	{

		char buff2[128];

		mpr->sourceAddress.ToString(true, buff2, static_cast<size_t>(128));

		debugInterface->ShowDiagnostic(FormatText("call SendOOBFromSpecifiedSocket(...,%s,...)", buff2).c_str());

		mpr->endpointAddress.ToString(true, buff2, static_cast<size_t>(128));

		debugInterface->ShowDiagnostic(FormatText("call SendOOBFromSpecifiedSocket(...,%s,...)", buff2).c_str());
	}

	// Tell source to send to forwardingPort
	MafiaNet::BitStream extraData;
	extraData.Write(mpr->forwardingPort);
	RakAssert(mpr->forwardingPort != 0);
	SendOOBFromRakNetPort(ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT, &extraData, mpr->sourceAddress);

	// Tell destination to send to forwardingPort
	extraData.Reset();
	extraData.Write(mpr->forwardingPort);
	RakAssert(mpr->forwardingPort);
	SendOOBFromRakNetPort(ID_ROUTER_2_REPLY_TO_SPECIFIED_PORT, &extraData, mpr->endpointAddress);
}
void Router2::OnRequestForwarding(Packet *packet)
{
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	bs.IgnoreBytes(sizeof(MessageID) + sizeof(unsigned char));
	RakNetGUID endpointGuid;
	bs.Read(endpointGuid);

	int pingToEndpoint = ReturnFailureOnCannotForward(packet->guid, endpointGuid);
	if (pingToEndpoint == -1)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed (packet->guid =%" PRIu64 ", endpointGuid = %" PRIu64 ") at %s:%i\n",
			                                       packet->guid.g, endpointGuid.g, __FILE__, __LINE__)
			                                .c_str());
		}
		return;
	}

	unsigned short forwardingPort = 0;
	__UDPSOCKET__ forwardingSocket = INVALID_SOCKET;
	SystemAddress endpointSystemAddress = rakPeerInterface->GetSystemAddressFromGuid(endpointGuid);
	UDPForwarderResult result = udpForwarder->StartForwarding(
	    packet->systemAddress, endpointSystemAddress, 30000, 0, socketFamily,
	    &forwardingPort, &forwardingSocket);

	if (result == UDPFORWARDER_FORWARDING_ALREADY_EXISTS)
	{
		if (debugInterface)
		{
			debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REQUEST_FORWARDING, result=UDPFORWARDER_FORWARDING_ALREADY_EXISTS "
			                                          "(packet->guid =%" PRIu64 ", endpointGuid = %" PRIu64 ") at %s:%i\n",
			                                          packet->guid.g, endpointGuid.g, __FILE__, __LINE__)
			                                   .c_str());
		}

		SendForwardingSuccess(ID_ROUTER_2_FORWARDING_ESTABLISHED, packet->guid, endpointGuid, forwardingPort);
	}
	else if (result == UDPFORWARDER_NO_SOCKETS)
	{
		char buff2[64];
		char buff3[64];
		packet->systemAddress.ToString(true, buff2, static_cast<size_t>(64));
		endpointSystemAddress.ToString(true, buff3, static_cast<size_t>(64));
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i with UDPFORWARDER_NO_SOCKETS, packet->systemAddress=%s, endpointSystemAddress=%s, forwardingPort=%i, forwardingSocket=%s\n",
			                                       __FILE__, __LINE__, buff2, buff3, forwardingPort, std::to_string(forwardingSocket).c_str())
			                                .c_str());
		}
		SendFailureOnCannotForward(packet->guid, endpointGuid);
	}
	else if (result == UDPFORWARDER_INVALID_PARAMETERS)
	{
		char buff2[64];
		char buff3[64];
		packet->systemAddress.ToString(true, buff2, static_cast<size_t>(64));
		endpointSystemAddress.ToString(true, buff3, static_cast<size_t>(64));
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i with UDPFORWARDER_INVALID_PARAMETERS, packet->systemAddress=%s, endpointSystemAddress=%s, forwardingPort=%i, forwardingSocket=%s\n",
			                                       __FILE__, __LINE__, buff2, buff3, forwardingPort, std::to_string(forwardingSocket).c_str())
			                                .c_str());
		}
		SendFailureOnCannotForward(packet->guid, endpointGuid);
	}
	else if (result == UDPFORWARDER_BIND_FAILED)
	{
		char buff2[64];
		char buff3[64];
		packet->systemAddress.ToString(true, buff2, static_cast<size_t>(64));
		endpointSystemAddress.ToString(true, buff3, static_cast<size_t>(64));
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2 failed at %s:%i with UDPFORWARDER_BIND_FAILED, packet->systemAddress=%s, endpointSystemAddress=%s, forwardingPort=%i, forwardingSocket=%s\n",
			                                       __FILE__, __LINE__, buff2, buff3, forwardingPort, std::to_string(forwardingSocket).c_str())
			                                .c_str());
		}
		SendFailureOnCannotForward(packet->guid, endpointGuid);
	}
	else
	{
		if (debugInterface)
		{
			char buff2[64];
			char buff3[64];
			endpointSystemAddress.ToString(true, buff2, static_cast<size_t>(64));
			packet->systemAddress.ToString(true, buff3, static_cast<size_t>(64));
			debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REQUEST_FORWARDING.\n"
			                                          "endpointAddress=%s\nsourceAddress=%s\nforwardingPort=%i\n "
			                                          "calling SendOOBMessages at %s:%i\n",
			                                          buff2, buff3, forwardingPort, __FILE__, __LINE__)
			                                   .c_str());
		}

		// Store the punch request
		MiniPunchRequest miniPunchRequest;
		miniPunchRequest.endpointAddress = endpointSystemAddress;
		miniPunchRequest.endpointGuid = endpointGuid;
		miniPunchRequest.gotReplyFromEndpoint = false;
		miniPunchRequest.gotReplyFromSource = false;
		miniPunchRequest.sourceGuid = packet->guid;
		miniPunchRequest.sourceAddress = packet->systemAddress;
		miniPunchRequest.forwardingPort = forwardingPort;
		miniPunchRequest.forwardingSocket = forwardingSocket;
		int ping1 = rakPeerInterface->GetAveragePing(packet->guid);
		int ping2 = rakPeerInterface->GetAveragePing(endpointGuid);
		if (ping1 > ping2)
		{
			miniPunchRequest.timeout = MafiaNet::GetTimeMS() + ping1 * 8 + 300;
		}
		else
		{
			miniPunchRequest.timeout = MafiaNet::GetTimeMS() + ping2 * 8 + 300;
		}
		miniPunchRequest.nextAction = MafiaNet::GetTimeMS() + 100;
		SendOOBMessages(&miniPunchRequest);
		miniPunchesInProgressMutex.Lock();
		miniPunchesInProgress.push_back(miniPunchRequest);
		miniPunchesInProgressMutex.Unlock();
	}
}
void Router2::OnMiniPunchReplyBounce(Packet *packet)
{
	// Find stored punch request
	unsigned int i = 0;

	if (debugInterface)
	{
		debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE from guid=%" PRIu64 " (miniPunchesInProgress.size() = %zu)",
		                                          packet->guid.g, miniPunchesInProgress.size())
		                                   .c_str());
	}

	miniPunchesInProgressMutex.Lock();
	while (i < miniPunchesInProgress.size())
	{
		if (miniPunchesInProgress[i].sourceGuid == packet->guid || miniPunchesInProgress[i].endpointGuid == packet->guid)
		{
			if (miniPunchesInProgress[i].sourceGuid == packet->guid)
			{
				miniPunchesInProgress[i].gotReplyFromSource = true;
			}
			if (miniPunchesInProgress[i].endpointGuid == packet->guid)
			{
				miniPunchesInProgress[i].gotReplyFromEndpoint = true;
			}

			if (debugInterface)
			{
				debugInterface->ShowDiagnostic(FormatText("Processing ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE, gotReplyFromSource=%i gotReplyFromEndpoint=%i at %s:%i\n", miniPunchesInProgress[i].gotReplyFromSource, miniPunchesInProgress[i].gotReplyFromEndpoint, __FILE__, __LINE__).c_str());
			}

			if (miniPunchesInProgress[i].gotReplyFromEndpoint == true &&
			    miniPunchesInProgress[i].gotReplyFromSource == true)
			{
				SendForwardingSuccess(ID_ROUTER_2_REROUTED, miniPunchesInProgress[i].endpointGuid, miniPunchesInProgress[i].sourceGuid, miniPunchesInProgress[i].forwardingPort);
				SendForwardingSuccess(ID_ROUTER_2_FORWARDING_ESTABLISHED, miniPunchesInProgress[i].sourceGuid, miniPunchesInProgress[i].endpointGuid, miniPunchesInProgress[i].forwardingPort);
				SwapRemove(miniPunchesInProgress, i);
			}
			else
			{
				i++;
			}
		}
		else
		{
			i++;
		}
	}
	miniPunchesInProgressMutex.Unlock();
}
void Router2::OnMiniPunchReply(Packet *packet)
{
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	bs.IgnoreBytes(sizeof(MessageID) + sizeof(unsigned char));
	RakNetGUID routerGuid;
	bs.Read(routerGuid);
	SendOOBFromRakNetPort(ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE, 0, rakPeerInterface->GetSystemAddressFromGuid(routerGuid));

	if (debugInterface)
	{

		char buff2[512];

		rakPeerInterface->GetSystemAddressFromGuid(routerGuid).ToString(true, buff2, static_cast<size_t>(512));

		debugInterface->ShowDiagnostic(FormatText("Sending ID_ROUTER_2_MINI_PUNCH_REPLY_BOUNCE (%s) at %s:%i\n", buff2, __FILE__, __LINE__).c_str());
	}
}
bool Router2::OnRerouted(Packet *packet)
{
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	bs.IgnoreBytes(sizeof(MessageID));
	RakNetGUID endpointGuid;
	unsigned short sourceToDestPort;
	if (!bs.Read(endpointGuid) || !bs.Read(sourceToDestPort))
	{
		return false;
	}

	SystemAddress intermediaryAddress = packet->systemAddress;
	intermediaryAddress.SetPortHostOrder(sourceToDestPort);

	unsigned int forwardingIndex;
	forwardedConnectionListMutex.Lock();
	for (forwardingIndex = 0; forwardingIndex < forwardedConnectionList.size(); forwardingIndex++)
	{
		if (forwardedConnectionList[forwardingIndex].endpointGuid == endpointGuid)
		{
			break;
		}
	}
	const bool known = forwardingIndex < forwardedConnectionList.size();

	// This message changes the address a system is reached at, and any connected peer can send it.
	// It is taken for a system that is not connected yet (the forwarded connection follows), from the
	// relay the system is already reached through, or from another one once that relay is gone. It
	// never moves a direct connection, or one whose relay is still there: the sender would receive
	// what is sent to a system that did not ask for it.
	bool allowed;
	if (known)
	{
		const RakNetGUID relay = forwardedConnectionList[forwardingIndex].intermediaryGuid;
		allowed = relay == packet->guid || rakPeerInterface->GetConnectionState(relay) != IS_CONNECTED;
	}
	else
	{
		allowed = rakPeerInterface->GetConnectionState(endpointGuid) == IS_NOT_CONNECTED;
	}
	if (!allowed)
	{
		forwardedConnectionListMutex.Unlock();
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2: ignored ID_ROUTER_2_REROUTED for %" PRIu64 " from %" PRIu64 ", which is not its relay, at %s:%i\n",
			                                       endpointGuid.g, packet->guid.g, __FILE__, __LINE__)
			                                .c_str());
		}
		return false;
	}

	if (known)
	{
		ForwardedConnection &ref_fc = forwardedConnectionList[forwardingIndex];
		ref_fc.intermediaryAddress = intermediaryAddress;
		ref_fc.intermediaryGuid = packet->guid;
	}
	else
	{
		ForwardedConnection fc;
		fc.endpointGuid = endpointGuid;
		fc.intermediaryAddress = intermediaryAddress;
		fc.intermediaryGuid = packet->guid;
		fc.weInitiatedForwarding = false;
		// add to forwarding list. This is only here to avoid reporting direct connections in Router2::ReturnFailureOnCannotForward
		forwardedConnectionList.push_back(fc);
	}
	forwardedConnectionListMutex.Unlock();

	rakPeerInterface->ChangeSystemAddress(endpointGuid, intermediaryAddress);

	if (debugInterface)
	{
		debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_REROUTE, returning ID_ROUTER_2_REROUTED,"
		                                          " Calling RakPeer::ChangeSystemAddress(%" PRIu64 ", %s) at %s:%i\n",
		                                          endpointGuid.g, MafiaNet::to_string(intermediaryAddress).c_str(), __FILE__, __LINE__)
		                                   .c_str());
	}
	return true;
}
bool Router2::OnForwardingSuccess(Packet *packet)
{
	MafiaNet::BitStream bs(packet->data, packet->length, false);
	bs.IgnoreBytes(sizeof(MessageID));
	RakNetGUID endpointGuid;
	unsigned short sourceToDestPort;
	if (!bs.Read(endpointGuid) || !bs.Read(sourceToDestPort))
	{
		return false;
	}

	// The answer of the relay this peer asked to forward to that endpoint, and of nobody else: it
	// names the address the endpoint is reached at from now on.
	connectionRequestsMutex.Lock();
	const unsigned int requestIndex = GetConnectionRequestIndex(endpointGuid);
	const bool asked = requestIndex != (unsigned int) -1 && connectionRequests[requestIndex]->requestState == REQUEST_STATE_REQUEST_FORWARDING &&
	                   connectionRequests[requestIndex]->lastRequestedForwardingSystem == packet->guid;
	connectionRequestsMutex.Unlock();
	if (!asked)
	{
		if (debugInterface)
		{
			debugInterface->ShowFailure(FormatText("Router2: ignored ID_ROUTER_2_FORWARDING_ESTABLISHED for %" PRIu64 " from %" PRIu64 ", which was not asked to forward, at %s:%i\n",
			                                       endpointGuid.g, packet->guid.g, __FILE__, __LINE__)
			                                .c_str());
		}
		return false;
	}

	unsigned int forwardingIndex;
	forwardedConnectionListMutex.Lock();
	for (forwardingIndex = 0; forwardingIndex < forwardedConnectionList.size(); forwardingIndex++)
	{
		if (forwardedConnectionList[forwardingIndex].endpointGuid == endpointGuid)
		{
			break;
		}
	}

	if (forwardingIndex < forwardedConnectionList.size())
	{
		// Return rerouted notice
		SystemAddress intermediaryAddress = packet->systemAddress;
		intermediaryAddress.SetPortHostOrder(sourceToDestPort);
		rakPeerInterface->ChangeSystemAddress(endpointGuid, intermediaryAddress);

		////////////////////////////////////////////////////////////////////////////
		ForwardedConnection &ref_fc = forwardedConnectionList[forwardingIndex];
		ref_fc.intermediaryAddress = packet->systemAddress;
		ref_fc.intermediaryAddress.SetPortHostOrder(sourceToDestPort);
		ref_fc.intermediaryGuid = packet->guid;
		////////////////////////////////////////////////////////////////////////////

		if (debugInterface)
		{
			debugInterface->ShowDiagnostic(FormatText("Got ID_ROUTER_2_FORWARDING_ESTABLISHED, returning ID_ROUTER_2_REROUTED, Calling RakPeer::ChangeSystemAddress at %s:%i\n", __FILE__, __LINE__).c_str());
		}

		packet->data[0] = ID_ROUTER_2_REROUTED;

		forwardedConnectionListMutex.Unlock();
		return true; // Return packet to user
	}
	else
	{
		forwardedConnectionListMutex.Unlock();

		ForwardedConnection fc;
		connectionRequestsMutex.Lock();
		unsigned int connectionRequestIndex = GetConnectionRequestIndex(endpointGuid);
		if (connectionRequestIndex == (unsigned int) -1)
		{
			connectionRequestsMutex.Unlock();
			return false;
		}
		fc.returnConnectionLostOnFailure = connectionRequests[connectionRequestIndex]->returnConnectionLostOnFailure;
		RemoveConnectionRequest(connectionRequestIndex);
		connectionRequestsMutex.Unlock();
		fc.endpointGuid = endpointGuid;
		fc.intermediaryAddress = packet->systemAddress;
		fc.intermediaryAddress.SetPortHostOrder(sourceToDestPort);
		fc.intermediaryGuid = packet->guid;
		fc.weInitiatedForwarding = true;

		// add to forwarding list
		forwardedConnectionListMutex.Lock();
		forwardedConnectionList.push_back(fc);
		forwardedConnectionListMutex.Unlock();

		if (debugInterface)
		{
			debugInterface->ShowDiagnostic(FormatText("Got and returning to user ID_ROUTER_2_FORWARDING_ESTABLISHED at %s:%i\n", __FILE__, __LINE__).c_str());
		}
	}
	return true; // Return packet to user
}
int Router2::GetLargestPingAmongConnectedSystems(void) const
{
	int avePing;
	int largestPing = -1;
	unsigned int maxPeers = rakPeerInterface->GetMaximumNumberOfPeers();
	if (maxPeers == 0)
	{
		return 9999;
	}
	unsigned int index;
	for (index = 0; index < rakPeerInterface->GetMaximumNumberOfPeers(); index++)
	{
		RakNetGUID g = rakPeerInterface->GetGUIDFromIndex(index);
		if (g != UNASSIGNED_RAKNET_GUID)
		{
			avePing = rakPeerInterface->GetAveragePing(rakPeerInterface->GetGUIDFromIndex(index));
			if (avePing > largestPing)
			{
				largestPing = avePing;
			}
		}
	}
	return largestPing;
}

unsigned int Router2::GetConnectionRequestIndex(RakNetGUID endpointGuid)
{
	unsigned int i;
	for (i = 0; i < connectionRequests.size(); i++)
	{
		if (connectionRequests[i]->endpointGuid == endpointGuid)
		{
			return i;
		}
	}
	return (unsigned int) -1;
}
unsigned int Router2::ConnnectRequest::GetGuidIndex(RakNetGUID guid)
{
	unsigned int i;
	for (i = 0; i < connectionRequestSystems.size(); i++)
	{
		if (connectionRequestSystems[i].guid == guid)
		{
			return i;
		}
	}
	return (unsigned int) -1;
}
void Router2::ReturnToUser(MessageID messageId, RakNetGUID endpointGuid, const SystemAddress &systemAddress, bool wasGeneratedLocally)
{
	Packet *p = AllocatePacketUnified(sizeof(MessageID) + sizeof(unsigned char));
	p->data[0] = messageId;
	p->systemAddress = systemAddress;
	p->systemAddress.systemIndex = (SystemIndex) -1;
	p->guid = endpointGuid;
	p->wasGeneratedLocally = wasGeneratedLocally;
	rakPeerInterface->PushBackPacket(p, true);
}
void Router2::ClearForwardedConnections(void)
{
	forwardedConnectionListMutex.Lock();
	forwardedConnectionList.clear();
	forwardedConnectionListMutex.Unlock();
}
void Router2::ClearAll(void)
{
	ClearConnectionRequests();
	ClearMinipunches();
	ClearForwardedConnections();
}
void Router2::SetDebugInterface(Router2DebugInterface *_debugInterface)
{
	debugInterface = _debugInterface;
}
Router2DebugInterface *Router2::GetDebugInterface(void) const
{
	return debugInterface;
}

#endif // _RAKNET_SUPPORT_*
