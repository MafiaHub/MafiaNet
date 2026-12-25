// Copyright (c) 2026, MafiaHub. MIT license.
#include "mafianet/thread_pool_executor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace MafiaNet;

namespace thread_pool_executor_tests_detail
{
// Adapts a lambda to ParallelFor's function pointer and context.
template <class Fn>
void ParallelRun(ParallelExecutor &executor, unsigned int count, Fn &&fn)
{
	executor.ParallelFor(count, [](void *context, unsigned int index)
	                     { (*static_cast<Fn *>(context))(index); }, &fn);
}
} // namespace thread_pool_executor_tests_detail

using namespace thread_pool_executor_tests_detail;

TEST(ThreadPoolExecutor, CallsEveryIndexExactlyOnce)
{
	ThreadPoolExecutor pool(3);
	EXPECT_EQ(3u, pool.GetWorkerCount());
	for (unsigned int count : {0u, 1u, 2u, 7u, 1000u})
	{
		std::vector<std::atomic<int>> calls(count);
		ParallelRun(pool, count, [&](unsigned int index)
		            { ++calls[index]; });
		for (unsigned int i = 0; i < count; ++i)
		{
			ASSERT_EQ(1, calls[i].load()) << "count " << count << " index " << i;
		}
	}
}

TEST(ThreadPoolExecutor, WithoutWorkersRunsEverythingOnTheCaller)
{
	ThreadPoolExecutor pool(0);
	const std::thread::id caller = std::this_thread::get_id();
	std::vector<std::thread::id> ran(16);
	ParallelRun(pool, 16, [&](unsigned int index)
	            { ran[index] = std::this_thread::get_id(); });
	for (const std::thread::id &id : ran)
	{
		EXPECT_EQ(caller, id);
	}
}

// Every lane (three workers and the caller) holds an iteration at once: the loop is really spread.
TEST(ThreadPoolExecutor, RunsIterationsOnTheWorkersAndTheCallerAtOnce)
{
	ThreadPoolExecutor pool(3);
	std::mutex mutex;
	std::condition_variable arrived;
	unsigned int inside = 0;
	bool allInside = true;
	ParallelRun(pool, 4, [&](unsigned int)
	            {
		std::unique_lock<std::mutex> lock(mutex);
		++inside;
		arrived.notify_all();
		if (!arrived.wait_for(lock, std::chrono::seconds(30), [&] { return inside == 4; })){
			allInside = false;
} });
	EXPECT_TRUE(allInside);
}

TEST(ThreadPoolExecutor, NestedParallelForRunsInlineOnTheIterationsThread)
{
	ThreadPoolExecutor pool(2);
	std::atomic<int> mismatches{0};
	std::atomic<int> inner{0};
	ParallelRun(pool, 8, [&](unsigned int)
	            {
		const std::thread::id outer = std::this_thread::get_id();
		ParallelRun(pool, 8, [&](unsigned int)
		    {
			++inner;
			if (std::this_thread::get_id() != outer){
				++mismatches;
} }); });
	EXPECT_EQ(64, inner.load());
	EXPECT_EQ(0, mismatches.load());
}

// A -> B -> A on one thread: the inner A loop sees it is still inside A, though B ran in between, and
// runs inline instead of taking A's workers again (whose run mutex this thread already holds).
TEST(ThreadPoolExecutor, NestedThroughAnotherPoolStillRunsInline)
{
	ThreadPoolExecutor a(2);
	ThreadPoolExecutor b(0);
	std::atomic<int> mismatches{0};
	std::atomic<int> inner{0};
	ParallelRun(a, 8, [&](unsigned int)
	            {
		const std::thread::id outer = std::this_thread::get_id();
		ParallelRun(b, 2, [&](unsigned int)
		    {
			ParallelRun(a, 8, [&](unsigned int)
			    {
				++inner;
				if (std::this_thread::get_id() != outer){
					++mismatches;
} }); }); });
	EXPECT_EQ(128, inner.load());
	EXPECT_EQ(0, mismatches.load());
}

// A second caller does not wait for the workers another caller holds: its loop runs on its own thread.
TEST(ThreadPoolExecutor, ConcurrentCallerRunsInlineWhileThePoolIsBusy)
{
	ThreadPoolExecutor pool(2);
	std::mutex mutex;
	std::condition_variable changed;
	bool firstStarted = false;
	bool secondDone = false;
	std::thread first([&]
	                  { ParallelRun(pool, 3, [&](unsigned int)
		                            {
		std::unique_lock<std::mutex> lock(mutex);
		firstStarted = true;
		changed.notify_all();
		changed.wait_for(lock, std::chrono::seconds(30), [&] { return secondDone; }); }); });
	{
		std::unique_lock<std::mutex> lock(mutex);
		ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&]
		                             { return firstStarted; }));
	}
	const std::thread::id caller = std::this_thread::get_id();
	std::vector<std::thread::id> ran(8);
	ParallelRun(pool, 8, [&](unsigned int index)
	            { ran[index] = std::this_thread::get_id(); });
	{
		std::lock_guard<std::mutex> lock(mutex);
		secondDone = true;
	}
	changed.notify_all();
	first.join();
	for (const std::thread::id &id : ran)
	{
		EXPECT_EQ(caller, id);
	}
}

// An iteration that throws does not stop the others; the exception is rethrown once all have returned.
TEST(ThreadPoolExecutor, RethrowsAThrownExceptionAfterEveryIterationReturned)
{
	ThreadPoolExecutor pool(3);
	std::vector<std::atomic<int>> calls(100);
	EXPECT_THROW(ParallelRun(pool, 100, [&](unsigned int index)
	                         {
		++calls[index];
		if (index % 10 == 3){
			throw std::runtime_error("iteration");
} }),
	             std::runtime_error);
	for (unsigned int i = 0; i < 100; ++i)
	{
		EXPECT_EQ(1, calls[i].load()) << i;
	}
	// The pool is still usable afterwards.
	std::atomic<int> after{0};
	ParallelRun(pool, 10, [&](unsigned int)
	            { ++after; });
	EXPECT_EQ(10, after.load());
}

TEST(ThreadPoolExecutor, DefaultWorkerCountLeavesTheCallerALane)
{
	ThreadPoolExecutor pool;
	const unsigned int hardware = std::thread::hardware_concurrency();
	EXPECT_EQ(hardware > 1 ? hardware - 1 : 0u, pool.GetWorkerCount());
}
