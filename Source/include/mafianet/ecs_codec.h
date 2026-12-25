// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs_codec.h
/// \brief ECS replication: how a value travels. By default from the type's Flecs reflection; the
/// Codec trait overrides it. Part of mafianet/ecs.h.

#pragma once

#include "mafianet/archive.h"
#include "mafianet/bit_stream.h"
#include "mafianet/export.h"

#include <flecs.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
struct State;
struct ClientSide;
struct ServerSide;
struct TokenTable;
} // namespace detail
class ReadContext;

namespace detail
{
const TokenTable *TokensOf(const ReadContext &context);
RAK_DLL_EXPORT void WriteVarUInt(BitStream &out, uint64_t value);
RAK_DLL_EXPORT bool ReadVarUInt(BitStream &in, uint64_t &value);
// A network id travelling alone (ecs::NetworkId::value): its index, and its generation when it has
// one. False for what is no id.
RAK_DLL_EXPORT void WriteNetworkId(BitStream &out, uint64_t id);
RAK_DLL_EXPORT bool ReadNetworkId(BitStream &in, uint64_t &id);
} // namespace detail

/// Handed to a codec's write function.
struct WriteContext
{
	flecs::world_t *world = nullptr;
	uint32_t tick = 0;
	detail::TokenTable *tokens = nullptr; // ecs::Token strings' ids (internal)
};

/// Handed to a codec's read function on the receiving peer.
class RAK_DLL_EXPORT ReadContext
{
public:
	/// The local entity for a network id written with WriteEntity() (0 for 0). A client creates
	/// an empty placeholder for an entity it has not received yet, which becomes the replicated
	/// entity when it is spawned. On a server (client messages and writes) the id must name a live
	/// replicated entity, otherwise 0: an id whose entity is gone names nothing, whoever has its
	/// index now.
	flecs::entity_t MapEntity(uint64_t networkId);
	flecs::world_t *world = nullptr;
	uint32_t tick = 0;

private:
	friend struct detail::State;
	friend const detail::TokenTable *detail::TokensOf(const ReadContext &context);
	detail::ClientSide *client = nullptr;
	detail::ServerSide *server = nullptr;
	bool lookup = false; // maps to entities that exist only (values presented again later)
};

/// Writes an entity reference as its network id (ecs::NetworkId on a server, ecs::Remote's id on a
/// client; 0 for an entity the other peer cannot name). Reflected flecs::entity_t members are
/// written this way automatically.
RAK_DLL_EXPORT void WriteEntity(BitStream &out, flecs::entity_t entity, const WriteContext &context);

/// Reads an entity reference written with WriteEntity() and maps it to a local entity.
inline bool ReadEntity(BitStream &in, ReadContext &context, flecs::entity_t &entity)
{
	uint64_t id;
	if (!detail::ReadNetworkId(in, id))
	{
		return false;
	}
	entity = id ? context.MapEntity(id) : 0;
	return true;
}

/// Trait, on a component (or message) entity: encodes the type by hand instead of from its Flecs
/// reflection. \a id and \a version are part of the protocol hash: change the version whenever
/// the encoding changes. A read function must return false on malformed input (never assert):
/// it reads what a remote peer sent. It reads into a default-constructed value.
///
/// \code
/// world.component<Health>().set(ecs::Replicate{}).set(ecs::Codec::Archive<Health>());
/// \endcode
struct Codec
{
	std::function<void(const void *value, BitStream &out, const WriteContext &context)> write;
	std::function<bool(void *value, BitStream &in, ReadContext &context)> read;
	std::string id = "custom";
	uint16_t version = 1;

	/// A codec from typed functions (lambdas welcome):
	/// write(const T &, BitStream &, const WriteContext &), read(T &, BitStream &, ReadContext &) -> bool.
	template <class T, class Write, class Read>
	static Codec Of(Write write, Read read, std::string id, uint16_t version = 1)
	{
		Codec codec;
		codec.write = [write](const void *value, BitStream &out, const WriteContext &context)
		{ write(*static_cast<const T *>(value), out, context); };
		codec.read = [read](void *value, BitStream &in, ReadContext &context) -> bool
		{ return read(*static_cast<T *>(value), in, context); };
		codec.id = std::move(id);
		codec.version = version;
		return codec;
	}

	/// The type's serialize(Ar &) through WriteArchive / ReadArchive.
	template <class T>
	static Codec Archive(uint16_t version = 1)
	{
		static_assert(HasSerialize<T, ReadArchive>::value, "MafiaNet::ecs::Codec::Archive needs T::serialize(Ar &)");
		return Of<T>([](const T &value, BitStream &out, const WriteContext &)
		             { WriteArchive(out) & value; },
		             [](T &value, BitStream &in, ReadContext &)
		             {
			             ReadArchive archive(in);
			             archive & value;
			             return archive.Good();
		             },
		             "archive", version);
	}

	/// The raw bytes of a trivially copyable type (same layout and endianness on both peers).
	template <class T>
	static Codec Bytes(uint16_t version = 1)
	{
		static_assert(std::is_trivially_copyable_v<T>, "MafiaNet::ecs::Codec::Bytes needs a trivially copyable T");
		return Of<T>([](const T &value, BitStream &out, const WriteContext &)
		             {
			             unsigned char bytes[sizeof(T)];
			             std::memcpy(bytes, &value, sizeof(T));
			             out.WriteAlignedBytes(bytes, sizeof(T)); },
		             [](T &value, BitStream &in, ReadContext &)
		             {
			             unsigned char bytes[sizeof(T)];
			             if (!in.ReadAlignedBytes(bytes, sizeof(T)))
			             {
				             return false;
			             }
			             std::memcpy(&value, bytes, sizeof(T));
			             return true;
		             },
		             "bytes", version);
	}
};

namespace detail
{
// Opaque callbacks with the exact C signatures Flecs calls them through (the typed C++ opaque
// builder casts function pointers, which -fsanitize=function reports).
template <class T>
struct VectorReflection
{
	static int Serialize(const ecs_serializer_t *s, const void *data)
	{
		for (const T &element : *static_cast<const std::vector<T> *>(data))
		{
			if (s->value(element) != 0)
			{
				return -1;
			}
		}
		return 0;
	}

	static size_t Count(const void *data) { return static_cast<const std::vector<T> *>(data)->size(); }

	static void Resize(void *data, size_t size) { static_cast<std::vector<T> *>(data)->resize(size); }

	static void *EnsureElement(void *data, size_t element)
	{
		auto &vector = *static_cast<std::vector<T> *>(data);
		if (vector.size() <= element)
		{
			vector.resize(element + 1);
		}
		return &vector[element];
	}
};
} // namespace detail

/// Registers Flecs reflection for std::vector<T> (an opaque collection of T), so components with
/// std::vector<T> members replicate from their reflection. T needs reflection itself.
/// std::string is registered by the Replication module.
template <class T>
void ReflectVector(flecs::world &world)
{
	ecs_opaque_desc_t desc{};
	desc.entity = world.component<std::vector<T>>().id();
	desc.type.as_type = world.vector<T>().id();
	desc.type.serialize = &detail::VectorReflection<T>::Serialize;
	desc.type.count = &detail::VectorReflection<T>::Count;
	desc.type.resize = &detail::VectorReflection<T>::Resize;
	desc.type.ensure_element = &detail::VectorReflection<T>::EnsureElement;
	ecs_opaque_init(world.c_ptr(), &desc);
}
} // namespace ecs
} // namespace MafiaNet
