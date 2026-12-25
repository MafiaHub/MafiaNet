// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication: type-erased values (any component through its Flecs type hooks) and the
// reflection codec, which encodes a value from its Flecs reflection data. Everything decoded here
// comes from a remote peer: a malformed value is refused, never asserted.

#include "ecs_internal.h"

#include <cstring>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
// -------------------------------------------------------------------------------------------
// Encoded, Scratch
// -------------------------------------------------------------------------------------------

Encoded Encoded::From(const BitStream &bits)
{
	Encoded encoded;
	encoded.bits = bits.GetNumberOfBitsUsed();
	encoded.bytes.assign(bits.GetData(), bits.GetData() + bits.GetNumberOfBytesUsed());
	return encoded;
}

Scratch::Scratch(const ValueType &type)
    : info(type.empty ? nullptr : type.info)
{
	if (!info || info->size <= 0)
	{
		return;
	}
	if (static_cast<std::size_t>(info->size) <= sizeof(inlined) && static_cast<std::size_t>(info->alignment) <= alignof(std::max_align_t))
	{
		pointer = inlined;
	}
	else
	{
		storage.resize((static_cast<std::size_t>(info->size) + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
		pointer = storage.data();
	}
	if (info->hooks.ctor)
	{
		info->hooks.ctor(pointer, 1, info);
	}
	else
	{
		std::memset(pointer, 0, static_cast<std::size_t>(info->size));
	}
}

bool Scratch::Assign(const void *source)
{
	if (!pointer || !source || (info->hooks.flags & ECS_TYPE_HOOK_COPY_ILLEGAL))
	{
		return false;
	}
	if (info->hooks.copy)
	{
		info->hooks.copy(pointer, source, 1, info);
	}
	else
	{
		std::memcpy(pointer, source, static_cast<std::size_t>(info->size));
	}
	return true;
}

Scratch::~Scratch()
{
	if (pointer && info->hooks.dtor)
	{
		info->hooks.dtor(pointer, 1, info);
	}
}

TypedScratch::TypedScratch(const ecs_type_info_t *typeInfo)
    : info(typeInfo)
{
	if (!info || info->size <= 0)
	{
		return;
	}
	storage.resize((static_cast<std::size_t>(info->size) + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
	pointer = storage.data();
	if (info->hooks.ctor)
	{
		info->hooks.ctor(pointer, 1, info);
	}
	else
	{
		std::memset(pointer, 0, static_cast<std::size_t>(info->size));
	}
}

TypedScratch::~TypedScratch()
{
	if (pointer && info->hooks.dtor)
	{
		info->hooks.dtor(pointer, 1, info);
	}
}

const EcsType *TypeOf(flecs::world_t *world, flecs::entity_t type)
{
	return type && ecs_is_alive(world, type) ? ecs_get(world, type, EcsType) : nullptr;
}

// The primitive kind a primitive, enum or bitmask is stored as; 0 for anything else.
ecs_primitive_kind_t ScalarKind(flecs::world_t *world, flecs::entity_t type)
{
	const EcsType *meta = TypeOf(world, type);
	if (!meta)
	{
		return static_cast<ecs_primitive_kind_t>(0);
	}
	switch (meta->kind)
	{
	case EcsPrimitiveType:
		return ecs_get(world, type, EcsPrimitive)->kind;
	case EcsEnumType:
	{
		const EcsEnum *e = ecs_get(world, type, EcsEnum);
		return e && e->underlying_type ? ScalarKind(world, e->underlying_type) : EcsI32;
	}
	case EcsBitmaskType:
		return EcsU32;
	default:
		return static_cast<ecs_primitive_kind_t>(0);
	}
}

namespace ecs_values_detail
{
// -------------------------------------------------------------------------------------------
// Reflection
// -------------------------------------------------------------------------------------------

constexpr int MaxDepth = 32;

uint64_t Mix(uint64_t hash, const void *data, std::size_t size)
{
	const auto *bytes = static_cast<const unsigned char *>(data);
	for (std::size_t i = 0; i < size; ++i)
	{
		hash ^= bytes[i];
		hash *= 1'099'511'628'211ull;
	}
	return hash;
}

uint64_t Mix(uint64_t hash, uint64_t value)
{
	return Mix(hash, &value, sizeof(value));
}

uint64_t Mix(uint64_t hash, const char *text)
{
	const std::size_t size = text ? std::strlen(text) : 0;
	return Mix(Mix(hash, size), text, size);
}

std::string NameOf(flecs::world_t *world, flecs::entity_t type)
{
	if (const char *symbol = ecs_get_symbol(world, type))
	{
		return symbol;
	}
	return std::string(flecs::entity(world, type).path().c_str());
}

ecs_size_t SizeOf(flecs::world_t *world, flecs::entity_t type)
{
	const ecs_type_info_t *info = ecs_get_type_info(world, type);
	return info ? info->size : 0;
}

const ecs_member_t *Members(flecs::world_t *world, flecs::entity_t type, int32_t &count)
{
	const EcsStruct *st = ecs_get(world, type, EcsStruct);
	count = st ? ecs_vec_count(&st->members) : 0;
	return st ? ecs_vec_first_t(&st->members, ecs_member_t) : nullptr;
}

// Whether an opaque type can assign a decoded scalar of this kind.
bool CanAssign(const EcsOpaque &opaque, ecs_primitive_kind_t kind)
{
	switch (kind)
	{
	case EcsBool:
		return opaque.assign_bool != nullptr;
	case EcsChar:
		return opaque.assign_char != nullptr;
	case EcsByte:
	case EcsU8:
	case EcsU16:
	case EcsU32:
	case EcsU64:
	case EcsUPtr:
		return opaque.assign_uint != nullptr;
	case EcsI8:
	case EcsI16:
	case EcsI32:
	case EcsI64:
	case EcsIPtr:
		return opaque.assign_int != nullptr;
	case EcsF32:
	case EcsF64:
		return opaque.assign_float != nullptr;
	case EcsString:
		return opaque.assign_string != nullptr;
	case EcsEntity:
		return opaque.assign_entity != nullptr;
	case EcsId:
		return opaque.assign_id != nullptr;
	}
	return false;
}

// Validates that \a type can be carried and hashes its layout.
bool Layout(flecs::world_t *world, flecs::entity_t type, uint64_t &hash, std::string &error, int depth, bool underOpaque)
{
	const std::string name = NameOf(world, type);
	if (depth > MaxDepth)
	{
		error = name + ": reflection nested too deep";
		return false;
	}
	const EcsType *meta = TypeOf(world, type);
	if (!meta)
	{
		error = name + ": no reflection data (describe it with .member<>() or set an ecs::Codec)";
		return false;
	}
	hash = Mix(hash, static_cast<uint64_t>(meta->kind));
	switch (meta->kind)
	{
	case EcsPrimitiveType:
	case EcsEnumType:
	case EcsBitmaskType:
		hash = Mix(hash, static_cast<uint64_t>(ScalarKind(world, type)));
		return true;
	case EcsStructType:
	{
		int32_t count = 0;
		const ecs_member_t *members = Members(world, type, count);
		hash = Mix(hash, static_cast<uint64_t>(count));
		for (int32_t i = 0; i < count; ++i)
		{
			hash = Mix(hash, members[i].name);
			hash = Mix(hash, static_cast<uint64_t>(members[i].count));
			if (!Layout(world, members[i].type, hash, error, depth + 1, false))
			{
				return false;
			}
		}
		return true;
	}
	case EcsArrayType:
	{
		const EcsArray *array = ecs_get(world, type, EcsArray);
		hash = Mix(hash, static_cast<uint64_t>(array->count));
		return Layout(world, array->type, hash, error, depth + 1, false);
	}
	case EcsVectorType:
		if (!underOpaque)
		{
			error = name + ": flecs vector members are not supported; use std::vector with ecs::ReflectVector<T>()";
			return false;
		}
		return Layout(world, ecs_get(world, type, EcsVector)->type, hash, error, depth + 1, false);
	case EcsOpaqueType:
	{
		const EcsOpaque *opaque = ecs_get(world, type, EcsOpaque);
		const EcsType *as = TypeOf(world, opaque->as_type);
		if (!opaque->serialize || !as)
		{
			error = name + ": opaque type without a serializer or an as_type";
			return false;
		}
		bool decodable = false;
		switch (as->kind)
		{
		case EcsPrimitiveType:
		case EcsEnumType:
		case EcsBitmaskType:
			decodable = CanAssign(*opaque, ScalarKind(world, opaque->as_type));
			break;
		case EcsVectorType:
		case EcsArrayType:
			decodable = opaque->ensure_element != nullptr;
			break;
		case EcsStructType:
			decodable = opaque->ensure_member != nullptr;
			break;
		default:
			break;
		}
		if (!decodable)
		{
			error = name + ": opaque type that cannot be assigned what it serializes";
			return false;
		}
		return Layout(world, opaque->as_type, hash, error, depth + 1, true);
	}
	default:
		error = name + ": unsupported reflection kind";
		return false;
	}
}

// --- Scalars ---

void EncodeScalar(ecs_primitive_kind_t kind, const void *p, BitStream &out, const WriteContext &context)
{
	switch (kind)
	{
	case EcsBool:
		out.Write(*static_cast<const bool *>(p));
		return;
	case EcsChar:
	case EcsByte:
	case EcsU8:
	case EcsI8:
		out.Write(*static_cast<const uint8_t *>(p));
		return;
	case EcsU16:
	case EcsI16:
		out.Write(*static_cast<const uint16_t *>(p));
		return;
	case EcsU32:
	case EcsI32:
		out.Write(*static_cast<const uint32_t *>(p));
		return;
	case EcsU64:
	case EcsI64:
	case EcsId:
		out.Write(*static_cast<const uint64_t *>(p));
		return;
	case EcsUPtr:
	case EcsIPtr:
		out.Write(static_cast<uint64_t>(*static_cast<const uintptr_t *>(p)));
		return;
	case EcsF32:
		out.Write(*static_cast<const float *>(p));
		return;
	case EcsF64:
		out.Write(*static_cast<const double *>(p));
		return;
	case EcsString:
	{
		const char *text = *static_cast<const char *const *>(p);
		if (!text)
		{
			WriteVarUInt(out, 0); // null
			return;
		}
		const std::size_t size = std::strlen(text);
		WriteVarUInt(out, size + 1);
		out.Write(text, static_cast<unsigned int>(size));
		return;
	}
	case EcsEntity:
		WriteEntity(out, *static_cast<const ecs_entity_t *>(p), context);
		return;
	}
}

// A decoded scalar, before it is stored in place or assigned to an opaque type.
struct Scalar
{
	uint64_t u = 0;
	int64_t i = 0;
	double f = 0;
	bool b = false;
	char c = 0;
	bool null = false;
	std::string text;
};

bool DecodeScalar(ecs_primitive_kind_t kind, Scalar &s, BitStream &in, ReadContext &context)
{
	switch (kind)
	{
	case EcsBool:
		return in.Read(s.b);
	case EcsChar:
	{
		uint8_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.c = static_cast<char>(v);
		s.u = v;
		return true;
	}
	case EcsByte:
	case EcsU8:
	{
		uint8_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.u = v;
		return true;
	}
	case EcsI8:
	{
		int8_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.i = v;
		return true;
	}
	case EcsU16:
	{
		uint16_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.u = v;
		return true;
	}
	case EcsI16:
	{
		int16_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.i = v;
		return true;
	}
	case EcsU32:
	{
		uint32_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.u = v;
		return true;
	}
	case EcsI32:
	{
		int32_t v;
		if (!in.Read(v))
		{
			return false;
		}
		s.i = v;
		return true;
	}
	case EcsU64:
	case EcsUPtr:
	case EcsId:
		return in.Read(s.u);
	case EcsI64:
	case EcsIPtr:
		return in.Read(s.i);
	case EcsF32:
	{
		float v;
		if (!in.Read(v))
		{
			return false;
		}
		s.f = v;
		return true;
	}
	case EcsF64:
		return in.Read(s.f);
	case EcsString:
	{
		uint64_t size;
		if (!ReadVarUInt(in, size))
		{
			return false;
		}
		if (size == 0)
		{
			s.null = true;
			return true;
		}
		--size;
		if (size > MaxStringLength || size * 8 > in.GetNumberOfUnreadBits())
		{
			return false;
		}
		s.text.resize(static_cast<std::size_t>(size));
		return size == 0 || in.Read(&s.text[0], static_cast<unsigned int>(size));
	}
	case EcsEntity:
	{
		flecs::entity_t entity = 0;
		if (!ReadEntity(in, context, entity))
		{
			return false;
		}
		s.u = entity;
		return true;
	}
	}
	return false;
}

void StoreScalar(ecs_primitive_kind_t kind, const Scalar &s, void *p)
{
	switch (kind)
	{
	case EcsBool:
		*static_cast<bool *>(p) = s.b;
		return;
	case EcsChar:
		*static_cast<char *>(p) = s.c;
		return;
	case EcsByte:
	case EcsU8:
		*static_cast<uint8_t *>(p) = static_cast<uint8_t>(s.u);
		return;
	case EcsI8:
		*static_cast<int8_t *>(p) = static_cast<int8_t>(s.i);
		return;
	case EcsU16:
		*static_cast<uint16_t *>(p) = static_cast<uint16_t>(s.u);
		return;
	case EcsI16:
		*static_cast<int16_t *>(p) = static_cast<int16_t>(s.i);
		return;
	case EcsU32:
		*static_cast<uint32_t *>(p) = static_cast<uint32_t>(s.u);
		return;
	case EcsI32:
		*static_cast<int32_t *>(p) = static_cast<int32_t>(s.i);
		return;
	case EcsU64:
	case EcsId:
	case EcsEntity:
		*static_cast<uint64_t *>(p) = s.u;
		return;
	case EcsUPtr:
		*static_cast<uintptr_t *>(p) = static_cast<uintptr_t>(s.u);
		return;
	case EcsI64:
		*static_cast<int64_t *>(p) = s.i;
		return;
	case EcsIPtr:
		*static_cast<intptr_t *>(p) = static_cast<intptr_t>(s.i);
		return;
	case EcsF32:
		*static_cast<float *>(p) = static_cast<float>(s.f);
		return;
	case EcsF64:
		*static_cast<double *>(p) = s.f;
		return;
	case EcsString:
	{
		char **slot = static_cast<char **>(p);
		ecs_os_free(*slot);
		*slot = s.null ? nullptr : ecs_os_strdup(s.text.c_str());
		return;
	}
	}
}

void AssignScalar(flecs::world_t *world, const EcsOpaque &opaque, ecs_primitive_kind_t kind, const Scalar &s, void *p)
{
	switch (kind)
	{
	case EcsBool:
		opaque.assign_bool(p, s.b);
		return;
	case EcsChar:
		opaque.assign_char(p, s.c);
		return;
	case EcsByte:
	case EcsU8:
	case EcsU16:
	case EcsU32:
	case EcsU64:
	case EcsUPtr:
		opaque.assign_uint(p, s.u);
		return;
	case EcsI8:
	case EcsI16:
	case EcsI32:
	case EcsI64:
	case EcsIPtr:
		opaque.assign_int(p, s.i);
		return;
	case EcsF32:
	case EcsF64:
		opaque.assign_float(p, s.f);
		return;
	case EcsString:
		if (s.null && opaque.assign_null)
		{
			opaque.assign_null(p);
		}
		else
		{
			opaque.assign_string(p, s.text.c_str());
		}
		return;
	case EcsEntity:
		opaque.assign_entity(p, world, s.u);
		return;
	case EcsId:
		opaque.assign_id(p, world, s.u);
		return;
	}
}

// --- Values ---

bool Encode(flecs::world_t *world, flecs::entity_t type, const void *p, BitStream &out, const WriteContext &context, int depth);

struct OpaqueWriter
{
	flecs::world_t *world;
	const WriteContext *context;
	BitStream data;
	uint64_t count = 0;
	// Struct-shaped opaque types: the members of the as_type, and the member being written.
	const ecs_member_t *members = nullptr;
	int32_t memberCount = 0;
	int64_t member = -1;
	int depth = 0;
	bool ok = true;
};

int OpaqueValue(const ecs_serializer_t *ser, ecs_entity_t type, const void *value)
{
	auto &writer = *static_cast<OpaqueWriter *>(ser->ctx);
	if (writer.members)
	{
		if (writer.member < 0)
		{
			writer.ok = false;
			return -1;
		}
		WriteVarUInt(writer.data, static_cast<uint64_t>(writer.member));
		writer.member = -1;
	}
	if (!Encode(writer.world, type, value, writer.data, *writer.context, writer.depth + 1))
	{
		writer.ok = false;
		return -1;
	}
	++writer.count;
	return 0;
}

int OpaqueMember(const ecs_serializer_t *ser, const char *name)
{
	auto &writer = *static_cast<OpaqueWriter *>(ser->ctx);
	writer.member = -1;
	for (int32_t i = 0; i < writer.memberCount; ++i)
	{
		if (name && writer.members[i].name && std::strcmp(name, writer.members[i].name) == 0)
		{
			writer.member = i;
		}
	}
	return writer.member < 0 ? -1 : 0;
}

bool Encode(flecs::world_t *world, flecs::entity_t type, const void *p, BitStream &out, const WriteContext &context, int depth)
{
	const EcsType *meta = TypeOf(world, type);
	if (!meta || depth > MaxDepth)
	{
		return false;
	}
	const auto *bytes = static_cast<const unsigned char *>(p);
	switch (meta->kind)
	{
	case EcsPrimitiveType:
	case EcsEnumType:
	case EcsBitmaskType:
		EncodeScalar(ScalarKind(world, type), p, out, context);
		return true;
	case EcsStructType:
	{
		int32_t count = 0;
		const ecs_member_t *members = Members(world, type, count);
		for (int32_t m = 0; m < count; ++m)
		{
			const int32_t elements = members[m].count > 1 ? members[m].count : 1;
			const ecs_size_t size = members[m].size / elements; // Flecs keeps the member's whole size
			for (int32_t e = 0; e < elements; ++e)
			{
				if (!Encode(world, members[m].type, bytes + members[m].offset + e * size, out, context, depth + 1))
				{
					return false;
				}
			}
		}
		return true;
	}
	case EcsArrayType:
	{
		const EcsArray *array = ecs_get(world, type, EcsArray);
		const ecs_size_t size = SizeOf(world, array->type);
		for (int32_t e = 0; e < array->count; ++e)
		{
			if (!Encode(world, array->type, bytes + e * size, out, context, depth + 1))
			{
				return false;
			}
		}
		return true;
	}
	case EcsOpaqueType:
	{
		const EcsOpaque *opaque = ecs_get(world, type, EcsOpaque);
		OpaqueWriter writer;
		writer.world = world;
		writer.context = &context;
		writer.depth = depth;
		const EcsType *as = TypeOf(world, opaque->as_type);
		if (as && as->kind == EcsStructType)
		{
			writer.members = Members(world, opaque->as_type, writer.memberCount);
		}
		ecs_serializer_t ser{};
		ser.value_ = &OpaqueValue;
		ser.member_ = &OpaqueMember;
		ser.world = world;
		ser.ctx = &writer;
		if (opaque->serialize(&ser, p) != 0 || !writer.ok)
		{
			return false;
		}
		WriteVarUInt(out, writer.count);
		AppendStream(out, writer.data);
		return true;
	}
	default:
		return false;
	}
}

bool Decode(flecs::world_t *world, flecs::entity_t type, void *p, BitStream &in, ReadContext &context, int depth)
{
	const EcsType *meta = TypeOf(world, type);
	if (!meta || depth > MaxDepth)
	{
		return false;
	}
	auto *bytes = static_cast<unsigned char *>(p);
	switch (meta->kind)
	{
	case EcsPrimitiveType:
	case EcsEnumType:
	case EcsBitmaskType:
	{
		const ecs_primitive_kind_t kind = ScalarKind(world, type);
		Scalar s;
		if (!DecodeScalar(kind, s, in, context))
		{
			return false;
		}
		StoreScalar(kind, s, p);
		return true;
	}
	case EcsStructType:
	{
		int32_t count = 0;
		const ecs_member_t *members = Members(world, type, count);
		for (int32_t m = 0; m < count; ++m)
		{
			const int32_t elements = members[m].count > 1 ? members[m].count : 1;
			const ecs_size_t size = members[m].size / elements; // Flecs keeps the member's whole size
			for (int32_t e = 0; e < elements; ++e)
			{
				if (!Decode(world, members[m].type, bytes + members[m].offset + e * size, in, context, depth + 1))
				{
					return false;
				}
			}
		}
		return true;
	}
	case EcsArrayType:
	{
		const EcsArray *array = ecs_get(world, type, EcsArray);
		const ecs_size_t size = SizeOf(world, array->type);
		for (int32_t e = 0; e < array->count; ++e)
		{
			if (!Decode(world, array->type, bytes + e * size, in, context, depth + 1))
			{
				return false;
			}
		}
		return true;
	}
	case EcsOpaqueType:
	{
		const EcsOpaque *opaque = ecs_get(world, type, EcsOpaque);
		const EcsType *as = TypeOf(world, opaque->as_type);
		uint64_t count;
		if (!as || !ReadVarUInt(in, count))
		{
			return false;
		}
		switch (as->kind)
		{
		case EcsPrimitiveType:
		case EcsEnumType:
		case EcsBitmaskType:
		{
			if (count != 1)
			{
				return false;
			}
			const ecs_primitive_kind_t kind = ScalarKind(world, opaque->as_type);
			Scalar s;
			if (!CanAssign(*opaque, kind) || !DecodeScalar(kind, s, in, context))
			{
				return false;
			}
			AssignScalar(world, *opaque, kind, s, p);
			return true;
		}
		case EcsVectorType:
		case EcsArrayType:
		{
			const flecs::entity_t element = as->kind == EcsVectorType ? ecs_get(world, opaque->as_type, EcsVector)->type : ecs_get(world, opaque->as_type, EcsArray)->type;
			if (count > MaxCollectionLength || !opaque->ensure_element)
			{
				return false;
			}
			if (opaque->resize)
			{
				opaque->resize(p, static_cast<size_t>(count));
			}
			else if (opaque->clear)
			{
				opaque->clear(p);
			}
			for (uint64_t e = 0; e < count; ++e)
			{
				void *slot = opaque->ensure_element(p, static_cast<size_t>(e));
				if (!slot || !Decode(world, element, slot, in, context, depth + 1))
				{
					return false;
				}
			}
			return true;
		}
		case EcsStructType:
		{
			int32_t memberCount = 0;
			const ecs_member_t *members = Members(world, opaque->as_type, memberCount);
			if (count > static_cast<uint64_t>(memberCount) || !opaque->ensure_member)
			{
				return false;
			}
			for (uint64_t i = 0; i < count; ++i)
			{
				uint64_t index;
				if (!ReadVarUInt(in, index) || index >= static_cast<uint64_t>(memberCount))
				{
					return false;
				}
				void *slot = opaque->ensure_member(p, members[index].name);
				if (!slot || !Decode(world, members[index].type, slot, in, context, depth + 1))
				{
					return false;
				}
			}
			return true;
		}
		default:
			return false;
		}
	}
	default:
		return false;
	}
}
} // namespace ecs_values_detail

using namespace ecs_values_detail;

// -------------------------------------------------------------------------------------------
// Type-erased components
// -------------------------------------------------------------------------------------------

bool EncodeReflected(flecs::world_t *world, flecs::entity_t type, const void *value, BitStream &out, const WriteContext &context)
{
	return Encode(world, type, value, out, context, 0);
}

bool DecodeReflected(flecs::world_t *world, flecs::entity_t type, void *value, BitStream &in, ReadContext &context)
{
	return Decode(world, type, value, in, context, 0);
}

bool ReflectedLayout(flecs::world_t *world, flecs::entity_t type, uint64_t &hash, std::string &error, bool underOpaque)
{
	return Layout(world, type, hash, error, 0, underOpaque);
}

uint64_t MixHash(uint64_t hash, uint64_t value)
{
	return Mix(hash, value);
}

uint64_t MixHash(uint64_t hash, const char *text)
{
	return Mix(hash, text);
}

bool ResolveValueType(flecs::world_t *world, flecs::entity_t type, ValueType &out, std::string &error)
{
	out.id = type;
	out.world = world;
	out.name = NameOf(world, type);
	// The wire name is the C++ name, and every compiler spells an anonymous namespace its own way
	// ("(anonymous namespace)", "{anonymous}", "`anonymous namespace'"): peers built by different
	// compilers would never agree. Anonymous namespaces are forbidden in protocol types.
	if (out.name.find("anonymous") != std::string::npos)
	{
		error = out.name + ": a protocol type in an anonymous namespace has no stable wire name; declare it in a named namespace";
		return false;
	}
	out.info = ecs_get_type_info(world, type);
	out.empty = !out.info || out.info->size <= 0;
	if (const Codec *codec = flecs::entity(world, type).try_get<Codec>())
	{
		if (out.empty || !codec->write || !codec->read)
		{
			error = out.name + ": an ecs::Codec needs a component with a value and both functions";
			return false;
		}
		out.codecWrite = codec->write;
		out.codecRead = codec->read;
		out.codecId = codec->id;
		out.codecVersion = codec->version;
	}
	else if (out.empty)
	{
		out.codecId = "empty";
		out.codecVersion = 1;
		return true;
	}
	else
	{
		out.codecId = "lanes";
		out.codecVersion = 1;
	}
	return BuildLanes(world, out, error);
}

void EncodeComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, BitStream &out, const WriteContext &context)
{
	if (type.empty)
	{
		return;
	}
	if (const void *value = ecs_get_id(world, entity, type.id))
	{
		WriteValue(type, value, out, context);
	}
}

Encoded EncodeComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, const WriteContext &context)
{
	BitStream bits;
	EncodeComponent(world, entity, type, bits, context);
	return Encoded::From(bits);
}

void SetComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, const void *value)
{
	if (type.empty)
	{
		ecs_add_id(world, entity, type.id);
	}
	else
	{
		ecs_set_id(world, entity, type.id, static_cast<size_t>(type.info->size), value);
	}
}

bool ApplyComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, BitStream &in, ReadContext &context)
{
	if (type.empty)
	{
		ecs_add_id(world, entity, type.id);
		return true;
	}
	Scratch value(type);
	if (!ReadValue(type, value.Get(), in, context))
	{
		return false;
	}
	SetComponent(world, entity, type, value.Get());
	return true;
}
} // namespace detail
} // namespace ecs
} // namespace MafiaNet
