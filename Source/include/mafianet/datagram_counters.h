/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

/// \file datagram_counters.h
/// \brief What DatagramStatistics counts, per connection.

#ifndef MAFIANET_DATAGRAM_COUNTERS_H
#define MAFIANET_DATAGRAM_COUNTERS_H

#include "mafianet/statistics.h"

#include <atomic>
#include <cstdint>

namespace MafiaNet
{

/// What a datagram carries, for DatagramStatistics.
enum class DatagramKind : uint8_t
{
	Data,
	Ack,
	Nak
};

/// The datagrams the socket accepted for one connection: counted on the network thread, read from any.
class DatagramCounters
{
public:
	void Count(DatagramKind kind)
	{
		sent.fetch_add(1, std::memory_order_relaxed);
		if (kind == DatagramKind::Ack)
		{
			ackOnly.fetch_add(1, std::memory_order_release);
		}
		else if (kind == DatagramKind::Nak)
		{
			nakOnly.fetch_add(1, std::memory_order_release);
		}
	}

	/// The kinds are read before the total, with acquire: an ACK or NAK datagram counted (release) was counted in
	/// the total first, so a reader never sees more of a kind than in all.
	void Read(DatagramStatistics &out) const
	{
		out.ackOnly = ackOnly.load(std::memory_order_acquire);
		out.nakOnly = nakOnly.load(std::memory_order_acquire);
		out.sent = sent.load(std::memory_order_relaxed);
	}

	void Reset()
	{
		ackOnly.store(0, std::memory_order_relaxed);
		nakOnly.store(0, std::memory_order_relaxed);
		sent.store(0, std::memory_order_relaxed);
	}

private:
	std::atomic<uint64_t> sent{0};
	std::atomic<uint64_t> ackOnly{0};
	std::atomic<uint64_t> nakOnly{0};
};

} // namespace MafiaNet

#endif // MAFIANET_DATAGRAM_COUNTERS_H
