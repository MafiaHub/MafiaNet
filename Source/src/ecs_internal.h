// Copyright (c) 2026, MafiaHub. MIT license.
//
// Private state of ECS replication (mafianet/ecs.h), shared by ecs.cpp (protocol, lifecycle,
// dispatch), ecs_values.cpp (type-erased values and reflection codecs), ecs_server.cpp and
// ecs_client.cpp.

#pragma once

#include "mafianet/ecs.h"
#include "mafianet/packet_priority.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/time.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace MafiaNet
{
namespace ecs
{
namespace detail
{
// Record kinds, the byte after ID_ECS_REPLICATION.
enum class Kind : uint8_t
{
	Hello = 1, // client -> server: u64 protocol hash
	HelloResult, // server -> client: u8 accepted, u64 server hash
	Update, // server -> client, reliable ordered: despawns, changes, authority
	Mutation, // server -> client, unreliable: u32 tick, u32 required update tick, u32 index, entities
	Ack, // client -> server, reliable: mutation indices
	Message, // either way: varuint message index, payload
	OwnerUpdate, // client -> server, unreliable: u32 sequence, owned entities' Writer::Owner values
	OwnerAck, // server -> client, reliable: owner update sequences
	Input, // client -> server, unreliable: varuint input index, varuint entity, u32 newest tick, framed inputs,
	// each with its view lag (1 / OriginFraction ticks)
	Tick, // server -> client, unreliable: u32 tick (heartbeat for the timeline)
	InputLead, // server -> client, unreliable: i32 smallest lead of the client's inputs lately
	Tokens, // server -> client, reliable ordered (update channel): u32 tick, (id, string) definitions
	Alive, // client -> server, unreliable, every AliveIntervalMs: its replication loop runs
	Snapshot, // server -> client, reliable ordered (update channel), once: the initial spawns were all sent
};

// How often a client tells the server its replication loop runs (Kind::Alive), so a client
// that froze can be told from one with nothing to say.
constexpr TimeMS AliveIntervalMs = 1000;

// Passes between two InputLead reports to a client that sends inputs.
constexpr uint32_t InputLeadInterval = 10;

// Bounds on what a remote peer may make us allocate or loop over.
constexpr uint64_t MaxRecordBits = 8ull * 1024 * 1024;
constexpr uint64_t MaxListLength = 1u << 20;
// Hierarchy levels a visibility check climbs (Flecs keeps hierarchies acyclic; this bounds the walk).
constexpr uint32_t MaxHierarchyDepth = 64;
constexpr uint64_t MaxInputsPerMessage = 64;
constexpr uint64_t MaxCollectionLength = 1u << 16;
constexpr uint64_t MaxStringLength = 1u << 20;
// Header bytes (ID, kind, ticks, index) plus RakNet/crypto overhead kept out of a datagram.
constexpr int MutationHeadroomBytes = 128;
constexpr uint32_t MinMutationMessageBytes = 256;

void WriteFramed(BitStream &out, BitStream &payload);
bool ReadFramed(BitStream &in, BitStream &payload);
Reliability ReliabilityOf(Channel channel);

inline bool TickNewer(uint32_t a, uint32_t b)
{
	return static_cast<int32_t>(a - b) > 0;
}

// Bumped when the records change shape without the registered components changing (part of the
// protocol hash, so peers of different versions refuse each other).
constexpr uint8_t WireVersion = 6;

// Origin time: when an owner read the values of an update from its game, as server-tick time in
// 1 / OriginFraction ticks. The server relays it with owner-written values as an age (units back
// from the message's tick).
constexpr unsigned OriginFraction = 16;
constexpr unsigned OriginFractionBits = 4;

struct OriginTime
{
	uint32_t tick = 0;
	uint8_t fraction = 0;
};

// a - b in units (wrap-safe on the tick).
inline int64_t OriginDiff(OriginTime a, OriginTime b)
{
	return static_cast<int64_t>(static_cast<int32_t>(a.tick - b.tick)) * OriginFraction + (static_cast<int64_t>(a.fraction) - static_cast<int64_t>(b.fraction));
}

inline OriginTime OriginAdd(OriginTime a, int64_t units)
{
	const int64_t total = static_cast<int64_t>(a.fraction) + units;
	int64_t ticks = total / static_cast<int64_t>(OriginFraction), fraction = total % static_cast<int64_t>(OriginFraction);
	if (fraction < 0)
	{
		fraction += OriginFraction;
		--ticks;
	}
	return {a.tick + static_cast<uint32_t>(ticks), static_cast<uint8_t>(fraction)};
}

// A clock that follows a target by running a little faster or slower than time: it never steps,
// short of a resync (the first use, or a target further than the limit).
struct SlewedClock
{
	double value = 0;
	bool started = false;

	// Advances by \a dtTicks at a rate within \a slew of 1, towards \a target. \return the rate.
	double Advance(double target, double dtTicks, double slew, double resyncTicks, bool &snapped)
	{
		snapped = false;
		if (dtTicks < 0)
		{
			dtTicks = 0;
		}
		const double error = target - (value + dtTicks);
		if (!started || !(error <= resyncTicks && error >= -resyncTicks))
		{
			snapped = started;
			started = true;
			value = target;
			return 1.0;
		}
		double rate = 1.0 + 0.1 * error;
		if (rate > 1.0 + slew)
		{
			rate = 1.0 + slew;
		}
		if (rate < 1.0 - slew)
		{
			rate = 1.0 - slew;
		}
		value += dtTicks * rate;
		return rate;
	}
};

inline uint64_t PopCount(uint64_t mask)
{
	uint64_t count = 0;
	for (; mask; mask &= mask - 1)
	{
		++count;
	}
	return count;
}

void BeginRecord(BitStream &out, Kind kind);

// -------------------------------------------------------------------------------------------
// Values (ecs_values.cpp)
// -------------------------------------------------------------------------------------------

// The network id an entity reference travels as: a server entity's NetworkId, a client entity's
// Remote id; 0 for none (or an entity the other peer cannot name).
uint64_t WireEntity(flecs::world_t *world, flecs::entity_t entity);
// Rule sets (which components an entry carries): a bitmask, or a count and indices, whichever is
// smaller for \a ruleCount rules.
void WriteRuleSet(BitStream &out, uint64_t mask, uint32_t ruleCount);
bool ReadRuleSet(BitStream &in, uint64_t &mask, uint32_t ruleCount);

// An encoded value, kept to compare, replay or resend it.
struct Encoded
{
	std::vector<unsigned char> bytes;
	BitSize_t bits = 0;

	bool operator==(const Encoded &other) const { return bits == other.bits && bytes == other.bytes; }

	static Encoded From(const BitStream &bits);
};

// A read-only stream over an Encoded value (valid while the value lives).
class EncodedReader : public BitStream
{
public:
	explicit EncodedReader(const Encoded &value)
	    : BitStream(const_cast<unsigned char *>(value.bytes.data()), static_cast<unsigned int>(value.bytes.size()), false)
	{
		SetWriteOffset(value.bits);
	}
};

template <class T>
void PushSample(std::deque<std::pair<uint32_t, T>> &samples, uint32_t tick, T value, uint32_t capacity)
{
	while (!samples.empty() && static_cast<int32_t>(samples.back().first - tick) >= 0)
	{
		samples.pop_back(); // a sample for this tick (or a newer one, after a resync) is replaced
	}
	samples.emplace_back(tick, std::move(value));
	while (samples.size() > (capacity ? capacity : 1))
	{
		samples.pop_front();
	}
}

// The sample at \a tick, or the newest older one; null when there is none.
template <class T>
const T *SampleAtOrBefore(const std::deque<std::pair<uint32_t, T>> &samples, uint32_t tick)
{
	for (auto it = samples.rbegin(); it != samples.rend(); ++it)
	{
		if (static_cast<int32_t>(it->first - tick) <= 0)
		{
			return &it->second;
		}
	}
	return nullptr;
}

// -------------------------------------------------------------------------------------------
// Bit codes (ecs_lanes.cpp)
// -------------------------------------------------------------------------------------------

// Bit copies at any offset, a byte at a time (BitStream's stream-to-stream copy goes a bit at a
// time when either side is unaligned).
inline void AppendBits(BitStream &out, const unsigned char *data, BitSize_t bits)
{
	if (bits)
	{
		out.WriteBits(data, bits, false);
	}
}

inline void AppendStream(BitStream &out, const BitStream &in)
{
	AppendBits(out, in.GetData(), in.GetNumberOfBitsUsed());
}

inline void AppendEncoded(BitStream &out, const Encoded &bits)
{
	AppendBits(out, bits.bytes.data(), bits.bits);
}

// Reads \a bits bits at the read offset into \a out.
bool ReadEncoded(BitStream &in, BitSize_t bits, Encoded &out);

// A bit writer for hot assembly loops: bits accumulate in a word and leave a byte at a time. It
// writes the same bits, in the same order, as the BitStream helpers (WriteBitsU, WriteGap,
// AppendEncoded), without BitStream's per-call checks.
class FastBitWriter
{
public:
	void Clear()
	{
		bytes.clear();
		acc = 0;
		accBits = 0;
	}

	BitSize_t Bits() const { return static_cast<BitSize_t>(bytes.size() * 8 + accBits); }

	void Bit(bool bit) { Put(bit ? 1u : 0u, 1); }

	// As WriteBitsU: little-endian bytes, the last one's low bits.
	void Value(uint64_t value, unsigned bits)
	{
		unsigned k = 0;
		for (; k + 8 <= bits; k += 8)
		{
			Put((value >> k) & 0xff, 8);
		}
		if (bits > k)
		{
			Put((value >> k) & ((1u << (bits - k)) - 1), bits - k);
		}
	}

	// As WriteGap.
	void Gap(uint64_t gap);

	// As AppendEncoded.
	void Append(const Encoded &bits)
	{
		const std::size_t full = bits.bits / 8;
		for (std::size_t i = 0; i < full; ++i)
		{
			Put(bits.bytes[i], 8);
		}
		const unsigned rest = static_cast<unsigned>(bits.bits % 8);
		if (rest)
		{
			Put(static_cast<uint64_t>(bits.bytes[full]) >> (8 - rest), rest);
		}
	}

	// What was written, as an Encoded value.
	void Into(Encoded &out) const
	{
		out.bits = Bits();
		out.bytes.assign(bytes.begin(), bytes.end());
		if (accBits)
		{
			out.bytes.push_back(static_cast<unsigned char>(acc << (8 - accBits)));
		}
	}

	// Appends what was written to \a out.
	void Into(BitStream &out)
	{
		const BitSize_t total = Bits();
		if (accBits)
		{
			bytes.push_back(static_cast<unsigned char>(acc << (8 - accBits)));
		}
		AppendBits(out, bytes.data(), total);
		if (accBits)
		{
			bytes.pop_back();
		}
	}

private:
	void Put(uint64_t value, unsigned bits) // at most 8 at a time from the callers above
	{
		acc = (acc << bits) | value;
		accBits += bits;
		while (accBits >= 8)
		{
			accBits -= 8;
			bytes.push_back(static_cast<unsigned char>(acc >> accBits));
		}
		acc &= (uint64_t(1) << accBits) - 1;
	}

	std::vector<unsigned char> bytes;
	uint64_t acc = 0;
	unsigned accBits = 0;
};

// Entropy coding of a record's payload (ServerConfig::compressMessages): the bit count, the
// coded size, the range-coded bytes. Decompressing refuses malformed input.
void CompressBits(const unsigned char *data, BitSize_t bits, BitStream &out);
bool DecompressBits(BitStream &in, BitStream &out);
// A record kind with this bit set carries a compressed payload.
constexpr uint8_t CompressedKind = 0x80;
void WriteBitsU(BitStream &out, uint64_t value, unsigned bits);
bool ReadBitsU(BitStream &in, uint64_t &value, unsigned bits);
// Unsigned values, small ones short: 4, 8, 16, 32 or 64 bits after a unary prefix.
void WriteVarBits(BitStream &out, uint64_t value);
bool ReadVarBits(BitStream &in, uint64_t &value);
// The age of an origin time at its message's tick, in origin units (-1: the values have none):
// 8 bits up to 7.9 ticks, then 13, 23 or 40. Reading refuses an age past MaxOriginAge.
constexpr uint64_t MaxOriginAge = uint64_t(1) << 36;
void WriteOriginAge(BitStream &out, int64_t age);
bool ReadOriginAge(BitStream &in, int64_t &age);
unsigned OriginAgeBits(int64_t age);
// Gaps between sorted ids (Gaffer's relative index encoding): 3, 6, 10 or 32 bits.
void WriteGap(BitStream &out, uint64_t gap);
// A network id travelling alone: see WriteNetworkId (ecs_codec.h).
void WriteNetworkId(FastBitWriter &out, uint64_t id);
bool ReadGap(BitStream &in, uint64_t &gap);
unsigned BitsFor(uint64_t maxValue);

inline uint64_t ZigZag(int64_t v)
{
	return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
}

inline int64_t UnZigZag(uint64_t v)
{
	return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1);
}

// -------------------------------------------------------------------------------------------
// Lanes: a value as a list of integers, the unit of quantization and delta encoding
// -------------------------------------------------------------------------------------------

enum class LaneKind : uint8_t
{
	Fixed, // an unsigned integer of `bits` bits
	Signed, // a signed integer (zigzag var-bits)
	Float32, // raw IEEE bits
	Float64,
	Entity, // a network id
	Blob, // an encoded subtree (strings, collections, opaque types, hand-written codecs)
	Token // a std::string as its id in the server's token table (ecs::Token)
};

enum class LaneSource : uint8_t
{
	Bool,
	U8,
	I8,
	U16,
	I16,
	U32,
	I32,
	U64,
	I64,
	UPtr,
	IPtr,
	F32,
	F64,
	RangedInt, // an integer member with a Flecs range: value - min in `bits`
	QuantF32, // a bounded quantized float: (value - min) / precision in `bits`
	QuantF64,
	ScaledF32, // an unbounded quantized float: value / precision, signed
	ScaledF64,
	QuatIndex, // smallest-three: the index of the largest component (first of four lanes)
	QuatPart, // smallest-three: one of the three others
	EntityRef,
	BlobReflect, // the subtree at `offset` of reflected type `type`
	BlobCodec, // the whole value through its Codec trait
	TokenString, // a std::string member with ecs::Token
	BlobVector // a reflected std::vector (ecs::ReflectVector) at `offset` of opaque type `type`:
	// its elements framed one by one, so changes travel per element
};

// ecs::Token strings by id. The server gives every distinct string an id (0: the empty string);
// a client knows the ids it was sent definitions of.
constexpr uint64_t MaxTokens = 1u << 20;
// Passes between two sweeps of the server's token table.
constexpr uint32_t TokenSweepInterval = 64;

struct TokenTable
{
	explicit TokenTable(bool assignsIds = false)
	    : assigns(assignsIds) {}

	bool assigns; // the server's: unknown strings get ids
	std::unordered_map<std::string, uint32_t> ids;
	std::vector<std::string> strings{std::string()};
	// The server: the pass each id was last seen in a recorded value, the freed ids, the ids
	// reused since the server last told the clients (it clears their knowledge of them).
	uint32_t tick = 0;
	std::vector<uint32_t> lastUsed{0};
	std::vector<uint32_t> freed, reused;
	uint64_t reuses = 0;

	// A string's id; on a client, an unknown string gets one no definition has.
	uint32_t Id(const std::string &text)
	{
		if (text.empty())
		{
			return 0;
		}
		auto found = ids.find(text);
		if (found != ids.end())
		{
			return found->second;
		}
		if (!assigns)
		{
			return UINT32_MAX;
		}
		uint32_t id;
		if (!freed.empty())
		{
			// A reclaimed id: every client must be sent its new definition.
			id = freed.back();
			freed.pop_back();
			strings[id] = text;
			reused.push_back(id);
			++reuses;
		}
		else
		{
			if (strings.size() >= MaxTokens)
			{
				return UINT32_MAX;
			}
			id = static_cast<uint32_t>(strings.size());
			strings.push_back(text);
			lastUsed.push_back(0);
		}
		ids.emplace(text, id);
		lastUsed[id] = tick;
		return id;
	}

	// The server: ids no recorded value has used for more than \a quarantine passes are freed
	// (marked: the ids in \a used). A freed id is reused for a new string only once no client can
	// decode a value that carries it as the old one: the server never uses baselines that old.
	template <class ForEachUsed>
	void Sweep(uint32_t now, uint32_t quarantine, ForEachUsed &&forEachUsed)
	{
		forEachUsed([&](uint64_t id)
		            {
			if (id > 0 && id < lastUsed.size()){
				lastUsed[static_cast<std::size_t>(id)] = now;
} });
		for (uint32_t id = 1; id < strings.size(); ++id)
		{
			if (!strings[id].empty() && now - lastUsed[id] > quarantine)
			{
				ids.erase(strings[id]);
				strings[id].clear();
				freed.push_back(id);
			}
		}
	}

	std::size_t Live() const { return ids.size(); }

	const std::string *Find(uint64_t id) const
	{
		if (id == 0)
		{
			return &strings[0];
		}
		return id < strings.size() && !strings[id].empty() ? &strings[static_cast<std::size_t>(id)] : nullptr;
	}

	// A client: a definition the server sent.
	bool Define(uint64_t id, std::string text)
	{
		if (id == 0 || id >= MaxTokens || text.empty())
		{
			return false;
		}
		if (strings.size() <= id)
		{
			strings.resize(static_cast<std::size_t>(id) + 1);
		}
		if (!strings[id].empty())
		{
			ids.erase(strings[id]);
		}
		ids[text] = static_cast<uint32_t>(id);
		strings[static_cast<std::size_t>(id)] = std::move(text);
		return true;
	}
};

struct Lane
{
	LaneKind kind = LaneKind::Fixed;
	LaneSource source = LaneSource::U32;
	uint8_t bits = 0;
	ecs_primitive_kind_t primitive = static_cast<ecs_primitive_kind_t>(0); // RangedInt's storage
	uint32_t offset = 0;
	double min = 0, precision = 1;
	uint64_t max = 0; // largest quantized value (Fixed lanes)
	flecs::entity_t type = 0; // a Blob lane's type
	// Read from the reflection when the lanes are built (the protocol is frozen from then on), so
	// encoding and decoding look nothing up. Type info pointers are stable; the opaque callbacks are
	// copied, not pointed to (component storage moves).
	const ecs_type_info_t *info = nullptr; // a Blob lane's type
	flecs::entity_t element = 0; // BlobVector's element type
	const ecs_type_info_t *elementInfo = nullptr;
	ecs_meta_serialize_t serialize = nullptr; // BlobVector's opaque callbacks
	void *(*ensureElement)(void *dst, size_t elem) = nullptr;
	void (*resize)(void *dst, size_t count) = nullptr;
};

struct Lanes
{
	std::vector<uint64_t> v; // one per lane (a Blob lane: its index in blobs)
	std::vector<Encoded> blobs; // the encoded subtrees, in lane order

	bool operator==(const Lanes &other) const { return v == other.v && blobs == other.blobs; }
};

struct ValueType;
// Builds the lanes of a type from its reflection and traits; hashes them into \a layout.
bool BuildLanes(flecs::world_t *world, ValueType &type, std::string &error);
void QuantizeValue(const ValueType &type, const void *value, Lanes &out, const WriteContext &context);
// \return false when a blob does not decode.
bool DequantizeValue(const ValueType &type, const Lanes &lanes, void *value, ReadContext &context);
// Every lane in full.
void WriteAbsolute(const ValueType &type, const Lanes &lanes, BitStream &out);
bool ReadAbsolute(const ValueType &type, BitStream &in, Lanes &out, ReadContext &context);
// Each lane against \a base: a changed bit, then a short delta (or the value).
void WriteDelta(const ValueType &type, const Lanes &lanes, const Lanes &base, BitStream &out);
void WriteDelta(const ValueType &type, const Lanes &lanes, const Lanes &base, FastBitWriter &out);
void WriteVarBits(FastBitWriter &out, uint64_t value);
void WriteOriginAge(FastBitWriter &out, int64_t age);
void WriteRuleSet(FastBitWriter &out, uint64_t mask, uint32_t ruleCount);
// \a base null: parsed only (the values are meaningless; nothing is validated but the shape).
bool ReadDelta(const ValueType &type, BitStream &in, const Lanes *base, Lanes &out, ReadContext &context);
// \a base extrapolated linearly from \a older (at tick \a olderTick) through \a newer (at
// \a newerTick) to \a tick; integer lanes only, others keep \a newer.
Lanes Extrapolated(const ValueType &type, const Lanes &older, uint32_t olderTick, const Lanes &newer, uint32_t newerTick, uint32_t tick);
Encoded EncodeLanes(const ValueType &type, const Lanes &lanes);
bool DecodeLanes(const ValueType &type, const Encoded &encoded, Lanes &out, ReadContext &context);

// A type the protocol carries (a replicated component, an input or a message), with its codec.
struct ValueType
{
	std::string name; // the wire name
	flecs::entity_t id = 0;
	const ecs_type_info_t *info = nullptr;
	bool empty = false; // a tag: no value
	std::string codecId;
	uint16_t codecVersion = 0;
	uint64_t layout = 0; // hash of the lanes and the reflected layout
	// Numbers only (no entity reference, no blob, no token): quantizing it touches nothing
	// shared, so different entities' values may be quantized at once.
	bool pure = false;
	// The indices of its Token lanes.
	std::vector<uint32_t> tokenLanes;
	flecs::world_t *world = nullptr;
	std::vector<Lane> lanes;
	Lanes defaults; // a default-constructed value's lanes: the baseline of spawns
	// The Codec trait's functions (BlobCodec).
	std::function<void(const void *, BitStream &, const WriteContext &)> codecWrite;
	std::function<bool(void *, BitStream &, ReadContext &)> codecRead;
};

// The value in full (quantized): Quantize + WriteAbsolute; ReadAbsolute + Dequantize (false on
// malformed input). Nothing for a tag.
void WriteValue(const ValueType &type, const void *value, BitStream &out, const WriteContext &context);
bool ReadValue(const ValueType &type, void *value, BitStream &in, ReadContext &context);

// A default-constructed value of a type, destroyed with it.
class Scratch
{
public:
	explicit Scratch(const ValueType &type);
	~Scratch();
	Scratch(const Scratch &) = delete;
	Scratch &operator=(const Scratch &) = delete;

	void *Get() { return pointer; }

	const void *Get() const { return pointer; }

	// Copies \a source (a value of the type) into this one; false when the type cannot be copied.
	bool Assign(const void *source);

private:
	const ecs_type_info_t *info;
	alignas(std::max_align_t) unsigned char inlined[64]; // small values: no allocation
	std::vector<std::max_align_t> storage;
	void *pointer = nullptr;
};

// The reflection of \a type (null when it has none or is not alive).
const EcsType *TypeOf(flecs::world_t *world, flecs::entity_t type);
// The primitive kind a primitive, enum or bitmask is stored as; 0 for anything else.
ecs_primitive_kind_t ScalarKind(flecs::world_t *world, flecs::entity_t type);

// Copies a value of \a type (one Flecs can copy) over another.
inline void CopyValue(const ValueType &type, void *destination, const void *source)
{
	if (type.info->hooks.copy)
	{
		type.info->hooks.copy(destination, source, 1, type.info);
	}
	else
	{
		std::memcpy(destination, source, static_cast<std::size_t>(type.info->size));
	}
}

// A default-constructed value of any type with type info (size 0: no storage).
class TypedScratch
{
public:
	TypedScratch(const ecs_type_info_t *info);
	~TypedScratch();
	TypedScratch(const TypedScratch &) = delete;
	TypedScratch &operator=(const TypedScratch &) = delete;

	void *Get() { return pointer; }

private:
	const ecs_type_info_t *info;
	std::vector<std::max_align_t> storage;
	void *pointer = nullptr;
};

// The reflection codec of a subtree (strings, collections, opaque types): self-delimiting.
bool EncodeReflected(flecs::world_t *world, flecs::entity_t type, const void *value, BitStream &out, const WriteContext &context);
bool DecodeReflected(flecs::world_t *world, flecs::entity_t type, void *value, BitStream &in, ReadContext &context);
// Validates that a reflected subtree can be carried, hashing its layout.
bool ReflectedLayout(flecs::world_t *world, flecs::entity_t type, uint64_t &hash, std::string &error, bool underOpaque);
uint64_t MixHash(uint64_t hash, uint64_t value);
uint64_t MixHash(uint64_t hash, const char *text);

// Resolves the codec of \a type: its Codec trait, else nothing for a tag, else its reflection.
bool ResolveValueType(flecs::world_t *world, flecs::entity_t type, ValueType &out, std::string &error);
// Encodes the entity's value of \a type (nothing for a tag).
void EncodeComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, BitStream &out, const WriteContext &context);
Encoded EncodeComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, const WriteContext &context);
// Sets the entity's component from a decoded value (adds a tag).
void SetComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, const void *value);
// Decodes a value and sets it on the entity; false on malformed input, the entity untouched.
bool ApplyComponent(flecs::world_t *world, flecs::entity_t entity, const ValueType &type, BitStream &in, ReadContext &context);

// -------------------------------------------------------------------------------------------
// Protocol
// -------------------------------------------------------------------------------------------

struct Rule
{
	ValueType value;
	Replicate options;
	bool predicted = false;
	bool extrapolate = false; // ecs::Extrapolate
	uint32_t rewindTicks = 0; // ecs::LagCompensate (server: values kept for ecs::Rewind)
	// ecs::VisibleAmong: the relationship a client must share a target of with the entity (0: none).
	flecs::entity_t among = 0;
	Interpolate interpolate;
	Validate validate;
};

// A component with the PredictLocal trait (client: recorded and rolled back with the prediction).
struct LocalRule
{
	ValueType value; // its id and type info (no codec)
	bool singleton = false; // flecs::Singleton: kept for the component's own entity
};

struct MessageType
{
	ValueType value;
	Message options;
};

struct InputType
{
	ValueType value;
};

struct OutgoingMessage
{
	Channel channel;
	BitStream bits;
};

// -------------------------------------------------------------------------------------------
// Server
// -------------------------------------------------------------------------------------------

// The events of ecs_events.h. One is recorded only while an observer in the world asks for it.
using EventValue = std::variant<EnteredView, LeftView, OwnerWriteRefused, RecordRejected, ProtocolMismatch, MessageFlood, Mispredicted>;

template <class T, class Variant>
struct EventIndex;

template <class T, class... Rest>
struct EventIndex<T, std::variant<T, Rest...>>
{
	static constexpr uint32_t value = 0;
};

template <class T, class First, class... Rest>
struct EventIndex<T, std::variant<First, Rest...>>
{
	static constexpr uint32_t value = 1 + EventIndex<T, std::variant<Rest...>>::value;
};

template <class T>
constexpr uint32_t EventBit = 1u << EventIndex<T, EventValue>::value;

// One recorded, for the entity it is emitted on.
struct RecordedEvent
{
	flecs::entity_t on = 0;
	EventValue value;
};

// How many of the events a remote peer can cause were recorded this frame (MaxReportsPerFrame).
struct ReportCount
{
	uint32_t frame = 0, count = 0;
};

struct ClientRecord;

// What the server tracks for one replicated entity.
struct EntityRecord
{
	// Per rule: the tick of the last observed write (0: never).
	std::vector<uint32_t> changeTick;
	// Components present at the start of the current pass.
	uint64_t mask = 0;
	// Highest changeTick, to skip unchanged entities quickly.
	uint32_t lastChange = 0;
	// The owning client entity (0: the server) and the authority epoch, bumped by every change of
	// owner and every correction.
	flecs::entity_t owner = 0;
	uint32_t epoch = 0;
	bool correction = false;
	// Newest owner write sequence applied (per epoch).
	uint32_t lastOwnerSeq = 0;
	// When the owner read the owner-written values the entity holds (relayed with them); none when
	// the server wrote one of them since, or the entity has no owner. The floor is the newest
	// origin time accepted from the current owner (per epoch): origin times only go forward.
	bool hasOrigin = false, hasOriginFloor = false;
	OriginTime origin, originFloor;
	// Tracked in the interest grid.
	bool spatial = false;
	// Its parent (ChildOf or Flecs' Parent) when that is replicated too (0: none): sent with its
	// spawn and structure, and the entity is visible to a client only with it.
	flecs::entity_t parent = 0;
	// PreSpawned: its salt and the tick being simulated when it was set (sent with its spawns, so
	// the client that predicted the entity adopts its own).
	bool preSpawned = false;
	uint64_t preSpawnSalt = 0;
	uint32_t preSpawnTick = 0;
	// Its network id: the index (what it is named by among the entities a client has) and the
	// generation (sent with its spawn, and wherever the id travels alone).
	uint32_t netId = 0;
	uint32_t netGeneration = 0;

	NetworkId Id() const { return NetworkId::Of(netId, netGeneration); }

	// Rules added since the last pass (their histories start afresh).
	uint64_t addedSincePass = 0;

	// Mutation bodies encoded during the current pass, by component mask and baseline ticks:
	// clients that acknowledged the same ticks get the same bytes. Client passes run in parallel:
	// readers scan what is published (an atomic tick and count) without a lock; a miss encodes
	// under the entity's own lock and publishes. Slots never move during a pass.
	struct EncodedBody
	{
		uint64_t mask = 0;
		uint32_t base = 0, prev = 0;
		Encoded bits;
		std::vector<uint32_t> ruleBits; // per rule, with ServerConfig::componentStats
	};

	struct EncodeCache
	{
		static constexpr unsigned Slots = 8;
		std::mutex lock;
		std::atomic<uint64_t> published{0}; // tick << 8 | count
		std::array<EncodedBody, Slots> slots;
	};

	std::unique_ptr<EncodeCache> encoded = std::make_unique<EncodeCache>();

	// The clients that know the entity: a changed value is offered to them only.
	// With each client's shard (ClientRecord::shard): offering is split by shard over threads
	// without reading the client records.
	struct Knower
	{
		ClientRecord *client;
		uint32_t shard;
	};

	std::vector<Knower> knownBy;
	// Per rule: the quantized values by the tick they were set (the newest is the current one);
	// ticks within the delta window, plus the newest older one. Cleared when the component goes.
	std::vector<std::deque<std::pair<uint32_t, Lanes>>> history;

	// Per LagCompensate rule: its values on the time clients present them at (ticks), oldest
	// first, within LagCompensate::ticks plus the newest older one (ecs::Rewind). \a owner: set by
	// the owner update being applied, dated by its origin time once that is known.
	struct RewindSample
	{
		double time = 0;
		std::unique_ptr<Scratch> value; // storage, kept for reuse even while absent
		bool owner = false;
		bool absent = false; // the component was removed at this time
	};

	// A vector, not a deque: MSVC's std::deque move is not noexcept, so a vector of deques of
	// move-only samples would be copied when it grows (and does not compile). The window is short.
	std::vector<std::vector<RewindSample>> rewind;
};

// The mutation bodies one client's pass encodes for itself alone. Their addresses stay put until it is
// destroyed. The storage is the thread's, used again by the next pass it runs (one at a time), and
// keeps no more than the bounds below between passes.
class PrivateBodies
{
public:
	static constexpr std::size_t KeptBodies = 1024, KeptBodyBytes = 1024;

	static std::deque<EntityRecord::EncodedBody> &Storage()
	{
		thread_local std::deque<EntityRecord::EncodedBody> bodies;
		return bodies;
	}

	PrivateBodies() = default;
	PrivateBodies(const PrivateBodies &) = delete;
	PrivateBodies &operator=(const PrivateBodies &) = delete;

	~PrivateBodies()
	{
		while (bodies.size() > KeptBodies)
		{
			bodies.pop_back();
		}
		for (std::size_t i = 0; i < std::min(used, bodies.size()); ++i)
		{
			if (bodies[i].bits.bytes.capacity() > KeptBodyBytes)
			{
				bodies[i] = {};
			}
		}
	}

	EntityRecord::EncodedBody &Next()
	{
		if (used == bodies.size())
		{
			bodies.emplace_back();
		}
		return bodies[used++];
	}

private:
	std::deque<EntityRecord::EncodedBody> &bodies = Storage();
	std::size_t used = 0;
};

// What one client knows about one entity.
struct KnownEntity
{
	uint64_t mask = 0; // components the client has
	uint32_t ackedTick = 0; // every change up to this tick has reached the client
	uint32_t prevAckedTick = 0; // the acknowledged tick before ackedTick (0: none)
	// Baselines before this tick are not used (the client may not hold the server's values for
	// owner-written components it wrote itself).
	uint32_t baseFloor = 0;
	// The last mutation of the entity; the first since every earlier one was acknowledged, and the
	// acknowledged tick then. The client received no value in between, so however old that tick is,
	// it keeps the values of it for the delta window from burstStart on.
	uint32_t sentTick = 0;
	uint32_t burstStart = 0;
	uint32_t burstBase = 0;
	uint32_t epochSent = 0; // the authority epoch the client was told about
	bool owned = false; // the client was told it owns the entity
	bool paused = false; // out of view but kept by the client (RetainOnClients)
	uint8_t tierInterval = 1; // its proximity tier's send interval for this client (rankTiers)
	uint32_t netId = 0; // the entity's network id (staggers due ticks without a lookup)
	bool hasParentSent = false; // the parent the client was told about (its network id)
	uint32_t parentSent = 0;
	// Queued in the client's send wheel for dueTick (values it has not acknowledged).
	bool queued = false;
	uint32_t dueTick = 0;
	bool held = false; // its due tick came between two mutation messages (ClientRecord::mutationStride)
	float accumulated = 0; // priority accumulated while a budget deferred it
};

struct PendingMutation
{
	uint32_t tick = 0;
	TimeMS sentAt = 0;
	std::vector<flecs::entity_t> entities;
};

// Inputs of one type for one entity, by tick.
// An input for one tick, with how many ticks behind it its client presented the others
// (InputStatus::viewTick).
struct BufferedInput
{
	Encoded value;
	double viewLag = 0;
};

struct InputBuffer
{
	std::map<uint32_t, BufferedInput> ticks;
	bool seen = false;
	// The newest view lag received, for a tick without its own input.
	double viewLag = 0;
	// The view tick of the input last applied: a missed input keeps it, with the input.
	double appliedView = 0;
	bool hasAppliedView = false;
};

struct ClientRecord
{
	flecs::entity_t entity = 0;
	PeerGuid guid{};
	// The GUID with its connection index: sends find the connection without a search.
	RakNetGUID rakGuid;
	SystemAddress address;
	bool authorized = false;
	// Its entity has ecs::Admitted (ServerConfig::requireAdmission).
	bool admitted = false;
	// Kind::Snapshot went: every entity visible at its first served pass was spawned.
	bool snapshotSent = false;
	// The initial snapshot's entities not yet spawned or gone from view, taken at the first served
	// pass (snapshotTaken); spawns queued later do not hold the snapshot back.
	bool snapshotTaken = false;
	std::unordered_set<flecs::entity_t> snapshotPending;

	// Whether the server replicates to it now: authorized, and admitted when admission is required.
	bool Served(const ServerConfig &config) const { return authorized && (admitted || !config.requireAdmission); }

	// This pass: the components inserted per entity (not mutations yet), and whether anything was
	// sent (else a heartbeat goes).
	std::unordered_map<flecs::entity_t, uint64_t> insertedNow;
	bool sentThisPass = false;
	// The connection's MTU, refreshed now and then (RakPeer looks it up by a linear search).
	uint32_t mutationMessageBytes = 0;
	uint32_t mtuCheckedTick = 0; // the tick of the next check
	std::unordered_map<flecs::entity_t, KnownEntity> known;
	std::map<uint32_t, PendingMutation> pending; // by mutation index (16 bits on the wire)
	std::vector<uint32_t> acksReceived; // mutation indices acknowledged since the last pass
	uint32_t shard = 0; // which offering job feeds it (OfferShards)
	uint32_t nextMutationIndex = 1;
	uint32_t lastUpdateTick = 0;
	std::vector<std::unique_ptr<OutgoingMessage>> outgoing;
	std::vector<uint32_t> ownerAcks;
	// The pass visits only what changed. The first pass after authorization (or a change of the
	// visibility policy) checks every entity instead.
	bool fullScan = true;
	// A VisibleAmong relationship of the client's entity changed: the components of every entity
	// it knows are checked again at its next pass.
	bool audienceDirty = false;
	// A fingerprint of the visible set at the last diff (unchanged: no diff needed).
	uint64_t viewFingerprint = 0;
	bool tiersStale = false; // entities were spawned since the tiers were last assigned
	SpatialPoint tierFacing{}; // the observer's direction when the tiers were last assigned
	SpatialPoint tierFocus{}; // the observer's position when the tiers were last assigned
	SpatialPoint tierCamera{}; // and its camera's (its position without one)
	uint32_t tierScale = 1; // ClientBudget::tierScale, the adaptive rate and
	float tierRate = 1; // ServerConfig::adaptiveTierScaleMax the tiers were last
	uint32_t tierMost = 0; // assigned with
	bool tiered = false; // the known entities hold tier intervals (reset when tiers stop)
	// The adaptive tier scale (ServerConfig::adaptiveTierScaleMax): the share of the tiers' full
	// update rate the client gets, the calm samples since its connection was last congested (never:
	// UINT32_MAX), the tick of the next sample, whether one was taken since the scale was turned on,
	// and the messages expired and the mutation messages sent at the last one.
	float adaptiveRate = 1;
	uint32_t adaptiveCalm = UINT32_MAX;
	uint32_t adaptiveCheckTick = 0;
	bool adaptiveSampled = false;
	uint64_t adaptiveExpired = 0;
	uint64_t adaptiveSent = 0;
	// Passes per mutation message: more than 1 for a congested client (MutationStride).
	uint32_t mutationStride = 1;
	// Spatial entities the client's observer saw at the last pass (diffed against the grid).
	std::vector<flecs::entity_t> inView; // sorted
	// Visible entities waiting for the spawn budget.
	std::unordered_set<flecs::entity_t> pendingSpawns;
	// Known entities that may have values the client has not acknowledged, by the tick they are
	// next due (slot dueTick % WheelSlots; an entry whose KnownEntity has another dueTick is stale
	// and skipped). A pass reads only its own slot: entities not due cost nothing (the Replication
	// Graph's frequency buckets).
	static constexpr uint32_t WheelSlots = 64;
	std::array<std::vector<flecs::entity_t>, WheelSlots> wheel;
	// Entities whose values changed this pass, queued for this client's pass.
	std::vector<flecs::entity_t> offered;
	ReportCount reports;
	// EnteredView (true) and LeftView of this pass, while observed: recorded after the (parallel) passes.
	std::vector<std::pair<flecs::entity_t, bool>> viewChanges;
	// Entities this pass made known or unknown to the client: their records' knownBy lists are
	// updated after the (parallel) client passes.
	std::vector<flecs::entity_t> knownAdded, knownRemoved;
	// Per rule, with ServerConfig::componentStats (published as ComponentTraffic).
	std::vector<ComponentBytes> traffic;
	// When the server last received a record from the client (a stalled client's Delegated
	// entities go to others; DelegationPolicy::graceMs).
	TimeMS lastHeardMs = 0;
	// The token ids the client was sent definitions of.
	std::vector<bool> tokensKnown;
	// By (entity, input index).
	std::map<std::pair<flecs::entity_t, uint32_t>, InputBuffer> inputs;
	// Smallest (newest input tick - tick being simulated) seen since the last InputLead report.
	int32_t minInputLead = INT32_MAX;
	// The accounting of the client's messages against ServerConfig::messageRateLimit (or its
	// ClientMessageLimit); made with the first message a limit applies to.
	std::unique_ptr<InboundRateLimiter> messageLimiter;
	// The connection is being closed for a message flood (FloodAction::Disconnect): its records are
	// ignored until the peer reports the close.
	bool closingForMessageFlood = false;
	// It registered another protocol and is being closed: its records are ignored, and DropMismatched() drops it once
	// ProtocolMismatch is emitted on its entity.
	bool mismatched = false;
	// The connection closed and its closure waits for the shared peer's poller: a new connection of
	// the GUID may already be up (ServerConnectionClosing).
	bool closed = false;
	ReplicationStats stats;
};

// Offering changed values to the clients that know them runs as this many jobs, each feeding
// the clients of its shard.
constexpr uint32_t OfferShards = 16;

struct ServerSide
{
	ServerConfig config;
	TokenTable tokens{true};
	std::vector<PeerGuid> mismatched; // the clients DropMismatched() drops at the end of this Receive()
	std::unordered_map<flecs::entity_t, EntityRecord> entities;
	std::vector<std::pair<flecs::entity_t, uint32_t>> despawned; // since the last pass, with their network ids
	// Network ids: by id, the entity; freed ids wait out a quarantine (release tick, id).
	std::unordered_map<uint32_t, flecs::entity_t> entityByNetId;

	// Freed indices, oldest first: given again from \c tick on, with \c generation.
	struct FreedNetId
	{
		uint32_t tick = 0, index = 0, generation = 0;
	};

	std::deque<FreedNetId> freedNetIds;
	uint32_t nextNetId = 1;
	uint32_t nextShard = 0; // clients are dealt to offering shards in turn
	std::vector<flecs::entity_t> unnamed; // tracked since the last pass, NetworkId not set yet
	// Ids handed out for entities referenced before they are replicated: the client's placeholder
	// becomes the entity when it is (replicon's entity mapping). Freed when such an entity dies.
	std::unordered_map<flecs::entity_t, NetworkId> reservedNetIds;
	std::unordered_map<PeerGuid, ClientRecord> clients;
	uint32_t tick = 0;
	// When the last pass ran, and how long after the one before it (0: not known yet).
	TimeMS lastPassMs = 0, passMs = 0;
	// The entity an owner update is being applied to (its writes keep the origin time; any other
	// write to an owner-written component drops it).
	flecs::entity_t applyingOwnerEntity = 0;
	flecs::entity_t observerScope = 0; // the parent of replication's observers
	flecs::entity_t delegatedQuery = 0; // Delegated entities (cached)
	std::unique_ptr<InterestGrid> grid;
	std::unordered_set<flecs::entity_t> interestDirty;
	std::unordered_set<flecs::entity_t> observerDirty;
	std::unordered_set<flecs::entity_t> ownerDirty;
	// Since the last pass, filled by observers so a pass never walks the whole world: entities
	// whose replicated components were added or removed, whose values were set, whose visibility
	// may have changed (new, spatial or not, VisibleTo / HiddenFrom), and pending corrections.
	std::unordered_set<flecs::entity_t> structureDirty;
	std::unordered_set<flecs::entity_t> valueDirty;
	std::unordered_set<flecs::entity_t> visibilityDirty;
	std::unordered_set<flecs::entity_t> corrections;
	// Hierarchy: entities whose parent may have changed (taken up before the pass), and the
	// replicated children of each replicated parent (EntityRecord::parent the other way).
	std::unordered_set<flecs::entity_t> parentDirty;
	std::unordered_map<flecs::entity_t, std::vector<flecs::entity_t>> children;
	bool shareEncodings = false; // more than one authorized client this pass
	bool anySendInterval = false, anyPriority = false; // this pass
	// Rule masks by option.
	uint64_t ownerOnlyMask = 0, ownerWriterMask = 0, onceMask = 0, tagMask = 0, amongMask = 0;
};

// -------------------------------------------------------------------------------------------
// Client
// -------------------------------------------------------------------------------------------

using History = std::deque<std::pair<uint32_t, Encoded>>;
using LaneHistory = std::deque<std::pair<uint32_t, Lanes>>;

// A value to present, at the time its writer gave it (the message's tick for the server's).
struct PresentSample
{
	double origin = 0;
	uint32_t tick = 0; // of the message that carried it
	// The tick its entity was presented at when it arrived: the entity moves to it from then on,
	// not from the previous value's time (a move after a rest, or after values were lost, takes the
	// time that is left and shows no jump).
	double known = 0;
	Lanes lanes;
	bool ownerDated = false;
	// Its value, decoded once, on first use; none for numbers only (ValueType::pure: cheaper to
	// decode again) or for one that names entities (`mapped`: decoded again each time, what it
	// names may be spawned or gone since). Shared by copies (MSVC copies a vector of deques when
	// it grows): it is never written once decoded.
	std::shared_ptr<const Scratch> decoded;
	bool mapped = false;
	uint64_t serial = 0; // ClientSide::presentSerial when its lanes were set
};

// What a rule of an entity presents, beyond its values.
struct PresentState
{
	// A blend from what was shown to the values, over [start, end] in presented ticks.
	// asked: to start at the next presentation, wanted by a new owner's time base (always) or by
	// a value that arrived past the newest one (rules that extrapolate).
	// What was shown at the start, and what the values said to show then (kept from one blend
	// to the next).
	std::shared_ptr<Scratch> from, target;
	double start = 0, end = 0;
	bool blending = false, askedByHandoff = false, askedByArrival = false;
	// The origin of the value presented from last (to tell when a new one is reached).
	double reached = 0;
	bool hasReached = false;
	// The message another owner's values were first seen in: owner values from before it are not
	// presented.
	uint32_t handoffTick = 0;
	bool handedOff = false;
	// The serial of the sample whose own value Interpolated<T> holds, unmixed and unblended (0:
	// anything else): while it stays the one presented at rest, nothing is set again.
	uint64_t restingOn = 0;
};

// How a stream of values arrives.
struct PresentTiming
{
	// Only a new distinct origin changes the interval. Keep the last eight in place and
	// discard gaps below a quarter tick (clock adjustments).
	std::array<double, 8> origins{};
	std::size_t count = 0;
	double minimumGap = 0;

	void Record(double origin)
	{
		if (count == origins.size())
		{
			std::move(origins.begin() + 1, origins.end(), origins.begin());
			--count;
		}
		origins[count++] = origin;
		minimumGap = 0;
		for (std::size_t i = 1; i < count; ++i)
		{
			const double gap = origins[i] - origins[i - 1];
			if (gap >= 0.25 && (minimumGap == 0 || gap < minimumGap))
			{
				minimumGap = gap;
			}
		}
	}

	// The largest lateness seen (the server time estimated here when a value arrived, less its
	// origin time), forgotten slowly: a jitter buffer's peak.
	double latePeak = 0;
};

struct RemoteEntity
{
	flecs::entity_t local = 0;
	uint32_t mutationTick = 0; // tick of the newest mutation applied
	// Its parent on the server (a network id), attached as ChildOf once that entity is spawned here.
	bool hasParent = false;
	uint64_t parent = 0;
	// The generation of its network id (the map's key is the index): from its spawn, or for a
	// placeholder from the reference that made it.
	uint32_t generation = 0;
	bool controlled = false;
	uint32_t epoch = 0;
	// Owner writes: per rule, the owner clock of the last local write; and the newest clock the
	// server acknowledged.
	std::vector<uint32_t> ownerChange;
	uint32_t ownerAcked = 0;
	// Per rule: the values received (absolute encodings by tick: delta baselines, confirmed
	// values for rollback, interpolation samples) and the predicted ones.
	std::vector<LaneHistory> received, predicted;
	// Per input type: the local inputs by simulation tick (controlled entities).
	std::vector<History> inputs;
	// By simulation tick: the tick the others were presented at when its inputs were made
	// (InputStatus::viewTick).
	std::deque<std::pair<uint32_t, double>> viewTicks;
	// Per interpolated rule: the values to present, ordered by origin time.
	std::vector<std::deque<PresentSample>> present;
	std::vector<PresentState> presentState;
	// How the entity's values arrive, for those dated by its owner [1] and by the server [0] (two
	// time bases): its delay is sized for both.
	std::array<PresentTiming, 2> timing;
	// Ticks behind Timeline::interpolationTick the entity is presented at (slewed to its target).
	double extraDelay = 0;
	bool delayStarted = false;
	// The tick last presented (valid once presented).
	double presented = 0;
	bool wasPresented = false;
	// Its first values are placed, not moved to (false after the game moved it itself).
	bool placeNext = true;

	// Per rule of a Predicted entity, with ClientConfig::correctionTicks: the last rollback's
	// error, from what was shown before it (from) to the prediction after it (to), both at
	// simulation tick `tick`. Presented as the prediction plus that error, shrinking to nothing.
	struct Correction
	{
		std::shared_ptr<Scratch> from, to;
		uint32_t tick = 0;
	};

	std::vector<Correction> corrections;
};

// An entity the server despawned, kept until what is presented reaches that moment.
struct DeferredDespawn
{
	uint64_t networkId = 0;
	RemoteEntity remote;
	double at = 0;
};

struct BufferedMutation
{
	uint32_t requiredUpdateTick;
	std::vector<unsigned char> bytes;
	BitSize_t bits;
};

struct PendingOwnerUpdate
{
	uint32_t clock = 0;
	TimeMS sentAt = 0;
	std::vector<uint64_t> entities; // network ids
};

struct RollbackCheck
{
	uint64_t networkId;
	uint32_t tick;
};

struct ClientSide
{
	ClientConfig config;
	TokenTable tokens;
	TimeMS lastAliveMs = 0; // when the last Kind::Alive went
	// The server's delta window (ServerConfig::deltaHistoryTicks), from its HelloResult.
	uint32_t deltaWindow = 0;
	ClientStatus::State state = ClientStatus::State::Disconnected;
	PeerGuid server{};
	SystemAddress serverAddress;
	std::unordered_map<uint64_t, RemoteEntity> remote; // by the index of their network id
	uint32_t lastUpdateTick = 0;
	bool receivedUpdate = false;
	std::deque<BufferedMutation> buffered;
	std::vector<uint32_t> acks;
	std::vector<std::unique_ptr<OutgoingMessage>> outgoing;
	ReplicationStats stats;
	flecs::world_t *world = nullptr;
	// The component replication is writing right now (entity, component id), so the owner-write
	// observer ignores exactly that write and not what game observers do in reaction to it.
	flecs::entity_t applyingEntity = 0;
	flecs::id_t applyingComponent = 0;

	// Owner writes.
	uint32_t ownerClock = 0;
	uint32_t ownerSeq = 0;
	std::map<uint32_t, PendingOwnerUpdate> ownerPending;
	flecs::entity_t observerScope = 0; // the parent of replication's observers
	flecs::entity_t predictedQuery = 0; // Predicted remote entities (cached)
	flecs::entity_t simulateQuery = 0; // the systems a rollback replays (cached, in pipeline order)
	flecs::entity_t controlledQuery = 0; // Controlled remote entities (cached)
	flecs::entity_t despawnTickQuery = 0; // PredictedDespawnTick (cached; the entities are disabled)

	// Timeline: the measured tick duration, and an anchor (a server tick as received at a local
	// time, in ms) advanced at that rate and corrected by every received tick.
	uint32_t timelineSamples = 0;
	uint32_t lastSampleTick = 0;
	double lastSampleMs = 0;
	double tickMs = 0;
	// Recent (tick, local ms) samples: the tick duration is the slope across them, which
	// averages the jitter out.
	std::deque<std::pair<uint32_t, double>> tickSamples;
	// Frames counted by the timeline: the ticks received in one frame are one observation of
	// the server's tick, and ticks behind the others for lateFrames frames are a server that
	// stood still, not late datagrams.
	uint32_t timelineFrame = 0, sampleFrame = 0, lateFrame = 0, lateFrames = 0;
	uint32_t frameShift = 0; // what the ticks received before were moved by in this frame
	double anchorTick = 0, anchorMs = 0, jitterTicks = 0;
	bool simulationStarted = false;
	// Ticks added to the simulation target from the server's InputLead reports.
	double leadCorrection = 0;
	// Input delay: the ticks of ClientConfig::inputDelayTicks taken off the simulation target this
	// frame (all of them, unless the client would fall behind what it receives).
	double inputDelayApplied = 0;
	// The interpolation clock (Timeline::interpolationTick) and the origin clock (the server time
	// owner updates are stamped with: now, as the server would date it), both advanced by the time
	// elapsed since lastClockMs.
	// The interpolation clock was set, not advanced: what entities presented was on another time.
	bool presentationRebase = false;
	flecs::entity_t presenting = 0; // the entity being presented (hand-written traits apply to it)
	uint64_t presentSerial = 0; // the last PresentSample::serial given
	uint64_t presentLookups = 0; // entities a presented value named (ReadContext::MapEntity)
	SlewedClock interpolationClock, originClock;
	double lastClockMs = 0, frameTicks = 0;
	std::vector<DeferredDespawn> despawning;
	// Children waiting for their parent's spawn (not spawned yet, or gone from this client's view
	// while they stayed): parent network id -> child network id.
	std::unordered_multimap<uint64_t, uint64_t> orphans;
	// Rules written by owners (they may carry an origin time).
	uint64_t ownerWriterMask = 0;

	// Prediction.
	std::vector<RollbackCheck> rollbackChecks;

	// Entities this client spawned in its prediction (PreSpawned), until the server's spawn of the
	// same key adopts them or they time out; adopted ones are kept a while to tell a replay's
	// second spawn of them.
	struct PreSpawn
	{
		flecs::entity_t entity = 0;
		uint32_t tick = 0;
		uint64_t salt = 0;
		bool adopted = false;
		std::vector<LaneHistory> predicted; // per rule, by simulation tick
	};

	std::vector<PreSpawn> preSpawned;
	// Spawned again by a replay (their key is known): deleted once the replay is over, never from
	// the observer that finds them (the game is still setting their components).
	std::vector<flecs::entity_t> preSpawnRepeats;

	// PredictLocal: per entity that is part of the prediction (and per singleton component), per
	// local rule, its values by simulation tick, oldest first, within maxRollbackTicks. `absent`:
	// the entity did not have the component from that tick on.
	struct LocalSample
	{
		uint32_t tick = 0;
		std::unique_ptr<Scratch> value; // storage, reused
		bool absent = false;
	};

	struct LocalEntity
	{
		std::vector<std::vector<LocalSample>> rules;
		uint32_t seen = 0; // the generation it was last recorded in
	};

	std::unordered_map<flecs::entity_t, LocalEntity> localHistory;
	uint32_t localGeneration = 0;

	// Frame interpolation (ClientConfig::frameInterpolation): per presented entity and interpolated
	// rule, what the last tick showed and what the one before did. `blended`: PresentFrame wrote
	// Interpolated<T> since, and the next tick puts its own value back first.
	struct FrameSample
	{
		uint32_t rule = 0;
		std::unique_ptr<Scratch> previous, current;
		bool hasPrevious = false, hasCurrent = false, blended = false;
		uint32_t seen = 0; // the generation (tick) it was last shown in
	};

	struct FrameEntity
	{
		std::vector<FrameSample> samples;
		uint32_t seen = 0; // the generation (tick) it was last shown in
	};

	std::unordered_map<flecs::entity_t, FrameEntity> frames;
	uint32_t frameGeneration = 0;
	bool framesBlended = false;
	// PredictedDespawn: added this frame (entity, simulation tick), taken at its end; and the
	// entities replication knows that this client's prediction despawned, by that tick, until the
	// server despawns them or says otherwise.
	std::vector<std::pair<flecs::entity_t, uint32_t>> despawnRequests;
	// Of those, the ones not predicted that the server sent a value of for the despawn's tick or
	// later (it still had them): undone after the packets are handled.
	std::vector<flecs::entity_t> despawnsContradicted;
	ReportCount reports, mispredictions;
};

// -------------------------------------------------------------------------------------------
// Runtime
// -------------------------------------------------------------------------------------------

enum class Role : uint8_t
{
	None,
	Server,
	Client
};

// With ServerConfig / ClientConfig::sharedPeer: a plugin on the peer that takes replication's
// packets as another poller receives (they stop there) and copies the connection events it
// needs (they go on to that poller). ReceivePhase handles what it queued.
//
// On a server, a closed connection is handed to ReceivePhase only once the poller has deallocated
// the closure's packet, that is, once it has acted on it: MafiaNet::Server parks packets over its
// poll budget and reports the leave in a later poll(), and the client entity must live until then.
// Until the poller lets go, ReceivePhase is told only that the connection is closing, and what the
// same GUID sends afterwards (it reconnected) waits behind the closure, so that the old client is
// dropped before the new one is accepted.
class SharedPeerTap : public PluginInterface2
{
public:
	struct Received
	{
		std::vector<unsigned char> data;
		RakNetGUID guid;
		SystemAddress address;
		// Server: the connection closed and its closure is still with the poller (no data).
		bool closing = false;
		// The closure's packet while the poller has it; never dereferenced.
		const Packet *held = nullptr;
		bool announced = false; // its `closing` was handed out
	};

	explicit SharedPeerTap(bool server)
	    : server(server) {}

	PluginReceiveResult OnReceive(Packet *packet) override;
	void OnPacketDeallocated(const Packet *packet) override;
	// What ReceivePhase handles now, in the order it was received.
	std::vector<Received> Take();

private:
	const bool server;
	std::mutex lock;
	std::vector<Received> queue;
	std::size_t heldCount = 0; // entries of queue with a held packet
};

struct State
{
	// EventBits of the event types the world has an observer for, read again once the module's
	// WatchObservers observer saw one come or go (watchStale). Written between passes only: the
	// clients' passes read it on the executor's threads.
	uint32_t watched = 0;
	bool watchStale = true;
	uint32_t reportFrame = 0; // counts Receive() calls (ReportCount)
	std::vector<RecordedEvent> events; // recorded, emitted by EmitEvents()
	std::vector<Rule> rules;
	std::vector<MessageType> messages;
	std::vector<InputType> inputs;
	std::vector<LocalRule> localRules; // PredictLocal components (not on the wire)
	std::unordered_map<flecs::id_t, uint32_t> ruleByComponent;
	std::unordered_map<flecs::id_t, uint32_t> messageByComponent;
	std::unordered_map<flecs::id_t, uint32_t> inputByComponent;
	uint64_t hash = 0;
	bool anyTokens = false; // a replicated component has ecs::Token members

	Role role = Role::None;
	RakPeerInterface *peer = nullptr;
	std::unique_ptr<SharedPeerTap> tap; // sharedPeer: attached to peer while the role runs
	bool presenting = false; // the PresentPredicted system is enabled
	bool delaying = false; // the DelayInputs system is enabled (ClientConfig::inputDelayTicks)
	flecs::entity_t clientSingleton = 0; // the entity ecs::Client is on
	// The module's own systems, found once when the state is made.
	flecs::entity_t presentSystem = 0;
	flecs::entity_t delaySystem = 0;
	State() = default;
	State(const State &) = delete;
	State &operator=(const State &) = delete;
	// A world destroyed while replicating leaves its peer (which outlives it) without the plugin.
	~State();
	// The peer replication failed to start on (ProtocolError): not retried until the role changes.
	RakPeerInterface *failedPeer = nullptr;
	std::unique_ptr<ServerSide> server;
	std::unique_ptr<ClientSide> client;
	// Replication calls under way (ActiveCall). A role removed by a game observer they run is
	// stopped once the outermost returns (stopRequested): until then its state stays.
	uint32_t active = 0;
	bool stopRequested = false;

	bool Running() const { return role != Role::None && !stopRequested; }

	template <class T>
	bool Watches() const { return (watched & EventBit<T>) != 0; }

	// Records an event the other peer caused, unless nobody observes it or it caused too many.
	template <class T>
	void Report(flecs::entity_t on, ReportCount &reports, const T &event)
	{
		if (!Watches<T>())
		{
			return;
		}
		if (reports.frame != reportFrame)
		{
			reports = {reportFrame, 0};
		}
		if (reports.count < MaxReportsPerFrame)
		{
			++reports.count;
			events.push_back({on, event});
		}
	}

	static ReadContext MakeReadContext(flecs::world_t *world, ClientSide *client, uint32_t tick, ServerSide *server = nullptr)
	{
		ReadContext context;
		context.world = world;
		context.tick = tick;
		context.client = client;
		context.server = server;
		return context;
	}

	// For decoding a value kept to be presented: the entities it names are looked up, not made.
	static ReadContext MakePresentContext(flecs::world_t *world, ClientSide *client, uint32_t tick)
	{
		ReadContext context = MakeReadContext(world, client, tick);
		context.lookup = true;
		return context;
	}

	// The grid's private members (VisibleOf, RefreshObservers) are reached through State.
	static const std::vector<NetworkID> *VisibleOf(InterestGrid &grid, PeerGuid guid) { return grid.VisibleOf(guid); }

	static void RefreshObservers(InterestGrid &grid, const std::vector<PeerGuid> &guids, ParallelExecutor &executor) { grid.RefreshObservers(guids, executor); }

	static bool ScopeOf(const InterestGrid &grid, NetworkID id, SpatialScope &out) { return grid.ScopeOf(id, out); }
};

// Parts of the client (ecs_client.cpp) the tests reach.
namespace ecs_client_detail
{
// A value received for an interpolated component of \a remote, kept to be presented at
// \a origin (\a live: from a message newer than the ones applied).
void RecordPresent(ClientSide &client, RemoteEntity &remote, uint32_t ruleIndex, std::size_t ruleCount, const Lanes &lanes, uint32_t tick, double origin, bool ownerDated,
                   bool live);
// The origin time read beside owner-written values, in ticks; \a dated false (and the message's
// tick) when there is none.
bool ReadOrigin(BitStream &in, uint32_t tick, double &origin, bool &dated);
} // namespace ecs_client_detail

// Client, with PredictedDespawn on an entity the server knows: the tick the client despawned it
// for, kept until the server despawns it too (or the prediction is undone).
struct PredictedDespawnTick
{
	uint32_t tick = 0;
};

// Client: an entity made for a server entity a value named before its spawn arrived (the spawn
// turns it into the remote entity, with Remote). \a networkId is the whole id (with generation).
struct Placeholder
{
	uint64_t networkId = 0;
};

// Singleton holding the replication runtime of a world.
struct Runtime
{
	std::shared_ptr<State> state;
};

// Builds the protocol from the traits registered in \a world: false (with a reason) when a type
// cannot be carried.
bool BuildProtocol(flecs::world &world, State &state, std::string &error);
// DescribeProtocol() of a protocol that was built.
std::string ProtocolText(const State &state);
// Stops the role now, or once the replication calls under way returned.
void StopRole(flecs::world &world, State &state);

// A replication call that runs game observers: a role they remove is stopped when it returns.
struct ActiveCall
{
	ActiveCall(flecs::world &world, std::shared_ptr<State> state)
	    : world(world), state(std::move(state)) { ++this->state->active; }

	ActiveCall(const ActiveCall &) = delete;
	ActiveCall &operator=(const ActiveCall &) = delete;

	~ActiveCall()
	{
		if (--state->active == 0 && state->stopRequested)
		{
			StopRole(world, *state);
		}
	}

	flecs::world &world;
	std::shared_ptr<State> state;
};

// Reads which events the world observes, when its observers changed.
void RefreshWatched(flecs::world &world, State &state);
// Emits what was recorded. Runs game observers: the last thing of a Receive() or Send().
void EmitEvents(flecs::world &world, State &state);
void DropMismatched(flecs::world &world, State &state);
RecordKind RecordKindOf(Kind kind);
std::shared_ptr<State> StateOf(flecs::world &world);
std::shared_ptr<State> FindState(const flecs::world &world);
void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, PeerGuid to);
// To a connection whose GUID carries its system index (RakPeer's fast lookup).
void SendBits(State &state, const BitStream &bits, Reliability reliability, char channel, const RakNetGUID &to);
// Emits a received message as a Flecs event of its type on \a entity (which has \a component).
void EmitMessage(flecs::world &world, const MessageType &type, const void *message, flecs::entity_t entity, flecs::id_t component);

template <class Fn>
void ForEachWith(flecs::world_t *world, flecs::id_t id, Fn &&fn)
{
	ecs_iter_t it = ecs_each_id(world, id);
	while (ecs_each_next(&it))
	{
		for (int32_t i = 0; i < it.count; ++i)
		{
			fn(it.entities[i]);
		}
	}
}

// A cached query that lives in a role's observer scope (deleted with it at stop), kept as its
// entity: \a builder is a configured flecs::query_builder.
template <class Builder>
flecs::entity_t MakeQuery(Builder &&builder)
{
	return builder.cache_kind(flecs::QueryCacheAuto).build().entity().id();
}

// Iterates the query of query entity \a query (MakeQuery): \a fn(iter, row).
template <class Fn>
void ForEachMatch(flecs::world_t *world, flecs::entity_t query, Fn &&fn)
{
	const EcsPoly *poly = query ? ecs_get_pair(world, query, EcsPoly, EcsQuery) : nullptr;
	if (!poly)
	{
		return;
	}
	ecs_iter_t it = ecs_query_iter(world, static_cast<ecs_query_t *>(poly->poly));
	while (ecs_query_next(&it))
	{
		for (int32_t i = 0; i < it.count; ++i)
		{
			fn(it, i);
		}
	}
}

// The entities with \a id, collected (safe to change them afterwards).
std::vector<flecs::entity_t> CollectWith(flecs::world_t *world, flecs::id_t id);

// Server (ecs_server.cpp).
void ServerStart(flecs::world &world, const std::shared_ptr<State> &state);
void ServerStop(flecs::world &world, State &state);
void ServerHandlePacket(flecs::world &world, State &state, const Packet &packet);
// The connection of \a guid is gone and its closure will follow (shared peer): replication to it
// stops, its client entity stays.
void ServerConnectionClosing(flecs::world &world, State &state, PeerGuid guid);
void ServerAfterReceive(flecs::world &world, State &state);
void ServerSend(flecs::world &world, State &state);
// PredictedDespawn on a world that is not a client: the entities with it are deleted (end of frame).
void DeleteDespawned(flecs::world &world);
flecs::entity_t ServerClientEntity(const State &state, PeerGuid guid);
// The record of the connection whose ConnectedClient entity is \a entity, or null: read from the
// entity's ConnectedClient, the guid the records are kept by.
ClientRecord *ConnectionOf(flecs::world_t *world, ServerSide &side, flecs::entity_t entity);
// The GUID's record is a closed connection waiting for its closure (shared peer).
bool ServerClientClosed(const State &state, PeerGuid guid);
NetworkId AllocateNetId(ServerSide &side);
// The index of an entity that is gone goes back, for the generation after \a id's.
void FreeNetId(ServerSide &side, NetworkId id);
// Client: the network id (index and generation) of the server entity \a local replicates, or none.
NetworkId ServerIdOf(const ClientSide &client, flecs::entity_t local);
// The live replicated entity \a id names (index and generation), or 0.
flecs::entity_t FindReplicated(const ServerSide &side, uint64_t id);

// Client (ecs_client.cpp).
void ClientStart(flecs::world &world, const std::shared_ptr<State> &state);
void ClientStop(flecs::world &world, State &state);
void ClientHandlePacket(flecs::world &world, State &state, const Packet &packet);
void ClientAfterReceive(flecs::world &world, State &state);
void ClientSend(flecs::world &world, State &state);
// Frame interpolation: Interpolated<T> between the last two ticks' values, and back on the last
// tick's before the next tick reads it.
// Input delay, before the game's SimulatePhase systems: what the game wrote is kept for the tick
// it is for, and the input components take the input of the tick simulated.
void ClientDelayInputs(flecs::world &world, State &state);
void ClientPresentFrame(flecs::world &world, State &state, float fraction);
void ClientRestoreFrame(flecs::world &world, State &state);
// The PredictedDespawn tags added this frame: kept (an entity replication knows) or deleted.
void ClientTakeDespawns(flecs::world &world, State &state);
// After SimulatePhase: what Predicted entities present (ClientConfig::correctionTicks).
void ClientPresentPredicted(flecs::world &world, State &state);
// Corrections were turned off: what Predicted entities presented goes.
void ClientWithdrawPredicted(flecs::world &world, State &state);
} // namespace detail
} // namespace ecs
} // namespace MafiaNet
