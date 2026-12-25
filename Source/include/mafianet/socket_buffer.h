/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

/// \file socket_buffer.h
/// \brief Portable sizing policy for UDP socket send / receive buffers.
///
/// The policy is header-only and takes the OS calls as callables, so it is unit tested on every platform against a
/// model of each kernel's behaviour; the socket glue lives in socket2_berkley.cpp.
///
/// What the kernels do with SO_SNDBUF / SO_RCVBUF:
/// - Linux doubles the request (bookkeeping) and reports the doubled value; a request above net.core.wmem_max /
///   rmem_max is silently clamped, not refused, so setsockopt succeeds while possibly *shrinking* a larger default
///   (wmem_default may exceed wmem_max).
/// - macOS and the BSDs refuse a request above kern.ipc.maxsockbuf: halving finds one they accept.
/// - Windows accepts any size and reports it as set.

#ifndef __MAFIANET_SOCKET_BUFFER_H
#define __MAFIANET_SOCKET_BUFFER_H

namespace MafiaNet
{

/// Buffer size requested for every UDP socket, send and receive (the size netcode / yojimbo use).
static const int SOCKET_BUFFER_TARGET_BYTES = 4 * 1024 * 1024;

/// Smallest request worth making: below it the OS default is kept.
static const int SOCKET_BUFFER_MINIMUM_BYTES = 64 * 1024;

/// What getsockopt reports for a size set with setsockopt, as a multiple of it.
#if defined(__linux__)
static const int SOCKET_BUFFER_REPORT_SCALE = 2;
#else
static const int SOCKET_BUFFER_REPORT_SCALE = 1;
#endif

/// Raises a socket buffer towards \a targetBytes and never leaves it smaller than it was.
///
/// \param get bool(int &reported): reads the buffer size as getsockopt reports it.
/// \param set bool(int requested): requests a size with setsockopt; false if the OS refused it.
/// \param targetBytes the size to request first; refused requests are halved down to \a minimumBytes.
/// \param minimumBytes the smallest request made.
/// \param limitBytes the largest size the OS grants without clamping (Linux wmem_max / rmem_max), or 0 if unknown.
///        Linux needs it: a request it clamps succeeds below a default larger than the limit, and nothing short of
///        CAP_NET_ADMIN (SO_SNDBUFFORCE) can put that default back, so the request must not be made.
/// \param reportScale SOCKET_BUFFER_REPORT_SCALE, a parameter so tests can model each kernel.
/// \return the size getsockopt reports afterwards, or 0 if it cannot be read.
template <class Get, class Set>
int RaiseSocketBuffer(Get get, Set set, int targetBytes, int minimumBytes, int limitBytes, int reportScale)
{
	int original = 0;
	const bool known = get(original) && original > 0;
	// A size that is not larger than what the socket already has is not worth requesting.
	auto gains = [&](int requested)
	{ return !known || requested > original / reportScale; };

	int request = targetBytes;
	if (limitBytes > 0 && request > limitBytes)
	{
		request = limitBytes; // the kernel would clamp to it anyway, and silently
	}
	// Stop at the first accepted request: a clamped one already got the most the OS grants.
	while (request >= minimumBytes && gains(request) && !set(request))
	{
		request /= 2;
	}

	int result = 0;
	return get(result) ? result : 0;
}

} // namespace MafiaNet

#endif
