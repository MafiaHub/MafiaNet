// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs_events.h
/// \brief What replication decides on its own, emitted as Flecs events for whoever observes them.
///
/// Observed like messages (see Message): the server's are emitted on the ConnectedClient entity concerned, the
/// client's on the Client singleton.
///
/// \code
/// world.observer<const ecs::ConnectedClient>().event<ecs::EnteredView>().each(
///     [](flecs::iter &it, size_t row, const ecs::ConnectedClient &) {
///         flecs::entity client = it.entity(row);
///         flecs::entity shown(it.world(), it.param<ecs::EnteredView>()->entity);
///     });
/// \endcode
///
/// They are recorded while replication works and emitted once its Receive() or Send() is done, on the thread that
/// called it, so an observer may do anything to the world. An event type without an observer costs a test of a flag
/// where it would be recorded, on paths that are rare already; nothing is recorded, allocated or emitted. What a
/// remote peer can cause (OwnerWriteRefused, RecordRejected, MessageFlood) and Mispredicted are recorded at most
/// MaxReportsPerFrame times a frame (per client on a server). ReplicationStats counts all of the first three; the
/// Mispredicted over the limit are not counted.

#pragma once

#include "mafianet/export.h"

#include <cstdint>
#include <string>

#include <flecs.h>

namespace MafiaNet
{
namespace ecs
{
/// How many OwnerWriteRefused, RecordRejected and MessageFlood together one client can cause a frame, and how many
/// Mispredicted, and RecordRejected, a client world emits a frame.
constexpr uint32_t MaxReportsPerFrame = 64;

/// Server, on the client: the pass just done sent it the spawn of \a entity, or resumed it (RetainOnClients).
/// Not before: an entity waiting for the spawn budget has not entered yet.
struct EnteredView
{
	flecs::entity_t entity = 0;
};

/// Server, on the client: the pass just done despawned \a entity on it, or paused it (RetainOnClients). The entity
/// may be deleted: check with is_alive(). None when the client disconnects, which takes its whole view.
struct LeftView
{
	flecs::entity_t entity = 0;
};

enum class WriteRefusal : uint8_t
{
	UnknownEntity, ///< Deleted, or never replicated. Normal for a moment after a deletion.
	NotOwner, ///< The client does not own it. Normal for a moment after it lost it.
	StaleAuthority, ///< Written before the last change of owner or CorrectOwner. Normal for a moment after those.
	NotOwnerWritten, ///< The component is not Writer::Owner: an honest client never sends it.
	Validation, ///< The component's Validate refused the value.
	OwnershipLost ///< A validator or an observer took the entity from the client while its update was applied.
};

/// Server, on the client: a value it sent for a component of an entity was not applied
/// (ReplicationStats::ownerWritesRefused).
struct OwnerWriteRefused
{
	flecs::entity_t entity = 0; ///< 0 with UnknownEntity.
	flecs::entity_t component = 0;
	WriteRefusal reason = WriteRefusal::UnknownEntity;
};

enum class RecordKind : uint8_t
{
	Unknown, ///< No such record, or one this side does not take.
	Compressed, ///< Does not decompress.
	Update, ///< Spawns, despawns, insertions, removals.
	Mutation, ///< New values.
	Acknowledgement,
	Message,
	OwnerUpdate,
	Input,
	Tokens
};

/// Either side: a record the other peer sent was dropped (ReplicationStats::rejected). The protocols matched, so it
/// is a bug in a Codec, or a peer that forges records.
struct RecordRejected
{
	RecordKind record = RecordKind::Unknown;
	/// Server: the client sent it before its protocol was accepted.
	bool beforeAuthorization = false;
	/// The component, input or message type that did not decode, when it is known; else 0.
	flecs::entity_t type = 0;
};

/// Server, on the client, just before its entity is deleted and the connection closed; and on the client it
/// happened to, with ClientStatus::State::Rejected. The two sides registered different protocols: compare their
/// DescribeProtocol().
struct ProtocolMismatch
{
	uint64_t serverHash = 0;
	uint64_t clientHash = 0;
};

/// Server, on the client: it crossed InboundRateLimit::flood_per_second of ServerConfig::messageRateLimit (or its
/// ClientMessageLimit) with FloodAction::Drop. Once per one-second window. With FloodAction::Disconnect the
/// disconnection is the report (DisconnectCause::InboundFlood).
struct MessageFlood
{
};

/// Client, on the Client singleton: the server's value of a predicted component for \a tick was not the one
/// predicted, so the simulation was corrected. One per component that differed.
struct Mispredicted
{
	flecs::entity_t entity = 0; ///< The local entity.
	flecs::entity_t component = 0; ///< 0: the client predicted a despawn, and the server still had the entity.
	uint32_t tick = 0; ///< The server tick the values are of.
	/// The ticks since were simulated again; false when they could not be (more than
	/// ClientConfig::maxRollbackTicks, or no SimulatePhase system) and the entity was placed at the server's values.
	bool replayed = false;
};

/// The protocol registered so far as text, one line per replicated component, message and input, sorted, with all
/// that ProtocolHash() covers: write it to a file on both sides of a ProtocolMismatch, and diff. When the protocol
/// cannot be built, the reason (as in ProtocolError).
RAK_DLL_EXPORT std::string DescribeProtocol(flecs::world &world);
} // namespace ecs
} // namespace MafiaNet
