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

/// \file
///

#if defined(_WIN32)
#include "mafianet/windows_includes.h"
// To call timeGetTime
// on Code::Blocks, this needs to be libwinmm.a instead
#pragma comment(lib, "Winmm.lib")

#endif

#include "mafianet/get_time.h"

#include "steady_time.h"
#include <atomic>
#include <chrono>

#if defined(_WIN32)
//DWORD mProcMask;
//DWORD mSysMask;
//HANDLE mThread;

#else
#include <sys/time.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
static bool initialized = false;
#endif

#if defined(GET_TIME_SPIKE_LIMIT) && GET_TIME_SPIKE_LIMIT > 0
#include "mafianet/simple_mutex.h"
MafiaNet::TimeUS lastNormalizedReturnedValue = 0;
MafiaNet::TimeUS lastNormalizedInputValue = 0;

/// This constraints timer forward jumps to 1 second, and does not let it jump backwards
/// See http://support.microsoft.com/kb/274323 where the timer can sometimes jump forward by hours or days
/// This also has the effect where debugging a sending system won't treat the time spent halted past 1 second as elapsed network time
MafiaNet::TimeUS NormalizeTime(MafiaNet::TimeUS timeIn)
{
	MafiaNet::TimeUS diff, lastNormalizedReturnedValueCopy;
	static MafiaNet::SimpleMutex mutex;

	mutex.Lock();
	if (timeIn >= lastNormalizedInputValue)
	{
		diff = timeIn - lastNormalizedInputValue;
		if (diff > GET_TIME_SPIKE_LIMIT)
		{
			lastNormalizedReturnedValue += GET_TIME_SPIKE_LIMIT;
		}
		else
		{
			lastNormalizedReturnedValue += diff;
		}
	}
	else
	{
		lastNormalizedReturnedValue += GET_TIME_SPIKE_LIMIT;
	}

	lastNormalizedInputValue = timeIn;
	lastNormalizedReturnedValueCopy = lastNormalizedReturnedValue;
	mutex.Unlock();

	return lastNormalizedReturnedValueCopy;
}
#endif // #if defined(GET_TIME_SPIKE_LIMIT) && GET_TIME_SPIKE_LIMIT>0
MafiaNet::Time MafiaNet::GetTime(void)
{
	return (MafiaNet::Time)(GetTimeUS() / 1000);
}

MafiaNet::TimeMS MafiaNet::GetTimeMS(void)
{
	return (MafiaNet::TimeMS)(GetTimeUS() / 1000);
}

#if defined(_WIN32)
MafiaNet::TimeUS GetTimeUS_Windows(void)
{
	if (initialized == false)
	{
		initialized = true;

		// Save the current process
		//		HANDLE mProc = GetCurrentProcess();

		// Get the current Affinity
#if defined(_M_X64)
//		GetProcessAffinityMask(mProc, (PDWORD_PTR)&mProcMask, (PDWORD_PTR)&mSysMask);
#else
//		GetProcessAffinityMask(mProc, &mProcMask, &mSysMask);
#endif
		//		mThread = GetCurrentThread();
	}

	// 9/26/2010 In China running LuDaShi, QueryPerformanceFrequency has to be called every time because CPU clock speeds can be different
	MafiaNet::TimeUS curTime;
	LARGE_INTEGER PerfVal;
	LARGE_INTEGER yo1;

	QueryPerformanceFrequency(&yo1);
	QueryPerformanceCounter(&PerfVal);

	__int64 quotient, remainder;
	quotient = ((PerfVal.QuadPart) / yo1.QuadPart);
	remainder = ((PerfVal.QuadPart) % yo1.QuadPart);
	curTime = (MafiaNet::TimeUS) quotient * (MafiaNet::TimeUS) 1'000'000 + (remainder * (MafiaNet::TimeUS) 1'000'000 / yo1.QuadPart);

#if defined(GET_TIME_SPIKE_LIMIT) && GET_TIME_SPIKE_LIMIT > 0
	return NormalizeTime(curTime);
#else
	return curTime;
#endif // #if defined(GET_TIME_SPIKE_LIMIT) && GET_TIME_SPIKE_LIMIT>0
}
#else
MafiaNet::TimeUS GetTimeUS_Linux(void)
{
	timeval tp;
	// Time is reported relative to the first call, otherwise MafiaNet::Time in
	// milliseconds underflows when dividing by 1000. A function-local static is
	// initialised exactly once even when the network and user threads race here.
	static const MafiaNet::TimeUS initialTime = []
	{
		timeval t;
		gettimeofday(&t, 0);
		return (t.tv_sec) * (MafiaNet::TimeUS) 1'000'000 + (t.tv_usec);
	}();

	// GCC
	MafiaNet::TimeUS curTime;
	gettimeofday(&tp, 0);

	curTime = (tp.tv_sec) * (MafiaNet::TimeUS) 1'000'000 + (tp.tv_usec);

#if defined(GET_TIME_SPIKE_LIMIT) && GET_TIME_SPIKE_LIMIT > 0
	return NormalizeTime(curTime - initialTime);
#else
	return curTime - initialTime;
#endif // #if defined(GET_TIME_SPIKE_LIMIT) && GET_TIME_SPIKE_LIMIT>0
}
#endif

namespace get_time_detail
{
std::atomic<MafiaNet::TimeSourceUS> g_timeSourceOverride{nullptr};
}

using namespace get_time_detail;

void MafiaNet::SetTimeSourceOverride(TimeSourceUS source)
{
	g_timeSourceOverride.store(source, std::memory_order_release);
}

MafiaNet::TimeUS MafiaNet::GetSteadyTimeUS()
{
	if (TimeSourceUS source = g_timeSourceOverride.load(std::memory_order_acquire))
	{
		return source();
	}
	using Clock = std::chrono::steady_clock;
	static const auto origin = Clock::now();
	return static_cast<TimeUS>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - origin).count());
}

MafiaNet::TimeUS MafiaNet::GetTimeUS(void)
{
	if (TimeSourceUS source = g_timeSourceOverride.load(std::memory_order_acquire))
	{
		return source();
	}

#if defined(_WIN32)
	return GetTimeUS_Windows();
#else
	return GetTimeUS_Linux();
#endif
}

bool MafiaNet::GreaterThan(MafiaNet::Time a, MafiaNet::Time b)
{
	// a > b?
	const MafiaNet::Time halfSpan = (MafiaNet::Time)(((MafiaNet::Time)(MafiaNet::Time) -1) / (MafiaNet::Time) 2);
	return b != a && b - a > halfSpan;
}

bool MafiaNet::LessThan(MafiaNet::Time a, MafiaNet::Time b)
{
	// a < b?
	const MafiaNet::Time halfSpan = ((MafiaNet::Time)(MafiaNet::Time) -1) / (MafiaNet::Time) 2;
	return b != a && b - a < halfSpan;
}
