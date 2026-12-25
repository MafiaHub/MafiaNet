// Copyright (c) 2026, MafiaHub. MIT license.
#pragma once

#include "mafianet/export.h"
#include "mafianet/parallel_executor.h"

#include <memory>

namespace MafiaNet
{
/// \brief A ready-made ParallelExecutor over its own worker threads (ecs::ServerConfig::executor).
/// \details The workers sleep between loops; a loop wakes them and the calling thread works too, each
/// taking the next index until none is left, so uneven iterations balance themselves.
///
/// - Nested: a ParallelFor() called from inside one of this pool's iterations runs inline, on that
///   iteration's thread.
/// - Concurrent: a ParallelFor() called while another thread's loop holds the workers does not wait
///   for them; it runs inline, on the calling thread.
/// - Exceptions: an iteration that throws does not stop the others; once every iteration has returned,
///   ParallelFor() rethrows the first exception caught. The pool stays usable.
///
/// Iterations must not destroy the pool. Destroying it while a ParallelFor() runs is undefined.
class RAK_DLL_EXPORT ThreadPoolExecutor final : public ParallelExecutor
{
public:
	/// Starts \a workers threads; 0 runs every loop on the caller.
	explicit ThreadPoolExecutor(unsigned int workers);
	/// One worker per hardware thread, less the caller's.
	ThreadPoolExecutor();
	~ThreadPoolExecutor() override;
	ThreadPoolExecutor(const ThreadPoolExecutor &) = delete;
	ThreadPoolExecutor &operator=(const ThreadPoolExecutor &) = delete;

	unsigned int GetWorkerCount() const;

	void ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context) override;

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};
} // namespace MafiaNet
