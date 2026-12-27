// Copyright (c) 2026, MafiaHub. MIT license.

/// \file session_events.h
/// \brief Callback types Server::on() and Client::on() share.

#pragma once

#include "mafianet/dispatcher.h"
#include "mafianet/peer_events.h"

namespace MafiaNet
{
/// An application message (ID_USER_PACKET_ENUM and above, also behind ID_TIMESTAMP) reached no handler: none is
/// registered for its id, or it was too short for the type registered (DispatchResult says which). MafiaNet's
/// own ids nobody handles, such as send receipts, are not reported. A remote can send as many as
/// InboundRateLimit lets through: count them or log a few, do not log each.
struct UnhandledMessage
{
	using Argument = UnhandledMessage;
	/// The sender. On a Client, the server's guid with generation 0.
	ConnectionKey connection;
	MessageID id;
	DispatchResult result;
	/// Bytes received, the id included.
	unsigned int length;
};

/// The connection's quality changed level, or its MTU stepped down. Sampled once a second per connection, only
/// while a handler is registered; a level holds for a few seconds before it is reported (ConnectionQualityTracker).
struct ConnectionQualityChanged
{
	using Argument = ConnectionQualityChanged;
	/// On a Client, the server's guid with generation 0.
	ConnectionKey connection;
	ConnectionQualityReport report;
};
} // namespace MafiaNet
