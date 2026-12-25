/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

#include "mafianet/mmsg_batch.h"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <functional>

namespace MafiaNet
{

namespace mmsg_batch_detail
{
// Relaxed is sufficient: the flag guards nothing but itself. A thread that
// reads a stale false simply attempts one more doomed syscall and latches it
// again; there is no data published alongside it that needs ordering.
std::atomic<bool> g_mmsgUnavailable(false);
} // namespace mmsg_batch_detail

using namespace mmsg_batch_detail;

bool MmsgUnavailable(void)
{
	return g_mmsgUnavailable.load(std::memory_order_relaxed);
}

void MarkMmsgUnavailable(void)
{
	g_mmsgUnavailable.store(true, std::memory_order_relaxed);
}

// Out of line, as Slot below: the thread's one waiting batch, whichever binary asks.
static thread_local RNS2SendBatchResults *waitingResults = nullptr;

RNS2SendBatchResults::RNS2SendBatchResults(const RNS2_SendParameters *sends, unsigned count)
    : sends(sends), count(count), outer(waitingResults)
{
	RakAssert(count <= MMSG_BATCH_MAX);
	waitingResults = this;
}

RNS2SendBatchResults::~RNS2SendBatchResults()
{
	waitingResults = outer;
}

void RNS2SendBatchResults::Report(const RNS2_SendParameters *sends, unsigned count, bool accepted)
{
	RNS2SendBatchResults *results = waitingResults;
	// std::less orders pointers into different arrays, which < need not.
	const std::less<const RNS2_SendParameters *> before;
	if (results == nullptr || before(sends, results->sends) || !before(sends, results->sends + results->count))
	{
		return;
	}
	const unsigned first = (unsigned) (sends - results->sends);
	const uint64_t bits = First(std::min(count, results->count - first)) << first;
	results->reported |= bits;
	results->accepted = accepted ? results->accepted | bits : results->accepted & ~bits;
}

uint64_t RNS2SendBatchResults::Accepted(RNS2SendResult returned) const
{
	if (returned <= 0)
	{
		return 0;
	}
	const unsigned total = std::min((unsigned) returned, count);
	if (reported == First(count) && std::bitset<64>(accepted).count() == total)
	{
		return accepted;
	}
	return First(total);
}

// One buffer block per thread that actually batches -- see the declaration in
// mmsg_batch.h for why these live here rather than inline in the header.
char *RNS2SendBatch::Slot(unsigned i)
{
	struct Block
	{
		char *bytes;

		Block()
		    : bytes(new char[MMSG_BATCH_MAX * MAXIMUM_MTU_SIZE]) {}

		~Block() { delete[] bytes; }
	};

	static thread_local Block block;
	return block.bytes + (size_t) i * MAXIMUM_MTU_SIZE;
}

bool &RNS2SendBatch::ThreadBatchLive()
{
	static thread_local bool live = false;
	return live;
}

unsigned CompactRecvSlots(RNS2RecvStruct **slots, unsigned allocated, unsigned consumed)
{
	if (consumed > allocated)
	{
		consumed = allocated;
	}
	const unsigned remaining = allocated - consumed;
	if (remaining > 0 && consumed > 0)
	{
		memmove(slots, slots + consumed, remaining * sizeof(slots[0]));
	}
	return remaining;
}

void DispatchRecvBatch(RNS2EventHandler *handler,
                       RNS2RecvStruct **slots, unsigned allocated,
                       const int *lens, const sockaddr_storage *addrs,
                       unsigned received, RakNetSocket2 *socket,
                       MafiaNet::TimeUS now)
{
	if (received > allocated)
	{
		received = allocated;
	}

	for (unsigned i = 0; i < received; ++i)
	{
		RNS2RecvStruct *s = slots[i];
		if (lens[i] > 0 && SockaddrToSystemAddress(addrs[i], &s->systemAddress))
		{
			s->bytesRead = lens[i];
			s->timeRead = now;
			s->socket = socket;
			handler->OnRNS2Recv(s);
		}
		else
		{
			// Zero-length read (same as the scalar bytesRead<=0 branch) or an
			// undecodable source address -- free the struct rather than
			// surfacing a packet we cannot attribute to a peer.
			handler->DeallocRNS2RecvStruct(s);
		}
	}

	// Hand back the unused tail so no preallocated buffer leaks.
	for (unsigned i = received; i < allocated; ++i)
	{
		handler->DeallocRNS2RecvStruct(slots[i]);
	}
}

} // namespace MafiaNet
