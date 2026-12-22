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

/// \file
/// \brief A structure that holds all statistical data returned by RakNet.
///


#ifndef __RAK_NET_STATISTICS_H
#define __RAK_NET_STATISTICS_H

#include "mafianet/packet_priority.h"
#include "mafianet/export.h"
#include "mafianet/types.h"

namespace MafiaNet
{

enum RNSPerSecondMetrics
{
	/// How many bytes per pushed via a call to RakPeerInterface::Send()
	USER_MESSAGE_BYTES_PUSHED,

	/// How many user message bytes were sent via a call to RakPeerInterface::Send(). This is less than or equal to USER_MESSAGE_BYTES_PUSHED.
	/// A message would be pushed, but not yet sent, due to congestion control
	USER_MESSAGE_BYTES_SENT,

	/// How many user message bytes were resent. A message is resent if it is marked as reliable, and either the message didn't arrive or the message ack didn't arrive.
	USER_MESSAGE_BYTES_RESENT,

	/// How many user message bytes were received, and returned to the user successfully.
	USER_MESSAGE_BYTES_RECEIVED_PROCESSED,

	/// How many user message bytes were received, but ignored due to data format errors. This will usually be 0.
	USER_MESSAGE_BYTES_RECEIVED_IGNORED,

	/// How many actual bytes were sent, including per-message and per-datagram overhead, and reliable message acks
	ACTUAL_BYTES_SENT,

	/// How many actual bytes were received, including overead and acks.
	ACTUAL_BYTES_RECEIVED,

	/// \internal
	RNS_PER_SECOND_METRICS_COUNT
};

/// \brief Network Statisics Usage
///
/// Store Statistics information related to network usage
/// GetDatagramStatistics() and DatagramStatistics exist.
#define MAFIANET_HAS_DATAGRAM_COUNTS 1

/// Datagrams sent to one connection since it opened: every kind together, and of them those that carried only
/// acknowledgements or only NAKs. What an anti-DDoS edge counts as packets per second. Counted when the
/// socket accepts a datagram, after the network simulator's loss and delay (RakPeerInterface::ApplyNetworkSimulator):
/// one it refuses (a full send buffer, an unreachable destination) is not. With USE_THREADED_SEND, off by default, a
/// datagram is counted when it is handed to the send thread, whether or not the socket then accepts it.
struct DatagramStatistics
{
	uint64_t sent = 0;
	uint64_t ackOnly = 0;
	uint64_t nakOnly = 0;
};

struct RAK_DLL_EXPORT RakNetStatistics
{
	/// For each type in RNSPerSecondMetrics, what is the value over the last 1 second?
	uint64_t valueOverLastSecond[RNS_PER_SECOND_METRICS_COUNT];

	/// For each type in RNSPerSecondMetrics, what is the total value over the lifetime of the connection?
	uint64_t runningTotal[RNS_PER_SECOND_METRICS_COUNT];

	/// When did the connection start?
	/// \sa MafiaNet::GetTimeUS()
	MafiaNet::TimeUS connectionStartTime;

	/// Is our current send rate throttled by congestion control?
	/// This value should be true if you send more data per second than your bandwidth capacity
	bool isLimitedByCongestionControl;

	/// If \a isLimitedByCongestionControl is true, what is the limit, in bytes per second?
	uint64_t BPSLimitByCongestionControl;

	/// Is our current send rate throttled by a call to RakPeer::SetPerConnectionOutgoingBandwidthLimit()?
	bool isLimitedByOutgoingBandwidthLimit;

	/// If \a isLimitedByOutgoingBandwidthLimit is true, what is the limit, in bytes per second?
	uint64_t BPSLimitByOutgoingBandwidthLimit;

	/// For each priority level, how many messages are waiting to be sent out?
	unsigned int messageInSendBuffer[MafiaNet::NUMBER_OF_PRIORITIES];

	/// For each priority level, how many bytes are waiting to be sent out?
	double bytesInSendBuffer[MafiaNet::NUMBER_OF_PRIORITIES];

	/// How many messages are waiting in the resend buffer? This includes messages waiting for an ack, so should normally be a small value
	/// If the value is rising over time, you are exceeding the bandwidth capacity. See BPSLimitByCongestionControl
	unsigned int messagesInResendBuffer;

	/// How many bytes are waiting in the resend buffer. See also messagesInResendBuffer
	uint64_t bytesInResendBuffer;

	/// Over the last second, what was our packetloss? This number will range from 0.0 (for none) to 1.0 (for 100%)
	float packetlossLastSecond;

	/// What is the average total packetloss over the lifetime of the connection?
	float packetlossTotal;

	/// How many received datagrams were dropped because they failed to
	/// authenticate under the session keys: forged, corrupted, replayed or too
	/// old. Always 0 on a plaintext connection.
	uint64_t droppedUnauthenticatedDatagrams;

	/// How many times this connection stepped its MTU one rung down because the
	/// path dropped its large datagrams (an in-session path-MTU black hole).
	/// Each step is permanent for the life of the connection; see
	/// RakPeerInterface::GetMTUSize() for the size now in use.
	unsigned int mtuStepDowns;

	/// How many application messages from this connection were dropped by
	/// RakPeerInterface::SetInboundRateLimit() before reaching Receive():
	/// beyond the sustained rate, or sent during a flood.
	uint64_t rateLimitedMessages;

	/// How many times this connection crossed InboundRateLimit::flood_per_second.
	uint64_t inboundFloods;

	/// How many unreliable messages to this connection were dropped unsent because they outwaited
	/// the lifetime they were queued with (DatagramSendOptions::lifetimeMs). A rising count means
	/// the connection cannot carry what is sent to it in time.
	uint64_t expiredUnreliableMessages;

	RakNetStatistics &operator+=(const RakNetStatistics &other)
	{
		unsigned i;
		for (i = 0; i < MafiaNet::NUMBER_OF_PRIORITIES; i++)
		{
			messageInSendBuffer[i] += other.messageInSendBuffer[i];
			bytesInSendBuffer[i] += other.bytesInSendBuffer[i];
		}

		for (i = 0; i < RNS_PER_SECOND_METRICS_COUNT; i++)
		{
			valueOverLastSecond[i] += other.valueOverLastSecond[i];
			runningTotal[i] += other.runningTotal[i];
		}

		droppedUnauthenticatedDatagrams += other.droppedUnauthenticatedDatagrams;
		mtuStepDowns += other.mtuStepDowns;
		rateLimitedMessages += other.rateLimitedMessages;
		inboundFloods += other.inboundFloods;
		expiredUnreliableMessages += other.expiredUnreliableMessages;

		return *this;
	}
};

/// Verbosity level currently supports 0 (low), 1 (medium), 2 (high)
/// \param[in] s The Statistical information to format out
/// \param[in] buffer The buffer containing a formated report
/// \param[in] bufferLength The size (in characters) of the buffer
/// \param[in] verbosityLevel
/// 0 low
/// 1 medium
/// 2 high
/// 3 debugging congestion control
void RAK_DLL_EXPORT StatisticsToString(RakNetStatistics *s, char *buffer, int verbosityLevel);
void RAK_DLL_EXPORT StatisticsToString(RakNetStatistics *s, char *buffer, size_t bufferLength, int verbosityLevel);

} // namespace MafiaNet

#endif
