// Copyright (c) 2026, MafiaHub. MIT license.
#include "mafianet/thread_pool_executor.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace MafiaNet
{
namespace thread_pool_executor_detail
{
// The pool whose loop this thread is running an iteration of.
static thread_local const void *runningPool = nullptr;

// Marks this thread as inside a pool's loop, and restores what it was however the loop ends.
class InLoop
{
public:
	explicit InLoop(const void *pool)
	    : previous(runningPool)
	{
		runningPool = pool;
	}
	~InLoop() { runningPool = previous; }
	InLoop(const InLoop &) = delete;
	InLoop &operator=(const InLoop &) = delete;

private:
	const void *previous;
};

// One loop: the iterations still to hand out and the first exception one threw.
struct Loop
{
	unsigned int count = 0;
	void (*fn)(void *, unsigned int) = nullptr;
	void *context = nullptr;
	std::atomic<unsigned int> next{0};
	std::mutex errorMutex;
	std::exception_ptr error;

	void Drain()
	{
		for (unsigned int i = next.fetch_add(1, std::memory_order_relaxed); i < count; i = next.fetch_add(1, std::memory_order_relaxed))
		{
			try
			{
				fn(context, i);
			}
			catch (...)
			{
				std::lock_guard<std::mutex> guard(errorMutex);
				if (!error)
					error = std::current_exception();
			}
		}
	}
};
}
}

using namespace MafiaNet::thread_pool_executor_detail;

struct MafiaNet::ThreadPoolExecutor::Impl
{
	std::vector<std::thread> threads;
	std::mutex runMutex; // held by the thread whose loop the workers run
	std::mutex mutex;
	std::condition_variable wake;
	std::condition_variable done;
	uint64_t run = 0;
	bool stopping = false;
	unsigned int pending = 0; // workers still inside the current loop
	Loop *loop = nullptr;

	void Work()
	{
		uint64_t seen = 0;
		for (;;)
		{
			Loop *current;
			{
				std::unique_lock<std::mutex> lock(mutex);
				wake.wait(lock, [&]
				          { return stopping || run != seen; });
				if (stopping)
					return;
				seen = run;
				current = loop;
			}
			{
				const InLoop inLoop(this);
				current->Drain();
			}
			std::lock_guard<std::mutex> lock(mutex);
			if (--pending == 0)
				done.notify_one();
		}
	}
};

MafiaNet::ThreadPoolExecutor::ThreadPoolExecutor(unsigned int workers)
    : impl(new Impl)
{
	impl->threads.reserve(workers);
	for (unsigned int i = 0; i < workers; ++i)
		impl->threads.emplace_back([this]
		                           { impl->Work(); });
}

MafiaNet::ThreadPoolExecutor::ThreadPoolExecutor()
    : ThreadPoolExecutor(std::thread::hardware_concurrency() > 1 ? std::thread::hardware_concurrency() - 1 : 0)
{
}

MafiaNet::ThreadPoolExecutor::~ThreadPoolExecutor()
{
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		impl->stopping = true;
	}
	impl->wake.notify_all();
	for (std::thread &thread : impl->threads)
		thread.join();
}

unsigned int MafiaNet::ThreadPoolExecutor::GetWorkerCount() const
{
	return static_cast<unsigned int>(impl->threads.size());
}

void MafiaNet::ThreadPoolExecutor::ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context)
{
	if (count == 0)
		return;
	Loop loop;
	loop.count = count;
	loop.fn = fn;
	loop.context = context;
	std::unique_lock<std::mutex> owner(impl->runMutex, std::defer_lock);
	// Inline: nested in one of our iterations, nobody to share with, one iteration, or another caller
	// holds the workers.
	if (runningPool == impl.get() || impl->threads.empty() || count == 1 || !owner.try_lock())
	{
		const InLoop inLoop(impl.get());
		loop.Drain();
	}
	else
	{
		{
			std::lock_guard<std::mutex> lock(impl->mutex);
			impl->loop = &loop;
			impl->pending = static_cast<unsigned int>(impl->threads.size());
			++impl->run;
		}
		impl->wake.notify_all();
		{
			const InLoop inLoop(impl.get());
			loop.Drain();
		}
		std::unique_lock<std::mutex> lock(impl->mutex);
		impl->done.wait(lock, [this]
		                { return impl->pending == 0; });
		impl->loop = nullptr;
	}
	if (loop.error)
		std::rethrow_exception(loop.error);
}
