/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2017, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

/// \file
/// \brief An interface for RakPeer.  Simply contains all user functions as pure virtuals.
///

#ifndef __RAK_PEER_INTERFACE_H
#define __RAK_PEER_INTERFACE_H

#include "mafianet/packet_priority.h"
#include "mafianet/remote_procedure_call.h"
#include "mafianet/types.h"
#include "mafianet/session_crypto.h"
#include "mafianet/session_admission.h"
#include "mafianet/inbound_rate_limit.h"
#include "mafianet/peer_events.h"
#include "mafianet/export.h"
#include <optional>
#include <utility>
#include <vector>
#include "mafianet/socket2.h"

namespace MafiaNet
{
// Forward declarations
class BitStream;
class PluginInterface2;
struct RakNetStatistics;
struct DatagramStatistics;
struct RakNetBandwidth;
class RouterInterface;

enum class DatagramSendStatus
{
	Queued,
	TooLarge,
	NotConnected,
	InvalidArgument,
	OutOfMemory
};

struct DatagramSendResult
{
	DatagramSendStatus status = DatagramSendStatus::InvalidArgument;
	uint32_t receipt = 0;
};

/// How SendDatagram() and SendDatagramToMany() queue a message.
struct DatagramSendOptions
{
	Priority priority = Priority::High;
	Reliability reliability = Reliability::Unreliable;
	char orderingChannel = 0;
	/// How long the message may wait in this peer's send queue, counted from the call, before it is
	/// dropped unsent and counted in RakNetStatistics::expiredUnreliableMessages; 0 waits as long as
	/// it takes. For data that is worthless once late (voice, the newest position), so a congested
	/// connection drops it rather than delivering it seconds behind.
	TimeMS lifetimeMs = 0;
	/// SendDatagram only: a message the path cannot carry whole is split instead of refused as TooLarge.
	/// Its parts are sent reliably, so it arrives whole or not at all. Its lifetime still holds until its
	/// first part is sent; from then on it is delivered whole, however long that takes. SendDatagramToMany
	/// refuses it (InvalidArgument).
	bool splitIfTooLarge = false;
};

struct DatagramFanOutResult
{
	/// Queued when at least one target was; otherwise why none was: NotConnected, TooLarge for every
	/// connected target, or InvalidArgument.
	DatagramSendStatus status = DatagramSendStatus::InvalidArgument;
	/// How many targets the message was queued for.
	unsigned queued = 0;
};

/// The primary interface for RakNet, RakPeer contains all major functions for the library.
/// See the individual functions for what the class can do.
/// \brief The main interface for network communications
class RAK_DLL_EXPORT RakPeerInterface
{
public:
	// GetInstance() and DestroyInstance(instance*)
	STATIC_FACTORY_DECLARATIONS(RakPeerInterface)

	/// Built-in named calls and signals. Registrations last for the lifetime of this peer.
	virtual RPC &GetRPC() = 0;

	/// Accept an established incoming connection as a player. Repeated calls return its ID.
	/// Returns nullopt for an unknown, outgoing or closing connection, or when IDs are exhausted.
	virtual std::optional<PlayerId> AcceptPlayer(PeerGuid guid) = 0;

	/// Look up an active game join. Departing players are identified by Packet::playerId.
	virtual std::optional<PlayerId> GetPlayerId(PeerGuid guid) const = 0;
	virtual std::optional<PeerGuid> GetPlayerGuid(PlayerId id) const = 0;

	/// Replace out with a snapshot of active game joins sorted by player number.
	virtual void GetPlayerList(std::vector<std::pair<PlayerId, PeerGuid>> &out) const = 0;

	///Destructor
	virtual ~RakPeerInterface() {}

	// --------------------------------------------------------------------------------------------Major Low Level Functions - Functions needed by most users--------------------------------------------------------------------------------------------
	/// \brief Starts the network threads, opens the listen port.
	/// \details You must call this before calling Connect().
	/// Multiple calls while already active are ignored.  To call this function again with different settings, you must first call Shutdown().
	/// \note Call SetMaximumIncomingConnections if you want to accept incoming connections
	/// \param[in] maxConnections The maximum number of connections between this instance of RakPeer and another instance of RakPeer. Required so the network can preallocate and for thread safety. A pure client would set this to 1.  A pure server would set it to the number of allowed clients.- A hybrid would set it to the sum of both types of connections. Connections that are only closing (waiting for the ack of a disconnection notification) do not count: a new connection that needs their slot ends the one closing longest.
	/// \param[in] localPort The port to listen for connections on. On linux the system may be set up so thast ports under 1024 are restricted for everything but the root user. Use a higher port for maximum compatibility.
	/// \param[in] socketDescriptors An array of SocketDescriptor structures to force RakNet to listen on a particular IP address or port (or both).  Each SocketDescriptor will represent one unique socket.  Do not pass redundant structures.  To listen on a specific port, you can pass SocketDescriptor(myPort,0); such as for a server.  For a client, it is usually OK to just pass SocketDescriptor();
	/// \param[in] socketDescriptorCount The size of the \a socketDescriptors array.  Pass 1 if you are not sure what to pass.
	/// \param[in] threadPriority Passed to the thread creation routine. Use THREAD_PRIORITY_NORMAL for Windows. For Linux based systems, you MUST pass something reasonable based on the thread priorities for your application.
	/// \return RAKNET_STARTED on success, otherwise appropriate failure enumeration.
	virtual StartupResult Startup(unsigned int maxConnections, SocketDescriptor *socketDescriptors, unsigned socketDescriptorCount, int threadPriority = -99999) = 0;

	/// \brief Sets whether connections must be encrypted. Must be called before Startup().
	/// \details EncryptionMode::Required (the default) encrypts and integrity-protects every connected datagram with
	/// session keys from an ephemeral X25519 exchange made during the connection handshake. On its own the exchange
	/// is not bound to an identity, so it does not stop an active man in the middle; a client that pins the server's
	/// identity key (SetIdentityKey(), and a PublicKey* in Connect()) does.
	/// EncryptionMode::Plaintext sends connected datagrams in clear; it is meant for LAN debugging and fuzzing.
	/// Both peers must use the same mode: a mismatch refuses the connection, with no fallback. The connecting side
	/// then receives ID_REMOTE_SYSTEM_REQUIRES_ENCRYPTION (it is Plaintext, the remote Required) or
	/// ID_OUR_SYSTEM_REQUIRES_SECURITY (it is Required, the remote Plaintext); the accepting side is not told.
	/// \return false, changing nothing, if the peer is already started.
	virtual bool SetEncryptionMode(EncryptionMode mode) = 0;

	/// \return The mode set by SetEncryptionMode(), EncryptionMode::Required by default.
	virtual EncryptionMode GetEncryptionMode() const = 0;

	/// \brief Installs this peer's long-term server identity key. Must be called before Startup().
	/// \details With an identity key, every ID_OPEN_CONNECTION_REPLY_2 this peer sends carries its Ed25519 public
	/// key and a signature over the handshake, in both encryption modes. A client that pins that public key (a
	/// non-null PublicKey* in Connect()) then knows it answered the handshake and not a man in the middle. Create
	/// a key pair with GenerateIdentityKeyPair() and publish the public half. There is no revocation: if the secret
	/// key leaks, generate a new pair and update the clients' pin.
	/// The peer keeps its own copy of the key across Shutdown() and Startup(), until it is replaced, removed
	/// (pass null) or the peer is destroyed; each of those wipes it (sodium_memzero).
	/// \param[in] secretKey The 64-byte libsodium Ed25519 secret key (seed followed by public key).
	/// \return false, changing nothing, if the peer is already started or \a secretKey is not a well-formed key.
	virtual bool SetIdentityKey(const uint8_t secretKey[64]) = 0;

	/// \brief Creates a new server identity key pair. Forwards to MafiaNet::GenerateIdentityKeyPair()
	/// (session_crypto.h): publish \a publicKey, keep \a secretKey private and wipe it when done.
	static void GenerateIdentityKeyPair(uint8_t publicKey[32], uint8_t secretKey[64]);

	/// \param[out] out The public half of the key set by SetIdentityKey().
	/// \return false, zeroing \a out, when no identity key is set.
	virtual bool GetIdentityPublicKey(uint8_t out[32]) const = 0;

	/// \brief The identity public key a remote server presented and proved when this peer connected to it.
	/// \details Filled for every connection this peer initiated to a server with an identity key, pinned or not,
	/// and valid once ID_CONNECTION_REQUEST_ACCEPTED has arrived for it (like the other getters it reads the
	/// connection without a lock; it is written before that message is queued). An incoming connection never
	/// has one: in peer-to-peer, trust a remote by this key, not by having called Connect() with a pin.
	/// The signature was verified, so the key is the one the server holds; without a pin nothing says it is the
	/// server you meant, which is for the application to decide (for example, trust on first use). In
	/// EncryptionMode::Plaintext it only means that server answered the handshake: the datagrams after it are
	/// not protected.
	/// The key is held with the connection and cleared when it closes, so this returns false after a disconnect,
	/// a lost connection or a failed attempt: read it while the connection is up (for example when
	/// ID_CONNECTION_REQUEST_ACCEPTED arrives) and keep a copy if you need it later.
	/// \param[out] out The remote's 32-byte Ed25519 public key.
	/// \return false, zeroing \a out, when there is no such connection or the remote presented no identity key.
	virtual bool GetRemoteIdentityKey(const AddressOrGUID systemIdentifier, uint8_t out[32]) const = 0;

	/// Sets how many incoming connections are allowed. If this is less than the number of players currently connected,
	/// no more players will be allowed to connect.  If this is greater than the maximum number of peers allowed,
	/// it will be reduced to the maximum number of peers allowed.
	/// Defaults to 0, meaning by default, nobody can connect to you
	/// \param[in] numberAllowed Maximum number of incoming connections allowed.
	virtual void SetMaximumIncomingConnections(unsigned short numberAllowed, unsigned short reserved = 0) = 0;

	/// Returns the value passed to SetMaximumIncomingConnections()
	/// \return the maximum number of incoming connections, which is always <= maxConnections
	virtual unsigned int GetMaximumIncomingConnections(void) const = 0;

	/// Returns how many open connections there are at this time
	/// \return the number of open connections
	virtual unsigned short NumberOfConnections(void) const = 0;

	/// Sets the password incoming connections must match in the call to Connect (defaults to none). Pass 0 to passwordData to specify no password
	/// This is a way to set a low level password for all incoming connections.  To selectively reject connections, implement your own scheme using CloseConnection() to remove unwanted connections
	/// \param[in] passwordData A data block that incoming connections must match.  This can be just a password, or can be a stream of data. Specify 0 for no password data
	/// \param[in] passwordDataLength The length in bytes of passwordData
	virtual void SetIncomingPassword(const char *passwordData, int passwordDataLength) = 0;

	/// Gets the password passed to SetIncomingPassword
	/// \param[out] passwordData  Should point to a block large enough to hold the password data you passed to SetIncomingPassword()
	/// \param[in,out] passwordDataLength Maximum size of the array passwordData.  Modified to hold the number of bytes actually written
	virtual void GetIncomingPassword(char *passwordData, int *passwordDataLength) = 0;

	/// \brief Connect to the specified host (ip or domain name) and server port.
	/// Calling Connect and not calling SetMaximumIncomingConnections acts as a dedicated client.
	/// Calling both acts as a true peer. This is a non-blocking connection.
	/// You know the connection is successful when GetConnectionState() returns IS_CONNECTED or Receive() gets a message with the type identifier ID_CONNECTION_REQUEST_ACCEPTED.
	/// If the connection is not successful, such as a rejected connection or no response then neither of these things will happen.
	/// \pre Requires that you first call Startup()
	/// \param[in] host Either a dotted IP address or a domain name
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] passwordData A data block that must match the data block on the server passed to SetIncomingPassword.  This can be a string or can be a stream of data.  Use 0 for no password.
	/// \param[in] passwordDataLength The length in bytes of passwordData
	/// \param[in] publicKey Null (the default) pins nothing. Non-null pins the server identity in publicKey->serverIdentity: the attempt then accepts only a server that signs the handshake with that key, and ends with ID_PUBLIC_KEY_MISMATCH otherwise (see SetIdentityKey()). Connections are encrypted by default either way (see SetEncryptionMode()).
	/// \param[in] connectionSocketIndex Index into the array of socket descriptors passed to socketDescriptors in RakPeer::Startup() to send on.
	/// \param[in] sendConnectionAttemptCount How many datagrams to send to the other system to try to connect.
	/// \param[in] timeBetweenSendConnectionAttemptsMS Time to elapse before a datagram is sent to the other system to try to connect. After sendConnectionAttemptCount number of attempts, ID_CONNECTION_ATTEMPT_FAILED is returned. Under low bandwidth conditions with multiple simultaneous outgoing connections, this value should be raised to 1000 or higher, or else the MTU detection can overrun the available bandwidth.
	/// \param[in] timeoutTime How long to keep the connection alive before dropping it on unable to send a reliable message. 0 to use the default from SetTimeoutTime(UNASSIGNED_SYSTEM_ADDRESS);
	/// \return CONNECTION_ATTEMPT_STARTED on successful initiation. Otherwise, an appropriate enumeration indicating failure.
	/// \note CONNECTION_ATTEMPT_STARTED does not mean you are already connected!
	/// \note ID_CONNECTION_ATTEMPT_FAILED is returned at once when the maxConnections passed to Startup() are all open. A connection closed with CloseConnection() does not count: Startup(1) can Connect() to another system right after it. Connect() to the system being closed returns ALREADY_CONNECTED_TO_ENDPOINT until the close completes.
	virtual ConnectionAttemptResult Connect(const char *host, unsigned short remotePort, const char *passwordData, int passwordDataLength, PublicKey *publicKey = 0, unsigned connectionSocketIndex = 0, unsigned sendConnectionAttemptCount = 12, unsigned timeBetweenSendConnectionAttemptsMS = 500, MafiaNet::TimeMS timeoutTime = 0) = 0;

	/// \brief Connect to the specified host (ip or domain name) and server port, using a shared socket from another instance of RakNet
	/// \param[in] host Either a dotted IP address or a domain name
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] passwordData A data block that must match the data block on the server passed to SetIncomingPassword.  This can be a string or can be a stream of data.  Use 0 for no password.
	/// \param[in] passwordDataLength The length in bytes of passwordData
	/// \param[in] socket A bound socket returned by another instance of RakPeerInterface
	/// \param[in] publicKey Null (the default) pins nothing; non-null pins the server identity, exactly as in Connect().
	/// \param[in] sendConnectionAttemptCount How many datagrams to send to the other system to try to connect.
	/// \param[in] timeBetweenSendConnectionAttemptsMS Time to elapse before a datagram is sent to the other system to try to connect. After sendConnectionAttemptCount number of attempts, ID_CONNECTION_ATTEMPT_FAILED is returned. Under low bandwidth conditions with multiple simultaneous outgoing connections, this value should be raised to 1000 or higher, or else the MTU detection can overrun the available bandwidth.
	/// \param[in] timeoutTime How long to keep the connection alive before dropping it on unable to send a reliable message. 0 to use the default from SetTimeoutTime(UNASSIGNED_SYSTEM_ADDRESS);
	/// \return CONNECTION_ATTEMPT_STARTED on successful initiation. Otherwise, an appropriate enumeration indicating failure.
	/// \note CONNECTION_ATTEMPT_STARTED does not mean you are already connected!
	virtual ConnectionAttemptResult ConnectWithSocket(const char *host, unsigned short remotePort, const char *passwordData, int passwordDataLength, RakNetSocket2 *socket, PublicKey *publicKey = 0, unsigned sendConnectionAttemptCount = 12, unsigned timeBetweenSendConnectionAttemptsMS = 500, MafiaNet::TimeMS timeoutTime = 0) = 0;

	/// \brief Stops the network threads and closes all connections.
	/// \param[in] blockDuration How long, in milliseconds, you should wait for all remaining messages to go out, including ID_DISCONNECTION_NOTIFICATION.  If 0, it doesn't wait at all.
	/// \param[in] orderingChannel If blockDuration > 0, ID_DISCONNECTION_NOTIFICATION will be sent on this channel
	/// \param[in] disconnectionNotificationPriority Priority at which ID_DISCONNECTION_NOTIFICATION is sent. Note that a blockDuration of 0 means the threads stop without waiting for it to flush.
	virtual void Shutdown(unsigned int blockDuration, unsigned char orderingChannel = 0, MafiaNet::Priority disconnectionNotificationPriority = MafiaNet::Priority::Low) = 0;

	/// Returns if the network thread is running
	/// \return true if the network thread is running, false otherwise
	virtual bool IsActive(void) const = 0;

	/// Fills the array remoteSystems with the SystemAddress of all the systems we are connected to
	/// \param[out] remoteSystems An array of SystemAddress structures to be filled with the SystemAddresss of the systems we are connected to. Pass 0 to remoteSystems to only get the number of systems we are connected to
	/// \param[in, out] numberOfSystems As input, the size of remoteSystems array.  As output, the number of elements put into the array
	virtual bool GetConnectionList(SystemAddress *remoteSystems, unsigned short *numberOfSystems) const = 0;

	/// Returns the next uint32_t that Send() will return
	/// \note If using RakPeer from multiple threads, this may not be accurate for your thread. Use IncrementNextSendReceipt() in that case.
	/// \return The next uint32_t that Send() or SendList will return
	virtual uint32_t GetNextSendReceipt(void) = 0;

	/// Returns the next uint32_t that Send() will return, and increments the value by one
	/// \note If using RakPeer from multiple threads, pass this to forceReceipt in the send function
	/// \return The next uint32_t that Send() or SendList will return
	virtual uint32_t IncrementNextSendReceipt(void) = 0;

	/// Sends a block of data to the specified system that you are connected to.
	/// This function only works while connected
	/// The first byte should be a message identifier starting at ID_USER_PACKET_ENUM
	/// \param[in] data The block of data to send
	/// \param[in] length The size in bytes of the data to send
	/// \param[in] priority What priority level to send on.  See packet_priority.h
	/// \param[in] reliability How reliability to send this data.  See packet_priority.h
	/// \param[in] orderingChannel When using ordered or sequenced messages, what channel to order these on. Messages are only ordered relative to other messages on the same stream
	/// \param[in] systemIdentifier Who to send this packet to, or in the case of broadcasting who not to send it to.  Pass either a SystemAddress structure or a RakNetGUID structure. Use UNASSIGNED_SYSTEM_ADDRESS or to specify none
	/// \param[in] broadcast True to send this packet to all connected systems. If true, then systemAddress specifies who not to send the packet to.
	/// \param[in] forceReceipt If 0, will automatically determine the receipt number to return. If non-zero, will return what you give it.
	/// \return 0 on bad input. Otherwise a number that identifies this message. If \a reliability is a type that returns a receipt, on a later call to Receive() you will get ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS with bytes 1-4 inclusive containing this number
	virtual uint32_t Send(const char *data, const int length, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, uint32_t forceReceiptNumber = 0) = 0;

	/// "Send" to yourself rather than a remote system. The message will be processed through the plugins and returned to the game as usual
	/// This function works anytime
	/// The first byte should be a message identifier starting at ID_USER_PACKET_ENUM
	/// \param[in] data The block of data to send
	/// \param[in] length The size in bytes of the data to send
	virtual void SendLoopback(const char *data, const int length) = 0;

	/// Sends a block of data to the specified system that you are connected to.  Same as the above version, but takes a BitStream as input.
	/// \param[in] bitStream The bitstream to send
	/// \param[in] priority What priority level to send on.  See packet_priority.h
	/// \param[in] reliability How reliability to send this data.  See packet_priority.h
	/// \param[in] orderingChannel When using ordered or sequenced messages, what channel to order these on. Messages are only ordered relative to other messages on the same stream
	/// \param[in] systemIdentifier Who to send this packet to, or in the case of broadcasting who not to send it to. Pass either a SystemAddress structure or a RakNetGUID structure. Use UNASSIGNED_SYSTEM_ADDRESS or to specify none
	/// \param[in] broadcast True to send this packet to all connected systems. If true, then systemAddress specifies who not to send the packet to.
	/// \param[in] forceReceipt If 0, will automatically determine the receipt number to return. If non-zero, will return what you give it.
	/// \return 0 on bad input. Otherwise a number that identifies this message. If \a reliability is a type that returns a receipt, on a later call to Receive() you will get ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS with bytes 1-4 inclusive containing this number
	/// \note COMMON MISTAKE: When writing the first byte, bitStream->Write((unsigned char) ID_MY_TYPE) be sure it is casted to a byte, and you are not writing a 4 byte enumeration.
	virtual uint32_t Send(const MafiaNet::BitStream *bitStream, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, uint32_t forceReceiptNumber = 0) = 0;

	/// Sends multiple blocks of data, concatenating them automatically.
	///
	/// This is equivalent to:
	/// MafiaNet::BitStream bs;
	/// bs.WriteAlignedBytes(block1, blockLength1);
	/// bs.WriteAlignedBytes(block2, blockLength2);
	/// bs.WriteAlignedBytes(block3, blockLength3);
	/// Send(&bs, ...)
	///
	/// This function only works while connected
	/// \param[in] data An array of pointers to blocks of data
	/// \param[in] lengths An array of integers indicating the length of each block of data
	/// \param[in] numParameters Length of the arrays data and lengths
	/// \param[in] priority What priority level to send on.  See packet_priority.h
	/// \param[in] reliability How reliability to send this data.  See packet_priority.h
	/// \param[in] orderingChannel When using ordered or sequenced messages, what channel to order these on. Messages are only ordered relative to other messages on the same stream
	/// \param[in] systemIdentifier Who to send this packet to, or in the case of broadcasting who not to send it to. Pass either a SystemAddress structure or a RakNetGUID structure. Use UNASSIGNED_SYSTEM_ADDRESS or to specify none
	/// \param[in] broadcast True to send this packet to all connected systems. If true, then systemAddress specifies who not to send the packet to.
	/// \param[in] forceReceipt If 0, will automatically determine the receipt number to return. If non-zero, will return what you give it.
	/// \return 0 on bad input. Otherwise a number that identifies this message. If \a reliability is a type that returns a receipt, on a later call to Receive() you will get ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS with bytes 1-4 inclusive containing this number
	virtual uint32_t SendList(const char **data, const int *lengths, const int numParameters, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, uint32_t forceReceiptNumber = 0) = 0;

	/// Gets a message from the incoming message queue.
	/// Use DeallocatePacket() to deallocate the message after you are done with it.
	/// User-thread functions, such as RPC calls and the plugin function PluginInterface::Update occur here.
	/// \return 0 if no packets are waiting to be handled, otherwise a pointer to a packet.
	/// \note COMMON MISTAKE: Be sure to call this in a loop, once per game tick, until it returns 0. If you only process one packet per game tick they will buffer up.
	/// sa types.h contains struct Packet
	virtual Packet *Receive(void) = 0;

	/// Blocks the calling thread until Receive() has a message to return, instead of polling it.
	/// Wakes early when the peer shuts down. Call it from one thread at a time.
	/// It can still return true while the peer is shutting down, so a loop around it exits on IsActive().
	/// Plugins only get their Update() inside Receive(): a thread that receives this way should wait with a short, bounded timeout and call Receive() after every wait.
	/// \param[in] timeoutMs The longest to wait, in milliseconds.
	/// \return true if at least one message is waiting, false on timeout or once the peer is no longer active.
	virtual bool WaitForPackets(MafiaNet::TimeMS timeoutMs) = 0;

	/// Call this to deallocate a message returned by Receive() when you are done handling it.
	/// \param[in] packet The message to deallocate.
	virtual void DeallocatePacket(Packet *packet) = 0;

	/// Return the total number of connections we are allowed
	virtual unsigned int GetMaximumNumberOfPeers(void) const = 0;

	/// \brief Raises the number of connections Startup() allowed, while the peer runs.
	/// \details Connections stay up and keep their system index. The memory of the added connections is allocated by
	/// this call, on the calling thread, and is freed by Shutdown(). The limit cannot be lowered: start the peer again
	/// for that, which also returns to the number given to Startup().
	///
	/// This is the room for connections of every kind. To admit more players, also raise
	/// SetMaximumIncomingConnections() (after this call, so it never promises a slot that does not exist yet), and
	/// SetMaximumPendingSessions() if more may wait: \a total is the sum of both, as for Startup().
	///
	/// Any thread may call it, also while another one calls Shutdown().
	/// \param[in] total The new total, not the number to add. 65535 at most.
	/// \return True when at least \a total connections are allowed now and \a total is not below the current number.
	/// False, with nothing changed, when \a total is lower than the current number or above 65535, when the peer is not
	/// active, or when there is not enough memory.
	virtual bool RaiseMaximumNumberOfPeers(unsigned int total) = 0;

	// -------------------------------------------------------------------------------------------- Connection Management Functions--------------------------------------------------------------------------------------------
	/// Close the connection to another host (if we initiated the connection it will disconnect, if they did it will kick them out).
	/// \param[in] target Which system to close the connection to.
	/// \param[in] sendDisconnectionNotification True to send ID_DISCONNECTION_NOTIFICATION to the recipient.  False to close it silently.
	/// \param[in] channel Which ordering channel to send the disconnection notification on, if any
	/// \param[in] disconnectionNotificationPriority Priority to send ID_DISCONNECTION_NOTIFICATION on.
	/// \param[in] reasonData Optional payload appended after the ID_DISCONNECTION_NOTIFICATION message ID so the
	///            remote peer can learn *why* it was dropped (e.g. an enum + custom string). The receiver reads it
	///            from packet->data+1 (length packet->length-1), exactly like any other message body. Only graceful
	///            disconnects (sendDisconnectionNotification==true) carry a reason; locally-synthesized notifications
	///            (ID_CONNECTION_LOST and timeout/dead-connection paths) stay payload-less, so consumers must tolerate
	///            a zero-length body. Pass nullptr (the default) for no reason. Appending bytes after the 1-byte ID is
	///            wire-backward-compatible: peers that only read data[0] are unaffected.
	virtual void CloseConnection(const AddressOrGUID target, bool sendDisconnectionNotification, unsigned char orderingChannel = 0, MafiaNet::Priority disconnectionNotificationPriority = MafiaNet::Priority::Low, const MafiaNet::BitStream *reasonData = nullptr) = 0;

	/// Returns if a system is connected, disconnected, connecting in progress, or various other states
	/// \param[in] systemIdentifier The system we are referring to
	/// \note This locks a mutex, do not call too frequently during connection attempts or the attempt will take longer and possibly even timeout
	/// \return What state the remote system is in
	virtual ConnectionState GetConnectionState(const AddressOrGUID systemIdentifier) = 0;

	/// Cancel a pending connection attempt
	/// If we are already connected, the connection stays open
	/// \details An attempt counts as pending until the application reads its ID_CONNECTION_REQUEST_ACCEPTED,
	/// including while the server holds the session request for a decision. A cancelled attempt reports nothing:
	/// neither ID_CONNECTION_REQUEST_ACCEPTED (one already queued but not read is taken back, with every packet the
	/// connection queued behind it) nor ID_CONNECTION_ATTEMPT_FAILED. When the attempt already reached the server,
	/// the server is told: it reports ID_SESSION_CONFIG_ABANDONED for a held request, or ID_DISCONNECTION_NOTIFICATION
	/// if it accepted meanwhile. Until that closing connection is gone, Connect() to the same system returns
	/// ALREADY_CONNECTED_TO_ENDPOINT.
	/// \note On a threaded peer the network thread may already be sending a request for this attempt; that one request
	/// may still go out after the call.
	/// \param[in] target Which system to cancel
	virtual void CancelConnectionAttempt(const SystemAddress target) = 0;

	/// Given a systemAddress, returns an index from 0 to the maximum number of players allowed - 1.
	/// \param[in] systemAddress The SystemAddress we are referring to
	/// \return The index of this SystemAddress or -1 on system not found.
	virtual int GetIndexFromSystemAddress(const SystemAddress systemAddress) const = 0;

	/// This function is only useful for looping through all systems
	/// Given an index, will return a SystemAddress.
	/// \param[in] index Index should range between 0 and the maximum number of players allowed - 1.
	/// \return The SystemAddress
	virtual SystemAddress GetSystemAddressFromIndex(unsigned int index) = 0;

	/// Same as GetSystemAddressFromIndex but returns RakNetGUID
	/// \param[in] index Index should range between 0 and the maximum number of players allowed - 1.
	/// \return The RakNetGUID
	virtual RakNetGUID GetGUIDFromIndex(unsigned int index) = 0;

	/// Copies one snapshot of the connected peers. Membership may change after the snapshot is published.
	/// Indices match each other, so \a addresses[0] and \a guids[0] refer to the same system
	/// \param[out] addresses All system addresses. Size of the list is the number of connections. Size of the list will match the size of the \a guids list.
	/// \param[out] guids All guids. Size of the list is the number of connections. Size of the list will match the size of the \a addresses list.
	virtual void GetSystemList(std::vector<SystemAddress> &addresses, std::vector<RakNetGUID> &guids) const = 0;

	/// Bans an IP from connecting.  Banned IPs persist between connections but are not saved on shutdown nor loaded on startup.
	/// param[in] IP Dotted IP address. Can use * as a wildcard, such as 128.0.0.* will ban all IP addresses starting with 128.0.0
	/// \param[in] milliseconds how many ms for a temporary ban.  Use 0 for a permanent ban
	virtual void AddToBanList(const char *IP, MafiaNet::TimeMS milliseconds = 0) = 0;

	/// Allows a previously banned IP to connect.
	/// param[in] Dotted IP address. Can use * as a wildcard, such as 128.0.0.* will banAll IP addresses starting with 128.0.0
	virtual void RemoveFromBanList(const char *IP) = 0;

	/// Allows all previously banned IPs to connect.
	virtual void ClearBanList(void) = 0;

	/// Returns true or false indicating if a particular IP is banned.
	/// \param[in] IP - Dotted IP address.
	/// \return true if IP matches any IPs in the ban list, accounting for any wildcards. False otherwise.
	virtual bool IsBanned(const char *IP) = 0;

	/// Enable or disable allowing frequent connections from the same IP adderss
	/// This is a security measure which is disabled by default, but can be set to true to prevent attackers from using up all connection slots
	/// \param[in] b True to limit connections from the same ip to at most 1 per 100 milliseconds.
	virtual void SetLimitIPConnectionFrequency(bool b) = 0;

	/// Limit the application messages this peer accepts from each connection (see InboundRateLimit).
	/// \details Messages over the limit are dropped on the network thread, before they are queued for Receive(),
	/// and counted in RakNetStatistics::rateLimitedMessages. RakPeer's own messages and those of built-in services
	/// and plugins are never limited. Applies to every connection, established ones included, from the next
	/// update on; each connection keeps its own budget, which starts full. A default InboundRateLimit, the
	/// default, disables it.
	/// \return false, changing nothing, when \a limit is not InboundRateLimit::valid().
	virtual bool SetInboundRateLimit(const InboundRateLimit &limit) = 0;
	virtual InboundRateLimit GetInboundRateLimit() const = 0;

	/// Close a connection for flooding, the way FloodAction::Disconnect does: for a limiter that runs above the
	/// peer, on messages SetInboundRateLimit() does not count (ECS replication's ServerConfig::messageRateLimit).
	/// \details The remote receives \a reason in ID_DISCONNECTION_NOTIFICATION. This peer reports
	/// ID_DISCONNECTION_NOTIFICATION with the same reason and Packet::disconnectCause set to
	/// DisconnectCause::InboundFlood, once the remote has acknowledged the notification or the connection timed
	/// out, and delivers nothing more the remote sends meanwhile. Applied by the next network update, to a
	/// connection that is still established then; otherwise nothing happens.
	/// \param[in] target Which connection to close.
	/// \param[in] reason Sent with the notification; opaque to MafiaNet. May be empty.
	virtual void CloseConnectionForFlood(const AddressOrGUID target, const std::string &reason) = 0;

	// --------------------------------------------------------------------------------------------Pinging Functions - Functions dealing with the automatic ping mechanism--------------------------------------------------------------------------------------------
	/// Send a ping to the specified connected system.
	/// \pre The sender and recipient must already be started via a successful call to Startup()
	/// \param[in] target Which system to ping
	virtual void Ping(const SystemAddress target) = 0;

	/// Send a ping to the specified unconnected system. The remote system, if it is Initialized, will respond with ID_PONG followed by sizeof(MafiaNet::TimeMS) containing the system time the ping was sent.(Default is 4 bytes - See __GET_TIME_64BIT in types.h
	/// System should reply with ID_PONG if it is active
	/// \param[in] host Either a dotted IP address or a domain name.  Can be 255.255.255.255 for LAN broadcast.
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] onlyReplyOnAcceptingConnections Only request a reply if the remote system is accepting connections
	/// \param[in] connectionSocketIndex Index into the array of socket descriptors passed to socketDescriptors in RakPeer::Startup() to send on.
	/// \return true on success, false on failure (unknown hostname)
	virtual bool Ping(const char *host, unsigned short remotePort, bool onlyReplyOnAcceptingConnections, unsigned connectionSocketIndex = 0) = 0;

	/// Returns the average of all ping times read for the specific system or -1 if none read yet
	/// \param[in] systemAddress Which system we are referring to
	/// \return The ping time for this system, or -1
	virtual int GetAveragePing(const AddressOrGUID systemIdentifier) = 0;

	/// Returns the last ping time read for the specific system or -1 if none read yet
	/// \param[in] systemAddress Which system we are referring to
	/// \return The last ping time for this system, or -1
	virtual int GetLastPing(const AddressOrGUID systemIdentifier) const = 0;

	/// Returns the lowest ping time read or -1 if none read yet
	/// \param[in] systemAddress Which system we are referring to
	/// \return The lowest ping time for this system, or -1
	virtual int GetLowestPing(const AddressOrGUID systemIdentifier) const = 0;

	/// Ping the remote systems every so often, or not. Can be called anytime.
	/// By default this is true. Recommended to leave on, because congestion control uses it to determine how often to resend lost packets.
	/// It would be true by default to prevent timestamp drift, since in the event of a clock spike, the timestamp deltas would no longer be accurate
	/// \param[in] doPing True to start occasional pings.  False to stop them.
	virtual void SetOccasionalPing(bool doPing) = 0;

	/// Return the clock difference between your system and the specified system
	/// Subtract GetClockDifferential() from a time returned by the remote system to get that time relative to your own system
	/// Returns 0 if the system is unknown
	/// \param[in] systemIdentifier Which system we are referring to
	virtual MafiaNet::Time GetClockDifferential(const AddressOrGUID systemIdentifier) = 0;

	// --------------------------------------------------------------------------------------------Static Data Functions - Functions dealing with API defined synchronized memory--------------------------------------------------------------------------------------------
	/// Sets the data to send along with a LAN server discovery or offline ping reply.
	/// \a length should be under 400 bytes, as a security measure against flood attacks
	/// \param[in] data a block of data to store, or 0 for none
	/// \param[in] length The length of data in bytes, or 0 for none
	/// \sa Ping.cpp
	virtual void SetOfflinePingResponse(const char *data, const unsigned int length) = 0;

	/// Returns pointers to a copy of the data passed to SetOfflinePingResponse
	/// \param[out] data A pointer to a copy of the data passed to \a SetOfflinePingResponse()
	/// \param[out] length A pointer filled in with the length parameter passed to SetOfflinePingResponse()
	/// \sa SetOfflinePingResponse
	virtual void GetOfflinePingResponse(char **data, unsigned int *length) = 0;

	// --------------------------------------------------------------------------------------------Session Handshake - Payloads exchanged before a connection is reported--------------------------------------------------------------------------------------------
	/// Sets this peer's session-handshake payload.
	/// \details The session handshake runs after the transport connection is up but before either side
	/// reports it. A connecting peer sends this payload in ID_SESSION_CONFIG_REQUEST. The accepting
	/// application must call AcceptSession() with its response or RejectSession() with a reason. Neither peer produces ID_CONNECTION_REQUEST_ACCEPTED / ID_NEW_INCOMING_CONNECTION
	/// until the exchange completes, so those packets mean "the remote's session payload is in hand".
	/// The bytes are opaque to MafiaNet. Call before Startup()/Connect().
	/// \param[in] data A block of data to send, or 0 for none
	/// \param[in] length The length of data in bytes, or 0 for none; at most MAXIMUM_SESSION_CONFIG_SIZE
	virtual void SetSessionConfig(const char *data, unsigned int length) = 0;

	/// Returns a pointer to the payload passed to SetSessionConfig
	/// \param[out] data A pointer to the data passed to SetSessionConfig()
	/// \param[out] length A pointer filled in with the length of that data
	/// \sa SetSessionConfig
	virtual void GetSessionConfig(char **data, unsigned int *length) = 0;

	/// Returns the session payload the remote peer sent during the handshake.
	/// \details Valid from the moment ID_CONNECTION_REQUEST_ACCEPTED or ID_NEW_INCOMING_CONNECTION surfaces
	/// for this system, for the lifetime of that connection.
	/// \param[in] systemIdentifier The connection to read
	/// \param[out] length Filled in with the payload length, or 0 when there is none
	/// \return Pointer to the payload owned by that connection, or 0 when there is none
	virtual const char *GetRemoteSessionConfig(const AddressOrGUID systemIdentifier, unsigned int *length) = 0;

	/// Server: accept a pending session request, sending \a data as this connection's payload.
	/// \details Completes the handshake and surfaces the withheld ID_NEW_INCOMING_CONNECTION. Only
	/// meaningful for a peer that surfaced ID_SESSION_CONFIG_REQUEST.
	/// Accepted claims capacity immediately. Full leaves the same request open for status, rejection or retry.
	/// Reserved callers can claim any available slot. Expired means the request already ended.
	/// \param[in] systemIdentifier The peer whose request to accept
	/// \param[in] data This connection's session payload, or 0 for none
	/// \param[in] length The length of data in bytes, at most MAXIMUM_SESSION_CONFIG_SIZE
	virtual SessionAcceptResult AcceptSession(const AddressOrGUID systemIdentifier, const char *data, unsigned int length, ConnectionSlot slot = ConnectionSlot::Public) = 0;

	/// Server: refuse a pending session request.
	/// \details The client reports ID_CONNECTION_ATTEMPT_FAILED and neither side ever reports a connection.
	/// \param[in] systemIdentifier The peer whose request to refuse
	/// \param[in] reason Delivered to the client in ID_SESSION_CONFIG_REJECTED; may be 0
	virtual void RejectSession(const AddressOrGUID systemIdentifier, const char *reason) = 0;

	/// Bound concurrent incoming handshakes from the transport exchange through the application's decision.
	/// The default is 32 waiting peers. Set total to zero to close the waiting queue.
	/// perAddress limits waiting peers sharing an IP (zero allows the whole pool).
	/// With raw Startup(), allocate room for connected plus pending peers.
	virtual void SetMaximumPendingSessions(unsigned short total, unsigned short perAddress) = 0;

	/// Bounds how long a session handshake may wait for its answer, instead of the connection timeout.
	/// \details On a server it is how long an interactive decision may take; on a client how long it waits
	/// for the server's answer. Every SendSessionStatus() restarts it on both ends, so a server that keeps a
	/// queued peer informed is never timed out by it. Set both ends: a client that gives up first fails the
	/// attempt however long the server is prepared to wait.
	/// \param[in] timeMS Milliseconds, or 0 to use the connection timeout (the default)
	virtual void SetSessionTimeout(MafiaNet::TimeMS timeMS) = 0;

	/// Server: send a status to a peer whose session request awaits AcceptSession()/RejectSession().
	/// \details The client receives it as ID_SESSION_CONFIG_STATUS with the payload after the id, and the
	/// session timeout restarts on both ends. Ignored for a peer that is not awaiting a decision.
	/// \param[in] systemIdentifier The waiting peer
	/// \param[in] data Payload, opaque to MafiaNet
	/// \param[in] length The length of data in bytes, at most MAXIMUM_SESSION_CONFIG_SIZE
	virtual void SendSessionStatus(const AddressOrGUID systemIdentifier, const char *data, unsigned int length) = 0;

	//--------------------------------------------------------------------------------------------Network Functions - Functions dealing with the network in general--------------------------------------------------------------------------------------------
	/// Return the unique address identifier that represents you or another system on the the network and is based on your local IP / port.
	/// \param[in] systemAddress Use UNASSIGNED_SYSTEM_ADDRESS to get your behind-LAN address. Use a connected system to get their behind-LAN address
	/// \param[in] index When you have multiple internal IDs, which index to return? Currently limited to MAXIMUM_NUMBER_OF_INTERNAL_IDS (so the maximum value of this variable is MAXIMUM_NUMBER_OF_INTERNAL_IDS-1)
	/// \return the identifier of your system internally, which may not be how other systems see if you if you are behind a NAT or proxy
	virtual SystemAddress GetInternalID(const SystemAddress systemAddress = UNASSIGNED_SYSTEM_ADDRESS, const int index = 0) const = 0;

	/// \brief Sets your internal IP address, for platforms that do not support reading it, or to override a value
	/// \param[in] systemAddress. The address to set. Use SystemAddress::FromString() if you want to use a dotted string
	/// \param[in] index When you have multiple internal IDs, which index to set?
	virtual void SetInternalID(SystemAddress systemAddress, int index = 0) = 0;

	/// Return the unique address identifier that represents you on the the network and is based on your externalIP / port
	/// (the IP / port the specified player uses to communicate with you)
	/// \param[in] target Which remote system you are referring to for your external ID.  Usually the same for all systems, unless you have two or more network cards.
	virtual SystemAddress GetExternalID(const SystemAddress target) const = 0;

	/// Return my own GUID
	virtual const RakNetGUID GetMyGUID(void) const = 0;

	/// Return the address bound to a socket at the specified index. A wildcard
	/// socket reports loopback with its port: 127.0.0.1 for an IPv4 or a
	/// dual-stack socket (see RakNetSocket2::IsDualStack()), ::1 for an
	/// IPv6-only one.
	virtual SystemAddress GetMyBoundAddress(const int socketIndex = 0) = 0;

	/// Get a random number (to generate a GUID)
	static uint64_t Get64BitUniqueRandomNumber(void);

	/// Given a connected system, give us the unique GUID representing that instance of RakPeer.
	/// This will be the same on all systems connected to that instance of RakPeer, even if the external system addresses are different
	/// Currently O(log(n)), but this may be improved in the future. If you use this frequently, you may want to cache the value as it won't change.
	/// Returns UNASSIGNED_RAKNET_GUID if system address can't be found.
	/// If \a input is UNASSIGNED_SYSTEM_ADDRESS, will return your own GUID
	/// \pre Call Startup() first, or the function will return UNASSIGNED_RAKNET_GUID
	/// \param[in] input The system address of the system we are connected to
	virtual const RakNetGUID &GetGuidFromSystemAddress(const SystemAddress input) const = 0;

	/// Given the GUID of a connected system, give us the system address of that system.
	/// The GUID will be the same on all systems connected to that instance of RakPeer, even if the external system addresses are different
	/// Currently O(log(n)), but this may be improved in the future. If you use this frequently, you may want to cache the value as it won't change.
	/// If \a input is UNASSIGNED_RAKNET_GUID, will return UNASSIGNED_SYSTEM_ADDRESS
	/// \param[in] input The RakNetGUID of the system we are checking to see if we are connected to
	virtual SystemAddress GetSystemAddressFromGuid(const RakNetGUID input) const = 0;

	/// Set the time, in MS, to use before considering ourselves disconnected after not being able to deliver a reliable message.
	/// Default time is 10,000 or 10 seconds in release and 30,000 or 30 seconds in debug.
	/// Do not set different values for different computers that are connected to each other, or you won't be able to reconnect after ID_CONNECTION_LOST
	/// \param[in] timeMS Time, in MS
	/// \param[in] target Which system to do this for. Pass UNASSIGNED_SYSTEM_ADDRESS for all systems.
	virtual void SetTimeoutTime(MafiaNet::TimeMS timeMS, const SystemAddress target) = 0;

	/// \param[in] target Which system to do this for. Pass UNASSIGNED_SYSTEM_ADDRESS to get the default value
	/// \return timeoutTime for a given system.
	virtual MafiaNet::TimeMS GetTimeoutTime(const SystemAddress target) = 0;

	/// Returns the current MTU size
	/// \param[in] target Which system to get this for.  UNASSIGNED_SYSTEM_ADDRESS to get the default
	/// \return The current MTU size
	virtual int GetMTUSize(const SystemAddress target) const = 0;

	/// Current application payload ceiling in bytes, or zero for an unknown peer or invalid reliability.
	virtual unsigned GetMaxUnfragmentedPayload(const AddressOrGUID target, Reliability reliability) const = 0;
	/// Queue an unreliable unicast without fragmentation or reliability promotion.
	/// A later path shrink may drop a queued datagram; receipt mode reports loss.
	virtual DatagramSendResult SendDatagram(const char *data, int length, Priority priority, Reliability reliability, char orderingChannel, const AddressOrGUID target) = 0;
	virtual DatagramSendResult SendDatagram(const BitStream &data, Priority priority, Reliability reliability, char orderingChannel, const AddressOrGUID target) = 0;
	/// As above, with \a options, which can also give the message a lifetime.
	virtual DatagramSendResult SendDatagram(const char *data, int length, const DatagramSendOptions &options, const AddressOrGUID target) = 0;
	/// Queue one unreliable message for each of \a count \a targets. The payload is copied once and every
	/// connection's queue shares that copy, so the cost per target is a queue entry rather than an
	/// allocation and a copy: for relaying one message to many systems, as a voice server does. Targets
	/// that are not connected, are this peer, or whose path cannot carry \a length bytes unfragmented are
	/// skipped. Only Unreliable and UnreliableSequenced: a receipt or a retransmission belongs to one
	/// connection, not to a shared copy. The lifetime in \a options applies to each copy separately.
	virtual DatagramFanOutResult SendDatagramToMany(const char *data, int length, const DatagramSendOptions &options, const RakNetGUID *targets, unsigned count) = 0;

	/// Returns the number of IP addresses this system has internally. Get the actual addresses from GetLocalIP()
	virtual unsigned GetNumberOfAddresses(void) = 0;

	/// Returns an IP address at index 0 to GetNumberOfAddresses-1
	/// \param[in] index index into the list of IP addresses
	/// \return The local IP address at this index
	virtual const char *GetLocalIP(unsigned int index) = 0;

	/// Is this a local IP?
	/// \param[in] An IP address to check, excluding the port
	/// \return True if this is one of the IP addresses returned by GetLocalIP
	virtual bool IsLocalIP(const char *ip) = 0;

	/// Allow or disallow connection responses from any IP. Normally this should be false, but may be necessary
	/// when connecting to servers with multiple IP addresses.
	/// \param[in] allow - True to allow this behavior, false to not allow. Defaults to false. Value persists between connections
	virtual void AllowConnectionResponseIPMigration(bool allow) = 0;

	/// Sends a one byte message ID_ADVERTISE_SYSTEM to the remote unconnected system.
	/// This will tell the remote system our external IP outside the LAN along with some user data.
	/// \pre The sender and recipient must already be started via a successful call to Initialize
	/// \param[in] host Either a dotted IP address or a domain name
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] data Optional data to append to the packet.
	/// \param[in] dataLength length of data in bytes.  Use 0 if no data.
	/// \param[in] connectionSocketIndex Index into the array of socket descriptors passed to socketDescriptors in RakPeer::Startup() to send on.
	/// \return false if IsActive()==false or the host is unresolvable. True otherwise
	virtual bool AdvertiseSystem(const char *host, unsigned short remotePort, const char *data, int dataLength, unsigned connectionSocketIndex = 0) = 0;

	/// Controls how often to return ID_DOWNLOAD_PROGRESS for large message downloads.
	/// ID_DOWNLOAD_PROGRESS is returned to indicate a new partial message chunk, roughly the MTU size, has arrived
	/// As it can be slow or cumbersome to get this notification for every chunk, you can set the interval at which it is returned.
	/// Defaults to 0 (never return this notification)
	/// \param[in] interval How many messages to use as an interval
	virtual void SetSplitMessageProgressInterval(int interval) = 0;

	/// Returns what was passed to SetSplitMessageProgressInterval()
	/// \return What was passed to SetSplitMessageProgressInterval(). Default to 0.
	virtual int GetSplitMessageProgressInterval(void) const = 0;

	/// Set how long to wait before giving up on sending an unreliable message
	/// Useful if the network is clogged up. Applies to every unreliable message on every connection;
	/// DatagramSendOptions::lifetimeMs gives one message a shorter one. Enforced by a cull every half
	/// timeout, so a message may still be sent up to half a timeout late; a lifetime is checked when the
	/// message would be sent. Dropped messages are counted in RakNetStatistics::expiredUnreliableMessages.
	/// Set to 0 or less to never timeout.  Defaults to 1000.
	/// \param[in] timeoutMS How many ms to wait before simply not sending an unreliable message.
	virtual void SetUnreliableTimeout(MafiaNet::TimeMS timeoutMS) = 0;

	/// Limits the received data a connection may make this peer hold without delivering it: the
	/// fragments of messages that are still incomplete and the ordered or sequenced messages that
	/// arrived ahead of their turn, each counted with the bookkeeping it costs. All of it is the
	/// remote's to grow, by never sending the part that is missing. A connection that goes past the
	/// limit is closed (ID_CONNECTION_LOST). It is also the largest single message a connection can
	/// receive, less about a sixth for the bookkeeping at the default MTU: raise it before sending
	/// larger ones, or send them in parts (FileListTransfer does). Applies to every connection, present and future.
	/// \param[in] bytes The limit for each connection. 0 for none. Defaults to 64 MiB.
	virtual void SetReceiveBacklogLimit(uint64_t bytes) = 0;

	/// \return What was passed to SetReceiveBacklogLimit(). Defaults to 64 MiB.
	virtual uint64_t GetReceiveBacklogLimit(void) const = 0;

	/// Sets the shortest time from the start of one update of the network thread to the start of the next. Every
	/// datagram received wakes that thread, and an update goes over every connection: without a minimum, a busy
	/// server makes thousands of updates a second that find nothing to do. What arrives or is sent meanwhile is
	/// handled together by the next update. A datagram received and a Priority::Immediate send, which wake the
	/// thread, wait at most this long for it, plus what the system's timer overruns, and not at all after a quiet
	/// moment. Other sends do not wake it: they go with the next update, as without a minimum, up to
	/// ReliabilityLayer::kMaxUpdateWaitMs later on an idle peer. No effect on a peer updated through RunUpdateCycle(). May be called at any time.
	/// \param[in] microseconds 0 for no minimum. At most 10000 (ReliabilityLayer::kMaxUpdateWaitMs); more is taken
	/// as that. Defaults to 1000, and to 0 on Windows, whose timers may turn a 1 ms wait into 15 ms.
	virtual void SetMinimumUpdateInterval(unsigned microseconds) = 0;

	/// \return The interval in use, in microseconds. See SetMinimumUpdateInterval().
	virtual unsigned GetMinimumUpdateInterval(void) const = 0;

	/// Send a message to host, with the IP socket option TTL set to 3
	/// This message will not reach the host, but will open the router.
	/// Used for NAT-Punchthrough
	virtual void SendTTL(const char *host, unsigned short remotePort, int ttl, unsigned connectionSocketIndex = 0) = 0;

	// -------------------------------------------------------------------------------------------- Plugin Functions--------------------------------------------------------------------------------------------
	/// \brief Attaches a Plugin interface to an instance of the base class (RakPeer or PacketizedTCP) to run code automatically on message receipt in the Receive call.
	/// If the plugin returns false from PluginInterface::UsesReliabilityLayer(), which is the case for all plugins except PacketLogger, you can call AttachPlugin() and DetachPlugin() for this plugin while RakPeer is active.
	/// \param[in] messageHandler Pointer to the plugin to attach.
	virtual void AttachPlugin(PluginInterface2 *plugin) = 0;

	/// \brief Detaches a Plugin interface from the instance of the base class (RakPeer or PacketizedTCP) it is attached to.
	///	\details This method disables the plugin code from running automatically on base class's updates or message receipt.
	/// If the plugin returns false from PluginInterface::UsesReliabilityLayer(), which is the case for all plugins except PacketLogger, you can call AttachPlugin() and DetachPlugin() for this plugin while RakPeer is active.
	/// \param[in] messageHandler Pointer to a plugin to detach.
	virtual void DetachPlugin(PluginInterface2 *messageHandler) = 0;

	/// \brief For an attached plugin, from its OnReceive(): call PluginInterface2::OnPacketDeallocated() when \a packet is deallocated.
	/// \details A plugin sees a packet when the application takes it from Receive(), which can be well before the
	/// application acts on it (MafiaNet::Server parks packets over a poll budget). This tells the plugin when the
	/// application is done. Detaching the plugin cancels it. Asking twice for the same packet (it was pushed back
	/// and received again) notifies once.
	/// \param[in] packet The packet OnReceive() was called with.
	/// \param[in] plugin The attached plugin to notify.
	/// \return false when \a plugin already follows \a packet.
	virtual bool NotifyOnDeallocate(const Packet *packet, PluginInterface2 *plugin) = 0;

	// --------------------------------------------------------------------------------------------Miscellaneous Functions--------------------------------------------------------------------------------------------
	/// Put a message back at the end of the receive queue in case you don't want to deal with it immediately
	/// \param[in] packet The packet you want to push back.
	/// \param[in] pushAtHead True to push the packet so that the next receive call returns it.  False to push it at the end of the queue (obviously pushing it at the end makes the packets out of order)
	virtual void PushBackPacket(Packet *packet, bool pushAtHead) = 0;

	/// \internal
	/// \brief For a given system identified by \a guid, change the SystemAddress to send to.
	/// \param[in] guid The connection we are referring to
	/// \param[in] systemAddress The new address to send to
	virtual void ChangeSystemAddress(RakNetGUID guid, const SystemAddress &systemAddress) = 0;

	/// \returns a packet for you to write to if you want to create a Packet for some reason.
	/// You can add it to the receive buffer with PushBackPacket
	/// \param[in] dataSize How many bytes to allocate for the buffer
	/// \return A packet you can write to
	virtual Packet *AllocatePacket(unsigned dataSize) = 0;

	/// Get the socket used with a particular active connection
	/// The smart pointer reference counts the RakNetSocket2 object, so the socket will remain active as long as the smart pointer does, even if RakNet were to shutdown or close the connection.
	/// \note This sends a query to the thread and blocks on the return value for up to one second. In practice it should only take a millisecond or so.
	/// \param[in] target Which system
	/// \return A smart pointer object containing the socket information about the socket. Be sure to check IsNull() which is returned if the update thread is unresponsive, shutting down, or if this system is not connected
	virtual RakNetSocket2 *GetSocket(const SystemAddress target) = 0;

	/// Get all sockets in use
	/// \note This sends a query to the thread and blocks on the return value for up to one second. In practice it should only take a millisecond or so.
	/// \param[out] sockets List of RakNetSocket2 structures in use. Sockets will not be closed until \a sockets goes out of scope
	virtual void GetSockets(std::vector<RakNetSocket2 *> &sockets) = 0;
	virtual void ReleaseSockets(std::vector<RakNetSocket2 *> &sockets) = 0;

	virtual void WriteOutOfBandHeader(MafiaNet::BitStream *bitStream) = 0;

	/// If you need code to run in the same thread as RakNet's update thread, this function can be used for that
	/// \param[in] _userUpdateThreadPtr C callback function
	/// \param[in] _userUpdateThreadData Passed to C callback function
	virtual void SetUserUpdateThread(void (*_userUpdateThreadPtr)(RakPeerInterface *, void *), void *_userUpdateThreadData) = 0;

	/// Set a C callback to be called whenever a datagram arrives
	/// Return true from the callback to have RakPeer handle the datagram. Return false and RakPeer will ignore the datagram.
	/// This can be used to filter incoming datagrams by system, or to share a recvfrom socket with RakPeer
	/// RNS2RecvStruct will only remain valid for the duration of the call
	/// If the incoming datagram is not from your game at all, it is a RakNet packet.
	/// If the incoming datagram has an IP address that matches a known address from your game, then check the first byte of data.
	/// For RakNet connected systems, the first bit is always 1. So for your own game packets, make sure the first bit is always 0.
	virtual void SetIncomingDatagramEventHandler(bool (*_incomingDatagramEventHandler)(RNS2RecvStruct *)) = 0;

	// --------------------------------------------------------------------------------------------Network Simulator Functions--------------------------------------------------------------------------------------------
	/// Adds simulated ping and packet loss to the outgoing data flow.
	/// To simulate bi-directional ping and packet loss, you should call this on both the sender and the recipient, with half the total ping and packetloss value on each.
	/// Compiled into every build configuration. It applies to connections that exist now and to later ones; pass 0, 0, 0 to turn it off.
	/// \param[in] packetloss Chance to lose a packet. Ranges from 0 to 1.
	/// \param[in] minExtraPing The minimum time to delay sends.
	/// \param[in] extraPingVariance The additional random time to delay sends.
	virtual void ApplyNetworkSimulator(float packetloss, unsigned short minExtraPing, unsigned short extraPingVariance) = 0;

	/// Limits how much outgoing bandwidth can be sent per-connection.
	/// This limit does not apply to the sum of all connections!
	/// Exceeding the limit queues up outgoing traffic
	/// \param[in] maxBitsPerSecond Maximum bits per second to send.  Use 0 for unlimited (default). Once set, it takes effect immedately and persists until called again.
	virtual void SetPerConnectionOutgoingBandwidthLimit(unsigned maxBitsPerSecond) = 0;

	/// Returns if you previously called ApplyNetworkSimulator
	/// \return If you previously called ApplyNetworkSimulator
	virtual bool IsNetworkSimulatorActive(void) = 0;

	// --------------------------------------------------------------------------------------------Statistical Functions - Functions dealing with API performance--------------------------------------------------------------------------------------------

	/// Returns a structure containing a large set of network statistics for the specified system.
	/// You can map this data to a string using the C style StatisticsToString() function
	/// \param[in] systemAddress: Which connected system to get statistics for
	/// \param[in] rns If you supply this structure, it will be written to it.  Otherwise it will use a static struct, which is not threadsafe
	/// \return 0 on can't find the specified system.  A pointer to a set of data otherwise.
	/// \sa statistics.h
	virtual RakNetStatistics *GetStatistics(const SystemAddress systemAddress, RakNetStatistics *rns = 0) = 0;
	/// \brief Returns the network statistics of the system at the given index in the remoteSystemList.
	///	\return True if the index is less than the maximum number of peers allowed and the system is active. False otherwise.
	virtual bool GetStatistics(const unsigned int index, RakNetStatistics *rns) = 0;
	/// \brief Returns the list of systems, and statistics for each of those systems
	/// Each system has one entry in each of the lists, in the same order
	/// \param[out] addresses SystemAddress for each connected system
	/// \param[out] guids RakNetGUID for each connected system
	/// \param[out] statistics Calculated RakNetStatistics for each connected system
	virtual void GetStatisticsList(std::vector<SystemAddress> &addresses, std::vector<RakNetGUID> &guids, std::vector<RakNetStatistics> &statistics) = 0;

	/// \Returns how many messages are waiting when you call Receive()
	virtual unsigned int GetReceiveBufferSize(void) = 0;

	// --------------------------------------------------------------------------------------------EVERYTHING AFTER THIS COMMENT IS FOR INTERNAL USE ONLY--------------------------------------------------------------------------------------------

	/// \internal
	// Call manually if RAKPEER_USER_THREADED==1 at least every 30 milliseconds (ReliabilityLayer::kMaxManualUpdateIntervalMs):
	// the other end resends what is not acknowledged in time, and allows for no longer interval.
	// updateBitStream should be:
	// 	BitStream updateBitStream( MAXIMUM_MTU_SIZE );
	virtual bool RunUpdateCycle(BitStream &updateBitStream) = 0;

	/// \internal
	virtual bool SendOutOfBand(const char *host, unsigned short remotePort, const char *data, BitSize_t dataLength, unsigned connectionSocketIndex = 0) = 0;

	/// The datagrams sent to \a systemAddress (DatagramStatistics). False if it is not connected. Declared last, so
	/// the virtual functions before it keep their places: a binary built against 1.1 calls the same functions.
	virtual bool GetDatagramStatistics(const SystemAddress systemAddress, DatagramStatistics *out) = 0;

	/// Which PeerEvents to collect: PeerEventKind values combined, PEER_EVENT_NONE (the default) for none. Any
	/// thread. The network thread queues them until TakePeerEvents(), at most MAX_QUEUED_PEER_EVENTS: more are
	/// lost, and counted by the next one (PeerEvent::lost). Events waiting of a kind no longer collected are dropped. A MafiaNet::Server or Client sets it from the callbacks
	/// registered on it: register those instead of calling this on a peer it owns.
	virtual void SetPeerEvents(uint32_t kinds) = 0;
	/// Moves the events collected since the last call into \a out (cleared first), oldest first. Any thread.
	/// \return whether there were any. Without any, it reads one atomic and takes no lock.
	virtual bool TakePeerEvents(std::vector<PeerEvent> &out) = 0;
};

} // namespace MafiaNet

#endif
