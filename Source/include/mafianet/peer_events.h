// Copyright (c) 2026, MafiaHub. MIT license.

/// \file peer_events.h
/// \brief What the network thread refuses, drops or measures, reported to the application on request:
/// RakPeerInterface::SetPeerEvents() / TakePeerEvents(), and the Server and Client callbacks built on them.
///
/// Off by default. An event kind nobody asked for costs one test of a flag where it would happen, on paths
/// that already send a refusal, drop a flood or run once a second; no lock, no allocation.

#pragma once

#include "mafianet/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace MafiaNet
{
/// Identifies one local incarnation of a remote connection. Safe to retain across polls.
struct ConnectionKey
{
	PeerGuid guid;
	uint64_t generation;

	friend bool operator==(ConnectionKey a, ConnectionKey b) { return a.guid == b.guid && a.generation == b.generation; }

	friend bool operator!=(ConnectionKey a, ConnectionKey b) { return !(a == b); }
};

/// How many PeerEvents wait for TakePeerEvents() at most.
constexpr std::size_t MAX_QUEUED_PEER_EVENTS = 1024;

/// Kinds of PeerEvent, combined into the mask RakPeerInterface::SetPeerEvents() takes.
enum PeerEventKind : uint32_t
{
	PEER_EVENT_NONE = 0,
	/// A connection crossed InboundRateLimit::flood_per_second with FloodAction::Drop. Once per one-second window.
	/// With FloodAction::Disconnect the close is the report (DisconnectCause::InboundFlood).
	PEER_EVENT_INBOUND_FLOOD = 1u << 0,
	/// This peer refused a remote before a session existed.
	PEER_EVENT_CONNECTION_REFUSED = 1u << 1,
	/// A connection's quality changed level, or its MTU stepped down.
	PEER_EVENT_QUALITY_CHANGED = 1u << 2
};

/// Why this peer refused a remote (what the remote was answered).
enum class RefusalReason : uint8_t
{
	Banned, ///< ID_CONNECTION_BANNED
	ServerFull, ///< ID_NO_FREE_INCOMING_CONNECTIONS
	InvalidPassword, ///< ID_INVALID_PASSWORD
	IncompatibleProtocol, ///< ID_INCOMPATIBLE_PROTOCOL_VERSION
	EncryptionMismatch, ///< One side requires encryption and the other does not.
	AlreadyConnected, ///< ID_ALREADY_CONNECTED
	RecentlyConnected ///< ID_IP_RECENTLY_CONNECTED
};

/// Coarse state of a connection, for a warning icon or a log line.
enum class ConnectionQuality : uint8_t
{
	Good,
	Fair, ///< Ping of 150 ms, 3% of the bytes resent, or a send queue congestion control holds back.
	Poor ///< Ping of 300 ms, or 10% of the bytes resent.
};

/// What a connection measured over the last second.
struct ConnectionQualitySample
{
	int pingMs = -1; ///< Average of the last pings; -1 when none was measured.
	float resent = 0; ///< Share of the message bytes sent that were resends (RakNetStatistics::packetlossLastSecond).
	bool congested = false; ///< Congestion control holds back more than 16 KiB of queued data.
	int mtu = 0; ///< Bytes per datagram.
};

/// A change of a connection's quality, and the sample that decided it.
struct ConnectionQualityReport
{
	ConnectionQuality quality = ConnectionQuality::Good;
	ConnectionQuality previous = ConnectionQuality::Good;
	/// The path stopped carrying the connection's large datagrams and its MTU stepped down (for good).
	/// Reported at once, also when the level did not change.
	bool mtuReduced = false;
	ConnectionQualitySample sample;
};

/// One thing the network thread reported. The fields of the other kinds keep their defaults.
struct PeerEvent
{
	PeerEventKind kind = PEER_EVENT_NONE;
	/// The connection; unassigned for a refusal, which happens before there is one.
	ConnectionKey connection{};
	SystemAddress address;
	RefusalReason refusal = RefusalReason::Banned;
	/// Refusals not reported before this one, over the limit of RefusalReporter.
	uint32_t suppressed = 0;
	/// Events of any kind lost just before this one: MAX_QUEUED_PEER_EVENTS were waiting.
	uint32_t lost = 0;
	ConnectionQualityReport quality;
};

/// Decides which refusals are reported: at most kPerWindow a second, and one a second for the same address and
/// reason. A refused datagram is unauthenticated and its source may be forged, so whoever sends them must not
/// decide how much work the application does. Pure: the caller supplies the time.
class RefusalReporter
{
public:
	static constexpr std::size_t kPerWindow = 32;
	static constexpr TimeUS kWindowUs = 1'000'000;

	/// Whether to report it. \a suppressed then receives how many were not reported since the last one that was.
	bool OnRefusal(const SystemAddress &address, RefusalReason reason, TimeUS now, uint32_t &suppressed)
	{
		if (!started || now < windowStart || now - windowStart >= kWindowUs)
		{
			started = true;
			windowStart = now;
			count = 0;
		}
		bool report = count < kPerWindow;
		for (std::size_t i = 0; report && i < count; ++i)
		{
			report = reported[i].reason != reason || !(reported[i].address == address);
		}
		if (!report)
		{
			++unreported;
			return false;
		}
		reported[count++] = {address, reason};
		suppressed = unreported;
		unreported = 0;
		return true;
	}

private:
	struct Entry
	{
		SystemAddress address;
		RefusalReason reason = RefusalReason::Banned;
	};

	std::array<Entry, kPerWindow> reported; // this window's
	std::size_t count = 0;
	uint32_t unreported = 0;
	TimeUS windowStart = 0;
	bool started = false;
};

/// Turns a sample a second into changes of level, with hysteresis: a level is left for a worse one after
/// kWorseSamples samples in a row, for a better one after kBetterSamples. Pure.
class ConnectionQualityTracker
{
public:
	static constexpr unsigned kWorseSamples = 2;
	static constexpr unsigned kBetterSamples = 5;

	static ConnectionQuality LevelOf(const ConnectionQualitySample &sample)
	{
		if (sample.pingMs >= 300 || sample.resent >= 0.1f)
		{
			return ConnectionQuality::Poor;
		}
		return sample.pingMs >= 150 || sample.resent >= 0.03f || sample.congested ? ConnectionQuality::Fair : ConnectionQuality::Good;
	}

	std::optional<ConnectionQualityReport> OnSample(const ConnectionQualitySample &sample)
	{
		ConnectionQualityReport report;
		report.previous = level;
		report.mtuReduced = mtu != 0 && sample.mtu < mtu;
		report.sample = sample;
		mtu = sample.mtu;
		const ConnectionQuality now = LevelOf(sample);
		if (now == level)
		{
			run = 0;
		}
		else
		{
			// A run on the other side of the level starts over; within one, the level taken is the best of
			// the samples that are worse, or the worst of those that are better.
			const bool worse = now > level;
			if (run == 0 || worse != (candidate > level))
			{
				run = 0;
				candidate = now;
			}
			candidate = (now < candidate) == worse ? now : candidate; // no std::min: a public header, and windows.h
			if (++run >= (worse ? kWorseSamples : kBetterSamples))
			{
				level = candidate;
				run = 0;
			}
		}
		report.quality = level;
		if (report.quality == report.previous && !report.mtuReduced)
		{
			return std::nullopt;
		}
		return report;
	}

private:
	ConnectionQuality level = ConnectionQuality::Good;
	ConnectionQuality candidate = ConnectionQuality::Good;
	unsigned run = 0; // samples in a row on the candidate's side of the level
	int mtu = 0;
};
} // namespace MafiaNet
