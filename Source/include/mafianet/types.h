/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2016-2019, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

/// \file
/// \brief Types used by RakNet, most of which involve user code.
///
#ifndef __NETWORK_TYPES_H
#define __NETWORK_TYPES_H

#include "mafianet/defines.h"
#include "mafianet/native_types.h"
#include "mafianet/time.h"
#include "mafianet/export.h"
#include "mafianet/windows_includes.h"
#include "mafianet/socket_includes.h"

#include <cstddef>
#include <functional>
#include <string>

namespace MafiaNet
{
/// Forward declarations
class RakPeerInterface;
class BitStream;
struct Packet;

enum StartupResult
{
	RAKNET_STARTED,
	RAKNET_ALREADY_STARTED,
	INVALID_SOCKET_DESCRIPTORS,
	INVALID_MAX_CONNECTIONS,
	SOCKET_FAMILY_NOT_SUPPORTED,
	SOCKET_PORT_ALREADY_IN_USE,
	SOCKET_FAILED_TO_BIND,
	SOCKET_FAILED_TEST_SEND,
	PORT_CANNOT_BE_ZERO,
	FAILED_TO_CREATE_NETWORK_THREAD,
	COULD_NOT_GENERATE_GUID,
	CRYPTO_INITIALIZATION_FAILED,
	STARTUP_OTHER_FAILURE
};

enum ConnectionAttemptResult
{
	CONNECTION_ATTEMPT_STARTED,
	INVALID_PARAMETER,
	CANNOT_RESOLVE_DOMAIN_NAME,
	ALREADY_CONNECTED_TO_ENDPOINT,
	CONNECTION_ATTEMPT_ALREADY_IN_PROGRESS
};

/// Returned from RakPeerInterface::GetConnectionState()
enum ConnectionState
{
	/// Connect() was called, but the process hasn't started yet
	IS_PENDING,
	/// Processing the connection attempt
	IS_CONNECTING,
	/// Is connected and able to communicate
	IS_CONNECTED,
	/// Was connected, but will disconnect as soon as the remaining messages are delivered
	IS_DISCONNECTING,
	/// A connection attempt failed and will be aborted
	IS_SILENTLY_DISCONNECTING,
	/// No longer connected
	IS_DISCONNECTED,
	/// Was never connected, or else was disconnected long enough ago that the entry has been discarded
	IS_NOT_CONNECTED
};

/// Given a number of bits, return how many bytes are needed to represent that.
#define BITS_TO_BYTES(x) (((x) + 7) >> 3)
#define BYTES_TO_BITS(x) ((x) << 3)

/// \sa network_id_object.h
typedef unsigned char UniqueIDType;
typedef unsigned short SystemIndex;
typedef unsigned char RPCIndex;
const int MAX_RPC_MAP_SIZE = ((RPCIndex) -1) - 1;
const int UNDEFINED_RPC_INDEX = ((RPCIndex) -1);

/// First byte of a network message
typedef unsigned char MessageID;

typedef uint32_t BitSize_t;

#define PRINTF_64_BIT_MODIFIER "ll"

/// A server identity to pin. Passing a non-null PublicKey* to RakPeerInterface::Connect() or
/// ConnectWithSocket() makes the attempt accept only a server that proves it holds the secret half of
/// \a serverIdentity (see RakPeerInterface::SetIdentityKey()); any other answer ends the attempt with
/// ID_PUBLIC_KEY_MISMATCH. Passing null (the default) pins nothing: the connection is still encrypted,
/// but the server is not authenticated.
struct RAK_DLL_EXPORT PublicKey
{
	/// The server's Ed25519 identity public key, as printed by GenerateIdentityKeyPair() or
	/// RakPeerInterface::GetIdentityPublicKey().
	uint8_t serverIdentity[32];
};

/// Describes the local socket to use for RakPeer::Startup
struct RAK_DLL_EXPORT SocketDescriptor
{
	SocketDescriptor();
	SocketDescriptor(unsigned short _port, const char *_hostAddress);

	/// The local port to bind to.  Pass 0 to have the OS autoassign a port.
	unsigned short port;

	/// The local network card address to bind to, such as "127.0.0.1".  Pass an empty string to use INADDR_ANY.
	char hostAddress[32];

	/// IP version. AF_UNSPEC (the default) opens one dual-stack socket (AF_INET6
	/// with IPV6_V6ONLY=0) that reaches both IPv4 and IPv6 peers; IPv4 peers are
	/// still reported as plain IPv4 addresses, never as ::ffff:a.b.c.d. Where the
	/// host has no IPv6, refuses dual-stack, or \a hostAddress
	/// names a specific address, it falls back to a single-family socket unless
	/// \a requireDualStack is set; RakNetSocket2::IsDualStack() tells which one
	/// you got. A dual-stack socket on the wildcard address reports 127.0.0.1 and
	/// its port from RakPeer::GetMyBoundAddress(), exactly as an IPv4 wildcard
	/// socket does. On Linux IPv4 and IPv6 share one port space, so a default
	/// socket on a port excludes a separate AF_INET socket on the same port.
	/// For an IPv4-only socket (the default before 1.0.0), use AF_INET. For an
	/// IPv6-only socket, use AF_INET6.
	/// IPV6 is the newer internet protocol. Instead of addresses such as natpunch.slikesoft.com, you may have an address such as fe80::7c:31f7:fec4:27de%14.
	/// Encoding takes 16 bytes instead of 4, so IPV6 is less efficient for bandwidth.
	/// On the positive side, NAT Punchthrough is not needed and should not be used with IPV6 because there are enough addresses that routers do not need to create address mappings.
	/// RakPeer::Startup() will fail if this IP version is not supported.
	short socketFamily;

	/// With socketFamily == AF_UNSPEC, fail Startup() with
	/// SOCKET_FAMILY_NOT_SUPPORTED instead of falling back to an IPv4 socket
	/// when no dual-stack socket can be opened (no IPv6 on the host, IPV6_V6ONLY=0
	/// refused, or a specific \a hostAddress, which can never be dual-stack).
	/// Ignored for every other family. Defaults to false.
	bool requireDualStack;

	// Set to true to use a blocking socket (default, do not change unless you have a reason to)
	bool blockingSocket;

	/// Protocol argument passed to socket(). Leave 0 (the default) for plain UDP.
	unsigned int extraSocketOptions;
};

extern bool NonNumericHostString(const char *host);

/// \internal Split "<host>[<portDelineator><port>]" into its host and port parts, as SystemAddress::FromString() does.
/// Never truncates: returns false if the host part does not fit in \a host (hostSize bytes, NUL included) or the
/// port part does not fit in \a port. A portDelineator of 0 means \a str holds no port.
extern bool SplitHostAndPort(const char *str, char portDelineator, char *host, size_t hostSize, char *port, size_t portSize);

/// \brief Network address for a system
/// \details Corresponds to a network address<BR>
/// This is not necessarily a unique identifier. For example, if a system has both LAN and internet connections, the system may be identified by either one, depending on who is communicating<BR>
/// Therefore, you should not transmit the SystemAddress over the network and expect it to identify a system, or use it to connect to that system, except in the case where that system is not behind a NAT (such as with a dedciated server)
/// Use RakNetGUID for a unique per-instance of RakPeer to identify systems
struct RAK_DLL_EXPORT SystemAddress
{
	/// Constructors
	SystemAddress();
	SystemAddress(const char *str);
	SystemAddress(const char *str, unsigned short port);

	/// SystemAddress holds either a sockaddr_in6 or a sockaddr_in, discriminated by sin_family
	union // In6OrIn4
	{
		sockaddr_in6 addr6;
		sockaddr_in addr4;
	} address;

	/// This is not used internally, but holds a copy of the port held in the address union, so for debugging it's easier to check what port is being held
	unsigned short debugPort;

	/// \internal Return the size to write to a bitStream
	static int size(void);

	/// Hash the system address
	static unsigned long ToInteger(const SystemAddress &sa);

	/// Return the IP version, either IPV4 or IPV6
	/// \return Either 4 or 6
	unsigned char GetIPVersion(void) const;

	/// \internal Returns either IPPROTO_IP or IPPROTO_IPV6
	/// \sa GetIPVersion
	unsigned int GetIPPROTO(void) const;

	/// Call SetToLoopback(), with whatever IP version is currently held. Defaults to IPV4
	void SetToLoopback(void);

	/// Call SetToLoopback() with a specific IP version
	/// \param[in] ipVersion Either 4 for IPV4 or 6 for IPV6
	void SetToLoopback(unsigned char ipVersion);

	/// \return If was set to 127.0.0.1 or ::1
	bool IsLoopback(void) const;

	/// Buffer size that holds any ToString() result. The worst case is 63 bytes: the longest IPv6 text (45
	/// characters), '%' and a scope id of up to 10 digits, the port delineator, a 5-digit port and the terminator.
	/// (Not derived from INET6_ADDRSTRLEN, which differs between platforms: 46, or 65 on Windows.)
	static constexpr size_t TO_STRING_BUFFER_SIZE = 64;

	// Return the systemAddress as a string in the format <IP>|<Port>
	// The overload without destLength assumes dest holds TO_STRING_BUFFER_SIZE bytes: pass a buffer at least that large.
	// The sized overload never writes more than destLength bytes; if the result does not fit, dest is set to "".
	// portDelineator should not be '.', ':', '%', '-', '/', a number, or a-f
	// THREADSAFE
	void ToString(bool writePort, char *dest, char portDelineator = '|') const;
	void ToString(bool writePort, char *dest, size_t destLength, char portDelineator = '|') const;
	/// The same text, as an owning string (the same as MafiaNet::to_string(address, writePort, portDelineator)).
	std::string ToString(bool writePort = true, char portDelineator = '|') const;

	/// Set the system address from a printable IP string, for example "192.0.2.1" or "2001:db8:63b3:1::3490"
	/// You can write the port as well, using the portDelineator, for example "192.0.2.1|1234"
	/// \param[in] str A printable IP string, for example "192.0.2.1" or "2001:db8:63b3:1::3490". Pass 0 for \a str to set to UNASSIGNED_SYSTEM_ADDRESS
	/// \param[in] portDelineator if \a str contains a port, delineate the port with this character. portDelineator should not be '.', ':', '%', '-', '/', a number, or a-f
	/// \param[in] ipVersion Only used if str is a pre-defined address in the wrong format, such as 127.0.0.1 but you want ip version 6, so you can pass 6 here to do the conversion
	/// \note The current port is unchanged if a port is not specified in \a str
	/// \note An IPv4-mapped IPv6 address (::ffff:a.b.c.d) is stored as the plain IPv4 address, the form sockets report that peer in
	/// \return True on success, false on ipVersion does not match type of passed string
	bool FromString(const char *str, char portDelineator = '|', int ipVersion = 0);

	/// Same as FromString(), but you explicitly set a port at the same time
	/// \note \a ipVersion does not override the canonical form: with \a ipVersion = 6, an IPv4-mapped literal
	/// (::ffff:a.b.c.d) returns true with the plain IPv4 address (GetIPVersion() == 4), as FromString() stores it
	bool FromStringExplicitPort(const char *str, unsigned short port, int ipVersion = 0);

	/// Copy the port from another SystemAddress structure
	void CopyPort(const SystemAddress &right);

	/// Returns if two system addresses have the same IP (port is not checked)
	bool EqualsExcludingPort(const SystemAddress &right) const;

	/// Returns the port in host order (this is what you normally use)
	unsigned short GetPort(void) const;

	/// \internal Returns the port in network order
	unsigned short GetPortNetworkOrder(void) const;

	/// Sets the port. The port value should be in host order (this is what you normally use)
	/// Renamed from SetPort because of winspool.h http://edn.embarcadero.com/article/21494
	void SetPortHostOrder(unsigned short s);

	/// \internal Sets the port. The port value should already be in network order.
	void SetPortNetworkOrder(unsigned short s);

	/// Old version, for crap platforms that don't support newer socket functions
	bool SetBinaryAddress(const char *str, char portDelineator = ':');

	/// \internal sockaddr_in6 requires extra data beyond just the IP and port. Copy that extra data from an existing SystemAddress that already has it
	void FixForIPVersion(const SystemAddress &boundAddressToSocket);

	bool IsLANAddress(void);

	/// \return True for an AF_INET6 address inside ::ffff:0:0/96 (an IPv4 address carried in IPv6 form)
	bool IsIPv4Mapped(void) const;

	/// Converts an IPv4-mapped IPv6 address to AF_INET, keeping the port. No-op for any other address
	void UnmapIPv4(void);

	// Member-wise copy. The assignment stays out-of-line (defaulted in types.cpp) so the
	// exported symbol is kept; the copy constructor is declared so it is not the deprecated
	// implicit one.
	SystemAddress(const SystemAddress &input) = default;
	SystemAddress &operator=(const SystemAddress &input);
	bool operator==(const SystemAddress &right) const;
	bool operator!=(const SystemAddress &right) const;
	bool operator>(const SystemAddress &right) const;
	bool operator<(const SystemAddress &right) const;

	/// \internal Used internally for fast lookup. Optional (use -1 to do regular lookup). Don't transmit this.
	SystemIndex systemIndex;

private:
	void ToString_New(bool writePort, char *dest, char portDelineator) const;
	void ToString_New(bool writePort, char *dest, size_t destLength, char portDelineator) const;
};

static_assert(sizeof(SystemAddress) <= 40, "SystemAddress is copied by value everywhere; keep it small");

/// Uniquely identifies an instance of RakPeer. Use RakPeer::GetGuidFromSystemAddress() and RakPeer::GetSystemAddressFromGuid() to go between SystemAddress and RakNetGUID
/// Use RakPeer::GetGuidFromSystemAddress(UNASSIGNED_SYSTEM_ADDRESS) to get your own GUID
struct RAK_DLL_EXPORT RakNetGUID
{
	RakNetGUID();

	explicit RakNetGUID(uint64_t _g)
	{
		g = _g;
		systemIndex = (SystemIndex) -1;
	}

	//	uint32_t g[6];
	uint64_t g;

	// Return the GUID as a string.
	// For an owning, thread-safe std::string use MafiaNet::to_string(guid)
	// from "mafianet/guid_util.h".
	// dest must be large enough to hold the output
	// THREADSAFE
	void ToString(char *dest) const;
	void ToString(char *dest, size_t destSize) const;
	/// The same text, as an owning string (the same as MafiaNet::to_string(guid)).
	std::string ToString() const;

	bool FromString(const char *source);

	static unsigned long ToUint32(const RakNetGUID &g);

	RakNetGUID(const RakNetGUID &input) = default;
	RakNetGUID &operator=(const RakNetGUID &input) = default;

	// Used internally for fast lookup. Optional (use -1 to do regular lookup). Don't transmit this.
	SystemIndex systemIndex;

	static int size() { return (int) sizeof(uint64_t); }

	bool operator==(const RakNetGUID &right) const;
	bool operator!=(const RakNetGUID &right) const;
	bool operator>(const RakNetGUID &right) const;
	bool operator<(const RakNetGUID &right) const;
};

/// Strong type for a peer's RakNetGUID value, distinct from NetworkID so the two
/// can't be passed interchangeably. Trivially copyable and 8 bytes, so it is
/// wire-compatible with the raw uint64_t it replaces. Convert with ToPeerGuid()/ToGuid().
enum class PeerGuid : uint64_t
{
};

inline PeerGuid ToPeerGuid(const RakNetGUID &guid)
{
	return static_cast<PeerGuid>(guid.g);
}

inline RakNetGUID ToGuid(PeerGuid guid)
{
	return RakNetGUID(static_cast<uint64_t>(guid));
}

constexpr PeerGuid UNASSIGNED_PEER_GUID = static_cast<PeerGuid>((uint64_t) -1);

/// Index of an invalid SystemAddress
//const SystemAddress UNASSIGNED_SYSTEM_ADDRESS =
//{
//	0xFFFFFFFF, 0xFFFF
//};
#ifndef SWIG
extern MAFIANET_DATA_API const SystemAddress UNASSIGNED_SYSTEM_ADDRESS;
extern MAFIANET_DATA_API const RakNetGUID UNASSIGNED_RAKNET_GUID;
#endif
//{
//	{0xFFFFFFFF,0xFFFFFFFF,0xFFFFFFFF,0xFFFFFFFF,0xFFFFFFFF,0xFFFFFFFF}
//	0xFFFFFFFFFFFFFFFF
//};

struct RAK_DLL_EXPORT AddressOrGUID
{
	RakNetGUID rakNetGuid;
	SystemAddress systemAddress;

	SystemIndex GetSystemIndex(void) const
	{
		if (rakNetGuid != UNASSIGNED_RAKNET_GUID)
		{
			return rakNetGuid.systemIndex;
		}
		else
		{
			return systemAddress.systemIndex;
		}
	}

	bool IsUndefined(void) const { return rakNetGuid == UNASSIGNED_RAKNET_GUID && systemAddress == UNASSIGNED_SYSTEM_ADDRESS; }

	void SetUndefined(void)
	{
		rakNetGuid = UNASSIGNED_RAKNET_GUID;
		systemAddress = UNASSIGNED_SYSTEM_ADDRESS;
	}

	static unsigned long ToInteger(const AddressOrGUID &aog);
	void ToString(bool writePort, char *dest) const;
	void ToString(bool writePort, char *dest, size_t destLength) const;
	/// The GUID if assigned, otherwise the address, as an owning string.
	std::string ToString(bool writePort = true) const;

	AddressOrGUID() {}

	AddressOrGUID(const AddressOrGUID &input)
	{
		rakNetGuid = input.rakNetGuid;
		systemAddress = input.systemAddress;
	}

	AddressOrGUID(const SystemAddress &input)
	{
		rakNetGuid = UNASSIGNED_RAKNET_GUID;
		systemAddress = input;
	}

	AddressOrGUID(Packet *packet);

	AddressOrGUID(const RakNetGUID &input)
	{
		rakNetGuid = input;
		systemAddress = UNASSIGNED_SYSTEM_ADDRESS;
	}

	AddressOrGUID &operator=(const AddressOrGUID &input)
	{
		rakNetGuid = input.rakNetGuid;
		systemAddress = input.systemAddress;
		return *this;
	}

	AddressOrGUID &operator=(const SystemAddress &input)
	{
		rakNetGuid = UNASSIGNED_RAKNET_GUID;
		systemAddress = input;
		return *this;
	}

	AddressOrGUID &operator=(const RakNetGUID &input)
	{
		rakNetGuid = input;
		systemAddress = UNASSIGNED_SYSTEM_ADDRESS;
		return *this;
	}

	inline bool operator==(const AddressOrGUID &right) const { return (rakNetGuid != UNASSIGNED_RAKNET_GUID && rakNetGuid == right.rakNetGuid) || (systemAddress != UNASSIGNED_SYSTEM_ADDRESS && systemAddress == right.systemAddress); }
};

typedef uint64_t NetworkID;

/// Server-local number for one accepted game join. Zero means no player.
enum class PlayerId : uint32_t
{
};

/// Why this peer closed a connection itself, on the local close notification it produces.
enum class DisconnectCause : uint8_t
{
	/// The remote disconnected, the connection was lost, or the application closed it.
	Unspecified,
	/// The remote exceeded InboundRateLimit::flood_per_second with FloodAction::Disconnect: the peer's own limit
	/// (SetInboundRateLimit), or one above it that closed the connection with CloseConnectionForFlood()
	/// (ecs::ServerConfig::messageRateLimit).
	InboundFlood
};

/// This represents a user message from another system.
struct Packet
{
	/// The system that send this packet.
	SystemAddress systemAddress;

	/// A unique identifier for the system that sent this packet, regardless of IP address (internal / external / remote system)
	/// Only valid once a connection has been established (ID_CONNECTION_REQUEST_ACCEPTED, or ID_NEW_INCOMING_CONNECTION)
	/// Until that time, will be UNASSIGNED_RAKNET_GUID
	RakNetGUID guid;

	/// The length of the data in bytes
	unsigned int length;

	/// The length of the data in bits
	BitSize_t bitSize;

	/// The data from the sender
	unsigned char *data;

	/// @internal
	/// Indicates whether to delete the data, or to simply delete the packet.
	bool deleteData;

	/// @internal
	/// If true, this message is meant for the user, not for the plugins, so do not process it through plugins
	bool wasGeneratedLocally;

	/// Departing player on a local disconnect or connection-lost notification. Zero otherwise.
	PlayerId playerId{};
	/// Local connection incarnation on server lifecycle events and received user messages.
	uint64_t connectionGeneration = 0;
	/// Why this peer closed the connection, on a local ID_DISCONNECTION_NOTIFICATION. Unspecified otherwise.
	DisconnectCause disconnectCause = DisconnectCause::Unspecified;
};

///  Index of an unassigned player
const SystemIndex UNASSIGNED_PLAYER_INDEX = 65535;

/// Unassigned object ID
const NetworkID UNASSIGNED_NETWORK_ID = (uint64_t) -1;

const int PING_TIMES_ARRAY_SIZE = 5;

struct RAK_DLL_EXPORT uint24_t
{
	uint32_t val;

	uint24_t() {}

	inline operator uint32_t() { return val; }

	inline operator uint32_t() const { return val; }

	inline uint24_t(const uint24_t &a) { val = a.val; }

	inline uint24_t operator++()
	{
		++val;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline uint24_t operator--()
	{
		--val;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline uint24_t operator++(int)
	{
		uint24_t temp(val);
		++val;
		val &= 0x00FFFFFF;
		return temp;
	}

	inline uint24_t operator--(int)
	{
		uint24_t temp(val);
		--val;
		val &= 0x00FFFFFF;
		return temp;
	}

	inline uint24_t operator&(const uint24_t &a) { return uint24_t(val & a.val); }

	inline uint24_t &operator=(const uint24_t &a)
	{
		val = a.val;
		return *this;
	}

	inline uint24_t &operator+=(const uint24_t &a)
	{
		val += a.val;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline uint24_t &operator-=(const uint24_t &a)
	{
		val -= a.val;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline bool operator==(const uint24_t &right) const { return val == right.val; }

	inline bool operator!=(const uint24_t &right) const { return val != right.val; }

	inline bool operator>(const uint24_t &right) const { return val > right.val; }

	inline bool operator<(const uint24_t &right) const { return val < right.val; }

	inline const uint24_t operator+(const uint24_t &other) const { return uint24_t(val + other.val); }

	inline const uint24_t operator-(const uint24_t &other) const { return uint24_t(val - other.val); }

	inline const uint24_t operator/(const uint24_t &other) const { return uint24_t(val / other.val); }

	inline const uint24_t operator*(const uint24_t &other) const { return uint24_t(val * other.val); }

	inline uint24_t(const uint32_t &a)
	{
		val = a;
		val &= 0x00FFFFFF;
	}

	inline uint24_t operator&(const uint32_t &a) { return uint24_t(val & a); }

	inline uint24_t &operator=(const uint32_t &a)
	{
		val = a;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline uint24_t &operator+=(const uint32_t &a)
	{
		val += a;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline uint24_t &operator-=(const uint32_t &a)
	{
		val -= a;
		val &= 0x00FFFFFF;
		return *this;
	}

	inline bool operator==(const uint32_t &right) const { return val == (right & 0x00FFFFFF); }

	inline bool operator!=(const uint32_t &right) const { return val != (right & 0x00FFFFFF); }

	inline bool operator>(const uint32_t &right) const { return val > (right & 0x00FFFFFF); }

	inline bool operator<(const uint32_t &right) const { return val < (right & 0x00FFFFFF); }

	inline const uint24_t operator+(const uint32_t &other) const { return uint24_t(val + other); }

	inline const uint24_t operator-(const uint32_t &other) const { return uint24_t(val - other); }

	inline const uint24_t operator/(const uint32_t &other) const { return uint24_t(val / other); }

	inline const uint24_t operator*(const uint32_t &other) const { return uint24_t(val * other); }
};

} // namespace MafiaNet

namespace std
{
/// Hashes with RakNetGUID::ToUint32, so a RakNetGUID can key a std::unordered_map.
template <>
struct hash<MafiaNet::RakNetGUID>
{
	size_t operator()(const MafiaNet::RakNetGUID &g) const { return (size_t) MafiaNet::RakNetGUID::ToUint32(g); }
};
} // namespace std

#endif
