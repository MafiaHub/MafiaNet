// Copyright (c) 2026, MafiaHub. MIT license.
#pragma once

#include <cstdint>

// Counts operator new on every thread while it is switched on; allocation_counter.cpp replaces it for the whole
// benchmark binary. Not seen: over-aligned allocations and what calls malloc itself (Flecs, libsodium).
struct AllocationCount
{
	uint64_t blocks = 0, bytes = 0;
};

// False in a sanitizer build, where operator new is the sanitizer's and nothing is counted.
bool CountsAllocations();
void CountAllocations(bool on);
// Since the program started.
AllocationCount CountedAllocations();
