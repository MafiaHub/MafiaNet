/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Hermetic unit tests for the portable batched-datagram helpers in
 *  mmsg_batch.h. These exercise the logic that is genuinely bug-prone in a
 *  recvmmsg/sendmmsg integration -- the sendmmsg partial-send resume loop, the
 *  byte-order handling when decoding a raw sockaddr, and fanning a received
 *  batch out to the event handler -- without touching any actual syscall, so
 *  they run everywhere including platforms that lack recvmmsg/sendmmsg.
 */

#include <gtest/gtest.h>

#include "mafianet/mmsg_batch.h"
#include "mafianet/socket2.h"
#include "mafianet/types.h"

#ifdef _WIN32
#include <ws2tcpip.h> // inet_pton, htons (winsock2 pulled in via socket2.h)
#else
#include <arpa/inet.h> // inet_pton, htons
#endif
#include <algorithm> // sort, adjacent_find (CompactRecvSlots accounting)
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace MafiaNet;

namespace mmsg_batch_tests_detail
{
sockaddr_storage MakeV4(const char *ip, unsigned short port)
{
	sockaddr_storage ss;
	memset(&ss, 0, sizeof(ss));
	sockaddr_in *in = reinterpret_cast<sockaddr_in *>(&ss);
	in->sin_family = AF_INET;
	in->sin_port = htons(port);
	inet_pton(AF_INET, ip, &in->sin_addr);
	return ss;
}

// Records everything DispatchRecvBatch does so tests can assert on it. No
// allocation happens here -- the tests own the RNS2RecvStruct storage.
struct RecordingHandler : RNS2EventHandler
{
	struct Received
	{
		int bytesRead;
		unsigned short port;
		RakNetSocket2 *socket;
		MafiaNet::TimeUS timeRead;
	};

	std::vector<Received> received;
	std::vector<RNS2RecvStruct *> deallocated;

	void OnRNS2Recv(RNS2RecvStruct *s) override
	{
		received.push_back({s->bytesRead, s->systemAddress.GetPort(),
		                    s->socket, s->timeRead});
	}

	void DeallocRNS2RecvStruct(RNS2RecvStruct *s) override
	{
		deallocated.push_back(s);
	}

	RNS2RecvStruct *AllocRNS2RecvStruct() override
	{
		return nullptr; // unused by DispatchRecvBatch
	}
};

// A sentinel non-null socket pointer; DispatchRecvBatch only stores it.
RakNetSocket2 *const kSentinelSocket = reinterpret_cast<RakNetSocket2 *>(0xF00D);

sockaddr_storage MakeFamily(unsigned short family)
{
	sockaddr_storage ss;
	memset(&ss, 0, sizeof(ss));
	ss.ss_family = family;
	return ss;
}

sockaddr_storage MakeV6(const char *ip, unsigned short port)
{
	sockaddr_storage ss;
	memset(&ss, 0, sizeof(ss));
	sockaddr_in6 *in6 = reinterpret_cast<sockaddr_in6 *>(&ss);
	in6->sin6_family = AF_INET6;
	in6->sin6_port = htons(port);
	inet_pton(AF_INET6, ip, &in6->sin6_addr);
	return ss;
}

// Records every datagram handed to Send(), so tests can assert on what the
// batch flushed and when. SendBatch is deliberately NOT overridden: these
// tests exercise the portable base implementation.
struct RecordingSocket : RakNetSocket2
{
	struct Sent
	{
		std::string payload;
		unsigned short port;
		int ttl;
	};

	std::vector<Sent> sent;
	unsigned sendCalls = 0;
	int failFrom = -1; // fail every Send() from this index on
	int failOnly = -1; // fail only the Send() at this index

	RNS2SendResult Send(RNS2_SendParameters *p) override
	{
		const unsigned index = sendCalls++;
		if (failFrom >= 0 && index >= (unsigned) failFrom)
		{
			return -1;
		}
		if (failOnly >= 0 && index == (unsigned) failOnly)
		{
			return -1;
		}
		sent.push_back({std::string(p->data, (size_t) p->length),
		                p->systemAddress.GetPort(), p->ttl});
		return p->length; // Send() reports bytes, not a datagram count
	}
};

SystemAddress MakeDest(unsigned short port)
{
	SystemAddress a;
	a.FromStringExplicitPort("127.0.0.1", port);
	return a;
}
} // namespace mmsg_batch_tests_detail

using namespace mmsg_batch_tests_detail;

// ---------------------------------------------------------------------------
// DriveBatchedSend -- the sendmmsg partial-send resume state machine.
// ---------------------------------------------------------------------------

TEST(DriveBatchedSend, SendsWholeBatchInOneCall)
{
	int calls = 0;
	int sent = DriveBatchedSend(5, [&](unsigned offset, unsigned count)
	                            {
		++calls;
		EXPECT_EQ(offset, 0u);
		EXPECT_EQ(count, 5u);
		return (int) count; });
	EXPECT_EQ(sent, 5);
	EXPECT_EQ(calls, 1);
}

TEST(DriveBatchedSend, ResumesFromOffsetAcrossPartialSends)
{
	// sendmmsg returns short counts; the loop must retry the remainder from the
	// advancing offset until the whole batch is sent.
	std::vector<unsigned> offsets;
	int sent = DriveBatchedSend(7, [&](unsigned offset, unsigned count)
	                            {
		                            offsets.push_back(offset);
		                            return (int) std::min(count, 3u); // accept at most 3 per call
	                            });
	EXPECT_EQ(sent, 7);
	EXPECT_EQ(offsets, (std::vector<unsigned>{0u, 3u, 6u}));
}

TEST(DriveBatchedSend, ReturnsErrorWhenNothingCouldBeSent)
{
	// Every message fails permanently, so nothing goes out: report the first
	// error, mirroring sendmmsg's -1-only-when-nothing-was-sent contract.
	int sent = DriveBatchedSend(4, [&](unsigned, unsigned)
	                            { return -1; });
	EXPECT_EQ(sent, -1);
}

TEST(DriveBatchedSend, ReturnsTheFirstErrorNotTheLast)
{
	int call = 0;
	int sent = DriveBatchedSend(3, [&](unsigned, unsigned)
	                            { return (call++ == 0) ? -EMSGSIZE : -EINVAL; });
	EXPECT_EQ(sent, -EMSGSIZE);
}

TEST(DriveBatchedSend, SkipsAPermanentlyFailedMessageAndSendsTheRest)
{
	// A negative return means the message at `offset` itself is undeliverable.
	// Stopping there would silently discard every datagram after it -- the
	// scalar Send() loop would have delivered those.
	std::vector<unsigned> offsets;
	int sent = DriveBatchedSend(5, [&](unsigned offset, unsigned count)
	                            {
		offsets.push_back(offset);
		if (offset == 2){
			return -EMSGSIZE; // the third datagram is the bad one
}
		return (int) std::min(count, 1u); });
	EXPECT_EQ(sent, 4) << "only the bad datagram should be lost";
	EXPECT_EQ(offsets, (std::vector<unsigned>{0u, 1u, 2u, 3u, 4u}));
}

TEST(DriveBatchedSend, ReturnsProgressWhenEveryRemainingMessageFails)
{
	// First call sends 4, the rest are all undeliverable: we already made
	// progress, so report the 4 that went out rather than the error.
	int call = 0;
	int sent = DriveBatchedSend(9, [&](unsigned, unsigned)
	                            { return (call++ == 0) ? 4 : -1; });
	EXPECT_EQ(sent, 4);
}

TEST(DriveBatchedSend, StopsOnATransientFailureInsteadOfSkippingMessages)
{
	// A transient socket-wide condition (EAGAIN) is reported as 0, not as a
	// negative: the messages are fine, so they must not be dropped one by one.
	int calls = 0;
	int sent = DriveBatchedSend(5, [&](unsigned, unsigned)
	                            {
		++calls;
		return calls == 1 ? 2 : 0; });
	EXPECT_EQ(sent, 2);
	EXPECT_EQ(calls, 2) << "must not burn a call per remaining datagram";
}

TEST(DriveBatchedSend, StopsOnNoProgressWithoutLooping)
{
	// A zero return means "no progress possible right now" -- stop instead of
	// spinning forever.
	int calls = 0;
	int sent = DriveBatchedSend(6, [&](unsigned, unsigned)
	                            {
		++calls;
		return 0; });
	EXPECT_EQ(sent, 0);
	EXPECT_EQ(calls, 1);
}

TEST(DriveBatchedSend, EmptyBatchNeverCallsTransmit)
{
	int calls = 0;
	int sent = DriveBatchedSend(0, [&](unsigned, unsigned)
	                            {
		++calls;
		return 0; });
	EXPECT_EQ(sent, 0);
	EXPECT_EQ(calls, 0);
}

// ---------------------------------------------------------------------------
// ClassifySendmmsgErrno -- the transient-vs-permanent split the RNS2_Linux
// sendmmsg override feeds into DriveBatchedSend. Getting this backwards loses
// traffic silently (a permanent error read as "stop" discards the whole batch
// tail; a transient one read as "drop" throws away a healthy datagram), and the
// syscall itself cannot be provoked from a unit test -- hence testing the
// mapping directly.
// ---------------------------------------------------------------------------

TEST(ClassifySendmmsgErrno, TransientSocketWideErrorsStopTheBatch)
{
	// 0 == "no progress possible right now", so DriveBatchedSend stops without
	// dropping anything. EAGAIN and EWOULDBLOCK are the same value on Linux;
	// both are listed because that is not guaranteed everywhere.
	EXPECT_EQ(ClassifySendmmsgErrno(EAGAIN), 0);
	EXPECT_EQ(ClassifySendmmsgErrno(EWOULDBLOCK), 0);
	EXPECT_EQ(ClassifySendmmsgErrno(ENOBUFS), 0);
	// sendmsg(2) lists ENOMEM alongside ENOBUFS; it clears on its own, so it must
	// not be read as "this datagram is undeliverable".
	EXPECT_EQ(ClassifySendmmsgErrno(ENOMEM), 0);
	EXPECT_EQ(ClassifySendmmsgErrno(EINTR), 0);
}

TEST(ClassifySendmmsgErrno, PermanentPerMessageErrorsDropOnlyThatDatagram)
{
	// A negative return names the message at the current offset as undeliverable,
	// so DriveBatchedSend drops it and still ships the rest of the batch.
	EXPECT_EQ(ClassifySendmmsgErrno(EMSGSIZE), -EMSGSIZE);
	EXPECT_EQ(ClassifySendmmsgErrno(EINVAL), -EINVAL);
	EXPECT_EQ(ClassifySendmmsgErrno(EDESTADDRREQ), -EDESTADDRREQ);
	EXPECT_EQ(ClassifySendmmsgErrno(ECONNREFUSED), -ECONNREFUSED);
}

TEST(ClassifySendmmsgErrno, UnsetErrnoStopsRatherThanSpinning)
{
	// errno left at 0 cannot be attributed to a single message, and -0 == 0 would
	// read as "stop" anyway. Pinned so it can never become a value that makes
	// DriveBatchedSend loop.
	EXPECT_EQ(ClassifySendmmsgErrno(0), 0);
	EXPECT_EQ(ClassifySendmmsgErrno(-1), 0);
}

TEST(ClassifySendmmsgErrno, DrivesTheBatchTailPastAPermanentFailure)
{
	// The end-to-end reason the split exists: a permanent error on the first
	// message must not cost the remaining four.
	std::vector<unsigned> offsets;
	int sent = DriveBatchedSend(5, [&](unsigned offset, unsigned remaining)
	                            {
		offsets.push_back(offset);
		if (offset == 0){
			return ClassifySendmmsgErrno(EMSGSIZE);
}
		return (int) remaining; });
	EXPECT_EQ(sent, 4);
	EXPECT_EQ(offsets, (std::vector<unsigned>{0, 1}));
}

TEST(ClassifySendmmsgErrno, StopsTheBatchTailOnATransientFailure)
{
	// The mirror image: a full send buffer must not be mistaken for a bad
	// datagram, which would drop one healthy message per remaining slot.
	std::vector<unsigned> offsets;
	int sent = DriveBatchedSend(5, [&](unsigned offset, unsigned)
	                            {
		offsets.push_back(offset);
		if (offset == 0){
			return 2; // two accepted, then the buffer fills up
}
		return ClassifySendmmsgErrno(ENOBUFS); });
	EXPECT_EQ(sent, 2);
	EXPECT_EQ(offsets, (std::vector<unsigned>{0, 2}));
}

// ---------------------------------------------------------------------------
// MmsgSyscallMissing -- "this system has no recvmmsg/sendmmsg" vs "this call
// failed". Batching is not a build option, so this is what keeps a kernel or
// sandbox that filters the syscalls from losing all traffic: it selects a
// runtime fallback to the per-datagram paths instead of failing every datagram.
// ---------------------------------------------------------------------------

TEST(MmsgSyscallMissing, ENOSYSMeansTheSyscallIsAbsent)
{
	EXPECT_TRUE(MmsgSyscallMissing(ENOSYS));
}

TEST(MmsgSyscallMissing, OrdinarySocketErrorsAreNotMistakenForAMissingSyscall)
{
	// Latching batching off process-wide for any of these would be a severe
	// overreaction -- they are per-datagram or transient conditions.
	EXPECT_FALSE(MmsgSyscallMissing(EAGAIN));
	EXPECT_FALSE(MmsgSyscallMissing(ENOBUFS));
	EXPECT_FALSE(MmsgSyscallMissing(ENOMEM));
	EXPECT_FALSE(MmsgSyscallMissing(EINTR));
	EXPECT_FALSE(MmsgSyscallMissing(EMSGSIZE));
	EXPECT_FALSE(MmsgSyscallMissing(EINVAL));
	EXPECT_FALSE(MmsgSyscallMissing(EDESTADDRREQ));
	EXPECT_FALSE(MmsgSyscallMissing(ECONNREFUSED));
	EXPECT_FALSE(MmsgSyscallMissing(0));
}

TEST(MmsgSyscallMissing, EPERMIsNotTreatedAsAMissingSyscall)
{
	// Some seccomp policies report EPERM for a filtered syscall, but a firewall
	// rejecting one destination reports EPERM too. Disabling batching for the
	// whole process on that basis would be wrong, so EPERM stays a per-datagram
	// error and only ENOSYS latches the fallback.
	EXPECT_FALSE(MmsgSyscallMissing(EPERM));
}

TEST(MmsgSyscallMissing, ENOSYSIsNotSilentlySwallowedByTheErrnoClassifier)
{
	// The send path checks MmsgSyscallMissing BEFORE ClassifySendmmsgErrno,
	// because the classifier would call ENOSYS a permanent per-message error --
	// which drops one datagram per remaining slot and takes out the whole batch.
	// Pinned so the two cannot be reordered without a test failing.
	EXPECT_EQ(ClassifySendmmsgErrno(ENOSYS), -ENOSYS);
	EXPECT_TRUE(MmsgSyscallMissing(ENOSYS));
}

// ---------------------------------------------------------------------------
// SockaddrToSystemAddress -- byte-order handling.
// ---------------------------------------------------------------------------

TEST(SockaddrToSystemAddress, DecodesIPv4PortToHostOrder)
{
	sockaddr_storage ss = MakeV4("192.0.2.1", 4660);
	SystemAddress out;
	SockaddrToSystemAddress(ss, &out);
	EXPECT_EQ(out.GetPort(), 4660);
	EXPECT_EQ(out.debugPort, 4660);
	EXPECT_EQ(out.GetIPVersion(), 4);
}

TEST(SockaddrToSystemAddress, PreservesIPv4Address)
{
	sockaddr_storage ss = MakeV4("203.0.113.7", 1234);
	const sockaddr_in *in = reinterpret_cast<const sockaddr_in *>(&ss);
	SystemAddress out;
	SockaddrToSystemAddress(ss, &out);
	EXPECT_EQ(out.address.addr4.sin_addr.s_addr, in->sin_addr.s_addr);
}

TEST(SockaddrToSystemAddress, DecodesIPv6PortToHostOrder)
{
	sockaddr_storage ss = MakeV6("2001:db8::1", 4660);
	const sockaddr_in6 *in6 = reinterpret_cast<const sockaddr_in6 *>(&ss);
	SystemAddress out;
	ASSERT_TRUE(SockaddrToSystemAddress(ss, &out));
	EXPECT_EQ(out.GetPort(), 4660);
	EXPECT_EQ(out.debugPort, 4660);
	EXPECT_EQ(out.GetIPVersion(), 6);
	EXPECT_EQ(memcmp(&out.address.addr6.sin6_addr, &in6->sin6_addr,
	                 sizeof(in6->sin6_addr)),
	          0);
}

TEST(SockaddrToSystemAddress, RejectsUndecodableFamilyWithoutKeepingStaleAddress)
{
	// recv structs are recycled, so `out` arrives holding the previous sender.
	// An address family this build cannot decode must not leave that in place --
	// the datagram would be attributed to the wrong peer.
	SystemAddress out;
	ASSERT_TRUE(SockaddrToSystemAddress(MakeV4("198.51.100.9", 5555), &out));
	ASSERT_EQ(out.GetPort(), 5555);

	sockaddr_storage unknown = MakeFamily(AF_UNSPEC);
	EXPECT_FALSE(SockaddrToSystemAddress(unknown, &out));
	EXPECT_EQ(out, UNASSIGNED_SYSTEM_ADDRESS);
}

// ---------------------------------------------------------------------------
// DispatchRecvBatch -- fanning a received batch out to the handler.
// ---------------------------------------------------------------------------

TEST(DispatchRecvBatch, DispatchesEachReceivedDatagramAndFreesTheTail)
{
	const unsigned allocated = 4;
	std::vector<RNS2RecvStruct> storage(allocated);
	RNS2RecvStruct *slots[allocated];
	for (unsigned i = 0; i < allocated; ++i)
	{
		slots[i] = &storage[i];
	}

	int lens[allocated] = {11, 22, 0, 0};
	sockaddr_storage addrs[allocated] = {
	    MakeV4("10.0.0.1", 1111), MakeV4("10.0.0.2", 2222), {}, {}};

	RecordingHandler handler;
	DispatchRecvBatch(&handler, slots, allocated, lens, addrs,
	                  /*received=*/2, kSentinelSocket, /*now=*/12345);

	ASSERT_EQ(handler.received.size(), 2u);
	EXPECT_EQ(handler.received[0].bytesRead, 11);
	EXPECT_EQ(handler.received[0].port, 1111);
	EXPECT_EQ(handler.received[0].socket, kSentinelSocket);
	EXPECT_EQ(handler.received[0].timeRead, 12345u);
	EXPECT_EQ(handler.received[1].bytesRead, 22);
	EXPECT_EQ(handler.received[1].port, 2222);

	// The two unused tail slots must be handed back, not leaked.
	EXPECT_EQ(handler.deallocated.size(), 2u);
}

TEST(DispatchRecvBatch, FreesZeroLengthDatagramsInsteadOfDispatching)
{
	// A zero-length read mirrors the scalar path's bytesRead<=0 branch: free it,
	// don't surface it as a packet.
	const unsigned allocated = 3;
	std::vector<RNS2RecvStruct> storage(allocated);
	RNS2RecvStruct *slots[allocated];
	for (unsigned i = 0; i < allocated; ++i)
	{
		slots[i] = &storage[i];
	}

	int lens[allocated] = {0, 22, 0};
	sockaddr_storage addrs[allocated] = {
	    MakeV4("10.0.0.1", 1111), MakeV4("10.0.0.2", 2222), {}};

	RecordingHandler handler;
	DispatchRecvBatch(&handler, slots, allocated, lens, addrs,
	                  /*received=*/2, kSentinelSocket, /*now=*/1);

	ASSERT_EQ(handler.received.size(), 1u);
	EXPECT_EQ(handler.received[0].bytesRead, 22);
	EXPECT_EQ(handler.received[0].port, 2222);
	// Freed: the zero-length slot 0 and the unused tail slot 2.
	EXPECT_EQ(handler.deallocated.size(), 2u);
}

TEST(DispatchRecvBatch, FreesEverythingWhenNothingReceived)
{
	const unsigned allocated = 3;
	std::vector<RNS2RecvStruct> storage(allocated);
	RNS2RecvStruct *slots[allocated];
	for (unsigned i = 0; i < allocated; ++i)
	{
		slots[i] = &storage[i];
	}

	int lens[allocated] = {0, 0, 0};
	sockaddr_storage addrs[allocated] = {{}, {}, {}};

	RecordingHandler handler;
	DispatchRecvBatch(&handler, slots, allocated, lens, addrs,
	                  /*received=*/0, kSentinelSocket, /*now=*/1);

	EXPECT_TRUE(handler.received.empty());
	EXPECT_EQ(handler.deallocated.size(), 3u);
}

TEST(DispatchRecvBatch, FreesDatagramsWhoseSourceAddressCannotBeDecoded)
{
	const unsigned allocated = 2;
	std::vector<RNS2RecvStruct> storage(allocated);
	RNS2RecvStruct *slots[allocated];
	for (unsigned i = 0; i < allocated; ++i)
	{
		slots[i] = &storage[i];
	}

	int lens[allocated] = {11, 22};
	sockaddr_storage addrs[allocated] = {MakeFamily(AF_UNSPEC),
	                                     MakeV4("10.0.0.2", 2222)};

	RecordingHandler handler;
	DispatchRecvBatch(&handler, slots, allocated, lens, addrs,
	                  /*received=*/2, kSentinelSocket, /*now=*/1);

	// Slot 0 has bytes but no usable source address: free it rather than
	// surfacing a packet attributed to the recycled struct's previous sender.
	ASSERT_EQ(handler.received.size(), 1u);
	EXPECT_EQ(handler.received[0].bytesRead, 22);
	EXPECT_EQ(handler.received[0].port, 2222);
	ASSERT_EQ(handler.deallocated.size(), 1u);
	EXPECT_EQ(handler.deallocated[0], slots[0]);
}

TEST(DispatchRecvBatch, ClampsAReceivedCountLargerThanTheAllocation)
{
	// Defensive clamp: a received count above the number of slots would otherwise
	// walk off the end of the arrays. Nothing beyond the allocation is touched.
	const unsigned allocated = 2;
	std::vector<RNS2RecvStruct> storage(allocated);
	RNS2RecvStruct *slots[allocated];
	for (unsigned i = 0; i < allocated; ++i)
	{
		slots[i] = &storage[i];
	}

	int lens[allocated] = {11, 22};
	sockaddr_storage addrs[allocated] = {MakeV4("10.0.0.1", 1111),
	                                     MakeV4("10.0.0.2", 2222)};

	RecordingHandler handler;
	DispatchRecvBatch(&handler, slots, allocated, lens, addrs,
	                  /*received=*/9, kSentinelSocket, /*now=*/1);

	ASSERT_EQ(handler.received.size(), 2u);
	EXPECT_EQ(handler.received[0].port, 1111);
	EXPECT_EQ(handler.received[1].port, 2222);
	EXPECT_TRUE(handler.deallocated.empty());
}

// ---------------------------------------------------------------------------
// CompactRecvSlots -- the recv-slot carry-over. The batched recv loop reuses its
// RNS2RecvStruct slots across passes; only the ones that received a datagram are
// handed to the event handler, and the rest must survive, in order, at the front
// of the array. Getting this wrong either leaks slots (never re-dispatched) or
// double-frees them (handed over twice), and on Linux it is the one piece of the
// loop that a clean loopback run never stresses -- every pass there consumes
// everything it allocated.
// ---------------------------------------------------------------------------

namespace mmsg_batch_tests_detail
{
// Distinct dummy pointers; CompactRecvSlots only moves them, never derefs.
RNS2RecvStruct *SlotId(unsigned i)
{
	return reinterpret_cast<RNS2RecvStruct *>(0x1000 + (uintptr_t) i);
}

std::vector<RNS2RecvStruct *> MakeSlots(unsigned n)
{
	std::vector<RNS2RecvStruct *> v(n);
	for (unsigned i = 0; i < n; ++i)
	{
		v[i] = SlotId(i);
	}
	return v;
}
} // namespace mmsg_batch_tests_detail

using namespace mmsg_batch_tests_detail;

TEST(CompactRecvSlots, ShiftsSurvivorsToTheFrontPreservingOrder)
{
	// Three of eight slots were dispatched: the remaining five must move down to
	// [0,5) in their original order, ready to be topped back up behind them.
	std::vector<RNS2RecvStruct *> slots = MakeSlots(8);
	const unsigned remaining = CompactRecvSlots(slots.data(), 8, 3);

	ASSERT_EQ(remaining, 5u);
	for (unsigned i = 0; i < remaining; ++i)
	{
		EXPECT_EQ(slots[i], SlotId(i + 3)) << "survivor " << i << " is not the expected slot";
	}
}

TEST(CompactRecvSlots, ConsumingNothingLeavesTheArrayUntouched)
{
	// A pass that dispatched nothing (recvmmsg failed) must keep every slot
	// exactly where it was -- re-allocating them would churn the handler's pool
	// on every transient error.
	std::vector<RNS2RecvStruct *> slots = MakeSlots(6);
	const std::vector<RNS2RecvStruct *> before = slots;

	EXPECT_EQ(CompactRecvSlots(slots.data(), 6, 0), 6u);
	EXPECT_EQ(slots, before);
}

TEST(CompactRecvSlots, ConsumingEverythingEmptiesTheArray)
{
	std::vector<RNS2RecvStruct *> slots = MakeSlots(4);
	EXPECT_EQ(CompactRecvSlots(slots.data(), 4, 4), 0u);
}

TEST(CompactRecvSlots, ConsumedCountAboveTheAllocationIsClamped)
{
	// Defensive: recvmmsg cannot return more messages than the vlen it was given,
	// but trusting that would read past the end of the array.
	std::vector<RNS2RecvStruct *> slots = MakeSlots(4);
	EXPECT_EQ(CompactRecvSlots(slots.data(), 4, 9), 0u);
}

TEST(CompactRecvSlots, EmptyArrayIsANoOp)
{
	EXPECT_EQ(CompactRecvSlots(nullptr, 0, 0), 0u);
}

TEST(CompactRecvSlots, RepeatedPartialPassesNeverLoseOrDuplicateASlot)
{
	// The steady state: each pass consumes a few slots and the caller tops the
	// array back up. Across many passes every slot must be accounted for exactly
	// once -- no slot silently dropped (leak) or left behind twice (double free).
	const unsigned capacity = MMSG_BATCH_MAX;
	std::vector<RNS2RecvStruct *> slots = MakeSlots(capacity);
	unsigned allocated = capacity;
	unsigned nextId = capacity; // ids handed out when refilling

	// Deterministic pseudo-random consume counts (fixed-seed LCG).
	uint32_t seed = 12345;
	std::vector<RNS2RecvStruct *> dispatched;

	for (int pass = 0; pass < 500; ++pass)
	{
		seed = seed * 1'103'515'245u + 12345u;
		const unsigned consumed = allocated == 0 ? 0 : (seed >> 16) % (allocated + 1);

		// Record what the loop would have handed to the event handler.
		for (unsigned i = 0; i < consumed; ++i)
		{
			dispatched.push_back(slots[i]);
		}

		allocated = CompactRecvSlots(slots.data(), allocated, consumed);

		// Survivors must still be a contiguous, duplicate-free prefix.
		std::vector<RNS2RecvStruct *> prefix(slots.begin(), slots.begin() + allocated);
		std::vector<RNS2RecvStruct *> sorted = prefix;
		std::sort(sorted.begin(), sorted.end());
		ASSERT_EQ(std::adjacent_find(sorted.begin(), sorted.end()), sorted.end())
		    << "duplicate slot in the carry-over on pass " << pass;

		// Refill exactly like the loop does, behind the survivors.
		for (; allocated < capacity; ++allocated)
		{
			slots[allocated] = SlotId(nextId++);
		}
	}

	// Every slot ever created was either dispatched once or is still held.
	std::vector<RNS2RecvStruct *> accounted = dispatched;
	accounted.insert(accounted.end(), slots.begin(), slots.begin() + capacity);
	std::sort(accounted.begin(), accounted.end());
	EXPECT_EQ(std::adjacent_find(accounted.begin(), accounted.end()), accounted.end())
	    << "a slot was dispatched twice or carried over twice";
	EXPECT_EQ(accounted.size(), (size_t) nextId)
	    << "slots went missing: created " << nextId << ", accounted for " << accounted.size();
}

// ---------------------------------------------------------------------------
// RakNetSocket2::SendBatch -- the portable default must match the sendmmsg
// override's contract: a datagram COUNT, and an error only if nothing went out.
// ---------------------------------------------------------------------------

TEST(SocketSendBatch, ReturnsDatagramCountNotByteTotal)
{
	RecordingSocket socket;
	RNS2_SendParameters sends[3];
	char payload[64] = {};
	for (unsigned i = 0; i < 3; ++i)
	{
		sends[i].data = payload;
		sends[i].length = 40; // 3 * 40 bytes, but only 3 datagrams
		sends[i].systemAddress = MakeDest(1000);
	}

	EXPECT_EQ(socket.SendBatch(sends, 3), 3);
	EXPECT_EQ(socket.sent.size(), 3u);
}

TEST(SocketSendBatch, PropagatesErrorOnlyWhenNothingWasSent)
{
	RNS2_SendParameters sends[4];
	char payload[8] = {};
	for (unsigned i = 0; i < 4; ++i)
	{
		sends[i].data = payload;
		sends[i].length = 8;
		sends[i].systemAddress = MakeDest(1000);
	}

	RecordingSocket allFail;
	allFail.failFrom = 0;
	EXPECT_EQ(allFail.SendBatch(sends, 4), -1);

	// Two out, then a failure: report the progress made, like sendmmsg does.
	RecordingSocket partial;
	partial.failFrom = 2;
	EXPECT_EQ(partial.SendBatch(sends, 4), 2);
	EXPECT_EQ(partial.sent.size(), 2u);
}

TEST(SocketSendBatch, DropsOnlyTheDatagramThatFailed)
{
	// One bad destination in the middle must not take the rest of the batch with
	// it -- the plain Send() loop this replaced kept going after a failed sendto.
	RecordingSocket socket;
	socket.failOnly = 1;
	RNS2_SendParameters sends[4];
	char payload[4] = {};
	for (unsigned i = 0; i < 4; ++i)
	{
		sends[i].data = payload;
		sends[i].length = 4;
		sends[i].systemAddress = MakeDest((unsigned short) (1000 + i));
	}

	EXPECT_EQ(socket.SendBatch(sends, 4), 3);
	ASSERT_EQ(socket.sent.size(), 3u);
	EXPECT_EQ(socket.sent[0].port, 1000);
	EXPECT_EQ(socket.sent[1].port, 1002) << "the datagram after the bad one must still go out";
	EXPECT_EQ(socket.sent[2].port, 1003);
}

TEST(DriveBatchedSend, ReportsWhichDatagramsWereAccepted)
{
	// Two accepted, one dropped, one accepted, then no progress: the total is 3, and it is known which.
	RNS2_SendParameters sends[6];
	const RNS2SendBatchResults results(sends, 6);
	RNS2SendBatchResults::Report(sends, 6, true); // from an attempt before this one: the last stands
	const int sent = DriveBatchedSend(sends, 6, [&](unsigned offset, unsigned) -> int
	                                  {
		if (offset == 0){
			return 2;
}
		if (offset == 2){
			return -1;
}
		return offset == 3 ? 1 : 0; });
	EXPECT_EQ(sent, 3);
	EXPECT_EQ(results.Accepted(sent), 0b001011u);
}

namespace mmsg_batch_tests_detail
{
// RNS2_SendParameters as 1.1 declares it.
struct ReleasedSendParameters
{
	ReleasedSendParameters() { ttl = 0; }

	char *data;
	int length;
	SystemAddress systemAddress;
	int ttl;
};

// A SendBatch override as one built with 1.1's headers: it returns the count, and knows of no other result.
// Calls onSend in place of the socket; \a delegate hands the batch to the library's implementation instead.
struct ReleasedOverrideSocket : RecordingSocket
{
	RNS2SendResult returns = 0;
	bool delegate = false;

	RNS2SendResult SendBatch(RNS2_SendParameters *sends, unsigned count) override
	{
		return delegate ? RakNetSocket2::SendBatch(sends, count) : returns;
	}
};

// Data, ACK, NAK and data for one connection, flushed through \a socket.
DatagramStatistics CountsOfABatchOfFour(RakNetSocket2 &socket)
{
	DatagramCounters counters;
	{
		RNS2SendBatch batch;
		for (const DatagramKind kind : {DatagramKind::Data, DatagramKind::Ack, DatagramKind::Nak, DatagramKind::Data})
		{
			batch.Add(&socket, MakeDest(1), "x", 1, &counters, kind);
		}
	}
	DatagramStatistics statistics;
	counters.Read(statistics);
	return statistics;
}
} // namespace mmsg_batch_tests_detail

using namespace mmsg_batch_tests_detail;

// Applications pass arrays of it, and override what takes them, built with any 1.x header.
TEST(SocketSendBatch, SendParametersKeepTheirReleasedLayout)
{
	EXPECT_EQ(sizeof(RNS2_SendParameters), sizeof(ReleasedSendParameters));
	EXPECT_EQ(alignof(RNS2_SendParameters), alignof(ReleasedSendParameters));
	RNS2_SendParameters now;
	ReleasedSendParameters released;
	auto offsets = [](const auto &p)
	{
		const char *start = reinterpret_cast<const char *>(&p);
		return std::vector<std::ptrdiff_t>{reinterpret_cast<const char *>(&p.data) - start, reinterpret_cast<const char *>(&p.length) - start,
		                                   reinterpret_cast<const char *>(&p.systemAddress) - start, reinterpret_cast<const char *>(&p.ttl) - start};
	};
	EXPECT_EQ(offsets(now), offsets(released));
}

// An override that only returns the count: that many datagrams are counted, the first ones, which is exact when all
// or none were accepted. Data, ACK, NAK and data each time, through a fresh batch.
TEST(RNS2SendBatch, AnOverrideThatReturnsAllOfItsCountHasThemAllCounted)
{
	ReleasedOverrideSocket socket;
	socket.returns = 4;
	const DatagramStatistics counted = CountsOfABatchOfFour(socket);
	EXPECT_EQ(counted.sent, 4u);
	EXPECT_EQ(counted.ackOnly, 1u);
	EXPECT_EQ(counted.nakOnly, 1u);
}

TEST(RNS2SendBatch, AnOverrideThatReturnsPartOfItsCountHasTheFirstOnesCounted)
{
	ReleasedOverrideSocket socket;
	socket.returns = 2;
	const DatagramStatistics counted = CountsOfABatchOfFour(socket);
	EXPECT_EQ(counted.sent, 2u);
	EXPECT_EQ(counted.ackOnly, 1u);
	EXPECT_EQ(counted.nakOnly, 0u);
}

TEST(RNS2SendBatch, AnOverrideThatReturnsNoneHasNoneCounted)
{
	ReleasedOverrideSocket socket;
	socket.returns = 0;
	EXPECT_EQ(CountsOfABatchOfFour(socket).sent, 0u);
}

TEST(RNS2SendBatch, AnOverrideThatReturnsAnErrorHasNoneCounted)
{
	ReleasedOverrideSocket socket;
	socket.returns = -1;
	EXPECT_EQ(CountsOfABatchOfFour(socket).sent, 0u);
}

// One that hands the batch on to the library's SendBatch has it counted exactly.
TEST(RNS2SendBatch, AnOverrideThatDelegatesIsCountedExactly)
{
	ReleasedOverrideSocket socket;
	socket.delegate = true;
	socket.failOnly = 1; // the ACK
	const DatagramStatistics counted = CountsOfABatchOfFour(socket);
	EXPECT_EQ(counted.sent, 3u);
	EXPECT_EQ(counted.ackOnly, 0u);
	EXPECT_EQ(counted.nakOnly, 1u);
}

// Reports are for the entries of the batch waited for alone: neither another array's (an override sending a copy),
// nor past its end, nor an inner batch's reach it.
TEST(RNS2SendBatchResults, OnlyTheWaitingBatchsOwnEntriesAreTaken)
{
	RNS2_SendParameters sends[MMSG_BATCH_MAX], others[2];
	RNS2SendBatchResults::Report(sends, 1, true); // nobody waits
	const RNS2SendBatchResults results(sends, 3);
	RNS2SendBatchResults::Report(sends, 3, false);
	RNS2SendBatchResults::Report(others, 2, true);
	RNS2SendBatchResults::Report(sends + 3, 1, true);
	{
		const RNS2SendBatchResults inner(others, 2);
		RNS2SendBatchResults::Report(others, 2, true);
		EXPECT_EQ(inner.Accepted(2), 0b11u);
	}
	RNS2SendBatchResults::Report(sends + 2, MMSG_BATCH_MAX - 2, true);
	EXPECT_EQ(results.Accepted(1), 0b100u);
	// Reports that disagree with the count returned are not believed.
	EXPECT_EQ(results.Accepted(2), 0b011u);
}

TEST(RNS2SendBatchResults, AFullBatchUsesEveryBit)
{
	RNS2_SendParameters sends[MMSG_BATCH_MAX];
	const RNS2SendBatchResults full(sends, MMSG_BATCH_MAX);
	RNS2SendBatchResults::Report(sends, MMSG_BATCH_MAX, true);
	EXPECT_EQ(full.Accepted(MMSG_BATCH_MAX), ~uint64_t{0});
}

TEST(RNS2SendBatch, CountsEachAcceptedDatagramByItsKindInItsOwnCounters)
{
	RecordingSocket socket;
	socket.failOnly = 1; // the first connection's ACK
	DatagramCounters first, second;
	{
		RNS2SendBatch batch;
		batch.Add(&socket, MakeDest(1), "a", 1, &first, DatagramKind::Data);
		batch.Add(&socket, MakeDest(1), "b", 1, &first, DatagramKind::Ack);
		batch.Add(&socket, MakeDest(1), "c", 1, &first, DatagramKind::Nak);
		batch.Add(&socket, MakeDest(2), "d", 1, &second, DatagramKind::Ack);
		batch.Add(&socket, MakeDest(3), "e", 1);
	}
	DatagramStatistics statistics;
	first.Read(statistics);
	EXPECT_EQ(statistics.sent, 2u);
	EXPECT_EQ(statistics.ackOnly, 0u);
	EXPECT_EQ(statistics.nakOnly, 1u);
	second.Read(statistics);
	EXPECT_EQ(statistics.sent, 1u);
	EXPECT_EQ(statistics.ackOnly, 1u);
	EXPECT_EQ(statistics.nakOnly, 0u);
}

TEST(SocketSendBatch, ForwardsPerDatagramTtl)
{
	// sendmmsg has no per-message TTL, so RNS2_Linux::SendBatch defers a batch
	// carrying one to this base loop. That only preserves the TTL if the loop
	// hands the whole parameter through to Send() untouched.
	RecordingSocket socket;
	RNS2_SendParameters sends[2];
	char payload[4] = {};
	for (unsigned i = 0; i < 2; ++i)
	{
		sends[i].data = payload;
		sends[i].length = 4;
		sends[i].systemAddress = MakeDest(1000);
		sends[i].ttl = (int) (i + 1);
	}

	EXPECT_EQ(socket.SendBatch(sends, 2), 2);
	ASSERT_EQ(socket.sent.size(), 2u);
	EXPECT_EQ(socket.sent[0].ttl, 1);
	EXPECT_EQ(socket.sent[1].ttl, 2);
}

// ---------------------------------------------------------------------------
// RNS2SendBatch -- accumulating datagrams and flushing them through SendBatch.
// ---------------------------------------------------------------------------

TEST(RNS2SendBatch, FlushesWithoutATtlSoTheSendmmsgPathIsNeverDeferred)
{
	// The reliability layer never asks for a TTL; keeping it zero is what lets
	// RNS2_Linux::SendBatch take the real sendmmsg path on every flush.
	RecordingSocket socket;
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		batch.Add("x", 1);
	}
	ASSERT_EQ(socket.sent.size(), 1u);
	EXPECT_EQ(socket.sent[0].ttl, 0);
}

TEST(RNS2SendBatch, CopiesPayloadsSoCallerCanReuseItsBuffer)
{
	// The reliability layer reuses one serialization buffer per datagram, so the
	// batch must copy rather than alias.
	RecordingSocket socket;
	char scratch[8];
	{
		RNS2SendBatch batch(&socket, MakeDest(4242));
		memcpy(scratch, "first", 5);
		batch.Add(scratch, 5);
		memcpy(scratch, "secnd", 5);
		batch.Add(scratch, 5);
		EXPECT_TRUE(socket.sent.empty()) << "nothing should go out before Flush";
	}

	ASSERT_EQ(socket.sent.size(), 2u);
	EXPECT_EQ(socket.sent[0].payload, "first");
	EXPECT_EQ(socket.sent[1].payload, "secnd");
	EXPECT_EQ(socket.sent[0].port, 4242);
	EXPECT_EQ(socket.sent[1].port, 4242);
}

TEST(RNS2SendBatch, DestructorFlushesAsBackstop)
{
	RecordingSocket socket;
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		batch.Add("x", 1);
	}
	ASSERT_EQ(socket.sent.size(), 1u);
	EXPECT_EQ(socket.sent[0].payload, "x");
}

TEST(RNS2SendBatch, ExplicitFlushIsNotRepeatedByTheDestructor)
{
	RecordingSocket socket;
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		batch.Add("x", 1);
		batch.Flush();
		EXPECT_EQ(socket.sent.size(), 1u);
	}
	EXPECT_EQ(socket.sent.size(), 1u) << "destructor must not re-send a flushed batch";
}

TEST(RNS2SendBatch, FlushesAtTheBatchBoundaryInsteadOfOverrunning)
{
	RecordingSocket socket;
	{
		RNS2SendBatch batch(&socket, MakeDest(7000));
		for (unsigned i = 0; i < MMSG_BATCH_MAX + 3; ++i)
		{
			const char byte = (char) ('a' + (i % 26));
			batch.Add(&byte, 1);
		}
		// The first MMSG_BATCH_MAX are flushed when slot MMSG_BATCH_MAX is added.
		EXPECT_EQ(socket.sent.size(), (size_t) MMSG_BATCH_MAX);
	}

	ASSERT_EQ(socket.sent.size(), (size_t) MMSG_BATCH_MAX + 3);
	for (unsigned i = 0; i < MMSG_BATCH_MAX + 3; ++i)
	{
		EXPECT_EQ(socket.sent[i].payload, std::string(1, (char) ('a' + (i % 26))))
		    << "datagram " << i << " out of order or corrupted across the boundary";
	}
}

TEST(RNS2SendBatch, KeepsEachDatagramsOwnDestination)
{
	// RakPeer's update cycle puts the datagrams of every connection in one batch.
	RecordingSocket socket;
	{
		RNS2SendBatch batch;
		batch.Add(&socket, MakeDest(1001), "a", 1);
		batch.Add(&socket, MakeDest(1002), "b", 1);
		batch.Add(&socket, MakeDest(1001), "c", 1);
		EXPECT_TRUE(socket.sent.empty());
	}
	ASSERT_EQ(socket.sent.size(), 3u);
	EXPECT_EQ(socket.sent[0].payload, "a");
	EXPECT_EQ(socket.sent[0].port, 1001);
	EXPECT_EQ(socket.sent[1].payload, "b");
	EXPECT_EQ(socket.sent[1].port, 1002);
	EXPECT_EQ(socket.sent[2].payload, "c");
	EXPECT_EQ(socket.sent[2].port, 1001);
}

TEST(RNS2SendBatch, AnotherSocketFlushesWhatIsQueuedFirst)
{
	RecordingSocket first, second;
	{
		RNS2SendBatch batch;
		batch.Add(&first, MakeDest(1), "1", 1);
		batch.Add(&first, MakeDest(2), "2", 1);
		EXPECT_TRUE(first.sent.empty());
		batch.Add(&second, MakeDest(3), "3", 1);
		ASSERT_EQ(first.sent.size(), 2u) << "switching sockets must flush the first socket's datagrams";
		EXPECT_TRUE(second.sent.empty());
		batch.Add(&first, MakeDest(4), "4", 1);
		ASSERT_EQ(second.sent.size(), 1u);
	}
	ASSERT_EQ(first.sent.size(), 3u);
	EXPECT_EQ(first.sent[0].payload, "1");
	EXPECT_EQ(first.sent[1].payload, "2");
	EXPECT_EQ(first.sent[2].payload, "4");
	EXPECT_EQ(first.sent[2].port, 4);
	EXPECT_EQ(second.sent[0].payload, "3");
	EXPECT_EQ(second.sent[0].port, 3);
}

TEST(RNS2SendBatch, MixedDestinationsSurviveTheBatchBoundary)
{
	RecordingSocket socket;
	{
		RNS2SendBatch batch;
		for (unsigned i = 0; i < MMSG_BATCH_MAX + 5; ++i)
		{
			const char byte = (char) ('a' + (i % 26));
			batch.Add(&socket, MakeDest((unsigned short) (2000 + i)), &byte, 1);
		}
	}
	ASSERT_EQ(socket.sent.size(), (size_t) MMSG_BATCH_MAX + 5);
	for (unsigned i = 0; i < MMSG_BATCH_MAX + 5; ++i)
	{
		EXPECT_EQ(socket.sent[i].port, 2000 + i);
		EXPECT_EQ(socket.sent[i].payload, std::string(1, (char) ('a' + (i % 26))));
	}
}

TEST(RNS2SendBatch, DropsOversizedDatagramsInsteadOfTruncating)
{
	// Silently clamping would ship corrupted bytes with no error signal; the
	// reliability layer resends what never went out.
#if defined(_DEBUG)
	GTEST_SKIP() << "the oversized case trips RakAssert by design in debug builds";
#else
	RecordingSocket socket;
	std::vector<char> oversized(MAXIMUM_MTU_SIZE + 1, 'z');
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		batch.Add(oversized.data(), MAXIMUM_MTU_SIZE + 1);
		batch.Add("ok", 2);
	}
	ASSERT_EQ(socket.sent.size(), 1u);
	EXPECT_EQ(socket.sent[0].payload, "ok");
#endif
}

TEST(RNS2SendBatch, FailedFlushDropsTheBatchInsteadOfRetryingIt)
{
	// Flush clears the batch unconditionally. Carrying refused datagrams into
	// the next flush would resend them behind whatever was queued meanwhile,
	// reordering the stream; the reliability layer already handles the resend.
	RecordingSocket socket;
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		socket.failFrom = 0;
		batch.Add("dropped", 7);
		batch.Flush();
		EXPECT_TRUE(socket.sent.empty());

		socket.failFrom = -1;
		batch.Add("fresh", 5);
	}
	ASSERT_EQ(socket.sent.size(), 1u) << "the refused datagram must not be resent";
	EXPECT_EQ(socket.sent[0].payload, "fresh");
}

TEST(RNS2SendBatch, PartiallyFailedFlushStillDeliversTheRest)
{
	RecordingSocket socket;
	socket.failOnly = 1;
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		batch.Add("aa", 2);
		batch.Add("bb", 2);
		batch.Add("cc", 2);
	}
	ASSERT_EQ(socket.sent.size(), 2u);
	EXPECT_EQ(socket.sent[0].payload, "aa");
	EXPECT_EQ(socket.sent[1].payload, "cc");
}

TEST(RNS2SendBatch, EmptyBatchSendsNothing)
{
	RecordingSocket socket;
	{
		RNS2SendBatch batch(&socket, MakeDest(1234));
		(void) batch;
	}
	EXPECT_EQ(socket.sendCalls, 0u);
}
