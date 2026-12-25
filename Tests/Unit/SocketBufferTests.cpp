/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  The UDP socket buffer sizing policy (socket_buffer.h) against a model of each kernel: Linux doubles and silently
 *  clamps to wmem_max / rmem_max, the BSDs refuse a request above their limit, Windows takes any size as given.
 */

#include <gtest/gtest.h>

#include "mafianet/socket_buffer.h"

#include <vector>

namespace socket_buffer_tests_detail
{

struct FakeKernel
{
	int reported;     // what getsockopt returns
	int max;          // the largest request granted
	int scale;        // 2 on Linux
	bool refuseAbove; // BSD: refuse a request above max instead of clamping it
	bool readable = true;
	std::vector<int> requests;

	int Raise(int limitBytes, int target = MafiaNet::SOCKET_BUFFER_TARGET_BYTES)
	{
		auto get = [this](int &out)
		{
			out = reported;
			return readable;
		};
		auto set = [this](int requested)
		{
			requests.push_back(requested);
			if (requested > max && refuseAbove)
			{
				return false;
			}
			reported = (requested > max ? max : requested) * scale;
			return true;
		};
		return MafiaNet::RaiseSocketBuffer(get, set, target, MafiaNet::SOCKET_BUFFER_MINIMUM_BYTES, limitBytes, scale);
	}
};

static FakeKernel Kernel(int defaultBytes, int maxBytes, int scale, bool refuseAbove)
{
	FakeKernel k;
	k.reported = defaultBytes;
	k.max = maxBytes;
	k.scale = scale;
	k.refuseAbove = refuseAbove;
	return k;
}

static FakeKernel Linux(int defaultBytes, int maxBytes)
{
	return Kernel(defaultBytes, maxBytes, 2, false);
}

} // namespace socket_buffer_tests_detail

using namespace socket_buffer_tests_detail;

static const int MiB = 1024 * 1024;

TEST(SocketBuffer, StockLinuxIsRaisedToTheDoubledMaximum)
{
	FakeKernel k = Linux(212992, 212992);
	EXPECT_EQ(k.Raise(212992), 425984);
}

TEST(SocketBuffer, TunedLinuxGetsTheTarget)
{
	FakeKernel k = Linux(212992, 64 * MiB);
	EXPECT_EQ(k.Raise(64 * MiB), 8 * MiB); // 4 MiB doubled
}

// The bug PR #217 fixes: a server tuned to a 32 MiB default, which the library used to force down to 16 KiB.
TEST(SocketBuffer, LargerLinuxDefaultIsLeftAlone)
{
	FakeKernel k = Linux(32 * MiB, 32 * MiB);
	EXPECT_EQ(k.Raise(32 * MiB), 32 * MiB);
	EXPECT_TRUE(k.requests.empty());
}

// wmem_default above wmem_max: a 4 MiB request "succeeds" and is clamped to wmem_max, below the default.
TEST(SocketBuffer, DefaultAboveTheLinuxMaximumIsNotClampedDown)
{
	FakeKernel k = Linux(1 * MiB, 212992);
	EXPECT_EQ(k.Raise(212992), 1 * MiB);
	EXPECT_TRUE(k.requests.empty());
}

// A limit below the target caps the request, so the BSD-style halving is not needed to reach it.
TEST(SocketBuffer, LinuxRequestIsCappedAtTheKnownLimit)
{
	FakeKernel k = Linux(212992, 1 * MiB);
	EXPECT_EQ(k.Raise(1 * MiB), 2 * MiB);
	EXPECT_EQ(k.requests, (std::vector<int>{1 * MiB}));
}

TEST(SocketBuffer, BsdRefusalIsHalvedUntilAccepted)
{
	FakeKernel k = Kernel(9216, 3 * MiB, 1, true); // macOS-like: small default, refuses above its limit
	EXPECT_EQ(k.Raise(0), 2 * MiB);
	EXPECT_EQ(k.requests, (std::vector<int>{4 * MiB, 2 * MiB}));
}

TEST(SocketBuffer, NothingAcceptedKeepsTheOsDefault)
{
	FakeKernel k = Kernel(9216, 32 * 1024, 1, true); // refuses everything down to the 64 KiB minimum
	EXPECT_EQ(k.Raise(0), 9216);
	EXPECT_EQ(k.requests.back(), 64 * 1024);
}

TEST(SocketBuffer, HalvingStopsBeforeRequestsNoLargerThanTheDefault)
{
	FakeKernel k = Kernel(786896, 512 * 1024, 1, true); // refuses 4, 2 and 1 MiB; 512 KiB is below the 768 KiB default
	EXPECT_EQ(k.Raise(0), 786896);
	EXPECT_EQ(k.requests, (std::vector<int>{4 * MiB, 2 * MiB, 1 * MiB}));
}

TEST(SocketBuffer, WindowsTakesTheTargetAsGiven)
{
	FakeKernel k = Kernel(65536, 1 << 30, 1, false);
	EXPECT_EQ(k.Raise(0), 4 * MiB);
}

TEST(SocketBuffer, UnreadableSizeStillRequestsTheTarget)
{
	FakeKernel k = Kernel(0, 1 << 30, 1, false);
	k.readable = false;
	EXPECT_EQ(k.Raise(0), 0);
	EXPECT_EQ(k.requests, (std::vector<int>{4 * MiB}));
}
