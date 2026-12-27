/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

/// \file rtt_minimum.h
/// \brief The lowest recent round trip of a path, and what it makes of a peer's reported acknowledgement delay.

#ifndef MAFIANET_RTT_MINIMUM_H
#define MAFIANET_RTT_MINIMUM_H

#include <algorithm>
#include <optional>

namespace MafiaNet
{

/// QUIC's min_rtt (RFC 9002 5.2) and its use against a wrong acknowledgement delay (5.3), for both congestion
/// controls. The minimum is of the times this end measured, whatever delay the peer reports: no estimate made from
/// Adjust() falls below it, so a peer that overstates its delay cannot pull one under the path's round trip.
///
/// The RFC leaves open how the minimum follows a path that got longer. Here it is over the interval under way and the
/// one before, so a time is forgotten after one to two intervals.
template <typename TimeType>
class RttMinimum
{
public:
	explicit RttMinimum(TimeType interval)
	    : interval(interval) {}

	void Reset(TimeType now)
	{
		previous.reset();
		current.reset();
		newest.reset();
		epoch = now;
	}

	/// Takes the round trip \a latest, from send to acknowledgement, into the minimum, and returns it less
	/// \a ackDelay, or as it is when that would be below the minimum: always so for the first one, which is the
	/// minimum. \a ackDelay is no more than the peer's maximum acknowledgement delay; the caller caps it.
	TimeType Adjust(TimeType now, TimeType latest, TimeType ackDelay)
	{
		Expire(now);
		newest = latest;
		current = current ? (std::min)(*current, latest) : latest;
		return latest >= ackDelay && latest - ackDelay >= *Get() ? latest - ackDelay : latest;
	}

	/// Forgets what is older than the interval before the one under way. The intervals keep their boundaries, every
	/// \a interval from Reset() or Restart(), so a round trip is forgotten one to two intervals after it was taken,
	/// never later.
	void Expire(TimeType now)
	{
		if (now - epoch < interval)
		{
			return;
		}
		const TimeType elapsed = (now - epoch) / interval;
		previous = elapsed == 1 ? current : std::nullopt;
		current.reset();
		epoch += elapsed * interval;
	}

	/// The minimum; empty before the first round trip.
	std::optional<TimeType> Get() const
	{
		return previous && current ? (std::min)(*previous, *current) : (current ? current : previous);
	}

	/// The path changed: the minimum starts again from the newest round trip (RFC 9002 5.2).
	void Restart(TimeType now)
	{
		previous.reset();
		current = newest;
		epoch = now;
	}

private:
	TimeType interval;
	TimeType epoch = 0;
	std::optional<TimeType> previous, current, newest;
};

} // namespace MafiaNet

#endif // MAFIANET_RTT_MINIMUM_H
