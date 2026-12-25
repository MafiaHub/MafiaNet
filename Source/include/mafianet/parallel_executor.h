// Copyright (c) 2026, MafiaHub. MIT license.
#pragma once

#include "mafianet/export.h"

namespace MafiaNet
{
/// \brief Runs the independent iterations of a loop on several threads (InterestGrid observer rebuilds).
/// \details Implement it over whatever thread pool the application already has.
class RAK_DLL_EXPORT ParallelExecutor
{
public:
	virtual ~ParallelExecutor() {}

	/// Call fn(context, index) once for every index in [0, count), on any threads, several at once, and return only when every call has returned and its effects are visible
	/// to the calling thread (as joining or waiting on a condition variable makes them). If ParallelFor() itself throws, it must also do so only after every call it started has
	/// returned.
	virtual void ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context) = 0;
};
} // namespace MafiaNet
