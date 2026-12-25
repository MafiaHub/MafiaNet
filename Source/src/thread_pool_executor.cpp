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
// Marks this thread as inside a pool's loop, and restores what it was however the loop ends. The frames
// chain, so a loop nested through other pools still knows every pool this thread is inside.
class InLoop
{
public:
	explicit InLoop(const void *pool)
	    : pool(pool), previous(innermost)
	{
		innermost = this;
	}

	~InLoop() { innermost = previous; }

	InLoop(const InLoop &) = delete;
	InLoop &operator=(const InLoop &) = delete;

	static bool Inside(const void *pool)
	{
		for (const InLoop *frame = innermost; frame != nullptr; frame = frame->previous)
		{
			if (frame->pool == pool)
			{
				return true;
			}
		}
		return false;
	}

private:
	static thread_local const InLoop *innermost;
	const void *pool;
	const InLoop *previous;
};

thread_local const InLoop *InLoop::innermost = nullptr;

// One loop: the iterations still to hand out and the first exception one threw.
struct Loop
{
	unsigned int count = 0;
	void (*fn)(void *, unsigned int) = nullptr;
	void *context = nullptr;
	// Wider than count: every thread's last fetch goes past it, which must not wrap back to index 0.
	std::atomic<uint64_t> next{0};
	std::mutex errorMutex;
	std::exception_ptr error;

	void Drain()
	{
		for (uint64_t i = next.fetch_add(1, std::memory_order_relaxed); i < count; i = next.fetch_add(1, std::memory_order_relaxed))
		{
			try
			{
				fn(context, static_cast<unsigned int>(i));
			}
			catch (...)
			{
				std::lock_guard<std::mutex> guard(errorMutex);
				if (!error)
				{
					error = std::current_exception();
				}
			}
		}
	}
};
} // namespace thread_pool_executor_detail
} // namespace MafiaNet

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

	void Stop()
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		wake.notify_all();
		for (std::thread &thread : threads)
		{
			thread.join();
		}
	}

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
				{
					return;
				}
				seen = run;
				current = loop;
			}
			{
				const InLoop inLoop(this);
				current->Drain();
			}
			std::lock_guard<std::mutex> lock(mutex);
			if (--pending == 0)
			{
				done.notify_one();
			}
		}
	}
};

MafiaNet::ThreadPoolExecutor::ThreadPoolExecutor(unsigned int workers)
    : impl(new Impl)
{
	impl->threads.reserve(workers);
	try
	{
		for (unsigned int i = 0; i < workers; ++i)
		{
			impl->threads.emplace_back([this]
			                           { impl->Work(); });
		}
	}
	catch (...)
	{
		// Destroying a joinable thread terminates: stop the workers already started before unwinding.
		impl->Stop();
		throw;
	}
}

MafiaNet::ThreadPoolExecutor::ThreadPoolExecutor()
    : ThreadPoolExecutor(std::thread::hardware_concurrency() > 1 ? std::thread::hardware_concurrency() - 1 : 0)
{
}

MafiaNet::ThreadPoolExecutor::~ThreadPoolExecutor()
{
	impl->Stop();
}

unsigned int MafiaNet::ThreadPoolExecutor::GetWorkerCount() const
{
	return static_cast<unsigned int>(impl->threads.size());
}

void MafiaNet::ThreadPoolExecutor::ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context)
{
	if (count == 0)
	{
		return;
	}
	Loop loop;
	loop.count = count;
	loop.fn = fn;
	loop.context = context;
	std::unique_lock<std::mutex> owner(impl->runMutex, std::defer_lock);
	// Inline: nested in one of our iterations, nobody to share with, one iteration, or another caller
	// holds the workers.
	if (InLoop::Inside(impl.get()) || impl->threads.empty() || count == 1 || !owner.try_lock())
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
	{
		std::rethrow_exception(loop.error);
	}
}
