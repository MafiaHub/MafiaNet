// Copyright (c) 2026, MafiaHub. MIT license.
#include "allocation_counter.h"

#include <atomic>
#include <cstdlib>
#include <new>

namespace allocation_counter_detail
{
std::atomic<bool> counting{false};
std::atomic<uint64_t> blocks{0}, bytes{0};
}
using namespace allocation_counter_detail;

void CountAllocations(bool on)
{
	counting.store(on, std::memory_order_relaxed);
}

AllocationCount CountedAllocations()
{
	return {blocks.load(std::memory_order_relaxed), bytes.load(std::memory_order_relaxed)};
}

// The library's array and nothrow forms call these.
void *operator new(std::size_t size)
{
	void *p = std::malloc(size ? size : 1);
	if (!p)
		throw std::bad_alloc();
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
