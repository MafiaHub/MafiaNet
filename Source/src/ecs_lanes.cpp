// Copyright (c) 2026, MafiaHub. MIT license.
//
// ECS replication: values as lanes. A replicated type is flattened from its Flecs reflection into
// a list of integer lanes (quantized where its traits say so) plus blob lanes for what has no
// fixed shape (strings, collections, opaque types, hand-written codecs). Lanes are written in full
// (absolute) or against a baseline (delta: a changed bit per lane, then a short difference), the
// way Gaffer's snapshot compression, Unity Netcode and Unreal's Iris do it. Everything read here
// comes from a remote peer: malformed input is refused, never asserted.

#include "ecs_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
// -------------------------------------------------------------------------------------------
// Bit codes
// -------------------------------------------------------------------------------------------

bool ReadEncoded(BitStream &in, BitSize_t bits, Encoded &out)
{
	if (bits > in.GetNumberOfUnreadBits())
	{
		return false;
	}
	out.bits = bits;
	out.bytes.assign((bits + 7) / 8, 0);
	return bits == 0 || in.ReadBits(out.bytes.data(), bits, false);
}

void WriteBitsU(BitStream &out, uint64_t value, unsigned bits)
{
	if (bits == 0)
	{
		return;
	}
	unsigned char bytes[8];
	for (unsigned i = 0; i < 8; ++i)
	{
		bytes[i] = static_cast<unsigned char>(value >> (8 * i));
	}
	out.WriteBits(bytes, bits, true);
}

bool ReadBitsU(BitStream &in, uint64_t &value, unsigned bits)
{
	value = 0;
	if (bits == 0)
	{
		return true;
	}
	if (bits > 64 || in.GetNumberOfUnreadBits() < bits)
	{
		return false;
	}
	unsigned char bytes[8] = {};
	if (!in.ReadBits(bytes, bits, true))
	{
		return false;
	}
	for (unsigned i = 0; i < 8; ++i)
	{
		value |= static_cast<uint64_t>(bytes[i]) << (8 * i);
	}
	if (bits < 64)
	{
		value &= (uint64_t(1) << bits) - 1;
	}
	return true;
}

namespace ecs_lanes_detail
{
// A unary prefix choosing one of the widths, then the value in that width.
template <std::size_t N>
void WriteTiered(BitStream &out, uint64_t value, const unsigned (&widths)[N])
{
	for (std::size_t i = 0; i < N; ++i)
	{
		const bool last = i + 1 == N;
		if (last || value < (uint64_t(1) << widths[i]))
		{
			for (std::size_t p = 0; p < i; ++p)
			{
				out.Write1();
			}
			if (!last)
			{
				out.Write0();
			}
			WriteBitsU(out, value, widths[i]);
			return;
		}
	}
}

template <std::size_t N>
bool ReadTiered(BitStream &in, uint64_t &value, const unsigned (&widths)[N])
{
	std::size_t tier = 0;
	while (tier + 1 < N)
	{
		bool one;
		if (!in.Read(one))
		{
			return false;
		}
		if (!one)
		{
			break;
		}
		++tier;
	}
	return ReadBitsU(in, value, widths[tier]);
}

constexpr unsigned VarWidths[] = {4, 8, 16, 32, 64};
constexpr unsigned GapWidths[] = {3, 6, 10, 32};
constexpr unsigned DeltaWidths[] = {4, 8, 12, 64}; // the last tier carries the value itself
// An origin age plus one (0: none). An owner a few ticks away fits the first tier: a byte.
constexpr unsigned OriginWidths[] = {7, 11, 20, 37};

uint64_t OriginCode(int64_t age)
{
	return age < 0 ? 0 : std::min<uint64_t>(static_cast<uint64_t>(age), MaxOriginAge) + 1;
}
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

void WriteVarBits(BitStream &out, uint64_t value)
{
	WriteTiered(out, value, VarWidths);
}

bool ReadVarBits(BitStream &in, uint64_t &value)
{
	return ReadTiered(in, value, VarWidths);
}

void WriteOriginAge(BitStream &out, int64_t age)
{
	WriteTiered(out, OriginCode(age), OriginWidths);
}

bool ReadOriginAge(BitStream &in, int64_t &age)
{
	uint64_t code;
	if (!ReadTiered(in, code, OriginWidths) || code > MaxOriginAge + 1)
	{
		return false;
	}
	age = static_cast<int64_t>(code) - 1;
	return true;
}

unsigned OriginAgeBits(int64_t age)
{
	const uint64_t code = OriginCode(age);
	const unsigned count = sizeof(OriginWidths) / sizeof(OriginWidths[0]);
	for (unsigned i = 0; i + 1 < count; ++i)
	{
		if (code < (uint64_t(1) << OriginWidths[i]))
		{
			return i + 1 + OriginWidths[i];
		}
	}
	return count - 1 + OriginWidths[count - 1];
}

void WriteNetworkId(BitStream &out, uint64_t id)
{
	const NetworkId parts{id};
	WriteVarBits(out, parts.Index());
	out.Write(parts.Generation() != 0);
	if (parts.Generation())
	{
		WriteVarBits(out, parts.Generation());
	}
}

bool ReadNetworkId(BitStream &in, uint64_t &id)
{
	uint64_t index, generation = 0;
	bool recycled;
	if (!ReadVarBits(in, index) || index > 0xffffffffull || !in.Read(recycled))
	{
		return false;
	}
	if (recycled && (!ReadVarBits(in, generation) || generation == 0 || generation > NetworkId::MaxGeneration))
	{
		return false;
	}
	id = NetworkId::Of(static_cast<uint32_t>(index), static_cast<uint32_t>(generation)).value;
	return true;
}

void WriteGap(BitStream &out, uint64_t gap)
{
	WriteTiered(out, gap, GapWidths);
}

bool ReadGap(BitStream &in, uint64_t &gap)
{
	return ReadTiered(in, gap, GapWidths);
}

void FastBitWriter::Gap(uint64_t gap)
{
	const unsigned count = sizeof(GapWidths) / sizeof(GapWidths[0]);
	for (unsigned i = 0; i < count; ++i)
	{
		const bool last = i + 1 == count;
		if (last || gap < (uint64_t(1) << GapWidths[i]))
		{
			for (unsigned p = 0; p < i; ++p)
			{
				Bit(true);
			}
			if (!last)
			{
				Bit(false);
			}
			Value(gap, GapWidths[i]);
			return;
		}
	}
}

unsigned BitsFor(uint64_t maxValue)
{
	unsigned bits = 0;
	while (bits < 64 && (maxValue >> bits) != 0)
	{
		++bits;
	}
	return bits;
}

namespace ecs_lanes_detail
{
// -------------------------------------------------------------------------------------------
// Building lanes
// -------------------------------------------------------------------------------------------

constexpr int MaxDepth = 32;

const EcsType *MetaOf(flecs::world_t *world, flecs::entity_t type)
{
	return type && ecs_is_alive(world, type) ? ecs_get(world, type, EcsType) : nullptr;
}

ecs_primitive_kind_t PrimitiveOf(flecs::world_t *world, flecs::entity_t type)
{
	const EcsType *meta = MetaOf(world, type);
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
		return e && e->underlying_type ? PrimitiveOf(world, e->underlying_type) : EcsI32;
	}
	case EcsBitmaskType:
		return EcsU32;
	default:
		return static_cast<ecs_primitive_kind_t>(0);
	}
}

const Quantize *QuantizeOf(flecs::world_t *world, flecs::entity_t entity)
{
	return entity && ecs_is_alive(world, entity) ? flecs::entity(world, entity).try_get<Quantize>() : nullptr;
}

// The element type of an opaque collection that can be framed element by element (a
// std::vector registered with ecs::ReflectVector), else 0.
flecs::entity_t VectorElementOf(flecs::world_t *world, flecs::entity_t type)
{
	const EcsType *meta = MetaOf(world, type);
	if (!meta || meta->kind != EcsOpaqueType)
	{
		return 0;
	}
	const EcsOpaque *opaque = ecs_get(world, type, EcsOpaque);
	const EcsType *as = opaque ? MetaOf(world, opaque->as_type) : nullptr;
	if (!as || as->kind != EcsVectorType || !opaque->serialize || !opaque->ensure_element || !opaque->resize)
	{
		return 0;
	}
	return ecs_get(world, opaque->as_type, EcsVector)->type;
}

struct Builder
{
	flecs::world_t *world;
	std::vector<Lane> &lanes;
	uint64_t &hash;
	std::string &error;
	std::string name;
	bool tokens = false; // ecs::Token: std::string members travel as token ids

	bool Fail(const std::string &what)
	{
		error = name + ": " + what;
		return false;
	}

	void Push(Lane lane)
	{
		hash = MixHash(hash, static_cast<uint64_t>(lane.kind));
		hash = MixHash(hash, static_cast<uint64_t>(lane.source));
		hash = MixHash(hash, static_cast<uint64_t>(lane.bits));
		hash = MixHash(hash, lane.max);
		uint64_t bits;
		std::memcpy(&bits, &lane.min, sizeof(bits));
		hash = MixHash(hash, bits);
		std::memcpy(&bits, &lane.precision, sizeof(bits));
		hash = MixHash(hash, bits);
		lanes.push_back(lane);
	}

	// A scalar (or anything else) at \a offset. \a quantize and the range come from the member.
	bool Scalar(flecs::entity_t type, uint32_t offset, const Quantize *quantize, const ecs_member_value_range_t *range, int depth)
	{
		const EcsType *meta = MetaOf(world, type);
		if (!meta)
		{
			return Fail("no reflection data (describe it with .member<>() or set an ecs::Codec)");
		}
		if (tokens && type == flecs::world(world).id<std::string>())
		{
			Lane lane;
			lane.kind = LaneKind::Token;
			lane.source = LaneSource::TokenString;
			lane.offset = offset;
			Push(lane);
			return true;
		}
		switch (meta->kind)
		{
		case EcsStructType:
			return Struct(type, offset, depth + 1);
		case EcsArrayType:
		{
			const EcsArray *array = ecs_get(world, type, EcsArray);
			const ecs_type_info_t *info = ecs_get_type_info(world, array->type);
			if (!info)
			{
				return Fail("array element without type info");
			}
			for (int32_t e = 0; e < array->count; ++e)
			{
				if (!Scalar(array->type, offset + static_cast<uint32_t>(e * info->size), quantize, range, depth + 1))
				{
					return false;
				}
			}
			return true;
		}
		case EcsOpaqueType:
		case EcsVectorType:
		{
			if (!ReflectedLayout(world, type, hash, error, false))
			{
				return false;
			}
			Lane lane;
			lane.kind = LaneKind::Blob;
			lane.source = VectorElementOf(world, type) ? LaneSource::BlobVector : LaneSource::BlobReflect;
			lane.offset = offset;
			lane.type = type;
			Push(lane);
			return true;
		}
		case EcsPrimitiveType:
		case EcsEnumType:
		case EcsBitmaskType:
			break;
		default:
			return Fail("unsupported reflection kind");
		}
		const ecs_primitive_kind_t kind = PrimitiveOf(world, type);
		Lane lane;
		lane.offset = offset;
		lane.primitive = kind;
		const bool ranged = range && range->min < range->max;
		switch (kind)
		{
		case EcsF32:
		case EcsF64:
		{
			const bool f32 = kind == EcsF32;
			if (!quantize)
			{
				lane.kind = f32 ? LaneKind::Float32 : LaneKind::Float64;
				lane.source = f32 ? LaneSource::F32 : LaneSource::F64;
				lane.bits = f32 ? 32 : 64;
				break;
			}
			if (!(quantize->precision > 0) || !std::isfinite(quantize->precision))
			{
				return Fail("ecs::Quantize needs a positive precision");
			}
			lane.precision = quantize->precision;
			double lo = 0, hi = 0;
			if (quantize->min < quantize->max)
			{
				lo = quantize->min;
				hi = quantize->max;
			}
			else if (ranged)
			{
				lo = range->min;
				hi = range->max;
			}
			if (lo < hi)
			{
				const double steps = std::ceil((hi - lo) / lane.precision);
				if (!(steps < 4294967296.0))
				{
					return Fail("a quantized range needs more than 32 bits at this precision");
				}
				lane.kind = LaneKind::Fixed;
				lane.source = f32 ? LaneSource::QuantF32 : LaneSource::QuantF64;
				lane.min = lo;
				lane.max = static_cast<uint64_t>(steps);
				lane.bits = static_cast<uint8_t>(BitsFor(lane.max));
			}
			else
			{
				lane.kind = LaneKind::Signed;
				lane.source = f32 ? LaneSource::ScaledF32 : LaneSource::ScaledF64;
			}
			break;
		}
		case EcsString:
		{
			if (!ReflectedLayout(world, type, hash, error, false))
			{
				return false;
			}
			lane.kind = LaneKind::Blob;
			lane.source = LaneSource::BlobReflect;
			lane.type = type;
			break;
		}
		case EcsEntity:
			lane.kind = LaneKind::Entity;
			lane.source = LaneSource::EntityRef;
			break;
		case EcsBool:
			lane.kind = LaneKind::Fixed;
			lane.source = LaneSource::Bool;
			lane.bits = 1;
			lane.max = 1;
			break;
		default:
		{
			static const LaneSource sources[] = {LaneSource::U8, LaneSource::I8, LaneSource::U16, LaneSource::I16, LaneSource::U32,
			                                     LaneSource::I32, LaneSource::U64, LaneSource::I64, LaneSource::UPtr, LaneSource::IPtr};
			LaneSource source;
			switch (kind)
			{
			case EcsChar:
			case EcsByte:
			case EcsU8:
				source = sources[0];
				break;
			case EcsI8:
				source = sources[1];
				break;
			case EcsU16:
				source = sources[2];
				break;
			case EcsI16:
				source = sources[3];
				break;
			case EcsU32:
				source = sources[4];
				break;
			case EcsI32:
				source = sources[5];
				break;
			case EcsU64:
			case EcsId:
				source = sources[6];
				break;
			case EcsI64:
				source = sources[7];
				break;
			case EcsUPtr:
				source = sources[8];
				break;
			case EcsIPtr:
				source = sources[9];
				break;
			default:
				return Fail("unsupported primitive kind");
			}
			if (ranged && kind != EcsChar && kind != EcsByte)
			{
				const double width = std::floor(range->max) - std::ceil(range->min);
				if (!(width >= 0) || !(width < 18446744073709551616.0))
				{
					return Fail("an integer range that does not fit 64 bits");
				}
				lane.kind = LaneKind::Fixed;
				lane.source = LaneSource::RangedInt;
				lane.min = std::ceil(range->min);
				lane.max = static_cast<uint64_t>(width);
				lane.bits = static_cast<uint8_t>(BitsFor(lane.max));
				hash = MixHash(hash, static_cast<uint64_t>(source));
			}
			else if (source == LaneSource::U8 || source == LaneSource::I8)
			{
				lane.kind = LaneKind::Fixed;
				lane.source = source;
				lane.bits = 8;
				lane.max = 255;
			}
			else
			{
				lane.kind = LaneKind::Signed;
				lane.source = source;
			}
			break;
		}
		}
		Push(lane);
		return true;
	}

	bool Struct(flecs::entity_t type, uint32_t offset, int depth)
	{
		if (depth > MaxDepth)
		{
			return Fail("reflection nested too deep");
		}
		int32_t count = 0;
		const EcsStruct *st = ecs_get(world, type, EcsStruct);
		count = st ? ecs_vec_count(&st->members) : 0;
		const ecs_member_t *members = st ? ecs_vec_first_t(&st->members, ecs_member_t) : nullptr;
		hash = MixHash(hash, static_cast<uint64_t>(count));
		if (const auto *smallest = flecs::entity(world, type).try_get<SmallestThree>())
		{
			if (count != 4)
			{
				return Fail("ecs::SmallestThree needs a struct of four float members");
			}
			for (int32_t i = 0; i < 4; ++i)
			{
				if (members[i].count > 1 || PrimitiveOf(world, members[i].type) != EcsF32)
				{
					return Fail("ecs::SmallestThree needs a struct of four float members");
				}
			}
			if (smallest->bits < 2 || smallest->bits > 30)
			{
				return Fail("ecs::SmallestThree bits must be between 2 and 30");
			}
			// Quantizing reads x, y, z, w as four consecutive floats from the struct's offset.
			for (int32_t i = 0; i < 4; ++i)
			{
				if (members[i].offset != i * static_cast<int32_t>(sizeof(float)))
				{
					return Fail("ecs::SmallestThree needs four consecutive float members");
				}
			}
			Lane index;
			index.kind = LaneKind::Fixed;
			index.source = LaneSource::QuatIndex;
			index.bits = 2;
			index.max = 3;
			index.offset = offset;
			Push(index);
			for (int32_t part = 0; part < 3; ++part)
			{
				Lane lane;
				lane.kind = LaneKind::Fixed;
				lane.source = LaneSource::QuatPart;
				lane.bits = smallest->bits;
				lane.max = (uint64_t(1) << smallest->bits) - 1;
				lane.offset = offset;
				Push(lane);
			}
			return true;
		}
		const Quantize *structQuantize = QuantizeOf(world, type);
		for (int32_t m = 0; m < count; ++m)
		{
			hash = MixHash(hash, members[m].name);
			hash = MixHash(hash, static_cast<uint64_t>(members[m].count));
			const Quantize *quantize = QuantizeOf(world, members[m].member);
			if (!quantize)
			{
				quantize = structQuantize;
			}
			const ecs_type_info_t *info = ecs_get_type_info(world, members[m].type);
			if (!info)
			{
				return Fail("a member without type info");
			}
			const int32_t elements = members[m].count > 1 ? members[m].count : 1;
			for (int32_t e = 0; e < elements; ++e)
			{
				if (!Scalar(members[m].type, offset + static_cast<uint32_t>(members[m].offset + e * info->size), quantize, &members[m].range, depth))
				{
					return false;
				}
			}
		}
		return true;
	}
};

// -------------------------------------------------------------------------------------------
// Quantizing
// -------------------------------------------------------------------------------------------

template <class T>
T Load(const unsigned char *p)
{
	T value;
	std::memcpy(&value, p, sizeof(T));
	return value;
}

template <class T>
void Store(unsigned char *p, T value)
{
	std::memcpy(p, &value, sizeof(T));
}

int64_t LoadInt(ecs_primitive_kind_t kind, const unsigned char *p)
{
	switch (kind)
	{
	case EcsI8:
		return Load<int8_t>(p);
	case EcsI16:
		return Load<int16_t>(p);
	case EcsI32:
		return Load<int32_t>(p);
	case EcsI64:
		return Load<int64_t>(p);
	case EcsIPtr:
		return static_cast<int64_t>(Load<intptr_t>(p));
	case EcsU8:
	case EcsChar:
	case EcsByte:
		return Load<uint8_t>(p);
	case EcsU16:
		return Load<uint16_t>(p);
	case EcsU32:
		return Load<uint32_t>(p);
	case EcsU64:
	case EcsId:
		return static_cast<int64_t>(Load<uint64_t>(p));
	case EcsUPtr:
		return static_cast<int64_t>(Load<uintptr_t>(p));
	default:
		return 0;
	}
}

void StoreInt(ecs_primitive_kind_t kind, unsigned char *p, int64_t v)
{
	switch (kind)
	{
	case EcsI8:
		Store(p, static_cast<int8_t>(v));
		return;
	case EcsI16:
		Store(p, static_cast<int16_t>(v));
		return;
	case EcsI32:
		Store(p, static_cast<int32_t>(v));
		return;
	case EcsI64:
		Store(p, v);
		return;
	case EcsIPtr:
		Store(p, static_cast<intptr_t>(v));
		return;
	case EcsU8:
	case EcsChar:
	case EcsByte:
		Store(p, static_cast<uint8_t>(v));
		return;
	case EcsU16:
		Store(p, static_cast<uint16_t>(v));
		return;
	case EcsU32:
		Store(p, static_cast<uint32_t>(v));
		return;
	case EcsU64:
	case EcsId:
		Store(p, static_cast<uint64_t>(v));
		return;
	case EcsUPtr:
		Store(p, static_cast<uintptr_t>(v));
		return;
	default:
		return;
	}
}

uint64_t QuantizeBounded(double value, const Lane &lane)
{
	if (!(value == value)) // NaN
	{
		return 0;
	}
	const double q = std::round((value - lane.min) / lane.precision);
	if (!(q > 0))
	{
		return 0;
	}
	if (q >= static_cast<double>(lane.max))
	{
		return lane.max;
	}
	return static_cast<uint64_t>(q);
}

int64_t QuantizeScaled(double value, double precision)
{
	if (!(value == value))
	{
		return 0;
	}
	const double q = std::round(value / precision);
	constexpr double limit = 4611686018427387904.0; // 2^62
	if (q >= limit)
	{
		return static_cast<int64_t>(limit);
	}
	if (q <= -limit)
	{
		return -static_cast<int64_t>(limit);
	}
	return static_cast<int64_t>(q);
}

constexpr float InvSqrt2 = 0.70710678118654752f;

void QuantizeQuat(const unsigned char *p, const Lane &part, uint64_t out[4])
{
	float q[4];
	for (int i = 0; i < 4; ++i)
	{
		q[i] = Load<float>(p + i * sizeof(float));
	}
	int largest = 0;
	for (int i = 1; i < 4; ++i)
	{
		if (std::fabs(q[i]) > std::fabs(q[largest]))
		{
			largest = i;
		}
	}
	const float sign = q[largest] < 0 ? -1.0f : 1.0f;
	out[0] = static_cast<uint64_t>(largest);
	int slot = 1;
	const double scale = static_cast<double>(part.max);
	for (int i = 0; i < 4; ++i)
	{
		if (i == largest)
		{
			continue;
		}
		double normalized = (static_cast<double>(q[i] * sign) / InvSqrt2 + 1.0) * 0.5; // [-1/sqrt2, 1/sqrt2] -> [0, 1]
		if (!(normalized == normalized))
		{
			normalized = 0.5;
		}
		normalized = std::min(1.0, std::max(0.0, normalized));
		out[slot++] = static_cast<uint64_t>(std::llround(normalized * scale));
	}
}

void DequantizeQuat(unsigned char *p, const Lane &part, const uint64_t in[4])
{
	float q[4];
	const int largest = static_cast<int>(in[0] & 3);
	float sum = 0;
	int slot = 1;
	for (int i = 0; i < 4; ++i)
	{
		if (i == largest)
		{
			continue;
		}
		const double normalized = static_cast<double>(in[slot++]) / static_cast<double>(part.max);
		q[i] = static_cast<float>((normalized * 2.0 - 1.0) * InvSqrt2);
		sum += q[i] * q[i];
	}
	q[largest] = std::sqrt(std::max(0.0f, 1.0f - sum));
	for (int i = 0; i < 4; ++i)
	{
		Store(p + i * sizeof(float), q[i]);
	}
}

// One framed element: its bit length, then its bits, which must decode as one \a element.
bool ReadFramedElement(flecs::world_t *world, flecs::entity_t element, BitStream &in, Encoded &out, ReadContext &context)
{
	uint64_t bits;
	if (!ReadVarBits(in, bits) || bits > MaxRecordBits || bits > in.GetNumberOfUnreadBits() || !ReadEncoded(in, static_cast<BitSize_t>(bits), out))
	{
		return false;
	}
	EncodedReader check(out);
	TypedScratch scratch(ecs_get_type_info(world, element));
	return scratch.Get() && DecodeReflected(world, element, scratch.Get(), check, context) && check.GetNumberOfUnreadBits() == 0;
}

// A framed vector: the element count, then each element as its bit length and its reflected
// encoding. Elements can be skipped, copied or compared one by one.
struct VectorWriter
{
	flecs::world_t *world;
	const WriteContext *context;
	std::vector<Encoded> *elements;
	bool ok = true;
};

int VectorElementValue(const ecs_serializer_t *ser, ecs_entity_t type, const void *value)
{
	auto &writer = *static_cast<VectorWriter *>(ser->ctx);
	BitStream bits;
	if (!EncodeReflected(writer.world, type, value, bits, *writer.context))
	{
		writer.ok = false;
		return -1;
	}
	writer.elements->push_back(Encoded::From(bits));
	return 0;
}

int VectorElementMember(const ecs_serializer_t *, const char *)
{
	return -1;
}

void WriteFramedVector(BitStream &out, const std::vector<Encoded> &elements)
{
	WriteVarUInt(out, elements.size());
	for (const Encoded &element : elements)
	{
		WriteVarBits(out, element.bits);
		AppendEncoded(out, element);
	}
}

// The elements of a framed vector, each decoded into a scratch element to validate it.
bool ReadFramedVector(flecs::world_t *world, flecs::entity_t element, BitStream &in, std::vector<Encoded> &out, ReadContext &context)
{
	uint64_t count;
	if (!ReadVarUInt(in, count) || count > MaxCollectionLength)
	{
		return false;
	}
	out.clear();
	for (uint64_t i = 0; i < count; ++i)
	{
		Encoded bits;
		if (!ReadFramedElement(world, element, in, bits, context))
		{
			return false;
		}
		out.push_back(std::move(bits));
	}
	return true;
}

// The elements of a framed vector this peer encoded or validated before (no checks).
std::vector<Encoded> SplitFramedVector(const Encoded &blob)
{
	std::vector<Encoded> elements;
	EncodedReader in(blob);
	uint64_t count, bits;
	if (!ReadVarUInt(in, count))
	{
		return elements;
	}
	for (uint64_t i = 0; i < count && ReadVarBits(in, bits); ++i)
	{
		Encoded element;
		if (!ReadEncoded(in, static_cast<BitSize_t>(bits), element))
		{
			break;
		}
		elements.push_back(std::move(element));
	}
	return elements;
}

Encoded JoinFramedVector(const std::vector<Encoded> &elements)
{
	BitStream out;
	WriteFramedVector(out, elements);
	return Encoded::From(out);
}

bool DecodesWithCodec(const ValueType &type, const Encoded &blob, ReadContext &context)
{
	EncodedReader check(blob);
	Scratch scratch(type);
	return type.codecRead(scratch.Get(), check, context) && check.GetNumberOfUnreadBits() == 0;
}

// A blob lane read in full from \a in: decoded into a scratch value (which validates it), and its
// bits kept. A hand-written codec's bits travel with their length and are decoded from a stream of
// their own, so its aligned reads and writes line up wherever the blob sits in a message.
bool ReadBlob(const ValueType &type, const Lane &lane, BitStream &in, Encoded &out, ReadContext &context)
{
	if (lane.source == LaneSource::BlobCodec)
	{
		uint64_t bits;
		if (!ReadVarBits(in, bits) || bits > MaxRecordBits || bits > in.GetNumberOfUnreadBits())
		{
			return false;
		}
		return ReadEncoded(in, static_cast<BitSize_t>(bits), out) && DecodesWithCodec(type, out, context);
	}
	if (lane.source == LaneSource::BlobVector)
	{
		std::vector<Encoded> elements;
		if (!ReadFramedVector(type.world, VectorElementOf(type.world, lane.type), in, elements, context))
		{
			return false;
		}
		out = JoinFramedVector(elements);
		return true;
	}
	const BitSize_t start = in.GetReadOffset();
	TypedScratch scratch(ecs_get_type_info(type.world, lane.type));
	if (!scratch.Get() || !DecodeReflected(type.world, lane.type, scratch.Get(), in, context))
	{
		return false;
	}
	const BitSize_t end = in.GetReadOffset();
	in.SetReadOffset(start);
	return ReadEncoded(in, end - start, out);
}

void WriteBlob(BitStream &out, const Lane &lane, const Encoded &blob)
{
	if (lane.source == LaneSource::BlobCodec)
	{
		WriteVarBits(out, blob.bits);
	}
	AppendEncoded(out, blob);
}
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

// -------------------------------------------------------------------------------------------
// Public (to the library) entry points
// -------------------------------------------------------------------------------------------

bool BuildLanes(flecs::world_t *world, ValueType &type, std::string &error)
{
	type.lanes.clear();
	uint64_t hash = 1'469'598'103'934'665'603ull;
	if (type.codecWrite)
	{
		Lane lane;
		lane.kind = LaneKind::Blob;
		lane.source = LaneSource::BlobCodec;
		type.lanes.push_back(lane);
		hash = MixHash(hash, static_cast<uint64_t>(LaneSource::BlobCodec));
	}
	else
	{
		Builder builder{world, type.lanes, hash, error, type.name};
		builder.tokens = flecs::entity(world, type.id).has<Token>();
		if (!builder.Scalar(type.id, 0, QuantizeOf(world, type.id), nullptr, 0))
		{
			return false;
		}
		if (builder.tokens && std::none_of(type.lanes.begin(), type.lanes.end(), [](const Lane &lane)
		                                   { return lane.kind == LaneKind::Token; }))
		{
			error = type.name + ": ecs::Token needs std::string members";
			return false;
		}
	}
	type.layout = hash;
	type.pure = std::none_of(type.lanes.begin(), type.lanes.end(), [](const Lane &lane)
	                         { return lane.kind == LaneKind::Entity || lane.kind == LaneKind::Blob || lane.kind == LaneKind::Token; });
	type.tokenLanes.clear();
	for (uint32_t i = 0; i < type.lanes.size(); ++i)
	{
		if (type.lanes[i].kind == LaneKind::Token)
		{
			type.tokenLanes.push_back(i);
		}
	}
	// The defaults: what a spawn is encoded against.
	Scratch defaults(type);
	const WriteContext context{world, 0};
	QuantizeValue(type, defaults.Get(), type.defaults, context);
	return true;
}

const TokenTable *TokensOf(const ReadContext &context)
{
	if (context.client)
	{
		return &context.client->tokens;
	}
	return context.server ? &context.server->tokens : nullptr;
}

namespace ecs_lanes_detail
{
const std::string &EmptyString()
{
	static const std::string empty;
	return empty;
}
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

void QuantizeValue(const ValueType &type, const void *value, Lanes &out, const WriteContext &context)
{
	const auto *bytes = static_cast<const unsigned char *>(value);
	out.v.assign(type.lanes.size(), 0);
	out.blobs.clear();
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		const unsigned char *p = bytes + lane.offset;
		switch (lane.source)
		{
		case LaneSource::Bool:
			out.v[i] = Load<bool>(p) ? 1 : 0;
			break;
		case LaneSource::U8:
		case LaneSource::I8:
			out.v[i] = Load<uint8_t>(p);
			break;
		case LaneSource::U16:
		case LaneSource::I16:
		case LaneSource::U32:
		case LaneSource::I32:
		case LaneSource::U64:
		case LaneSource::I64:
		case LaneSource::UPtr:
		case LaneSource::IPtr:
			out.v[i] = static_cast<uint64_t>(LoadInt(lane.primitive, p));
			break;
		case LaneSource::F32:
			out.v[i] = Load<uint32_t>(p);
			break;
		case LaneSource::F64:
			out.v[i] = Load<uint64_t>(p);
			break;
		case LaneSource::RangedInt:
		{
			const int64_t v = LoadInt(lane.primitive, p);
			const double offset = static_cast<double>(v) - lane.min;
			out.v[i] = offset <= 0 ? 0 : offset >= static_cast<double>(lane.max) ? lane.max
			                                                                     : static_cast<uint64_t>(v - static_cast<int64_t>(lane.min));
			break;
		}
		case LaneSource::QuantF32:
			out.v[i] = QuantizeBounded(Load<float>(p), lane);
			break;
		case LaneSource::QuantF64:
			out.v[i] = QuantizeBounded(Load<double>(p), lane);
			break;
		case LaneSource::ScaledF32:
			out.v[i] = static_cast<uint64_t>(QuantizeScaled(Load<float>(p), lane.precision));
			break;
		case LaneSource::ScaledF64:
			out.v[i] = static_cast<uint64_t>(QuantizeScaled(Load<double>(p), lane.precision));
			break;
		case LaneSource::QuatIndex:
		{
			uint64_t q[4];
			QuantizeQuat(p, type.lanes[i + 1], q);
			for (int k = 0; k < 4; ++k)
			{
				out.v[i + k] = q[k];
			}
			i += 3;
			break;
		}
		case LaneSource::QuatPart:
			break; // filled with its index lane
		case LaneSource::EntityRef:
			out.v[i] = WireEntity(context.world, Load<ecs_entity_t>(p));
			break;
		case LaneSource::TokenString:
		{
			const std::string &text = *reinterpret_cast<const std::string *>(p);
			out.v[i] = context.tokens ? context.tokens->Id(text) : (text.empty() ? 0 : UINT32_MAX);
			break;
		}
		case LaneSource::BlobVector:
		{
			std::vector<Encoded> elements;
			VectorWriter writer{type.world, &context, &elements};
			ecs_serializer_t ser{};
			ser.value_ = &VectorElementValue;
			ser.member_ = &VectorElementMember;
			ser.world = type.world;
			ser.ctx = &writer;
			const EcsOpaque *opaque = ecs_get(type.world, lane.type, EcsOpaque);
			if (opaque->serialize(&ser, p) != 0 || !writer.ok)
			{
				elements.clear();
			}
			out.v[i] = out.blobs.size();
			out.blobs.push_back(JoinFramedVector(elements));
			break;
		}
		case LaneSource::BlobReflect:
		case LaneSource::BlobCodec:
		{
			BitStream bits;
			if (lane.source == LaneSource::BlobCodec)
			{
				type.codecWrite(value, bits, context);
			}
			else
			{
				EncodeReflected(type.world, lane.type, p, bits, context);
			}
			out.v[i] = out.blobs.size();
			out.blobs.push_back(Encoded::From(bits));
			break;
		}
		}
	}
}

bool DequantizeValue(const ValueType &type, const Lanes &lanes, void *value, ReadContext &context)
{
	auto *bytes = static_cast<unsigned char *>(value);
	if (lanes.v.size() != type.lanes.size())
	{
		return false;
	}
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		unsigned char *p = bytes + lane.offset;
		const uint64_t v = lanes.v[i];
		switch (lane.source)
		{
		case LaneSource::Bool:
			Store(p, v != 0);
			break;
		case LaneSource::U8:
		case LaneSource::I8:
			Store(p, static_cast<uint8_t>(v));
			break;
		case LaneSource::U16:
		case LaneSource::I16:
		case LaneSource::U32:
		case LaneSource::I32:
		case LaneSource::U64:
		case LaneSource::I64:
		case LaneSource::UPtr:
		case LaneSource::IPtr:
			StoreInt(lane.primitive, p, static_cast<int64_t>(v));
			break;
		case LaneSource::F32:
			Store(p, static_cast<uint32_t>(v));
			break;
		case LaneSource::F64:
			Store(p, v);
			break;
		case LaneSource::RangedInt:
			StoreInt(lane.primitive, p, static_cast<int64_t>(lane.min) + static_cast<int64_t>(std::min(v, lane.max)));
			break;
		case LaneSource::QuantF32:
			Store(p, static_cast<float>(lane.min + static_cast<double>(std::min(v, lane.max)) * lane.precision));
			break;
		case LaneSource::QuantF64:
			Store(p, lane.min + static_cast<double>(std::min(v, lane.max)) * lane.precision);
			break;
		case LaneSource::ScaledF32:
			Store(p, static_cast<float>(static_cast<double>(static_cast<int64_t>(v)) * lane.precision));
			break;
		case LaneSource::ScaledF64:
			Store(p, static_cast<double>(static_cast<int64_t>(v)) * lane.precision);
			break;
		case LaneSource::QuatIndex:
		{
			if (i + 3 >= type.lanes.size())
			{
				return false;
			}
			const uint64_t q[4] = {lanes.v[i], lanes.v[i + 1], lanes.v[i + 2], lanes.v[i + 3]};
			DequantizeQuat(p, type.lanes[i + 1], q);
			i += 3;
			break;
		}
		case LaneSource::QuatPart:
			break;
		case LaneSource::EntityRef:
			Store<ecs_entity_t>(p, v ? context.MapEntity(v) : 0);
			break;
		case LaneSource::TokenString:
		{
			const TokenTable *tokens = TokensOf(context);
			const std::string *text = tokens ? tokens->Find(v) : (v == 0 ? &EmptyString() : nullptr);
			if (!text)
			{
				return false; // an id this peer has no definition of
			}
			*reinterpret_cast<std::string *>(p) = *text;
			break;
		}
		case LaneSource::BlobVector:
		{
			if (v >= lanes.blobs.size())
			{
				return false;
			}
			const flecs::entity_t element = VectorElementOf(type.world, lane.type);
			const EcsOpaque *opaque = ecs_get(type.world, lane.type, EcsOpaque);
			const std::vector<Encoded> elements = SplitFramedVector(lanes.blobs[v]);
			opaque->resize(p, elements.size());
			for (std::size_t e = 0; e < elements.size(); ++e)
			{
				void *slot = opaque->ensure_element(p, e);
				EncodedReader in(elements[e]);
				if (!slot || !DecodeReflected(type.world, element, slot, in, context))
				{
					return false;
				}
			}
			break;
		}
		case LaneSource::BlobReflect:
		case LaneSource::BlobCodec:
		{
			if (v >= lanes.blobs.size())
			{
				return false;
			}
			EncodedReader in(lanes.blobs[v]);
			const bool ok = lane.source == LaneSource::BlobCodec ? type.codecRead(value, in, context) : DecodeReflected(type.world, lane.type, p, in, context);
			if (!ok)
			{
				return false;
			}
			break;
		}
		}
	}
	return true;
}

void WriteAbsolute(const ValueType &type, const Lanes &lanes, BitStream &out)
{
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		const uint64_t v = lanes.v[i];
		switch (lane.kind)
		{
		case LaneKind::Fixed:
		case LaneKind::Float32:
		case LaneKind::Float64:
			WriteBitsU(out, v, lane.bits);
			break;
		case LaneKind::Signed:
			WriteVarBits(out, ZigZag(static_cast<int64_t>(v)));
			break;
		case LaneKind::Entity:
			WriteNetworkId(out, v);
			break;
		case LaneKind::Token:
			WriteVarBits(out, v);
			break;
		case LaneKind::Blob:
			WriteBlob(out, lane, lanes.blobs[v]);
			break;
		}
	}
}

namespace ecs_lanes_detail
{
bool ReadLaneAbsolute(const ValueType &type, const Lane &lane, BitStream &in, uint64_t &v, Lanes &out, ReadContext &context)
{
	switch (lane.kind)
	{
	case LaneKind::Fixed:
		return ReadBitsU(in, v, lane.bits) && v <= lane.max;
	case LaneKind::Float32:
	case LaneKind::Float64:
		return ReadBitsU(in, v, lane.bits);
	case LaneKind::Signed:
	{
		uint64_t z;
		if (!ReadVarBits(in, z))
		{
			return false;
		}
		v = static_cast<uint64_t>(UnZigZag(z));
		return true;
	}
	case LaneKind::Entity:
		return ReadNetworkId(in, v);
	case LaneKind::Token:
		return ReadVarBits(in, v) && v <= 0xffffffffull;
	case LaneKind::Blob:
	{
		Encoded blob;
		if (!ReadBlob(type, lane, in, blob, context))
		{
			return false;
		}
		v = out.blobs.size();
		out.blobs.push_back(std::move(blob));
		return true;
	}
	}
	return false;
}
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

bool ReadAbsolute(const ValueType &type, BitStream &in, Lanes &out, ReadContext &context)
{
	out.v.assign(type.lanes.size(), 0);
	out.blobs.clear();
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		if (!ReadLaneAbsolute(type, type.lanes[i], in, out.v[i], out, context))
		{
			return false;
		}
	}
	return true;
}

namespace ecs_lanes_detail
{
// The writers the delta encoder runs on: a BitStream, or the fast accumulator (same bits).
struct StreamOut
{
	BitStream &s;

	void Bit(bool bit) { bit ? s.Write1() : s.Write0(); }

	void Value(uint64_t value, unsigned bits) { WriteBitsU(s, value, bits); }

	void Var(uint64_t value) { WriteVarBits(s, value); }

	void Blob(const Lane &lane, const Encoded &blob) { WriteBlob(s, lane, blob); }

	void Raw(const Encoded &bits) { AppendEncoded(s, bits); }
};

struct FastOut
{
	FastBitWriter &w;

	void Bit(bool bit) { w.Bit(bit); }

	void Value(uint64_t value, unsigned bits) { w.Value(value, bits); }

	void Var(uint64_t value)
	{
		const unsigned count = sizeof(VarWidths) / sizeof(VarWidths[0]);
		for (unsigned i = 0; i < count; ++i)
		{
			const bool last = i + 1 == count;
			if (last || value < (uint64_t(1) << VarWidths[i]))
			{
				for (unsigned p = 0; p < i; ++p)
				{
					w.Bit(true);
				}
				if (!last)
				{
					w.Bit(false);
				}
				w.Value(value, VarWidths[i]);
				return;
			}
		}
	}

	void Blob(const Lane &lane, const Encoded &blob)
	{
		if (lane.source == LaneSource::BlobCodec)
		{
			Var(blob.bits);
		}
		w.Append(blob);
	}

	void Raw(const Encoded &bits) { w.Append(bits); }
};

// A changed vector: in full (0), or (1) an edit of the client's copy, whichever is smaller
// (Unreal's fast arrays and replicon's diffable collections send what changed, not the
// collection). Elements are matched by content, so insertions, removals and moves cost a few
// bits instead of resending what follows them. A cursor walks the client's copy; per element:
//   1           the element at the cursor (cursor + 1)
//   01 k        the client's element k (a move or after a removal; cursor = k + 1)
//   001 bits    a changed element, in place of the one at the cursor (cursor + 1)
//   000 bits    an inserted element (cursor unchanged)
uint64_t ElementHash(const Encoded &element)
{
	uint64_t hash = 1'469'598'103'934'665'603ull ^ element.bits;
	for (unsigned char byte : element.bytes)
	{
		hash = (hash ^ byte) * 1'099'511'628'211ull;
	}
	return hash;
}

uint64_t VarBitsCost(uint64_t value)
{
	unsigned tier = 0;
	while (tier + 1 < sizeof(VarWidths) / sizeof(VarWidths[0]) && value >= (uint64_t(1) << VarWidths[tier]))
	{
		++tier;
	}
	return tier + (tier + 1 < sizeof(VarWidths) / sizeof(VarWidths[0]) ? 1 : 0) + VarWidths[tier];
}

template <class Out>
void VectorDelta(const Encoded &value, const Encoded &base, Out &out)
{
	const std::vector<Encoded> now = SplitFramedVector(value), before = SplitFramedVector(base);
	// Where each of the client's elements is, by content; and which of its elements are still in
	// the new list (one that is not was changed or removed).
	std::unordered_multimap<uint64_t, std::size_t> positions;
	positions.reserve(before.size());
	for (std::size_t k = 0; k < before.size(); ++k)
	{
		positions.emplace(ElementHash(before[k]), k);
	}
	std::unordered_multimap<uint64_t, std::size_t> kept;
	kept.reserve(now.size());
	for (std::size_t e = 0; e < now.size(); ++e)
	{
		kept.emplace(ElementHash(now[e]), e);
	}
	auto stillThere = [&](std::size_t k)
	{
		auto range = kept.equal_range(ElementHash(before[k]));
		for (auto it = range.first; it != range.second; ++it)
		{
			if (now[it->second] == before[k])
			{
				return true;
			}
		}
		return false;
	};
	enum class Op : uint8_t
	{
		Next,
		Copy,
		Replace,
		Insert
	};

	struct Step
	{
		Op op;
		std::size_t k;
	};

	std::vector<Step> steps;
	steps.reserve(now.size());
	uint64_t deltaBits = VarBitsCost(now.size());
	std::size_t cursor = 0;
	for (std::size_t e = 0; e < now.size(); ++e)
	{
		if (cursor < before.size() && now[e] == before[cursor])
		{
			steps.push_back({Op::Next, cursor});
			++cursor;
			deltaBits += 1;
			continue;
		}
		// Copied from elsewhere: the first match at or after the cursor, else the first match.
		std::size_t ahead = before.size(), behind = before.size();
		auto range = positions.equal_range(ElementHash(now[e]));
		for (auto it = range.first; it != range.second; ++it)
		{
			const std::size_t k = it->second;
			if (!(now[e] == before[k]))
			{
				continue;
			}
			if (k >= cursor)
			{
				ahead = std::min(ahead, k);
			}
			else
			{
				behind = std::min(behind, k);
			}
		}
		const std::size_t found = ahead < before.size() ? ahead : behind;
		if (found < before.size())
		{
			steps.push_back({Op::Copy, found});
			cursor = found + 1;
			deltaBits += 2 + VarBitsCost(found);
			continue;
		}
		// New: in place of the element at the cursor when that one is gone, else inserted.
		const bool replaces = cursor < before.size() && !stillThere(cursor);
		steps.push_back({replaces ? Op::Replace : Op::Insert, 0});
		if (replaces)
		{
			++cursor;
		}
		deltaBits += 3 + VarBitsCost(now[e].bits) + now[e].bits;
	}
	if (deltaBits >= value.bits)
	{
		out.Bit(false);
		out.Raw(value);
		return;
	}
	out.Bit(true);
	out.Var(now.size());
	for (std::size_t e = 0; e < now.size(); ++e)
	{
		switch (steps[e].op)
		{
		case Op::Next:
			out.Bit(true);
			break;
		case Op::Copy:
			out.Bit(false);
			out.Bit(true);
			out.Var(steps[e].k);
			break;
		case Op::Replace:
		case Op::Insert:
			out.Bit(false);
			out.Bit(false);
			out.Bit(steps[e].op == Op::Replace);
			out.Var(now[e].bits);
			out.Raw(now[e]);
			break;
		}
	}
}

// A changed hand-written codec's value: in full (0), or (1) the bytes that differ from the
// client's copy, whichever is smaller. The codec's bits have no structure known here, so the delta
// is the bytes both begin with, the bytes both end with, and the bits between them.
template <class Out>
void CodecDelta(const Lane &lane, const Encoded &value, const Encoded &base, Out &out)
{
	const std::size_t size = value.bytes.size(), shorter = std::min(size, base.bytes.size());
	std::size_t prefix = 0, suffix = 0;
	while (prefix < shorter && prefix < value.bits / 8 && prefix < base.bits / 8 && value.bytes[prefix] == base.bytes[prefix])
	{
		++prefix;
	}
	if (value.bits % 8 == base.bits % 8) // else the last bytes do not line up
	{
		while (suffix < shorter - prefix && value.bytes[size - 1 - suffix] == base.bytes[base.bytes.size() - 1 - suffix])
		{
			++suffix;
		}
	}
	Encoded middle;
	middle.bits = static_cast<BitSize_t>(suffix ? (size - prefix - suffix) * 8 : value.bits - prefix * 8);
	if (VarBitsCost(prefix) + VarBitsCost(suffix) + VarBitsCost(middle.bits) + middle.bits >= VarBitsCost(value.bits) + value.bits)
	{
		out.Bit(false);
		out.Blob(lane, value);
		return;
	}
	middle.bytes.assign(value.bytes.begin() + static_cast<std::ptrdiff_t>(prefix), value.bytes.end() - static_cast<std::ptrdiff_t>(suffix));
	out.Bit(true);
	out.Var(prefix);
	out.Var(suffix);
	out.Var(middle.bits);
	out.Raw(middle);
}

template <class Out>
void DeltaInto(const ValueType &type, const Lanes &lanes, const Lanes &base, Out &&out)
{
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		const uint64_t v = lanes.v[i], b = base.v[i];
		const bool changed = lane.kind == LaneKind::Blob ? !(lanes.blobs[v] == base.blobs[b]) : v != b;
		out.Bit(changed);
		if (!changed)
		{
			continue;
		}
		switch (lane.kind)
		{
		case LaneKind::Fixed:
			if (lane.bits <= 8)
			{
				out.Value(v, lane.bits);
			}
			else
			{
				const uint64_t d = ZigZag(static_cast<int64_t>(v) - static_cast<int64_t>(b)) - 1;
				// The last tier carries the value itself, in the lane's width.
				if (d < 16 && lane.bits > 4)
				{
					out.Bit(false);
					out.Value(d, 4);
				}
				else if (d < 256 && lane.bits > 8)
				{
					out.Bit(true);
					out.Bit(false);
					out.Value(d, 8);
				}
				else if (d < 4096 && lane.bits > 12)
				{
					out.Bit(true);
					out.Bit(true);
					out.Bit(false);
					out.Value(d, 12);
				}
				else
				{
					out.Bit(true);
					out.Bit(true);
					out.Bit(true);
					out.Value(v, lane.bits);
				}
			}
			break;
		case LaneKind::Signed:
			out.Var(ZigZag(static_cast<int64_t>(v - b)) - 1);
			break;
		case LaneKind::Float32:
		case LaneKind::Float64:
			out.Value(v, lane.bits);
			break;
		case LaneKind::Entity:
		{
			// As WriteNetworkId.
			const NetworkId id{v};
			out.Var(id.Index());
			out.Bit(id.Generation() != 0);
			if (id.Generation())
			{
				out.Var(id.Generation());
			}
			break;
		}
		case LaneKind::Token:
			out.Var(v);
			break;
		case LaneKind::Blob:
			if (lane.source == LaneSource::BlobVector)
			{
				VectorDelta(lanes.blobs[v], base.blobs[b], out);
			}
			else if (lane.source == LaneSource::BlobCodec)
			{
				CodecDelta(lane, lanes.blobs[v], base.blobs[b], out);
			}
			else
			{
				out.Blob(lane, lanes.blobs[v]);
			}
			break;
		}
	}
}
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

void WriteDelta(const ValueType &type, const Lanes &lanes, const Lanes &base, BitStream &out)
{
	DeltaInto(type, lanes, base, StreamOut{out});
}

void WriteDelta(const ValueType &type, const Lanes &lanes, const Lanes &base, FastBitWriter &out)
{
	DeltaInto(type, lanes, base, FastOut{out});
}

void WriteVarBits(FastBitWriter &out, uint64_t value)
{
	FastOut{out}.Var(value);
}

void WriteNetworkId(FastBitWriter &out, uint64_t id)
{
	const NetworkId parts{id};
	FastOut{out}.Var(parts.Index());
	out.Bit(parts.Generation() != 0);
	if (parts.Generation())
	{
		FastOut{out}.Var(parts.Generation());
	}
}

void WriteOriginAge(FastBitWriter &out, int64_t age)
{
	const uint64_t code = OriginCode(age);
	const unsigned count = sizeof(OriginWidths) / sizeof(OriginWidths[0]);
	unsigned tier = 0;
	while (tier + 1 < count && code >= (uint64_t(1) << OriginWidths[tier]))
	{
		++tier;
	}
	for (unsigned p = 0; p < tier; ++p)
	{
		out.Bit(true);
	}
	if (tier + 1 < count)
	{
		out.Bit(false);
	}
	out.Value(code, OriginWidths[tier]);
}

namespace ecs_lanes_detail
{
// VectorDelta's edit against \a base (null: parsed only, the result is meaningless).
bool ReadVectorDelta(const ValueType &type, const Lane &lane, BitStream &in, const Encoded *base, Lanes &out, uint64_t &v, ReadContext &context)
{
	const flecs::entity_t element = VectorElementOf(type.world, lane.type);
	uint64_t count;
	if (!ReadVarBits(in, count) || count > MaxCollectionLength)
	{
		return false;
	}
	const std::vector<Encoded> before = base ? SplitFramedVector(*base) : std::vector<Encoded>();
	std::vector<Encoded> now;
	uint64_t cursor = 0;
	for (uint64_t e = 0; e < count; ++e)
	{
		bool next, copy = false, replace = false;
		if (!in.Read(next) || (!next && !in.Read(copy)) || (!next && !copy && !in.Read(replace)))
		{
			return false;
		}
		Encoded bits;
		if (next || copy)
		{
			uint64_t k = cursor;
			if (copy && (!ReadVarBits(in, k) || k >= MaxCollectionLength))
			{
				return false;
			}
			if (base && k >= before.size())
			{
				return false; // the client has no such element
			}
			if (base)
			{
				bits = before[static_cast<std::size_t>(k)];
			}
			cursor = k + 1;
		}
		else
		{
			if (!ReadFramedElement(type.world, element, in, bits, context))
			{
				return false;
			}
			if (replace)
			{
				++cursor;
			}
		}
		now.push_back(std::move(bits));
	}
	v = out.blobs.size();
	out.blobs.push_back(JoinFramedVector(now));
	return true;
}

// CodecDelta's edit against \a base (null: parsed only, the result is meaningless).
bool ReadCodecDelta(const ValueType &type, BitStream &in, const Encoded *base, Lanes &out, uint64_t &v, ReadContext &context)
{
	uint64_t prefix, suffix, middleBits;
	if (!ReadVarBits(in, prefix) || !ReadVarBits(in, suffix) || !ReadVarBits(in, middleBits))
	{
		return false;
	}
	if (middleBits > MaxRecordBits || middleBits > in.GetNumberOfUnreadBits() || (suffix && middleBits % 8))
	{
		return false;
	}
	Encoded middle, value;
	if (!ReadEncoded(in, static_cast<BitSize_t>(middleBits), middle))
	{
		return false;
	}
	if (base)
	{
		const std::size_t size = base->bytes.size();
		if (prefix > base->bits / 8 || suffix > size - prefix)
		{
			return false; // the client has no such bytes
		}
		const uint64_t bits = prefix * 8 + middleBits + (suffix ? suffix * 8 - (size * 8 - base->bits) : 0);
		if (bits > MaxRecordBits)
		{
			return false;
		}
		value.bits = static_cast<BitSize_t>(bits);
		value.bytes.reserve(static_cast<std::size_t>(prefix) + middle.bytes.size() + static_cast<std::size_t>(suffix));
		value.bytes.insert(value.bytes.end(), base->bytes.begin(), base->bytes.begin() + static_cast<std::ptrdiff_t>(prefix));
		value.bytes.insert(value.bytes.end(), middle.bytes.begin(), middle.bytes.end());
		value.bytes.insert(value.bytes.end(), base->bytes.end() - static_cast<std::ptrdiff_t>(suffix), base->bytes.end());
		if (!DecodesWithCodec(type, value, context))
		{
			return false;
		}
	}
	v = out.blobs.size();
	out.blobs.push_back(std::move(value));
	return true;
}
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

bool ReadDelta(const ValueType &type, BitStream &in, const Lanes *base, Lanes &out, ReadContext &context)
{
	if (base && base->v.size() != type.lanes.size())
	{
		return false;
	}
	out.v.assign(type.lanes.size(), 0);
	out.blobs.clear();
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		const uint64_t b = base ? base->v[i] : 0;
		bool changed;
		if (!in.Read(changed))
		{
			return false;
		}
		if (!changed)
		{
			if (lane.kind == LaneKind::Blob && base)
			{
				if (b >= base->blobs.size())
				{
					return false;
				}
				out.v[i] = out.blobs.size();
				out.blobs.push_back(base->blobs[b]);
			}
			else
			{
				out.v[i] = b;
			}
			continue;
		}
		uint64_t &v = out.v[i];
		switch (lane.kind)
		{
		case LaneKind::Fixed:
			if (lane.bits <= 8)
			{
				if (!ReadBitsU(in, v, lane.bits))
				{
					return false;
				}
			}
			else
			{
				unsigned tier = 0;
				for (; tier < 3; ++tier)
				{
					bool one;
					if (!in.Read(one))
					{
						return false;
					}
					if (!one)
					{
						break;
					}
				}
				if (tier == 3)
				{
					if (!ReadBitsU(in, v, lane.bits))
					{
						return false;
					}
				}
				else
				{
					uint64_t d;
					if (!ReadBitsU(in, d, DeltaWidths[tier]))
					{
						return false;
					}
					v = b + static_cast<uint64_t>(UnZigZag(d + 1));
				}
			}
			if (base && v > lane.max)
			{
				return false;
			}
			break;
		case LaneKind::Signed:
		{
			uint64_t d;
			if (!ReadVarBits(in, d) || d == std::numeric_limits<uint64_t>::max())
			{
				return false;
			}
			v = b + static_cast<uint64_t>(UnZigZag(d + 1));
			break;
		}
		case LaneKind::Float32:
		case LaneKind::Float64:
			if (!ReadBitsU(in, v, lane.bits))
			{
				return false;
			}
			break;
		case LaneKind::Entity:
			if (!ReadNetworkId(in, v))
			{
				return false;
			}
			break;
		case LaneKind::Token:
			if (!ReadVarBits(in, v) || v > 0xffffffffull)
			{
				return false;
			}
			break;
		case LaneKind::Blob:
			if (lane.source == LaneSource::BlobVector)
			{
				bool delta;
				if (!in.Read(delta))
				{
					return false;
				}
				if (delta)
				{
					if (!ReadVectorDelta(type, lane, in, base ? &base->blobs[b] : nullptr, out, v, context))
					{
						return false;
					}
					break;
				}
			}
			else if (lane.source == LaneSource::BlobCodec)
			{
				bool delta;
				if (!in.Read(delta))
				{
					return false;
				}
				if (delta)
				{
					if (!ReadCodecDelta(type, in, base ? &base->blobs[b] : nullptr, out, v, context))
					{
						return false;
					}
					break;
				}
			}
			if (!ReadLaneAbsolute(type, lane, in, v, out, context))
			{
				return false;
			}
			break;
		}
	}
	return true;
}

Lanes Extrapolated(const ValueType &type, const Lanes &older, uint32_t olderTick, const Lanes &newer, uint32_t newerTick, uint32_t tick)
{
	Lanes out = newer;
	const int64_t span = static_cast<int32_t>(newerTick - olderTick);
	const int64_t ahead = static_cast<int32_t>(tick - newerTick);
	if (span <= 0 || ahead <= 0 || older.v.size() != newer.v.size() || newer.v.size() != type.lanes.size())
	{
		return out;
	}
	for (std::size_t i = 0; i < type.lanes.size(); ++i)
	{
		const Lane &lane = type.lanes[i];
		if (lane.source == LaneSource::QuatIndex)
		{
			if (older.v[i] != newer.v[i])
			{
				i += 3; // the largest component changed: the parts are not comparable
			}
			continue;
		}
		if (lane.kind != LaneKind::Fixed && lane.kind != LaneKind::Signed)
		{
			continue;
		}
		if (lane.kind == LaneKind::Fixed && lane.bits <= 8)
		{
			continue; // flags and small enums do not move linearly
		}
		const int64_t a = static_cast<int64_t>(older.v[i]), c = static_cast<int64_t>(newer.v[i]);
		const int64_t step = c - a;
		// Rounded to nearest: step * ahead / span.
		const int64_t numerator = step * ahead;
		const int64_t moved = numerator >= 0 ? (numerator + span / 2) / span : -((-numerator + span / 2) / span);
		int64_t p = c + moved;
		if (lane.kind == LaneKind::Fixed)
		{
			p = std::max<int64_t>(0, std::min<int64_t>(p, static_cast<int64_t>(lane.max)));
		}
		out.v[i] = static_cast<uint64_t>(p);
	}
	return out;
}

Encoded EncodeLanes(const ValueType &type, const Lanes &lanes)
{
	BitStream bits;
	WriteAbsolute(type, lanes, bits);
	return Encoded::From(bits);
}

bool DecodeLanes(const ValueType &type, const Encoded &encoded, Lanes &out, ReadContext &context)
{
	EncodedReader in(encoded);
	return ReadAbsolute(type, in, out, context) && in.GetNumberOfUnreadBits() == 0;
}

void WriteValue(const ValueType &type, const void *value, BitStream &out, const WriteContext &context)
{
	if (type.empty)
	{
		return;
	}
	Lanes lanes;
	QuantizeValue(type, value, lanes, context);
	WriteAbsolute(type, lanes, out);
}

bool ReadValue(const ValueType &type, void *value, BitStream &in, ReadContext &context)
{
	if (type.empty)
	{
		return true;
	}
	Lanes lanes;
	return ReadAbsolute(type, in, lanes, context) && DequantizeValue(type, lanes, value, context);
}
} // namespace detail
} // namespace ecs
} // namespace MafiaNet

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
// -------------------------------------------------------------------------------------------
// Entropy coding: an adaptive binary range coder (LZMA's), each bit predicted from the 11 bits
// before it. Bit-packed replication data repeats short patterns (changed flags, prefix codes,
// the same shape entry after entry) that this learns within a message.
// -------------------------------------------------------------------------------------------

namespace ecs_lanes_detail
{
constexpr unsigned ProbBits = 11;
constexpr uint32_t ProbOne = 1u << ProbBits;
constexpr unsigned ProbShift = 5;
constexpr unsigned ContextBits = 11;
constexpr uint32_t TopValue = 1u << 24;

class RangeEncoder
{
public:
	explicit RangeEncoder(std::vector<unsigned char> &out)
	    : bytes(out)
	{
	}

	void Bit(uint16_t &prob, unsigned bit)
	{
		const uint32_t bound = (range >> ProbBits) * prob;
		if (bit == 0)
		{
			range = bound;
			prob = static_cast<uint16_t>(prob + ((ProbOne - prob) >> ProbShift));
		}
		else
		{
			low += bound;
			range -= bound;
			prob = static_cast<uint16_t>(prob - (prob >> ProbShift));
		}
		while (range < TopValue)
		{
			range <<= 8;
			ShiftLow();
		}
	}

	void Flush()
	{
		for (int i = 0; i < 5; ++i)
		{
			ShiftLow();
		}
	}

private:
	void ShiftLow()
	{
		if (static_cast<uint32_t>(low) < 0xFF000000u || (low >> 32) != 0)
		{
			unsigned char carry = cache;
			do
			{
				bytes.push_back(static_cast<unsigned char>(carry + static_cast<unsigned char>(low >> 32)));
				carry = 0xFF;
			} while (--cacheSize != 0);
			cache = static_cast<unsigned char>(static_cast<uint32_t>(low) >> 24);
		}
		++cacheSize;
		low = static_cast<uint32_t>(low) << 8;
	}

	std::vector<unsigned char> &bytes;
	uint64_t low = 0;
	uint32_t range = 0xFFFFFFFFu;
	unsigned char cache = 0;
	uint64_t cacheSize = 1;
};

class RangeDecoder
{
public:
	RangeDecoder(const unsigned char *data, std::size_t size)
	    : input(data), length(size)
	{
		for (int i = 0; i < 5; ++i)
		{
			code = (code << 8) | Next();
		}
	}

	unsigned Bit(uint16_t &prob)
	{
		const uint32_t bound = (range >> ProbBits) * prob;
		unsigned bit;
		if (code < bound)
		{
			range = bound;
			prob = static_cast<uint16_t>(prob + ((ProbOne - prob) >> ProbShift));
			bit = 0;
		}
		else
		{
			code -= bound;
			range -= bound;
			prob = static_cast<uint16_t>(prob - (prob >> ProbShift));
			bit = 1;
		}
		while (range < TopValue)
		{
			range <<= 8;
			code = (code << 8) | Next();
		}
		return bit;
	}

	// Reading well past the end means the input was not ours.
	bool Overran() const { return position > length + 4; }

private:
	uint32_t Next()
	{
		const uint32_t byte = position < length ? input[position] : 0;
		++position;
		return byte;
	}

	const unsigned char *input;
	std::size_t length, position = 0;
	uint32_t code = 0, range = 0xFFFFFFFFu;
};
} // namespace ecs_lanes_detail

using namespace ecs_lanes_detail;

void CompressBits(const unsigned char *data, BitSize_t bits, BitStream &out)
{
	std::vector<uint16_t> probs(std::size_t(1) << ContextBits, static_cast<uint16_t>(ProbOne / 2));
	std::vector<unsigned char> coded;
	coded.reserve(BITS_TO_BYTES(bits));
	RangeEncoder encoder(coded);
	uint32_t context = 0;
	const uint32_t mask = (1u << ContextBits) - 1;
	for (BitSize_t i = 0; i < bits; ++i)
	{
		const unsigned bit = (data[i >> 3] >> (7 - (i & 7))) & 1u;
		encoder.Bit(probs[context], bit);
		context = ((context << 1) | bit) & mask;
	}
	encoder.Flush();
	WriteVarBits(out, bits);
	WriteVarBits(out, coded.size());
	AppendBits(out, coded.data(), static_cast<BitSize_t>(coded.size() * 8));
}

bool DecompressBits(BitStream &in, BitStream &out)
{
	uint64_t bits, size;
	if (!ReadVarBits(in, bits) || bits > MaxRecordBits || !ReadVarBits(in, size) || size > BITS_TO_BYTES(MaxRecordBits) + 16 || size * 8 > in.GetNumberOfUnreadBits())
	{
		return false;
	}
	Encoded coded;
	if (!ReadEncoded(in, static_cast<BitSize_t>(size * 8), coded))
	{
		return false;
	}
	std::vector<uint16_t> probs(std::size_t(1) << ContextBits, static_cast<uint16_t>(ProbOne / 2));
	std::vector<unsigned char> plain(BITS_TO_BYTES(bits), 0);
	RangeDecoder decoder(coded.bytes.data(), coded.bytes.size());
	uint32_t context = 0;
	const uint32_t mask = (1u << ContextBits) - 1;
	for (uint64_t i = 0; i < bits; ++i)
	{
		const unsigned bit = decoder.Bit(probs[context]);
		if (bit)
		{
			plain[i >> 3] = static_cast<unsigned char>(plain[i >> 3] | (0x80u >> (i & 7)));
		}
		context = ((context << 1) | bit) & mask;
		if (decoder.Overran())
		{
			return false;
		}
	}
	out.Reset();
	AppendBits(out, plain.data(), static_cast<BitSize_t>(bits));
	return true;
}
} // namespace detail
} // namespace ecs
} // namespace MafiaNet
