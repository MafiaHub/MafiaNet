/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

/// \file live_statistics.h
/// \brief The connection statistics the network thread keeps and any thread reads.

#ifndef MAFIANET_LIVE_STATISTICS_H
#define MAFIANET_LIVE_STATISTICS_H

#include "mafianet/packet_priority.h"
#include "mafianet/statistics.h"
#include "mafianet/time.h"

#include <atomic>
#include <cstdint>

namespace MafiaNet
{

/// A value one thread writes and any thread reads. Having one writer, an update is a plain load and store, not a
/// locked instruction: it costs that thread what an ordinary variable does. A reader gets a value that was stored,
/// never a torn one, but two of them read in a row may be from either side of an update.
template <typename T>
class SingleWriter
{
public:
	SingleWriter(T initial = T())
	    : value(initial) {}

	SingleWriter(const SingleWriter &) = delete;
	SingleWriter &operator=(const SingleWriter &) = delete;

	operator T() const { return value.load(std::memory_order_relaxed); }

	// The writing thread only.
	SingleWriter &operator=(T v)
	{
		value.store(v, std::memory_order_relaxed);
		return *this;
	}

	SingleWriter &operator+=(T v) { return *this = static_cast<T>(*this + v); }

	SingleWriter &operator-=(T v) { return *this = static_cast<T>(*this - v); }

	void operator++(int) { *this += T(1); }

	void operator--(int) { *this -= T(1); }

private:
	std::atomic<T> value;
};

/// The fields of RakNetStatistics a ReliabilityLayer keeps up to date, on the network thread, under the same names.
struct LiveStatistics
{
	SingleWriter<MafiaNet::TimeUS> connectionStartTime;
	SingleWriter<bool> isLimitedByCongestionControl;
	SingleWriter<uint64_t> BPSLimitByCongestionControl;
	SingleWriter<bool> isLimitedByOutgoingBandwidthLimit;
	SingleWriter<uint64_t> BPSLimitByOutgoingBandwidthLimit;
	SingleWriter<unsigned int> messageInSendBuffer[MafiaNet::NUMBER_OF_PRIORITIES];
	SingleWriter<double> bytesInSendBuffer[MafiaNet::NUMBER_OF_PRIORITIES];
	SingleWriter<unsigned int> messagesInResendBuffer;
	SingleWriter<uint64_t> bytesInResendBuffer;

	/// The writing thread only.
	void Reset()
	{
		connectionStartTime = 0;
		isLimitedByCongestionControl = false;
		BPSLimitByCongestionControl = 0;
		isLimitedByOutgoingBandwidthLimit = false;
		BPSLimitByOutgoingBandwidthLimit = 0;
		for (unsigned int i = 0; i < MafiaNet::NUMBER_OF_PRIORITIES; i++)
		{
			messageInSendBuffer[i] = 0;
			bytesInSendBuffer[i] = 0;
		}
		messagesInResendBuffer = 0;
		bytesInResendBuffer = 0;
	}

	/// Any thread.
	void Read(RakNetStatistics &out) const
	{
		out.connectionStartTime = connectionStartTime;
		out.isLimitedByCongestionControl = isLimitedByCongestionControl;
		out.BPSLimitByCongestionControl = BPSLimitByCongestionControl;
		out.isLimitedByOutgoingBandwidthLimit = isLimitedByOutgoingBandwidthLimit;
		out.BPSLimitByOutgoingBandwidthLimit = BPSLimitByOutgoingBandwidthLimit;
		for (unsigned int i = 0; i < MafiaNet::NUMBER_OF_PRIORITIES; i++)
		{
			out.messageInSendBuffer[i] = messageInSendBuffer[i];
			out.bytesInSendBuffer[i] = bytesInSendBuffer[i];
		}
		out.messagesInResendBuffer = messagesInResendBuffer;
		out.bytesInResendBuffer = bytesInResendBuffer;
	}
};

} // namespace MafiaNet

#endif // MAFIANET_LIVE_STATISTICS_H
