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

/// \file
/// \brief \b [Internal] A class which stores a user message, and all information associated with sending and receiving that message.
///

#ifndef __INTERNAL_PACKET_H
#define __INTERNAL_PACKET_H

#include "mafianet/packet_priority.h"
#include "mafianet/types.h"
#include "mafianet/defines.h"
#include "mafianet/native_types.h"
#include "mafianet/defines.h"
#if USE_SLIDING_WINDOW_CONGESTION_CONTROL != 1
#include "mafianet/cc_udt.h"
#else
#include "mafianet/cc_sliding_window.h"
#endif

namespace MafiaNet
{

typedef uint16_t SplitPacketIdType;
typedef uint32_t SplitPacketIndexType;

/// This is the counter used for holding packet numbers, so we can detect duplicate packets.  It should be large enough that if the variables
/// Internally assumed to be 4 bytes, but written as 3 bytes in ReliabilityLayer::WriteToBitStreamFromInternalPacket
typedef uint24_t MessageNumberType;

/// This is the counter used for holding ordered packet numbers, so we can detect out-of-order packets.  It should be large enough that if the variables
/// were to wrap, the newly wrapped values would no longer be in use.  Warning: Too large of a value wastes bandwidth!
typedef MessageNumberType OrderingIndexType;

typedef MafiaNet::TimeUS RemoteSystemTimeType;

struct InternalPacketFixedSizeTransmissionHeader
{
	/// A unique numerical identifier given to this user message. Used to identify reliable messages on the network
	MessageNumberType reliableMessageNumber;
	///The ID used as identification for ordering messages. Also included in sequenced messages
	OrderingIndexType orderingIndex;
	// Used only with sequenced messages
	OrderingIndexType sequencingIndex;
	///What ordering channel this packet is on, if the reliability type uses ordering channels
	unsigned char orderingChannel;
	///The ID of the split packet, if we have split packets.  This is the maximum number of split messages we can send simultaneously per connection.
	SplitPacketIdType splitPacketId;
	///If this is a split packet, the index into the array of subsplit packets
	SplitPacketIndexType splitPacketIndex;
	///The size of the array of subsplit packets
	SplitPacketIndexType splitPacketCount;
	;
	///How many bits long the data is
	BitSize_t dataBitLength;
	///What type of reliability algorithm to use with this packet
	MafiaNet::Reliability reliability;
	// Not endian safe
	// unsigned char priority : 3;
	// unsigned char reliability : 5;
};

/// Used in InternalPacket when pointing to sharedDataBlock, rather than allocating itself
struct InternalPacketRefCountedData
{
	unsigned char *sharedDataBlock;
	unsigned int refCount;
};

/// Holds a user message, and related information
/// Don't use a constructor or destructor, due to the memory pool I am using
struct InternalPacket : public InternalPacketFixedSizeTransmissionHeader
{
	/// Identifies the order in which this number was sent. Used locally
	MessageNumberType messageInternalOrder;
	/// Has this message number been assigned yet?  We don't assign until the message is actually sent.
	/// This fixes a bug where pre-determining message numbers and then sending a message on a different channel creates a huge gap.
	/// This causes performance problems and causes those messages to timeout.
	bool messageNumberAssigned;
	/// Was this packet number used this update to track windowing drops or increases?  Each packet number is only used once per update.
	//	bool allowWindowUpdate;
	///When this packet was created
	MafiaNet::TimeUS creationTime;
	///The resendNext time to take action on this packet
	MafiaNet::TimeUS nextActionTime;
	// For debugging
	MafiaNet::TimeUS retransmissionTime;
	// Size of the header when encoded into a bitstream
	BitSize_t headerLength;
	/// Buffer is a pointer to the actual data, assuming this packet has data at all
	unsigned char *data;

	/// How to alloc and delete the data member
	enum AllocationScheme
	{
		/// Data is allocated using std::malloc. Just std::free it
		NORMAL,

		/// data points to a larger block of data, where the larger block is reference counted. internalPacketRefCountedData is used in this case
		REF_COUNTED,

		/// If allocation scheme is STACK, data points to stackData and should not be deallocated
		/// This is only used when sending. Received packets are deallocated in RakPeer
		STACK
	} allocationScheme;

	InternalPacketRefCountedData *refCountedData;
	/// How many attempts we made at sending this message
	unsigned char timesSent;
	/// The priority level of this packet
	MafiaNet::Priority priority;
	/// If the reliability type requires a receipt, then return this number with it
	uint32_t sendReceiptSerial;

	/// Sender-side bookkeeping, never transmitted: for a split fragment, the
	/// exact bit length of the whole original message (bits, not bytes --
	/// Send() takes bit lengths and reassembly reproduces them exactly). All
	/// fragments of one message share their data through
	/// refCountedData->sharedDataBlock, so together with this length the
	/// original message can be rebuilt and re-split at a smaller size when an
	/// in-session MTU black hole forces the negotiated MTU down (see
	/// ReliabilityLayer::ReSplitOversizedMessages). Zero for anything that is
	/// not a split fragment.
	BitSize_t splitOriginalBitLength;

	/// Transmitted as a flag bit in the message header. Set on a message that
	/// ReliabilityLayer::ReSplitOversizedMessages rebuilt after an MTU step-down
	/// to replace one sent under reliable message numbers the receiver may or may
	/// not have: its data starts with a re-split header naming those numbers (see
	/// ReliabilityLayer::ResolveReSplitCopy), so the receiver can close them and
	/// deliver the payload exactly once.
	bool resplitCopy;

	/// Sender-side bookkeeping, never transmitted: when this packet last went
	/// out (set by ReliabilityLayer::PushPacket), so a resend knows when the
	/// transmission that failed was made (MtuBlackHoleEvidence::OnResend).
	MafiaNet::TimeUS lastTransmissionTime;

	/// Sender-side bookkeeping, never transmitted: an unreliable message still
	/// queued at this time is dropped instead of sent (DatagramSendOptions::lifetimeMs).
	/// Zero for no deadline.
	MafiaNet::TimeUS expiresAt;

	// Used for the resend queue
	// Linked list implementation so I can remove from the list via a pointer, without finding it in the list
	InternalPacket *resendPrev, *resendNext, *unreliablePrev, *unreliableNext;

	unsigned char stackData[128];
};

} // namespace MafiaNet

#endif
