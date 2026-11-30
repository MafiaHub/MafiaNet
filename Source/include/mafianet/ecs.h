// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs.h
/// \brief ECS-first replication: the game's flecs::world is the replicated state.
///
/// \details Modelled on bevy_replicon and lightyear. There are no replica classes and no
/// Serialize() overrides: the unit of replication is a component type, an entity opts in
/// with a tag, and change detection decides what travels.
///
/// \code
/// struct Position { float x, y; };
/// struct Health { int value; template <class Ar> void serialize(Ar &ar) { ar & value; } };
///
/// // Both peers, same names (the order does not matter):
/// flecs::world world;
/// MafiaNet::ecs::Replicate<Position>(world, "Position");
/// MafiaNet::ecs::Replicate<Health>(world, "Health");
///
/// // Server:
/// MafiaNet::ecs::StartServer(world, *peer);
/// world.entity().add<MafiaNet::ecs::Replicated>().set(Position{1, 2}).set(Health{100});
/// while (running) world.progress();   // receive in OnLoad, replicate in OnStore
///
/// // Client:
/// MafiaNet::ecs::StartClient(world, *peer);
/// peer->Connect(...);
/// while (running) world.progress();   // entities arrive tagged ecs::Remote
/// \endcode
///
/// Model (same as replicon):
/// - **Connections are entities.** The server spawns one entity per connection with
///   ConnectedClient, adds AuthorizedClient once the protocol hashes match, and destroys it on
///   disconnect. Per-client settings (ClientVisibility) are components on that entity.
/// - **Registration.** Replicate<T>() declares a replicated component with its codec. Both
///   peers register the same names; the protocol hash (names, codec ids and versions) is checked
///   in the handshake and a mismatch rejects the client.
/// - **Change detection.** A write is replicated when Flecs reports it: set<T>(), or a write
///   through ensure<T>()/get_mut<T>() followed by modified<T>(). A raw write without
///   modified<T>() is not seen. Insertions and removals are detected from the entity's type.
/// - **Two streams.** Updates (spawns, despawns, insertions, removals, and server messages on
///   the ordered channel) are reliable and ordered. Mutations (new values of components the
///   client already has) are unreliable; the client acknowledges each message and the server
///   resends whatever changed after the last acknowledged tick, so a lost mutation is repaired
///   by a later one with the latest value. A mutation never applies before the update it
///   depends on.
/// - **Entity mapping.** Entities are identified on the wire by the server's entity id. The
///   client keeps a server->client map; a codec maps entity references with
///   ReadContext::MapEntity().
/// - **Visibility.** ClientVisibility on a client entity hides or reveals entities for that
///   client (default policy: everything visible). Losing visibility despawns the entity on that
///   client; regaining it spawns it again with its current state.
///
/// Threading: everything runs on the thread that calls world.progress() (or Receive()/Send()).

#pragma once

#include "mafianet/archive.h"
#include "mafianet/bit_stream.h"
#include "mafianet/export.h"
#include "mafianet/packet_priority.h"
#include "mafianet/types.h"

#include <flecs.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MafiaNet
{
class RakPeerInterface;

namespace ecs
{
/// Per-client component masks are one 64-bit word: at most this many replicated components.
constexpr std::size_t MaxReplicatedComponents = 64;

// -------------------------------------------------------------------------------------------
// Components
// -------------------------------------------------------------------------------------------

/// Server: replicate this entity (and its registered components) to authorized clients.
/// Removing the tag despawns the entity on clients without deleting it on the server.
struct Replicated
{
};

/// Client: the entity was spawned by replication. \a serverEntity is its id on the server.
struct Remote
{
	uint64_t serverEntity = 0;
};

/// Server: one entity per connected peer, from ID_NEW_INCOMING_CONNECTION to its disconnect.
struct ConnectedClient
{
	PeerGuid guid{};
	SystemAddress address;
};

/// Server: the client's protocol hash matched; replication to it is active.
struct AuthorizedClient
{
};

/// Server: whether an entity starts visible to a client that has no override for it.
enum class VisibilityPolicy : uint8_t
{
	All,      ///< Every replicated entity is visible unless hidden with ClientVisibility::Set(e, false).
	Whitelist ///< Nothing is visible unless revealed with ClientVisibility::Set(e, true).
};

/// Server, on a ConnectedClient entity: per-entity visibility overrides for that client.
/// Written by the game at any time; read when replication runs.
struct ClientVisibility
{
	void Set(flecs::entity_t entity, bool visible) { overrides[entity] = visible; }
	void Clear(flecs::entity_t entity) { overrides.erase(entity); }
	bool IsVisible(flecs::entity_t entity, VisibilityPolicy policy) const
	{
		auto it = overrides.find(entity);
		return it != overrides.end() ? it->second : policy == VisibilityPolicy::All;
	}
	std::unordered_map<flecs::entity_t, bool> overrides;
};

/// Singleton. Server: the tick of the last replication pass (incremented by every Send()).
/// Client: the newest server tick whose update or mutation was applied.
struct ReplicationTick
{
	uint32_t value = 0;
};

/// Client singleton: the session as replication sees it.
struct ClientStatus
{
	enum class State : uint8_t
	{
		Disconnected,
		Connected, ///< Connected; waiting for the server to accept the protocol hash.
		Authorized,
		Rejected ///< The server's protocol hash differs; it closes the connection.
	};
	State state = State::Disconnected;
	PeerGuid server{};
};

/// A packet replication did not consume (connection lifecycle and ID_ECS_REPLICATION are
/// consumed), copied so it outlives the transport's buffer. \a client is the ConnectedClient
/// entity of the sender on a server, 0 elsewhere.
struct ReceivedPacket
{
	PeerGuid guid{};
	SystemAddress address;
	flecs::entity_t client = 0;
	std::vector<unsigned char> data;
};

/// Singleton: the packets of the current frame that replication did not consume. Cleared at the
/// start of every Receive().
struct ReceivedPackets
{
	std::vector<ReceivedPacket> packets;
};

// -------------------------------------------------------------------------------------------
// Codecs
// -------------------------------------------------------------------------------------------

namespace detail
{
struct State;
struct ClientSide;
RAK_DLL_EXPORT void WriteVarUInt(BitStream &out, uint64_t value);
RAK_DLL_EXPORT bool ReadVarUInt(BitStream &in, uint64_t &value);
}

/// Handed to a codec's write function.
struct WriteContext
{
	flecs::world_t *world = nullptr;
	uint32_t tick = 0;
};

/// Handed to a codec's read function on the receiving peer.
class RAK_DLL_EXPORT ReadContext
{
public:
	/// The local entity for a server entity id written with WriteEntity(). A client creates an
	/// empty placeholder for an entity it has not received yet, which becomes the replicated
	/// entity when it is spawned. On a server (client messages) ids are server ids already.
	flecs::entity_t MapEntity(uint64_t serverEntity);
	flecs::world_t *world = nullptr;
	uint32_t tick = 0;

private:
	friend struct detail::State;
	detail::ClientSide *client = nullptr;
};

/// Writes an entity reference. On a server this is the entity's id; the client maps it.
inline void WriteEntity(BitStream &out, flecs::entity_t entity)
{
	detail::WriteVarUInt(out, entity);
}
/// Reads an entity reference written with WriteEntity() and maps it to a local entity.
inline bool ReadEntity(BitStream &in, ReadContext &context, flecs::entity_t &entity)
{
	uint64_t id;
	if (!detail::ReadVarUInt(in, id))
		return false;
	entity = context.MapEntity(id);
	return true;
}

/// How a value of T travels. \a id and \a version are part of the protocol hash: change the
/// version whenever the encoding changes. A read function must return false on malformed
/// input (never assert): it reads what a remote peer sent.
template <class T>
struct Codec
{
	void (*write)(const T &value, BitStream &out, const WriteContext &context) = nullptr;
	bool (*read)(T &value, BitStream &in, ReadContext &context) = nullptr;
	const char *id = "default";
	uint16_t version = 1;
};

/// The default codec: nothing for an empty type (a tag), the type's serialize(Ar&) through
/// WriteArchive/ReadArchive when it has one, otherwise the raw bytes of a trivially copyable
/// type (same layout and endianness on both peers).
template <class T>
Codec<T> DefaultCodec()
{
	Codec<T> codec;
	if constexpr (std::is_empty_v<T>)
	{
		codec.id = "empty";
		codec.write = [](const T &, BitStream &, const WriteContext &) {};
		codec.read = [](T &, BitStream &, ReadContext &)
		{ return true; };
	}
	else if constexpr (HasSerialize<T, ReadArchive>::value)
	{
		codec.id = "archive";
		codec.write = [](const T &value, BitStream &out, const WriteContext &)
		{ WriteArchive(out) & value; };
		codec.read = [](T &value, BitStream &in, ReadContext &)
		{
			ReadArchive archive(in);
			archive & value;
			return archive.Good();
		};
	}
	else
	{
		static_assert(std::is_trivially_copyable_v<T>, "MafiaNet::ecs: give T a serialize(Ar&) or pass a Codec<T>");
		codec.id = "bytes";
		codec.write = [](const T &value, BitStream &out, const WriteContext &)
		{
			unsigned char bytes[sizeof(T)];
			std::memcpy(bytes, &value, sizeof(T));
			out.WriteAlignedBytes(bytes, sizeof(T));
		};
		codec.read = [](T &value, BitStream &in, ReadContext &)
		{
			unsigned char bytes[sizeof(T)];
			if (!in.ReadAlignedBytes(bytes, sizeof(T)))
				return false;
			std::memcpy(&value, bytes, sizeof(T));
			return true;
		};
	}
	return codec;
}

// -------------------------------------------------------------------------------------------
// Messages (replicon's client/server messages)
// -------------------------------------------------------------------------------------------

/// Delivery of a message type. Ordered server messages travel on the update stream, after the
/// spawns and changes of the same pass, so they never arrive before the entities they name.
enum class Channel : uint8_t
{
	Ordered,
	Unordered,
	Unreliable
};

/// Server: a message a client sent, with the sender's ConnectedClient entity.
template <class M>
struct FromClient
{
	flecs::entity_t client = 0;
	M message;
};

/// Server singleton: the messages of type M received this frame (cleared by every Receive()).
template <class M>
struct ClientMessages
{
	std::vector<FromClient<M>> received;
};

/// Client singleton: the messages of type M received this frame (cleared by every Receive()).
template <class M>
struct ServerMessages
{
	std::vector<M> received;
};

/// Server: who receives a message.
struct ToClients
{
	enum class Mode : uint8_t
	{
		Broadcast,      ///< every authorized client
		Direct,         ///< only \a client
		BroadcastExcept ///< every authorized client but \a client
	};
	Mode mode = Mode::Broadcast;
	flecs::entity_t client = 0;
	static ToClients All() { return {}; }
	static ToClients Only(flecs::entity_t client) { return {Mode::Direct, client}; }
	static ToClients AllExcept(flecs::entity_t client) { return {Mode::BroadcastExcept, client}; }
};

// -------------------------------------------------------------------------------------------
// Configuration and lifecycle
// -------------------------------------------------------------------------------------------

struct ServerConfig
{
	VisibilityPolicy visibility = VisibilityPolicy::All;
	/// Accept every session request (ID_SESSION_CONFIG_REQUEST) with an empty response. When
	/// false, session requests are left in ReceivedPackets for the game to answer.
	bool acceptSessions = true;
	/// Bytes of mutation data per unreliable message (one datagram). Zero derives it from the
	/// connection's MTU.
	uint32_t mutationMessageBytes = 0;
	/// Unacknowledged mutation messages are forgotten after this long (their values are resent
	/// anyway while unacknowledged; this only bounds the bookkeeping).
	uint32_t mutationTimeoutMs = 5000;
	/// Ordering channel of the update stream (and of Ordered messages).
	char updateChannel = 0;
};

struct ClientConfig
{
	/// Mutations waiting for their update are dropped beyond this many.
	uint32_t maxBufferedMutations = 1024;
	char updateChannel = 0;
};

/// Replication counters (per client on a server, the session on a client).
struct ReplicationStats
{
	uint64_t updateMessages = 0, updateBytes = 0;
	uint64_t mutationMessages = 0, mutationBytes = 0;
	uint64_t spawns = 0, despawns = 0, insertions = 0, removals = 0, mutations = 0;
	uint64_t acks = 0, rejected = 0;
};

namespace detail
{
/// Type-erased replication rule of one component.
struct Rule
{
	std::string name;
	flecs::id_t component = 0;
	std::type_index type{typeid(void)};
	std::string codecId;
	uint16_t codecVersion = 0;
	bool tag = false;
	std::function<void(flecs::world_t *, flecs::entity_t, BitStream &, const WriteContext &)> write;
	std::function<bool(flecs::world_t *, flecs::entity_t, BitStream &, ReadContext &)> apply;
};

enum class MessageDirection : uint8_t
{
	ClientToServer,
	ServerToClient
};

/// Type-erased message type.
struct MessageType
{
	std::string name;
	std::type_index type{typeid(void)};
	MessageDirection direction = MessageDirection::ClientToServer;
	Channel channel = Channel::Ordered;
	std::string codecId;
	uint16_t codecVersion = 0;
	/// Encodes one message (a const M*).
	std::function<void(const void *, BitStream &, const WriteContext &)> write;
	/// Decodes one message and queues it in the receiving singleton.
	std::function<bool(flecs::world_t *, flecs::entity_t client, BitStream &, ReadContext &)> deliver;
	/// Clears the receiving singleton.
	std::function<void(flecs::world_t *)> clear;
};

RAK_DLL_EXPORT bool RegisterRule(flecs::world &world, Rule rule);
RAK_DLL_EXPORT bool RegisterMessage(flecs::world &world, MessageType type);
RAK_DLL_EXPORT bool QueueServerMessage(flecs::world &world, std::type_index type, const void *message, ToClients target);
RAK_DLL_EXPORT bool QueueClientMessage(flecs::world &world, std::type_index type, const void *message);

/// Singleton holding the replication runtime of a world.
struct Runtime
{
	std::shared_ptr<State> state;
};
}

/// The flecs module: registers the components above and two systems, Receive in OnLoad and
/// Send in OnStore. Imported by every function below; import it yourself to name the phases.
struct RAK_DLL_EXPORT Module
{
	explicit Module(flecs::world &world);
};

/// Declares a replicated component. Call it on both peers with the same \a name before
/// StartServer()/StartClient(); \return false after start, for a duplicate name or type, or
/// beyond MaxReplicatedComponents.
template <class T>
bool Replicate(flecs::world &world, std::string_view name, Codec<T> codec = DefaultCodec<T>())
{
	detail::Rule rule;
	rule.name = std::string(name);
	rule.component = world.component<T>().id();
	rule.type = std::type_index(typeid(T));
	rule.codecId = codec.id ? codec.id : "";
	rule.codecVersion = codec.version;
	rule.tag = std::is_empty_v<T>;
	if (!codec.write || !codec.read)
		return false;
	auto write = codec.write;
	auto read = codec.read;
	rule.write = [write](flecs::world_t *w, flecs::entity_t e, BitStream &out, const WriteContext &context)
	{
		if constexpr (std::is_empty_v<T>)
		{
			(void) w;
			(void) e;
			T value{};
			write(value, out, context);
		}
		else
		{
			const void *raw = ecs_get_id(w, e, flecs::_::type<T>::id(w));
			if (raw)
				write(*static_cast<const T *>(raw), out, context);
		}
	};
	rule.apply = [read](flecs::world_t *w, flecs::entity_t e, BitStream &in, ReadContext &context)
	{
		T value{};
		if (!read(value, in, context))
			return false;
		if constexpr (std::is_empty_v<T>)
			flecs::entity(w, e).add<T>();
		else
			flecs::entity(w, e).set<T>(std::move(value));
		return true;
	};
	return detail::RegisterRule(world, std::move(rule));
}

/// Declares a message the client sends and the server receives as ClientMessages<M>.
template <class M>
bool AddClientMessage(flecs::world &world, std::string_view name, Channel channel = Channel::Ordered, Codec<M> codec = DefaultCodec<M>())
{
	detail::MessageType type;
	type.name = std::string(name);
	type.type = std::type_index(typeid(M));
	type.direction = detail::MessageDirection::ClientToServer;
	type.channel = channel;
	type.codecId = codec.id ? codec.id : "";
	type.codecVersion = codec.version;
	if (!codec.write || !codec.read)
		return false;
	world.component<ClientMessages<M>>();
	auto read = codec.read;
	type.deliver = [read](flecs::world_t *w, flecs::entity_t client, BitStream &in, ReadContext &context)
	{
		FromClient<M> item;
		item.client = client;
		if (!read(item.message, in, context))
			return false;
		flecs::world(w).ensure<ClientMessages<M>>().received.push_back(std::move(item));
		return true;
	};
	type.clear = [](flecs::world_t *w)
	{
		if (auto *messages = flecs::world(w).try_get_mut<ClientMessages<M>>())
			messages->received.clear();
	};
	auto write = codec.write;
	type.write = [write](const void *message, BitStream &out, const WriteContext &context)
	{ write(*static_cast<const M *>(message), out, context); };
	return detail::RegisterMessage(world, std::move(type));
}

/// Declares a message the server sends and the client receives as ServerMessages<M>.
template <class M>
bool AddServerMessage(flecs::world &world, std::string_view name, Channel channel = Channel::Ordered, Codec<M> codec = DefaultCodec<M>())
{
	detail::MessageType type;
	type.name = std::string(name);
	type.type = std::type_index(typeid(M));
	type.direction = detail::MessageDirection::ServerToClient;
	type.channel = channel;
	type.codecId = codec.id ? codec.id : "";
	type.codecVersion = codec.version;
	if (!codec.write || !codec.read)
		return false;
	world.component<ServerMessages<M>>();
	auto read = codec.read;
	type.deliver = [read](flecs::world_t *w, flecs::entity_t, BitStream &in, ReadContext &context)
	{
		M message{};
		if (!read(message, in, context))
			return false;
		flecs::world(w).ensure<ServerMessages<M>>().received.push_back(std::move(message));
		return true;
	};
	type.clear = [](flecs::world_t *w)
	{
		if (auto *messages = flecs::world(w).try_get_mut<ServerMessages<M>>())
			messages->received.clear();
	};
	auto write = codec.write;
	type.write = [write](const void *message, BitStream &out, const WriteContext &context)
	{ write(*static_cast<const M *>(message), out, context); };
	return detail::RegisterMessage(world, std::move(type));
}

/// Server: encodes \a message for \a target now; it is sent by the next Send(), after that
/// pass's updates. \return false when M is not a registered server message, this world is not
/// a running server, or a Direct target is not an authorized client.
template <class M>
bool SendToClients(flecs::world &world, const M &message, ToClients target = ToClients::All())
{
	return detail::QueueServerMessage(world, std::type_index(typeid(M)), &message, target);
}

/// Client: encodes \a message now; it is sent to the server by the next Send(). \return false
/// when M is not a registered client message or the client is not authorized.
template <class M>
bool SendToServer(flecs::world &world, const M &message)
{
	return detail::QueueClientMessage(world, std::type_index(typeid(M)), &message);
}

/// Starts replicating \a world as a server over \a peer (started, accepting connections). The
/// peer must outlive the world or a Stop(). Freezes the registered components and messages.
RAK_DLL_EXPORT bool StartServer(flecs::world &world, RakPeerInterface &peer, ServerConfig config = {});
/// Starts receiving replication into \a world as a client over \a peer. Connect the peer
/// yourself; replication starts when the connection is accepted.
RAK_DLL_EXPORT bool StartClient(flecs::world &world, RakPeerInterface &peer, ClientConfig config = {});
/// Stops replication. Server: client entities are destroyed. Client: remote entities are
/// destroyed. Registrations are kept; Start again to resume.
RAK_DLL_EXPORT void Stop(flecs::world &world);
/// Drains the peer: connection lifecycle, replication records and messages. Run by the
/// module's OnLoad system; call it yourself only when not using world.progress().
RAK_DLL_EXPORT void Receive(flecs::world &world);
/// Server: advances ReplicationTick and replicates to every authorized client. Client: sends
/// acknowledgements and queued messages. Run by the module's OnStore system.
RAK_DLL_EXPORT void Send(flecs::world &world);
/// The hash peers compare in the handshake: registered components and messages, by name, with
/// their codec ids and versions. Zero before any registration.
RAK_DLL_EXPORT uint64_t ProtocolHash(flecs::world &world);
/// Server: counters for one client entity. Client: \a client is ignored.
RAK_DLL_EXPORT ReplicationStats GetStats(flecs::world &world, flecs::entity_t client = 0);
/// Client: the local entity for a server entity id, or 0.
RAK_DLL_EXPORT flecs::entity_t FindRemote(flecs::world &world, uint64_t serverEntity);
}
}
