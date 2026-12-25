// Copyright (c) 2026, MafiaHub. MIT license.
#include "allocation_counter.h"

#include <atomic>
#include <cstdlib>
#include <new>

// Under a sanitizer, operator new stays the runtime's (TSan's cannot be replaced).
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BENCHMARK_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BENCHMARK_SANITIZER 1
#endif
#endif

namespace allocation_counter_detail
{
std::atomic<bool> counting{false};
std::atomic<uint64_t> blocks{0}, bytes{0};
} // namespace allocation_counter_detail

using namespace allocation_counter_detail;

bool CountsAllocations()
{
#ifdef BENCHMARK_SANITIZER
	return false;
#else
	return true;
#endif
}

void CountAllocations(bool on)
{
	counting.store(on, std::memory_order_relaxed);
}

AllocationCount CountedAllocations()
{
	return {blocks.load(std::memory_order_relaxed), bytes.load(std::memory_order_relaxed)};
}

#ifndef BENCHMARK_SANITIZER
// The library's array and nothrow forms call these.
void *operator new(std::size_t size)
{
	void *p = std::malloc(size ? size : 1);
	if (!p)
	{
		throw std::bad_alloc();
	}
	if (counting.load(std::memory_order_relaxed))
	{
		blocks.fetch_add(1, std::memory_order_relaxed);
		bytes.fetch_add(size, std::memory_order_relaxed);
	}
	return p;
}

void operator delete(void *p) noexcept
{
	std::free(p);
}

void operator delete(void *p, std::size_t) noexcept
{
	std::free(p);
}
#endif
