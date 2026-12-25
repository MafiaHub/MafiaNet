/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

#include "mafianet/mtu_black_hole.h"

#include "mafianet/mtu_size.h"

#include <limits.h>

namespace MafiaNet
{

const int MTU_LADDER[MTU_LADDER_SIZE] = {MAXIMUM_MTU_SIZE, 1280, 1024, 576};

int NextLowerMtu(int currentMtuBytes)
{
	for (int i = 0; i < MTU_LADDER_SIZE; i++)
	{
		if (MTU_LADDER[i] < currentMtuBytes)
		{
			return MTU_LADDER[i];
		}
	}
	return 0;
}

bool ShouldStepDownMtu(uint32_t timesSent, int requiredDatagramBytes, int currentMtuBytes)
{
	if (timesSent < MTU_BLACKHOLE_RESEND_THRESHOLD)
	{
		return false;
	}
	const int nextLower = NextLowerMtu(currentMtuBytes);
	if (nextLower == 0)
	{
		return false;
	}
	// Only a packet that would actually shrink is evidence of a black hole:
	// one that already fits the next rung would go out unchanged after a
	// step-down, so its failures indicate loss, not size.
	return requiredDatagramBytes > nextLower;
}

MtuBlackHoleEvidence::MtuBlackHoleEvidence()
{
	Reset();
}

void MtuBlackHoleEvidence::OnResend(int requiredDatagramBytes, int currentMtuBytes, uint64_t previousTransmissionTime, uint64_t now)
{
	const int nextLower = NextLowerMtu(currentMtuBytes);
	if (nextLower == 0 || requiredDatagramBytes <= nextLower)
	{
		return;
	}
	if (requiredDatagramBytes < smallestFailedBytes)
	{
		smallestFailedBytes = requiredDatagramBytes;
	}
	// Sent before the last counted failure was detected: it failed in the
	// same round, not in a later one.
	if (failures > 0 && previousTransmissionTime < lastCountedAt)
	{
		return;
	}
	failures++;
	lastCountedAt = now;
}

void MtuBlackHoleEvidence::OnDatagramAcked(int datagramBytes)
{
	if (failures > 0 && datagramBytes >= smallestFailedBytes)
	{
		Reset();
	}
}

void MtuBlackHoleEvidence::Reset()
{
	failures = 0;
	smallestFailedBytes = INT_MAX;
	lastCountedAt = 0;
}

bool MtuBlackHoleEvidence::IsBlackHoleLikely() const
{
	return failures >= MTU_BLACKHOLE_LARGE_FAILURE_THRESHOLD;
}

} // namespace MafiaNet
