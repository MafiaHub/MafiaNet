/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2017-2018, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

/// \file
/// \brief Declares RakPeer class.
///

// TODO - RakNet 4 - Add network simulator
// TODO - RakNet 4 - Enable disabling flow control per connections

#ifndef __RAK_PEER_H
#define __RAK_PEER_H

#include "mafianet/reliability_layer.h"
#include "mafianet/peer_interface.h"
#include "mafianet/bit_stream.h"
#include "mafianet/locked_queue.h"
#include "mafianet/simple_mutex.h"
#include "mafianet/export.h"
#include "mafianet/thread.h"
//#include "socket.h"
#include "mafianet/signaled_event.h"
#include "mafianet/native_feature_includes.h"
#include "mafianet/handshake_challenge.h"
#include "mafianet/session_crypto.h"
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace MafiaNet
{
/// Forward declarations
class HuffmanEncodingTree;
class RakNetSocket2Factory;
class PluginInterface2;
class PlayerRoster;

namespace detail
{
class ServerState;
enum class SessionDecision;
} // namespace detail

// Sucks but this struct has to be outside the class.  Inside and DevCPP won't let you refer to the struct as RakPeer::RemoteSystemIndex while GCC
// forces you to do RakPeer::RemoteSystemIndex
struct RemoteSystemIndex
{
	unsigned index;
	RemoteSystemIndex *next;
};

//int RAK_DLL_EXPORT SystemAddressAndIndexComp( const SystemAddress &key, const RemoteSystemIndex &data ); // GCC requires RakPeer::RemoteSystemIndex or it won't compile

///\brief Main interface for network communications.
/// \details It implements most of RakNet's functionality and is the primary interface for RakNet.
///
/// Inherits RakPeerInterface.
///
/// See the individual functions for what the class can do.
///
class RAK_DLL_EXPORT RakPeer : public RakPeerInterface, public RNS2EventHandler
{
public:
	///Constructor
	RakPeer();
	RPC &GetRPC();
	std::optional<PlayerId> AcceptPlayer(PeerGuid guid);
	std::optional<PlayerId> GetPlayerId(PeerGuid guid) const;
	std::optional<PeerGuid> GetPlayerGuid(PlayerId id) const;
	void GetPlayerList(std::vector<std::pair<PlayerId, PeerGuid>> &out) const;

	/// Delay between starting successive candidates of a raced Connect() on a
	/// dual-stack socket (RFC 8305 section 5, "Connection Attempt Delay").
	static constexpr MafiaNet::TimeMS HAPPY_EYEBALLS_ATTEMPT_DELAY_MS = 250;

	///Destructor
	virtual ~RakPeer();

	// --------------------------------------------------------------------------------------------Major Low Level Functions - Functions needed by most users--------------------------------------------------------------------------------------------
	/// \brief Starts the network threads and opens the listen port.
	/// \details You must call this before calling Connect().
	/// \note Multiple calls while already active are ignored.  To call this function again with different settings, you must first call Shutdown().
	/// \note Call SetMaximumIncomingConnections if you want to accept incoming connections.
	/// \param[in] maxConnections Maximum number of connections between this instance of RakPeer and another instance of RakPeer. Required so that the network can preallocate and for thread safety. A pure client would set this to 1.  A pure server would set it to the number of allowed clients.A hybrid would set it to the sum of both types of connections.
	/// \param[in] localPort The port to listen for connections on. On linux the system may be set up so thast ports under 1024 are restricted for everything but the root user. Use a higher port for maximum compatibility.
	/// \param[in] socketDescriptors An array of SocketDescriptor structures to force RakNet to listen on a particular IP address or port (or both).  Each SocketDescriptor will represent one unique socket.  Do not pass redundant structures.  To listen on a specific port, you can pass SocketDescriptor(myPort,0); such as for a server.  For a client, it is usually OK to just pass SocketDescriptor();
	/// \param[in] socketDescriptorCount The size of the \a socketDescriptors array.  Pass 1 if you are not sure what to pass.
	/// \param[in] threadPriority Passed to the thread creation routine. Use THREAD_PRIORITY_NORMAL for Windows. For Linux based systems, you MUST pass something reasonable based on the thread priorities for your application.
	/// \return RAKNET_STARTED on success, otherwise appropriate failure enumeration.
	StartupResult Startup(unsigned int maxConnections, SocketDescriptor *socketDescriptors, unsigned socketDescriptorCount, int threadPriority = -99999);

	/// \brief Sets whether connections must be encrypted. Must be called before Startup().
	/// \details See RakPeerInterface::SetEncryptionMode().
	/// \return false, changing nothing, if the peer is already started.
	bool SetEncryptionMode(EncryptionMode mode);

	/// \return The mode set by SetEncryptionMode(), EncryptionMode::Required by default.
	EncryptionMode GetEncryptionMode() const;

	/// \brief Installs this peer's server identity key. Must be called before Startup().
	/// \details See RakPeerInterface::SetIdentityKey().
	bool SetIdentityKey(const uint8_t secretKey[64]);

	/// \details See RakPeerInterface::GetIdentityPublicKey().
	bool GetIdentityPublicKey(uint8_t out[32]) const;

	/// \details See RakPeerInterface::GetRemoteIdentityKey().
	bool GetRemoteIdentityKey(const AddressOrGUID systemIdentifier, uint8_t out[32]) const;

	/// \internal Test-only: the stateless challenge this peer issues in ID_OPEN_CONNECTION_REPLY_1, so a test
	/// can forge a well-formed ID_OPEN_CONNECTION_REQUEST_2 (or fix the secret). Not thread safe.
	HandshakeChallenge &GetHandshakeChallengeForTesting();

	/// \internal Test-only: copies the session keys installed for \a remote into \a out.
	/// \return false (and zeroes \a out) when \a remote has no active connection or no keys.
	/// Call only from the thread that runs the update cycle (any thread with SetManualUpdate). Not thread safe.
	bool GetSessionKeysForTesting(const SystemAddress &remote, SessionKeys *out) const;

	/// \internal Test-only: the kOfflineMessageDataIdBytes-byte marker every offline handshake message carries
	/// after its MessageID, so a test can forge one without copying the constant.
	static const unsigned char *GetOfflineMessageDataIdForTesting();
	static constexpr unsigned int kOfflineMessageDataIdBytes = 16;

	/// \internal Test-only: the client crypt info nonce of this peer's pending connection attempt to \a remote,
	/// which ID_OPEN_CONNECTION_REPLY_2 must echo. \return false when no attempt to \a remote is pending.
	bool GetPendingHandshakeNonceForTesting(const SystemAddress &remote, uint64_t *out);

	/// \internal Test-only: how many X25519 key exchanges this peer has run answering ID_OPEN_CONNECTION_REQUEST_2.
	uint64_t GetServerKeyExchangeCountForTesting() const;

	/// \internal Test-only: entries of the address -> remote system hash index allocated and not yet released.
	/// One per referenced remote system; an entry lost on the way (never linked, never freed) keeps it growing.
	unsigned int GetLiveRemoteSystemIndexEntriesForTesting() const;

	/// \brief Sets the maximum number of incoming connections allowed.
	/// \details If the number of incoming connections is less than the number of players currently connected,
	/// no more players will be allowed to connect.  If this is greater than the maximum number of peers allowed,
	/// it will be reduced to the maximum number of peers allowed.
	///
	/// Defaults to 0, meaning by default, nobody can connect to you
	/// \param[in] numberAllowed Maximum number of incoming connections allowed.
	void SetMaximumIncomingConnections(unsigned short numberAllowed, unsigned short reserved = 0);

	/// \brief Returns the value passed to SetMaximumIncomingConnections().
	/// \return Maximum number of incoming connections, which is always <= maxConnections
	unsigned int GetMaximumIncomingConnections(void) const;

	/// \brief Returns how many open connections exist at this time.
	/// \return Number of open connections.
	unsigned short NumberOfConnections(void) const;

	/// \brief Sets the password for the incoming connections.
	/// \details  The password must match in the call to Connect (defaults to none).
	/// Pass 0 to passwordData to specify no password.
	/// This is a way to set a low level password for all incoming connections.  To selectively reject connections, implement your own scheme using CloseConnection() to remove unwanted connections.
	/// \param[in] passwordData A data block that incoming connections must match.  This can be just a password, or can be a stream of data. Specify 0 for no password data
	/// \param[in] passwordDataLength The length in bytes of passwordData
	void SetIncomingPassword(const char *passwordData, int passwordDataLength);

	/// \brief Gets the password passed to SetIncomingPassword
	/// \param[out] passwordData  Should point to a block large enough to hold the password data you passed to SetIncomingPassword()
	/// \param[in,out] passwordDataLength Maximum size of the passwordData array.  Modified to hold the number of bytes actually written.
	void GetIncomingPassword(char *passwordData, int *passwordDataLength);

	/// \brief Connect to the specified host (ip or domain name) and server port.
	/// \details Calling Connect and not calling SetMaximumIncomingConnections acts as a dedicated client.
	/// Calling both acts as a true peer.
	///
	/// This is a non-blocking connection.
	///
	/// The connection is successful when GetConnectionState() returns IS_CONNECTED or Receive() gets a message with the type identifier ID_CONNECTION_REQUEST_ACCEPTED.
	/// If the connection is not successful, such as a rejected connection or no response then neither of these things will happen.
	/// \pre Requires that you first call Startup().
	/// \param[in] host Either a dotted IP address or a domain name.
	/// \param[in] remotePort Port to connect to on the remote machine.
	/// \param[in] passwordData A data block that must match the data block on the server passed to SetIncomingPassword().  This can be a string or can be a stream of data.  Use 0 for no password.
	/// \param[in] passwordDataLength The length in bytes of passwordData.
	/// \param[in] publicKey Null (the default) pins nothing. Non-null pins the server identity in publicKey->serverIdentity: the attempt then accepts only a server that signs the handshake with that key, and ends with ID_PUBLIC_KEY_MISMATCH otherwise (see SetIdentityKey()). Connections are encrypted by default either way (see SetEncryptionMode()).
	/// \param[in] connectionSocketIndex Index into the array of socket descriptors passed to socketDescriptors in RakPeer::Startup() to determine the one to send on.
	/// \param[in] sendConnectionAttemptCount Number of datagrams to send to the other system to try to connect.
	/// \param[in] timeBetweenSendConnectionAttemptsMS Time to elapse before a datagram is sent to the other system to try to connect. After sendConnectionAttemptCount number of attempts, ID_CONNECTION_ATTEMPT_FAILED is returned. Under low bandwidth conditions with multiple simultaneous outgoing connections, this value should be raised to 1000 or higher, or else the MTU detection can overrun the available bandwidth.
	/// \param[in] timeoutTime Time to elapse before dropping the connection if a reliable message could not be sent. 0 to use the default value from SetTimeoutTime(UNASSIGNED_SYSTEM_ADDRESS);
	/// \return CONNECTION_ATTEMPT_STARTED on successful initiation. Otherwise, an appropriate enumeration indicating failure.
	/// \note CONNECTION_ATTEMPT_STARTED does not mean you are already connected!
	/// \note It is possible to immediately get back ID_CONNECTION_ATTEMPT_FAILED if you exceed the maxConnections parameter passed to Startup(). This could happen if you call CloseConnection() with sendDisconnectionNotificaiton true, then immediately call Connect() before the connection has closed.
	/// \note On a dual-stack socket (SocketDescriptor::socketFamily == AF_UNSPEC), a \a host that resolves to more than one address is raced (RFC 8305, "Happy Eyeballs"):
	/// the candidates, interleaved by family starting with the resolver's first answer (see OrderConnectCandidates), start HAPPY_EYEBALLS_ATTEMPT_DELAY_MS apart, or as soon as
	/// the previous one gives up. Each keeps the usual sendConnectionAttemptCount / timeBetweenSendConnectionAttemptsMS schedule. The first to answer wins and the others are
	/// dropped silently. If every candidate fails, ID_CONNECTION_ATTEMPT_FAILED arrives once, with the first candidate's address; a rejection the server sends ends the whole race.
	/// GetConnectionState() and CancelConnectionAttempt() given any candidate's address, the first one included, apply to the whole race. Once a candidate wins, GetConnectionState()
	/// answers for the connection under the winner's address and under the first candidate's address. A numeric literal is never raced.
	ConnectionAttemptResult Connect(const char *host, unsigned short remotePort, const char *passwordData, int passwordDataLength, PublicKey *publicKey = 0, unsigned connectionSocketIndex = 0, unsigned sendConnectionAttemptCount = 6, unsigned timeBetweenSendConnectionAttemptsMS = 1000, MafiaNet::TimeMS timeoutTime = 0);

	/// \brief Connect to the specified host (ip or domain name) and server port.
	/// \param[in] host Either a dotted IP address or a domain name.
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] passwordData A data block that must match the data block on the server passed to SetIncomingPassword().  This can be a string or can be a stream of data.  Use 0 for no password.
	/// \param[in] passwordDataLength The length in bytes of passwordData.
	/// \param[in] socket A bound socket returned by another instance of RakPeerInterface.
	/// \param[in] publicKey Null (the default) pins nothing; non-null pins the server identity, exactly as in Connect().
	/// \param[in] sendConnectionAttemptCount Number of datagrams to send to the other system to try to connect.
	/// \param[in] timeBetweenSendConnectionAttemptsMS Time to elapse before a datagram is sent to the other system to try to connect. After sendConnectionAttemptCount number of attempts, ID_CONNECTION_ATTEMPT_FAILED is returned.. Under low bandwidth conditions with multiple simultaneous outgoing connections, this value should be raised to 1000 or higher, or else the MTU detection can overrun the available bandwidth.
	/// \param[in] timeoutTime Time to elapse before dropping the connection if a reliable message could not be sent. 0 to use the default from SetTimeoutTime(UNASSIGNED_SYSTEM_ADDRESS);
	/// \return CONNECTION_ATTEMPT_STARTED on successful initiation. Otherwise, an appropriate enumeration indicating failure.
	/// \note CONNECTION_ATTEMPT_STARTED does not mean you are already connected!
	virtual ConnectionAttemptResult ConnectWithSocket(const char *host, unsigned short remotePort, const char *passwordData, int passwordDataLength, RakNetSocket2 *socket, PublicKey *publicKey = 0, unsigned sendConnectionAttemptCount = 6, unsigned timeBetweenSendConnectionAttemptsMS = 1000, MafiaNet::TimeMS timeoutTime = 0);

	/// \brief Stops the network threads and closes all connections.
	/// \param[in] blockDuration Wait time(milli seconds) for all remaining messages to go out, including ID_DISCONNECTION_NOTIFICATION.  If 0, it doesn't wait at all.
	/// \param[in] orderingChannel Channel on which ID_DISCONNECTION_NOTIFICATION will be sent, if blockDuration > 0.
	/// \param[in] disconnectionNotificationPriority Priority at which ID_DISCONNECTION_NOTIFICATION is sent. Note that a blockDuration of 0 means the threads stop without waiting for it to flush.
	void Shutdown(unsigned int blockDuration, unsigned char orderingChannel = 0, MafiaNet::Priority disconnectionNotificationPriority = MafiaNet::Priority::Low);

	/// \brief Returns true if the network thread is running.
	/// \return True if the network thread is running, False otherwise
	bool IsActive(void) const;

	/// \brief Fills the array remoteSystems with the SystemAddress of all the systems we are connected to.
	/// \param[out] remoteSystems An array of SystemAddress structures, to be filled with the SystemAddresss of the systems we are connected to. Pass 0 to remoteSystems to get the number of systems we are connected to.
	/// \param[in, out] numberOfSystems As input, the size of remoteSystems array.  As output, the number of elements put into the array.
	bool GetConnectionList(SystemAddress *remoteSystems, unsigned short *numberOfSystems) const;

	/// Returns the next uint32_t that Send() will return
	/// \note If using RakPeer from multiple threads, this may not be accurate for your thread. Use IncrementNextSendReceipt() in that case.
	/// \return The next uint32_t that Send() or SendList will return
	virtual uint32_t GetNextSendReceipt(void);

	/// Returns the next uint32_t that Send() will return, and increments the value by one
	/// \note If using RakPeer from multiple threads, pass this to forceReceipt in the send function
	/// \return The next uint32_t that Send() or SendList will return
	virtual uint32_t IncrementNextSendReceipt(void);

	/// \brief Sends a block of data to the specified system that you are connected to.
	/// \note This function only works while connected.
	/// \note The first byte should be a message identifier starting at ID_USER_PACKET_ENUM.
	/// \param[in] data Block of data to send.
	/// \param[in] length Size in bytes of the data to send.
	/// \param[in] priority Priority level to send on.  See packet_priority.h
	/// \param[in] reliability How reliably to send this data.  See packet_priority.h
	/// \param[in] orderingChannel When using ordered or sequenced messages, the channel to order these on. Messages are only ordered relative to other messages on the same stream.
	/// \param[in] systemIdentifier Who to send this packet to, or in the case of broadcasting who not to send it to. Pass either a SystemAddress structure or a RakNetGUID structure. Use UNASSIGNED_SYSTEM_ADDRESS or to specify none
	/// \param[in] broadcast True to send this packet to all connected systems. If true, then systemAddress specifies who not to send the packet to.
	/// \param[in] forceReceipt If 0, will automatically determine the receipt number to return. If non-zero, will return what you give it.
	/// \return 0 on bad input. Otherwise a number that identifies this message. If \a reliability is a type that returns a receipt, on a later call to Receive() you will get ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS with bytes 1-4 inclusive containing this number
	uint32_t Send(const char *data, const int length, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, uint32_t forceReceiptNumber = 0);

	/// \brief "Send" to yourself rather than a remote system.
	/// \details The message will be processed through the plugins and returned to the game as usual.
	/// This function works anytime
	/// \note The first byte should be a message identifier starting at ID_USER_PACKET_ENUM
	/// \param[in] data Block of data to send.
	/// \param[in] length Size in bytes of the data to send.
	void SendLoopback(const char *data, const int length);

	/// \brief Sends a block of data to the specified system that you are connected to.
	///
	/// Same as the above version, but takes a BitStream as input.
	/// \param[in] bitStream Bitstream to send
	/// \param[in] priority Priority level to send on.  See packet_priority.h
	/// \param[in] reliability How reliably to send this data.  See packet_priority.h
	/// \param[in] orderingChannel Channel to order the messages on, when using ordered or sequenced messages. Messages are only ordered relative to other messages on the same stream.
	/// \param[in] systemIdentifier System Address or RakNetGUID to send this packet to, or in the case of broadcasting, the address not to send it to.  Use UNASSIGNED_SYSTEM_ADDRESS to specify none.
	/// \param[in] broadcast True to send this packet to all connected systems. If true, then systemAddress specifies who not to send the packet to.
	/// \param[in] forceReceipt If 0, will automatically determine the receipt number to return. If non-zero, will return what you give it.
	/// \return 0 on bad input. Otherwise a number that identifies this message. If \a reliability is a type that returns a receipt, on a later call to Receive() you will get ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS with bytes 1-4 inclusive containing this number
	/// \note COMMON MISTAKE: When writing the first byte, bitStream->Write((unsigned char) ID_MY_TYPE) be sure it is casted to a byte, and you are not writing a 4 byte enumeration.
	uint32_t Send(const MafiaNet::BitStream *bitStream, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, uint32_t forceReceiptNumber = 0);

	/// \brief Sends multiple blocks of data, concatenating them automatically.
	///
	/// This is equivalent to:
	/// MafiaNet::BitStream bs;
	/// bs.WriteAlignedBytes(block1, blockLength1);
	/// bs.WriteAlignedBytes(block2, blockLength2);
	/// bs.WriteAlignedBytes(block3, blockLength3);
	/// Send(&bs, ...)
	///
	/// This function only works when connected.
	/// \param[in] data An array of pointers to blocks of data
	/// \param[in] lengths An array of integers indicating the length of each block of data
	/// \param[in] numParameters Length of the arrays data and lengths
	/// \param[in] priority Priority level to send on.  See packet_priority.h
	/// \param[in] reliability How reliably to send this data.  See packet_priority.h
	/// \param[in] orderingChannel Channel to order the messages on, when using ordered or sequenced messages. Messages are only ordered relative to other messages on the same stream.
	/// \param[in] systemIdentifier System Address or RakNetGUID to send this packet to, or in the case of broadcasting, the address not to send it to.  Use UNASSIGNED_SYSTEM_ADDRESS to specify none.
	/// \param[in] broadcast True to send this packet to all connected systems. If true, then systemAddress specifies who not to send the packet to.
	/// \param[in] forceReceipt If 0, will automatically determine the receipt number to return. If non-zero, will return what you give it.
	/// \return 0 on bad input. Otherwise a number that identifies this message. If \a reliability is a type that returns a receipt, on a later call to Receive() you will get ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS with bytes 1-4 inclusive containing this number
	uint32_t SendList(const char **data, const int *lengths, const int numParameters, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, uint32_t forceReceiptNumber = 0);

	/// \brief Gets a message from the incoming message queue.
	/// \details Use DeallocatePacket() to deallocate the message after you are done with it.
	/// User-thread functions, such as RPC calls and the plugin function PluginInterface::Update occur here.
	/// \return 0 if no packets are waiting to be handled, otherwise a pointer to a packet.
	/// \note COMMON MISTAKE: Be sure to call this in a loop, once per game tick, until it returns 0. If you only process one packet per game tick they will buffer up.
	/// \sa types.h contains struct Packet.
	Packet *Receive(void);

	/// \brief Blocks the calling thread until Receive() has a message to return, instead of polling it.
	/// \details Wakes early when the peer shuts down. Call it from one thread at a time.
	/// It can still return true while the peer is shutting down, so a loop around it exits on IsActive().
	/// Plugins only get their Update() inside Receive(): a thread that receives this way should wait with a short, bounded timeout and call Receive() after every wait.
	/// \param[in] timeoutMs The longest to wait, in milliseconds.
	/// \return true if at least one message is waiting, false on timeout or once the peer is no longer active.
	bool WaitForPackets(MafiaNet::TimeMS timeoutMs);

	/// \brief Call this to deallocate a message returned by Receive() when you are done handling it.
	/// \param[in] packet Message to deallocate.
	void DeallocatePacket(Packet *packet);

	/// \brief Return the total number of connections we are allowed.
	/// \return Total number of connections allowed.
	unsigned int GetMaximumNumberOfPeers(void) const;
	/// \brief Raises the number of connections Startup() allowed, while the peer runs. Any thread.
	/// \param[in] total The new total, not the number to add. 65535 at most.
	/// \return False, with nothing changed, when \a total is lower than the current number or above 65535, when the peer is not active, or when there is not enough memory.
	bool RaiseMaximumNumberOfPeers(unsigned int total);

	// -------------------------------------------------------------------------------------------- Connection Management Functions--------------------------------------------------------------------------------------------
	/// \brief Close the connection to another host (if we initiated the connection it will disconnect, if they did it will kick them out).
	/// \details This method closes the connection irrespective of who initiated the connection.
	/// \param[in] target Which system to close the connection to.
	/// \param[in] sendDisconnectionNotification True to send ID_DISCONNECTION_NOTIFICATION to the recipient.  False to close it silently.
	/// \param[in] channel Which ordering channel to send the disconnection notification on, if any
	/// \param[in] disconnectionNotificationPriority Priority to send ID_DISCONNECTION_NOTIFICATION on.
	void CloseConnection(const AddressOrGUID target, bool sendDisconnectionNotification, unsigned char orderingChannel = 0, MafiaNet::Priority disconnectionNotificationPriority = MafiaNet::Priority::Low, const MafiaNet::BitStream *reasonData = nullptr);

	/// \brief Cancel a pending connection attempt.
	/// \details If we are already connected, the connection stays open
	/// \note On a threaded peer the network thread may already be sending a request for this attempt; that one request
	/// may still go out after the call.
	/// \param[in] target Target system to cancel.
	void CancelConnectionAttempt(const SystemAddress target);
	/// Returns if a system is connected, disconnected, connecting in progress, or various other states
	/// \param[in] systemIdentifier The system we are referring to
	/// \note This locks a mutex, do not call too frequently during connection attempts or the attempt will take longer and possibly even timeout
	/// \return What state the remote system is in
	ConnectionState GetConnectionState(const AddressOrGUID systemIdentifier);

	/// \brief Given \a systemAddress, returns its index into remoteSystemList.
	/// \details Values range from 0 to the maximum number of players allowed - 1.
	/// This includes systems which were formerly connected, but are now not connected.
	/// \param[in] systemAddress The SystemAddress we are referring to
	/// \return The index of this SystemAddress or -1 on system not found.
	int GetIndexFromSystemAddress(const SystemAddress systemAddress) const;

	/// \brief Given \a index into remoteSystemList, will return a SystemAddress.
	/// This function is only useful for looping through all systems.
	///
	/// \param[in] index Index should range between 0 and the maximum number of players allowed - 1.
	/// \return The SystemAddress structure corresponding to \a index in remoteSystemList.
	SystemAddress GetSystemAddressFromIndex(unsigned int index);

	/// \brief Same as GetSystemAddressFromIndex but returns RakNetGUID
	/// \param[in] index Index should range between 0 and the maximum number of players allowed - 1.
	/// \return The RakNetGUID
	RakNetGUID GetGUIDFromIndex(unsigned int index);

	/// \brief Copies one published snapshot of connected addresses and GUIDs.
	/// Indices match each other, so \a addresses[0] and \a guids[0] refer to the same system
	/// \param[out] addresses All system addresses. Size of the list is the number of connections. Size of the \a addresses list will match the size of the \a guids list.
	/// \param[out] guids All guids. Size of the list is the number of connections. Size of the list will match the size of the \a addresses list.
	void GetSystemList(std::vector<SystemAddress> &addresses, std::vector<RakNetGUID> &guids) const;

	/// \brief Bans an IP from connecting.
	/// \details Banned IPs persist between connections but are not saved on shutdown nor loaded on startup.
	/// \param[in] IP Dotted IP address. You can use * for a wildcard address, such as 128.0.0. * will ban all IP addresses starting with 128.0.0.
	/// \param[in] milliseconds Gives time in milli seconds for a temporary ban of the IP address.  Use 0 for a permanent ban.
	void AddToBanList(const char *IP, MafiaNet::TimeMS milliseconds = 0);

	/// \brief Allows a previously banned IP to connect.
	/// param[in] Dotted IP address. You can use * as a wildcard. An IP such as 128.0.0.* will ban all IP addresses starting with 128.0.0.
	void RemoveFromBanList(const char *IP);

	/// \brief Allows all previously banned IPs to connect.
	void ClearBanList(void);

	/// \brief Returns true or false indicating if a particular IP is banned.
	/// \param[in] IP Dotted IP address.
	/// \return True if IP matches any IPs in the ban list, accounting for any wildcards. False otherwise.
	bool IsBanned(const char *IP);

	/// \brief Enable or disable allowing frequent connections from the same IP adderss
	/// \details This is a security measure which is disabled by default, but can be set to true to prevent attackers from using up all connection slots.
	/// \param[in] b True to limit connections from the same ip to at most 1 per 100 milliseconds.
	void SetLimitIPConnectionFrequency(bool b);

	/// \brief Limit the application messages accepted from each connection.
	/// \details See RakPeerInterface::SetInboundRateLimit.
	bool SetInboundRateLimit(const InboundRateLimit &limit);
	InboundRateLimit GetInboundRateLimit() const;
	/// \details See RakPeerInterface::CloseConnectionForFlood.
	void CloseConnectionForFlood(const AddressOrGUID target, const std::string &reason);

	// --------------------------------------------------------------------------------------------Pinging Functions - Functions dealing with the automatic ping mechanism--------------------------------------------------------------------------------------------
	/// Send a ping to the specified connected system.
	/// \pre The sender and recipient must already be started via a successful call to Startup()
	/// \param[in] target Which system to ping
	void Ping(const SystemAddress target);

	/// \brief Send a ping to the specified unconnected system.
	/// \details The remote system, if it is Initialized, will respond with ID_PONG followed by sizeof(MafiaNet::TimeMS) containing the system time the ping was sent. Default is 4 bytes - See __GET_TIME_64BIT in types.h
	/// System should reply with ID_PONG if it is active
	/// \param[in] host Either a dotted IP address or a domain name.  Can be 255.255.255.255 for LAN broadcast.
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] onlyReplyOnAcceptingConnections Only request a reply if the remote system is accepting connections
	/// \param[in] connectionSocketIndex Index into the array of socket descriptors passed to socketDescriptors in RakPeer::Startup() to send on.
	/// \return true on success, false on failure (unknown hostname)
	bool Ping(const char *host, unsigned short remotePort, bool onlyReplyOnAcceptingConnections, unsigned connectionSocketIndex = 0);

	/// \brief Returns the average of all ping times read for the specific system or -1 if none read yet
	/// \param[in] systemAddress Which system we are referring to
	/// \return The ping time for this system, or -1
	int GetAveragePing(const AddressOrGUID systemIdentifier);

	/// \brief Returns the last ping time read for the specific system or -1 if none read yet.
	/// \param[in] systemAddress Which system we are referring to
	/// \return The last ping time for this system, or -1.
	int GetLastPing(const AddressOrGUID systemIdentifier) const;

	/// \brief Returns the lowest ping time read or -1 if none read yet.
	/// \param[in] systemIdentifier Which system we are referring to
	/// \return The lowest ping time for this system, or -1.
	int GetLowestPing(const AddressOrGUID systemIdentifier) const;

	/// Ping the remote systems every so often, or not. Can be called anytime.
	/// By default this is true. Recommended to leave on, because congestion control uses it to determine how often to resend lost packets.
	/// It would be true by default to prevent timestamp drift, since in the event of a clock spike, the timestamp deltas would no longer be accurate
	/// \param[in] doPing True to start occasional pings.  False to stop them.
	void SetOccasionalPing(bool doPing);

	/// Return the clock difference between your system and the specified system
	/// Subtract GetClockDifferential() from a time returned by the remote system to get that time relative to your own system
	/// Returns 0 if the system is unknown
	/// \param[in] systemIdentifier Which system we are referring to
	MafiaNet::Time GetClockDifferential(const AddressOrGUID systemIdentifier);

	// --------------------------------------------------------------------------------------------Static Data Functions - Functions dealing with API defined synchronized memory--------------------------------------------------------------------------------------------
	/// \brief Sets the data to send along with a LAN server discovery or offline ping reply.
	/// \param[in] data Block of data to send, or 0 for none
	/// \param[in] length Length of the data in bytes, or 0 for none
	/// \note \a length should be under 400 bytes, as a security measure against flood attacks
	/// \sa Ping.cpp
	void SetOfflinePingResponse(const char *data, const unsigned int length);

	/// \brief Returns pointers to a copy of the \a data passed to SetOfflinePingResponse.
	/// \param[out] data A pointer to a copy of the data passed to SetOfflinePingResponse()
	/// \param[out] length A pointer filled in with the length parameter passed to SetOfflinePingResponse()
	/// \sa SetOfflinePingResponse
	void GetOfflinePingResponse(char **data, unsigned int *length);

	// --------------------------------------------------------------------------------------------------------------
	// Session handshake
	// --------------------------------------------------------------------------------------------------------------
	/// \brief Sets this peer's session-handshake payload.
	/// \details Exchanged before either side reports a connection: a client sends it in
	/// ID_SESSION_CONFIG_REQUEST. The accepting application supplies its own reply to AcceptSession(). The bytes are opaque to
	/// MafiaNet. Call before Startup()/Connect().
	/// \param[in] data Payload to send, or 0 for none.
	/// \param[in] length Length of \a data in bytes; must not exceed MAXIMUM_SESSION_CONFIG_SIZE.
	void SetSessionConfig(const char *data, unsigned int length);

	/// \brief Returns a pointer to the payload passed to SetSessionConfig.
	void GetSessionConfig(char **data, unsigned int *length);

	/// \brief Returns the remote peer's session payload.
	/// \details Valid from the moment ID_CONNECTION_REQUEST_ACCEPTED or ID_NEW_INCOMING_CONNECTION
	/// surfaces for \a systemIdentifier, for the lifetime of that connection.
	/// \param[in] systemIdentifier The connection to read.
	/// \param[out] length Filled in with the payload length; 0 when there is none.
	/// \return Pointer to the payload owned by the connection, or 0 when there is none.
	const char *GetRemoteSessionConfig(const AddressOrGUID systemIdentifier, unsigned int *length);

	/// \brief Server: accept a pending session request, sending \a data as this connection's payload.
	/// \details Only meaningful for a peer that surfaced ID_SESSION_CONFIG_REQUEST. Completes the
	/// handshake and surfaces the withheld ID_NEW_INCOMING_CONNECTION.
	SessionAcceptResult AcceptSession(const AddressOrGUID systemIdentifier, const char *data, unsigned int length, ConnectionSlot slot = ConnectionSlot::Public);

	/// \brief Server: refuse a pending session request.
	/// \details The client reports ID_CONNECTION_ATTEMPT_FAILED and neither side ever reports a
	/// connection. \a reason is delivered to the client in ID_SESSION_CONFIG_REJECTED; it may be 0.
	void RejectSession(const AddressOrGUID systemIdentifier, const char *reason);

	/// rief Server: hold peers in the session handshake in a pool of their own instead of in the incoming limit.
	/// \details See RakPeerInterface::SetMaximumPendingSessions.
	void SetMaximumPendingSessions(unsigned short total, unsigned short perAddress);

	/// rief Bounds how long a session handshake may wait for its answer; 0 uses the connection timeout.
	void SetSessionTimeout(MafiaNet::TimeMS timeMS);

	/// rief Server: send ID_SESSION_CONFIG_STATUS to a peer awaiting a session decision.
	void SendSessionStatus(const AddressOrGUID systemIdentifier, const char *data, unsigned int length);

	//--------------------------------------------------------------------------------------------Network Functions - Functions dealing with the network in general--------------------------------------------------------------------------------------------
	/// \brief Returns the unique address identifier that represents you or another system on the the network
	/// \param[in] systemAddress Use UNASSIGNED_SYSTEM_ADDRESS to get your behind-LAN address. Use a connected system to get their behind-LAN address. This does not return the port.
	/// \param[in] index When you have multiple internal IDs, which index to return? Currently limited to MAXIMUM_NUMBER_OF_INTERNAL_IDS (so the maximum value of this variable is MAXIMUM_NUMBER_OF_INTERNAL_IDS-1)
	/// \return Identifier of your system internally, which may not be how other systems see if you if you are behind a NAT or proxy.
	SystemAddress GetInternalID(const SystemAddress systemAddress = UNASSIGNED_SYSTEM_ADDRESS, const int index = 0) const;

	/// \brief Sets your internal IP address, for platforms that do not support reading it, or to override a value
	/// \param[in] systemAddress. The address to set. Use SystemAddress::FromString() if you want to use a dotted string
	/// \param[in] index When you have multiple internal IDs, which index to set?
	void SetInternalID(SystemAddress systemAddress, int index = 0);

	/// \brief Returns the unique address identifier that represents the target on the the network and is based on the target's external IP / port.
	/// \param[in] target The SystemAddress of the remote system. Usually the same for all systems, unless you have two or more network cards.
	SystemAddress GetExternalID(const SystemAddress target) const;

	/// Return my own GUID
	const RakNetGUID GetMyGUID(void) const;

	/// Return the address bound to a socket at the specified index. A wildcard
	/// socket reports loopback with its port: 127.0.0.1 for an IPv4 or a
	/// dual-stack socket (see RakNetSocket2::IsDualStack()), ::1 for an
	/// IPv6-only one.
	SystemAddress GetMyBoundAddress(const int socketIndex = 0);

	/// \brief  Given a connected system address, this method gives the unique GUID representing that instance of RakPeer.
	/// This will be the same on all systems connected to that instance of RakPeer, even if the external system addresses are different.
	/// Complexity is O(log2(n)).
	/// If \a input is UNASSIGNED_SYSTEM_ADDRESS, will return your own GUID
	/// \pre Call Startup() first, or the function will return UNASSIGNED_RAKNET_GUID
	/// \param[in] input The system address of the target system we are connected to.
	const RakNetGUID &GetGuidFromSystemAddress(const SystemAddress input) const;

	/// \brief Gives the system address of a connected system, given its GUID.
	/// The GUID will be the same on all systems connected to that instance of RakPeer, even if the external system addresses are different.
	/// Currently O(log(n)), but this may be improved in the future
	/// If \a input is UNASSIGNED_RAKNET_GUID, UNASSIGNED_SYSTEM_ADDRESS is returned.
	/// \param[in] input The RakNetGUID of the target system.
	SystemAddress GetSystemAddressFromGuid(const RakNetGUID input) const;

	/// \brief Set the time, in MS, to use before considering ourselves disconnected after not being able to deliver a reliable message.

	/// Set the time, in MS, to use before considering ourselves disconnected after not being able to deliver a reliable message.
	/// Default time is 10,000 or 10 seconds in release and 30,000 or 30 seconds in debug.
	/// Do not set different values for different computers that are connected to each other, or you won't be able to reconnect after ID_CONNECTION_LOST
	/// \param[in] timeMS Time, in MS
	/// \param[in] target SystemAddress structure of the target system. Pass UNASSIGNED_SYSTEM_ADDRESS for all systems.
	void SetTimeoutTime(MafiaNet::TimeMS timeMS, const SystemAddress target);

	/// \brief Returns the Timeout time for the given system.
	/// \param[in] target Target system to get the TimeoutTime for. Pass UNASSIGNED_SYSTEM_ADDRESS to get the default value.
	/// \return Timeout time for a given system.
	MafiaNet::TimeMS GetTimeoutTime(const SystemAddress target);

	/// \brief Returns the current MTU size
	/// \param[in] target Which system to get MTU for.  UNASSIGNED_SYSTEM_ADDRESS to get the default
	/// \return The current MTU size of the target system.
	int GetMTUSize(const SystemAddress target) const;

	unsigned GetMaxUnfragmentedPayload(const AddressOrGUID target, Reliability reliability) const;
	DatagramSendResult SendDatagram(const char *data, int length, Priority priority, Reliability reliability, char orderingChannel, const AddressOrGUID target);
	DatagramSendResult SendDatagram(const BitStream &data, Priority priority, Reliability reliability, char orderingChannel, const AddressOrGUID target);
	DatagramSendResult SendDatagram(const char *data, int length, const DatagramSendOptions &options, const AddressOrGUID target);
	DatagramFanOutResult SendDatagramToMany(const char *data, int length, const DatagramSendOptions &options, const RakNetGUID *targets, unsigned count);

	/// \brief Returns the number of IP addresses this system has internally.
	/// \details Get the actual addresses from GetLocalIP()
	unsigned GetNumberOfAddresses(void);

	/// Returns an IP address at index 0 to GetNumberOfAddresses-1 in ipList array.
	/// \param[in] index index into the list of IP addresses
	/// \return The local IP address at this index
	const char *GetLocalIP(unsigned int index);

	/// Is this a local IP?
	/// Checks if this ip is in the ipList array.
	/// \param[in] An IP address to check, excluding the port.
	/// \return True if this is one of the IP addresses returned by GetLocalIP
	bool IsLocalIP(const char *ip);

	/// \brief Allow or disallow connection responses from any IP.
	/// \details Normally this should be false, but may be necessary when connecting to servers with multiple IP addresses.
	/// \param[in] allow - True to allow this behavior, false to not allow. Defaults to false. Value persists between connections.
	void AllowConnectionResponseIPMigration(bool allow);

	/// \brief Sends a one byte message ID_ADVERTISE_SYSTEM to the remote unconnected system.
	/// This will send our external IP outside the LAN along with some user data to the remote system.
	/// \pre The sender and recipient must already be started via a successful call to Initialize
	/// \param[in] host Either a dotted IP address or a domain name
	/// \param[in] remotePort Which port to connect to on the remote machine.
	/// \param[in] data Optional data to append to the packet.
	/// \param[in] dataLength Length of data in bytes.  Use 0 if no data.
	/// \param[in] connectionSocketIndex Index into the array of socket descriptors passed to socketDescriptors in RakPeer::Startup() to send on.
	/// \return False if IsActive()==false or the host is unresolvable. True otherwise.
	bool AdvertiseSystem(const char *host, unsigned short remotePort, const char *data, int dataLength, unsigned connectionSocketIndex = 0);

	/// \brief Controls how often to return ID_DOWNLOAD_PROGRESS for large message downloads.
	/// \details ID_DOWNLOAD_PROGRESS is returned to indicate a new partial message chunk, roughly the MTU size, has arrived.
	/// As it can be slow or cumbersome to get this notification for every chunk, you can set the interval at which it is returned.
	/// Defaults to 0 (never return this notification).
	/// \param[in] interval How many messages to use as an interval before a download progress notification is returned.
	void SetSplitMessageProgressInterval(int interval);

	/// \brief Returns what was passed to SetSplitMessageProgressInterval().
	/// \return Number of messages to be recieved before a download progress notification is returned. Default to 0.
	int GetSplitMessageProgressInterval(void) const;

	/// \brief Set how long to wait before giving up on sending an unreliable message.
	/// Useful if the network is clogged up.
	/// Set to 0 or less to never timeout.  Defaults to 0.
	/// \param[in] timeoutMS How many ms to wait before simply not sending an unreliable message.
	void SetUnreliableTimeout(MafiaNet::TimeMS timeoutMS);

	void SetReceiveBacklogLimit(uint64_t bytes);
	uint64_t GetReceiveBacklogLimit(void) const;
	void SetMinimumUpdateInterval(unsigned microseconds);
	unsigned GetMinimumUpdateInterval(void) const;

	/// \brief Send a message to a host, with the IP socket option TTL set to 3.
	/// \details This message will not reach the host, but will open the router.
	/// \param[in] host The address of the remote host in dotted notation.
	/// \param[in] remotePort The port number to send to.
	/// \param[in] ttl Max hops of datagram, set to 3
	/// \param[in] connectionSocketIndex userConnectionSocketIndex.
	/// \remarks Used for NAT-Punchthrough
	void SendTTL(const char *host, unsigned short remotePort, int ttl, unsigned connectionSocketIndex = 0);

	// -------------------------------------------------------------------------------------------- Plugin Functions--------------------------------------------------------------------------------------------
	/// \brief Attaches a Plugin interface to an instance of the base class (RakPeer or PacketizedTCP) to run code automatically on message receipt in the Receive call.
	/// If the plugin returns false from PluginInterface::UsesReliabilityLayer(), which is the case for all plugins except PacketLogger, you can call AttachPlugin() and DetachPlugin() for this plugin while RakPeer is active.
	/// \param[in] messageHandler Pointer to the plugin to attach.
	void AttachPlugin(PluginInterface2 *plugin);

	/// \brief Detaches a Plugin interface from the instance of the base class (RakPeer or PacketizedTCP) it is attached to.
	///	\details This method disables the plugin code from running automatically on base class's updates or message receipt.
	/// If the plugin returns false from PluginInterface::UsesReliabilityLayer(), which is the case for all plugins except PacketLogger, you can call AttachPlugin() and DetachPlugin() for this plugin while RakPeer is active.
	/// \param[in] messageHandler Pointer to a plugin to detach.
	void DetachPlugin(PluginInterface2 *messageHandler);

	/// \brief For an attached plugin, from its OnReceive(): call PluginInterface2::OnPacketDeallocated() when \a packet is deallocated.
	/// \param[in] packet The packet OnReceive() was called with.
	/// \param[in] plugin The attached plugin to notify.
	/// \return false when \a plugin already follows \a packet.
	bool NotifyOnDeallocate(const Packet *packet, PluginInterface2 *plugin);

	// --------------------------------------------------------------------------------------------Miscellaneous Functions--------------------------------------------------------------------------------------------
	/// \brief Puts a message back in the receive queue in case you don't want to deal with it immediately.
	/// \param[in] packet The pointer to the packet you want to push back.
	/// \param[in] pushAtHead True to push the packet at the start of the queue so that the next receive call returns it.  False to push it at the end of the queue.
	/// \note Setting pushAtHead to false end makes the packets out of order.
	void PushBackPacket(Packet *packet, bool pushAtHead);

	/// \internal
	/// \brief For a given system identified by \a guid, change the SystemAddress to send to.
	/// \param[in] guid The connection we are referring to
	/// \param[in] systemAddress The new address to send to
	void ChangeSystemAddress(RakNetGUID guid, const SystemAddress &systemAddress);

	/// \brief Returns a packet for you to write to if you want to create a Packet for some reason.
	/// You can add it to the receive buffer with PushBackPacket
	/// \param[in] dataSize How many bytes to allocate for the buffer
	/// \return A packet.
	Packet *AllocatePacket(unsigned dataSize);

	/// \brief Get the socket used with a particular active connection.
	/// The smart pointer reference counts the RakNetSocket object, so the socket will remain active as long as the smart pointer does, even if RakNet were to shutdown or close the connection.
	/// \note This sends a query to the thread and blocks on the return value for up to one second. In practice it should only take a millisecond or so.
	/// \param[in] target Which system.
	/// \return A smart pointer object containing the socket information about the target. Be sure to check IsNull() which is returned if the update thread is unresponsive, shutting down, or if this system is not connected.
	virtual RakNetSocket2 *GetSocket(const SystemAddress target);

	/// \brief Gets all sockets in use.
	/// \note This sends a query to the thread and blocks on the return value for up to one second. In practice it should only take a millisecond or so.
	/// \param[out] sockets List of RakNetSocket structures in use.
	virtual void GetSockets(std::vector<RakNetSocket2 *> &sockets);
	virtual void ReleaseSockets(std::vector<RakNetSocket2 *> &sockets);

	/// \internal
	virtual void WriteOutOfBandHeader(MafiaNet::BitStream *bitStream);

	/// If you need code to run in the same thread as RakNet's update thread, this function can be used for that
	/// \param[in] _userUpdateThreadPtr C callback function
	/// \param[in] _userUpdateThreadData Passed to C callback function
	virtual void SetUserUpdateThread(void (*_userUpdateThreadPtr)(RakPeerInterface *, void *), void *_userUpdateThreadData);

	/// \internal Testing seams, used by Tests/Support/SimulatedNetwork to run
	/// peers over an in-process network with a virtual clock. Call the two
	/// setters before Startup.
	///
	/// Sockets come from \a factory instead of being bound on the OS.
	void SetSocketFactory(RakNetSocket2Factory *factory);
	/// No internal update thread: the caller drives the peer with
	/// RunManualUpdate(). Shutdown(blockDuration) then flushes once instead of
	/// waiting, since nothing else would advance the peer meanwhile. That flush
	/// sends nothing if the clock has not moved since the last update (the
	/// reliability layer skips a zero-length tick), so advance a test clock
	/// before shutting down if the disconnection notification must go out.
	void SetManualUpdate(bool manual);
	/// One update-thread iteration: the user update callback, then the update
	/// cycle. Only valid with SetManualUpdate(true).
	void RunManualUpdate();

	/// Set a C callback to be called whenever a datagram arrives
	/// Return true from the callback to have RakPeer handle the datagram. Return false and RakPeer will ignore the datagram.
	/// This can be used to filter incoming datagrams by system, or to share a recvfrom socket with RakPeer
	/// RNS2RecvStruct will only remain valid for the duration of the call
	virtual void SetIncomingDatagramEventHandler(bool (*_incomingDatagramEventHandler)(RNS2RecvStruct *));

	// --------------------------------------------------------------------------------------------Network Simulator Functions--------------------------------------------------------------------------------------------
	/// Adds simulated ping and packet loss to the outgoing data flow.
	/// To simulate bi-directional ping and packet loss, you should call this on both the sender and the recipient, with half the total ping and packetloss value on each.
	/// Compiled into every build configuration. It applies to connections that exist now and to later ones; pass 0, 0, 0 to turn it off.
	/// \param[in] packetloss Chance to lose a packet. Ranges from 0 to 1.
	/// \param[in] minExtraPing The minimum time to delay sends.
	/// \param[in] extraPingVariance The additional random time to delay sends.
	virtual void ApplyNetworkSimulator(float packetloss, unsigned short minExtraPing, unsigned short extraPingVariance);

	/// Limits how much outgoing bandwidth can be sent per-connection.
	/// This limit does not apply to the sum of all connections!
	/// Exceeding the limit queues up outgoing traffic
	/// \param[in] maxBitsPerSecond Maximum bits per second to send.  Use 0 for unlimited (default). Once set, it takes effect immedately and persists until called again.
	virtual void SetPerConnectionOutgoingBandwidthLimit(unsigned maxBitsPerSecond);

	/// Returns if you previously called ApplyNetworkSimulator
	/// \return If you previously called ApplyNetworkSimulator
	virtual bool IsNetworkSimulatorActive(void);

	// --------------------------------------------------------------------------------------------Statistical Functions - Functions dealing with API performance--------------------------------------------------------------------------------------------

	/// \brief Returns a structure containing a large set of network statistics for the specified system.
	/// You can map this data to a string using the C style StatisticsToString() function
	/// \param[in] systemAddress Which connected system to get statistics for.
	/// \param[in] rns If you supply this structure,the network statistics will be written to it. Otherwise the method uses a static struct to write the data, which is not threadsafe.
	/// \return 0 if the specified system can't be found. Otherwise a pointer to the struct containing the specified system's network statistics.
	/// \sa statistics.h
	RakNetStatistics *GetStatistics(const SystemAddress systemAddress, RakNetStatistics *rns = 0);
	/// \brief Returns the network statistics of the system at the given index in the remoteSystemList.
	///	\return True if the index is less than the maximum number of peers allowed and the system is active. False otherwise.
	bool GetStatistics(const unsigned int index, RakNetStatistics *rns);
	/// \brief Returns the list of systems, and statistics for each of those systems
	/// Each system has one entry in each of the lists, in the same order
	/// \param[out] addresses SystemAddress for each connected system
	/// \param[out] guids RakNetGUID for each connected system
	/// \param[out] statistics Calculated RakNetStatistics for each connected system
	virtual void GetStatisticsList(std::vector<SystemAddress> &addresses, std::vector<RakNetGUID> &guids, std::vector<RakNetStatistics> &statistics);

	/// \Returns how many messages are waiting when you call Receive()
	virtual unsigned int GetReceiveBufferSize(void);

	// --------------------------------------------------------------------------------------------EVERYTHING AFTER THIS COMMENT IS FOR INTERNAL USE ONLY--------------------------------------------------------------------------------------------

	/// \internal
	// Call manually if RAKPEER_USER_THREADED==1 at least every 30 milliseconds.
	// updateBitStream should be:
	// 	BitStream updateBitStream( MAXIMUM_MTU_SIZE );
	bool RunUpdateCycle(BitStream &updateBitStream);

	/// \internal
	// Call manually if RAKPEER_USER_THREADED==1 at least every 30 milliseconds.
	// Call in a loop until returns false if the socket is non-blocking
	// extraSocketOptions is from SocketDescriptor when the socket was created
	// bool RunRecvFromOnce( RakNetSocket *s );

	/// \internal
	bool SendOutOfBand(const char *host, unsigned short remotePort, const char *data, BitSize_t dataLength, unsigned connectionSocketIndex = 0);
	bool GetDatagramStatistics(const SystemAddress systemAddress, DatagramStatistics *out);
	void SetPeerEvents(uint32_t kinds);
	bool TakePeerEvents(std::vector<PeerEvent> &out);

	// static Packet *AllocPacket(unsigned dataSize);

	/// \internal
	/// \brief Holds the clock differences between systems, along with the ping
	struct PingAndClockDifferential
	{
		unsigned short pingTime;
		MafiaNet::Time clockDifferential;
	};

	/// \internal
	/// \brief All the information representing a connected system
	struct RemoteSystemStruct
	{
		bool isActive; // Is this structure in use?
		SystemAddress systemAddress; /// Their external IP on the internet
		SystemAddress myExternalSystemAddress; /// Your external IP on the internet, from their perspective
		SystemAddress theirInternalSystemAddress[MAXIMUM_NUMBER_OF_INTERNAL_IDS]; /// Their internal IP, behind the LAN
		ReliabilityLayer reliabilityLayer; /// The reliability layer associated with this player
		bool weInitiatedTheConnection; /// True if we started this connection via Connect.  False if someone else connected to us.
		PingAndClockDifferential pingAndClockDifferential[PING_TIMES_ARRAY_SIZE]; /// last x ping times and calculated clock differentials with it
		MafiaNet::Time pingAndClockDifferentialWriteIndex; /// The index we are writing into the pingAndClockDifferential circular buffer
		unsigned short lowestPing; ///The lowest ping value encountered
		MafiaNet::Time nextPingTime; /// When to next ping this player
		MafiaNet::Time lastReliableSend; /// When did the last reliable send occur.  Reliable sends must occur at least once every timeoutTime/2 units to notice disconnects
		MafiaNet::Time connectionTime; /// connection time, if active.
		    //		int connectionSocketIndex; // index into connectionSockets to send back on.
		RakNetGUID guid;
		std::atomic<int> MTUSize;
		// Network thread only: notBannedAddress was found not banned at ban-list generation
		// notBannedAtBanListGeneration (0: never checked). See IsBannedOnNetworkThread.
		uint64_t notBannedAtBanListGeneration = 0;
		SystemAddress notBannedAddress;
		// Reference counted socket to send back on
		RakNetSocket2 *rakNetSocket;
		SystemIndex remoteSystemIndex;

		// Optional disconnect-reason payload received with an incoming ID_DISCONNECTION_NOTIFICATION. The payload is
		// stashed here when the notification arrives and copied into the user-facing notification packet that is
		// synthesized after outstanding ACKs are flushed (the raw reliability-layer buffer is freed in between, so it
		// cannot be delivered directly). null/0 when the remote sent no reason. Owned by this struct; copied out at
		// delivery and freed via ClearDisconnectReason() on every slot teardown (including the immediate close that
		// directly follows delivery) and on slot reuse.
		unsigned char *disconnectReasonData;
		unsigned int disconnectReasonLength;

		// The first candidate's address of the Happy Eyeballs race this connection won, when a later candidate won
		// it (UNASSIGNED_SYSTEM_ADDRESS otherwise): GetConnectionState() keeps answering for the address the
		// application's Connect() reported. Set when the winning request becomes this remote system, cleared when
		// the slot is reused or the connection closes.
		SystemAddress raceFirstAddress;

		// The crypt infos (public halves only: mode, ephemeral public key, nonce) of the handshake that
		// created this connection, on the accepting side. A retransmitted ID_OPEN_CONNECTION_REQUEST_2 carrying
		// the same client crypt info is answered with the same server crypt info; the ephemeral secret that
		// produced it is long wiped. Set by AssignSystemAddressToRemoteSystemList.
		CryptInfo handshakeLocalCryptInfo;
		CryptInfo handshakeRemoteCryptInfo;

		// The identity public key the remote proved in ID_OPEN_CONNECTION_REPLY_2 (connections we initiated to a
		// server with an identity key; see GetRemoteIdentityKey). Set when the slot is assigned, cleared on reuse.
		bool hasRemoteIdentityKey;
		uint8_t remoteIdentityKey[32];
		// On the accepting side, the identity block our REPLY_2 carried (absent without an identity key). A
		// retransmitted REQUEST_2 is answered with it, unchanged. Both identity fields are cleared by
		// ClearHandshakeIdentity when the slot is assigned and on every teardown.
		IdentityBlock handshakeLocalIdentity;

		// Session-handshake payload received from the remote peer (see RakPeerInterface::SetSessionConfig).
		// null/0 until the exchange completes. Owned by this struct; freed via ClearSessionConfig() on every
		// slot teardown and on slot reuse, exactly like disconnectReasonData above.
		unsigned char *remoteSessionConfigData;
		unsigned int remoteSessionConfigLength;

		// An interactive request was delivered and still awaits an application decision.
		bool sessionConfigAwaitingLocalDecision;

		// True when WE initiated this connection, i.e. we are the peer that will report
		// ID_CONNECTION_REQUEST_ACCEPTED. Recorded explicitly rather than inferred from the withheld
		// packet so it stays correct even if that allocation failed, and so the session-handshake
		// messages can be bound to the role that is allowed to send them. In a simultaneous
		// (cross-connection) handshake both peers legitimately have this set.
		bool sessionConfigIsConnectingSide;

		// True once the withheld connection packet has actually been handed to the application. A
		// connection refused by RejectSession(), or dropped while still exchanging session data, never
		// reaches this point on the accepting side -- and a close notification for a connection the
		// application was never told about would be a lie.
		bool connectionReportedToApplication;

		// Our own Connect() to this peer lost the cross-connection tie-break and was dropped in favour of this
		// incoming connection (DropConnectionAttemptSupersededBy). Until connectionReportedToApplication, that
		// Connect() is still unanswered: if this connection dies first it reports ID_CONNECTION_ATTEMPT_FAILED.
		bool absorbedOurConnectAttempt;

		// GetTimeMS() at which this connection entered EXCHANGING_SESSION_DATA, so a handshake that never
		// completes is timed out instead of pinning the slot forever.
		MafiaNet::TimeMS sessionConfigStartTime;

		// The ID_CONNECTION_REQUEST_ACCEPTED / ID_NEW_INCOMING_CONNECTION bytes held back while the session
		// handshake runs, replayed verbatim by ProduceWithheldConnectionPacket() once it completes. Owned by
		// this struct; freed via ClearSessionConfig().
		unsigned char *withheldConnectionPacketData;
		unsigned int withheldConnectionPacketLength;

		// Application messages that arrived while we, the connecting side, were still in
		// EXCHANGING_SESSION_DATA. The accepting side reports its connection as soon as it answers our
		// session request and may send at once, so its first messages can overtake its ID_SESSION_CONFIG
		// (always, when that datagram is lost). They have been acked already, so dropping them would lose
		// them for good. Held in arrival order and handed on by ProduceWithheldConnectionPacket() right
		// after the connection packet; freed, never delivered, by ClearSessionConfig() when the connection
		// ends before that. Bounded by MAXIMUM_HELD_SESSION_MESSAGES and MAXIMUM_HELD_SESSION_BYTES.
		// Touched only by the network thread (and by Shutdown() once it has stopped).
		struct HeldBytesFree
		{
			void operator()(unsigned char *bytes) const { std::free(bytes); }
		};

		struct HeldApplicationMessage
		{
			std::unique_ptr<unsigned char, HeldBytesFree> data; // std::malloc'd by the reliability layer
			BitSize_t bitSize;
		};

		std::deque<HeldApplicationMessage> heldApplicationMessages;
		unsigned int heldApplicationBytes;

		// EXCHANGING_SESSION_DATA sits between HANDLING_CONNECTION_REQUEST and CONNECTED: the reliability
		// layer is fully up (MTU negotiated, acks flowing) but the application has NOT been told a
		// connection exists. ID_CONNECTION_REQUEST_ACCEPTED / ID_NEW_INCOMING_CONNECTION are withheld until
		// the session payloads have been exchanged, so those packets mean "the remote's session payload is
		// in hand" and an application can never observe a connection without it.
		enum ConnectMode
		{
			NO_ACTION,
			DISCONNECT_ASAP,
			DISCONNECT_ASAP_SILENTLY,
			DISCONNECT_ON_NO_ACK,
			REQUESTED_CONNECTION,
			HANDLING_CONNECTION_REQUEST,
			UNVERIFIED_SENDER,
			EXCHANGING_SESSION_DATA,
			CONNECTED
		};

		// Written only by the network thread, but read lock-free from user threads (Send()'s
		// session-handshake gate, GetConnectionState, GetSystemList...), hence atomic.
		std::atomic<ConnectMode> connectMode;
		// Network thread only. Captured when a connection leaves CONNECTED.
		PlayerId departingPlayerId{};
		uint64_t generation = 0;
		// Network thread only, except its counters, which GetStatistics() reads. Reset when the slot is assigned.
		InboundRateLimiter inboundRateLimiter;
		// This peer is closing the connection because the remote flooded it (FloodAction::Disconnect): its
		// application messages are dropped, and the local close notification carries the flood reason and
		// DisconnectCause::InboundFlood. Network thread only; cleared when the slot is assigned.
		bool closingForInboundFlood = false;
		// Network thread only, with PEER_EVENT_QUALITY_CHANGED: the connection's level, and GetTimeMS() of its next
		// sample. Reset when the slot is assigned.
		ConnectionQualityTracker quality;
		MafiaNet::TimeMS nextQualitySample = 0;
		// Network thread only. GetTimeMS() when the slot started closing (IsClosing()), so ReclaimClosingSlot()
		// can take the connection that has been closing longest.
		MafiaNet::TimeMS closingSince = 0;
	};

protected:
	friend class detail::ServerState;
	friend class SimulatedNetwork; // inspects a manual peer between updates
	friend RAK_THREAD_DECLARATION(UpdateNetworkLoop);
	//friend RAK_THREAD_DECLARATION(RecvFromLoop);
	friend RAK_THREAD_DECLARATION(UDTConnect);

	friend bool ProcessOfflineNetworkPacket(SystemAddress systemAddress, const char *data, const int length, RakPeer *rakPeer, RakNetSocket2 *rakNetSocket, bool *isOfflineMessage, MafiaNet::TimeUS timeRead, RemoteSystemStruct *connectedSystem);
	friend void ProcessNetworkPacket(const SystemAddress systemAddress, const char *data, const int length, RakPeer *rakPeer, MafiaNet::TimeUS timeRead, BitStream &updateBitStream);
	friend void ProcessNetworkPacket(const SystemAddress systemAddress, const char *data, const int length, RakPeer *rakPeer, RakNetSocket2 *rakNetSocket, MafiaNet::TimeUS timeRead, BitStream &updateBitStream);

	int GetIndexFromSystemAddress(const SystemAddress systemAddress, bool calledFromNetworkThread) const;
	int GetIndexFromGuid(const RakNetGUID guid);

	//void RemoveFromRequestedConnectionsList( const SystemAddress systemAddress );
	// Two versions needed because some buggy compilers strip the last parameter if unused, and crashes
	// pinnedServerIdentity: the 32-byte server identity Connect()'s PublicKey* pins, or null.
	ConnectionAttemptResult SendConnectionRequest(const char *host, unsigned short remotePort, const char *passwordData, int passwordDataLength, unsigned connectionSocketIndex, unsigned int extraData, unsigned sendConnectionAttemptCount, unsigned timeBetweenSendConnectionAttemptsMS, MafiaNet::TimeMS timeoutTime, RakNetSocket2 *socket, const uint8_t *pinnedServerIdentity);
	ConnectionAttemptResult SendConnectionRequest(const char *host, unsigned short remotePort, const char *passwordData, int passwordDataLength, unsigned connectionSocketIndex, unsigned int extraData, unsigned sendConnectionAttemptCount, unsigned timeBetweenSendConnectionAttemptsMS, MafiaNet::TimeMS timeoutTime, const uint8_t *pinnedServerIdentity = nullptr);
	///Get the reliability layer associated with a systemAddress.
	/// \param[in] systemAddress The player identifier
	/// \return 0 if none
	RemoteSystemStruct *GetRemoteSystemFromSystemAddress(const SystemAddress systemAddress, bool calledFromNetworkThread, bool onlyActive) const;
	RakPeer::RemoteSystemStruct *GetRemoteSystem(const AddressOrGUID systemIdentifier, bool calledFromNetworkThread, bool onlyActive) const;
	void ValidateRemoteSystemLookup(void) const;
	RemoteSystemStruct *GetRemoteSystemFromGUID(const RakNetGUID guid, bool onlyActive) const;
	///Parse out a connection request packet
	void ParseConnectionRequestPacket(RakPeer::RemoteSystemStruct *remoteSystem, const SystemAddress &systemAddress, const char *data, int byteSize);
	void OnConnectionRequest(RakPeer::RemoteSystemStruct *remoteSystem, MafiaNet::Time incomingTimestamp);
	///Send a reliable disconnect packet to this player and disconnect them when it is delivered
	void NotifyAndFlagForShutdown(const SystemAddress systemAddress, bool performImmediate, unsigned char orderingChannel, MafiaNet::Priority disconnectionNotificationPriority, const MafiaNet::BitStream *reasonData = nullptr);
	///Returns how many remote systems initiated a connection to us
	unsigned int GetNumberOfRemoteInitiatedConnections(void) const;
	///	\brief Get a free remote system from the list and assign our systemAddress to it.
	/// \note Should only be called from the update thread - not the user thread.
	/// \param[in] systemAddress	systemAddress to be assigned
	/// \param[in] connectionMode	connection mode of the RemoteSystem.
	/// \param[in] rakNetSocket
	/// \param[in] thisIPConnectedRecently	Is this IP connected recently? set to False;
	/// \param[in] bindingAddress	Address to be binded with the remote system
	/// \param[in] incomingMTU	MTU for the remote system
	/// \param[in] sessionKeys	Freshly derived session keys to install (EncryptionMode::Required), or null in Plaintext mode
	/// \param[in] localCryptInfo, remoteCryptInfo	The handshake's crypt infos, kept for retransmitted requests
	RemoteSystemStruct *AssignSystemAddressToRemoteSystemList(const SystemAddress systemAddress, RemoteSystemStruct::ConnectMode connectionMode, RakNetSocket2 *incomingRakNetSocket, bool *thisIPConnectedRecently, SystemAddress bindingAddress, int incomingMTU, RakNetGUID guid, const SessionKeys *sessionKeys, const CryptInfo &localCryptInfo, const CryptInfo &remoteCryptInfo, const IdentityBlock &localIdentity);
	///	\brief Adjust the timestamp of the incoming packet to be relative to this system.
	/// \param[in] data	Data in the incoming packet.
	/// \param[in] systemAddress Sender of the incoming packet.
	void ShiftIncomingTimestamp(unsigned char *data, const SystemAddress &systemAddress) const;
	/// Get the most accurate clock differential for a certain player.
	/// \param[in] systemAddress The player with whose clock the time difference is calculated.
	/// \returns The clock differential for a certain player.
	MafiaNet::Time GetBestClockDifferential(const SystemAddress systemAddress) const;

	bool IsLoopbackAddress(const AddressOrGUID &systemIdentifier, bool matchPort) const;
	// SetLimitIPConnectionFrequency: true when another active connection from this IP (any port) was created less
	// than 100 ms ago. Loopback is exempt. Network thread only.
	bool IPConnectedRecently(const SystemAddress &systemAddress, MafiaNet::TimeMS time) const;
	SystemAddress GetLoopbackAddress(void) const;

	/// Set this to true to terminate the Peer thread execution.
	/// Atomic, not volatile: the update thread and Startup/Shutdown hand off
	/// through these flags, and volatile gives no happens-before edge.
	std::atomic<bool> endThreads;
	/// true if the peer thread is active.
	std::atomic<bool> isMainLoopThreadActive;
	/// See SetSocketFactory / SetManualUpdate.
	RakNetSocket2Factory *socketFactory;
	bool manualUpdate;

	bool occasionalPing; /// Do we occasionally ping the other systems?*/
	/// Store the maximum number of peers allowed to connect, which is also how many connection slots there are.
	/// RaiseMaximumNumberOfPeers() stores it last, once the added slots are ready: a thread that reads it may use
	/// every slot below it, and no slot moves or goes before Shutdown().
	std::atomic<unsigned int> maximumNumberOfPeers;
	/// Held to add slots, so that two raises, or a raise and a Shutdown(), do not overlap.
	std::mutex remoteSystemSlotsMutex;
	//05/02/06 Just using maximumNumberOfPeers instead
	///Store the maximum number of peers able to connect, including reserved connection slots for pings, etc.
	//unsigned short remoteSystemListSize;
	MafiaNet::BitStream offlinePingResponse;
	/// Payload sent with outgoing ID_SESSION_CONFIG_REQUEST (see SetSessionConfig).
	MafiaNet::BitStream sessionConfig;
	/// SetSessionTimeout(). 0 uses the connection timeout.
	MafiaNet::TimeMS sessionTimeout;
	///Local Player ID
	// SystemAddress mySystemAddress[MAXIMUM_NUMBER_OF_INTERNAL_IDS];
	char incomingPassword[256];
	unsigned char incomingPasswordLength;

	/// Pointers to connection slots, held in pages so that adding some leaves those other threads are reading where
	/// they are. Only maximumNumberOfPeers says how many may be read.
	class RemoteSystemPointers
	{
	public:
		static constexpr unsigned int kMaximum = 65535; // a SystemIndex is 16 bits, and this one is "unassigned"

		/// Makes room for \a count pointers. Throws std::bad_alloc, and what was there stays usable.
		void Reserve(unsigned int count)
		{
			for (unsigned int page = 0; page * kPageSize < count; page++)
			{
				if (pages[page] == nullptr)
				{
					pages[page].reset(new RemoteSystemStruct *[kPageSize]);
				}
			}
		}

		RemoteSystemStruct *&operator[](unsigned int index) const { return pages[index / kPageSize][index % kPageSize]; }

		bool IsEmpty() const { return pages[0] == nullptr; }

		void Clear()
		{
			for (auto &page : pages)
			{
				page.reset();
			}
		}

	private:
		static constexpr unsigned int kPageSize = 256;
		std::unique_ptr<RemoteSystemStruct *[]> pages[kMaximum / kPageSize + 1];
	};

	/// The connection slots. They are allocated by Startup() and RaiseMaximumNumberOfPeers(), never by a remote that
	/// connects, and stay where they are until Shutdown().
	class RemoteSystemSlots
	{
	public:
		/// Adds the slots from \a first up to \a total. Throws std::bad_alloc with no slot added.
		void Add(unsigned int first, unsigned int total)
		{
			pointers.Reserve(total);
			blocks.push_back(std::unique_ptr<RemoteSystemStruct[]>(new RemoteSystemStruct[total - first]));
			for (unsigned int index = first; index < total; index++)
			{
				pointers[index] = &blocks.back()[index - first];
			}
		}

		RemoteSystemStruct &operator[](unsigned int index) const { return *pointers[index]; }

		explicit operator bool() const { return !pointers.IsEmpty(); }

		void Clear()
		{
			pointers.Clear();
			blocks.clear();
		}

	private:
		RemoteSystemPointers pointers;
		std::vector<std::unique_ptr<RemoteSystemStruct[]>> blocks; // one for each Add()
	};

	RemoteSystemSlots remoteSystemList;
	/// Adds slots up to \a total and allows them to be used. Throws std::bad_alloc with nothing changed. Call it with
	/// remoteSystemSlotsMutex held.
	void AddRemoteSystemSlots(unsigned int total);
	/// activeSystemList holds the slots in use, in no particular order, and has room for all of them. Only the network
	/// thread changes it, below activeSystemListSize.
	RemoteSystemPointers activeSystemList;
	unsigned int activeSystemListSize;

	struct ConnectedSystem
	{
		SystemAddress address;
		RakNetGUID guid; // its systemIndex is the connection's slot in remoteSystemList
		int mtu;
		uint64_t generation = 0; // RemoteSystemStruct::generation
	};

	// Sorted by guid, so a target named by its guid alone is found by binary search.
	using ConnectedSystems = std::vector<ConnectedSystem>;
	ConnectedSystem FindDatagramTarget(const AddressOrGUID target) const;
	static ConnectedSystem FindDatagramTarget(const ConnectedSystems &systems, const AddressOrGUID target);
	DatagramSendResult QueueDatagram(const char *data, uint64_t bits, const DatagramSendOptions &options, const AddressOrGUID target);
	std::shared_ptr<const ConnectedSystems> connectedSystems;
	// Every active slot, whatever its connectMode: those still connecting and those closing as well as the connected
	// ones. Sorted by guid like connectedSystems. A slot leaves it before it is given to another, so a reader that
	// finds an entry's generation still here after its copy read that connection's counters.
	std::shared_ptr<const ConnectedSystems> activeSlots;
	// A thread other than the network thread that reads remoteSystemList (a connection's statistics) holds a
	// SlotReader while it does. Shutdown clears slotsReadable, then waits for the readers to leave before it frees
	// the slots: a reader that overlaps it finds nothing instead of freed memory.
	std::atomic<bool> slotsReadable{false};
	std::atomic<unsigned int> slotReaders{0};
	// Set while Shutdown is held up by a reader still in the slots, for as long as it is: so a test can tell a
	// Shutdown that waits for its reader from one the scheduler has not run yet.
	std::atomic<bool> shutdownHeldBySlotReader{false};

	class SlotReader
	{
	public:
		explicit SlotReader(RakPeer &peer)
		    : peer(peer)
		{
			// Once Shutdown has begun, a reader does not count itself even for a moment: readers polling in a loop
			// would otherwise keep the count above zero, and Shutdown waiting for it.
			if (!peer.slotsReadable.load())
			{
				return;
			}
			peer.slotReaders.fetch_add(1);
			readable = peer.slotsReadable.load();
			if (!readable)
			{
				peer.slotReaders.fetch_sub(1);
			}
		}

		~SlotReader()
		{
			if (readable)
			{
				peer.slotReaders.fetch_sub(1);
			}
		}

		SlotReader(const SlotReader &) = delete;
		SlotReader &operator=(const SlotReader &) = delete;

		explicit operator bool() const { return readable; }

	private:
		RakPeer &peer;
		bool readable = false;
	};

	std::unique_ptr<PlayerRoster> playerRoster;
	uint64_t lastConnectionGeneration = 0; // Network thread only, retained across Startup.
	void SetConnectMode(RemoteSystemStruct &system, RemoteSystemStruct::ConnectMode mode);
	/// A connection being torn down (DISCONNECT_*): it only waits to deliver or acknowledge its last messages.
	static bool IsClosing(RemoteSystemStruct::ConnectMode mode);
	/// Active slots that are not closing. Startup()'s maxConnections bounds these; closing connections may
	/// occupy the remaining slots until a new connection needs one (ReclaimClosingSlot()).
	unsigned int CountOpenSystems(void) const;
	/// Free the slot of the connection that has been closing longest, ending it as its normal teardown would
	/// (notification to the application, final acks). False when no connection is closing. Network thread only.
	bool ReclaimClosingSlot(void);
	/// End a connection now: report it to the application if it was reported or is our pending Connect(),
	/// flush outstanding acks and free the slot. Network thread only.
	void EndConnection(RemoteSystemStruct *remoteSystem, MafiaNet::TimeUS timeNS, BitStream &updateBitStream, RNS2SendBatch *sendBatch = nullptr);
	/// Publish connectedSystems and activeSlots from the slots. Network thread only: after a connection reaches or
	/// leaves CONNECTED, and after a slot is assigned or freed, before the slot can be given to another.
	void PublishConnectedSystems();
	/// The statistics of an entry of \a published (connectedSystems or activeSlots) the caller loaded, from its slot's atomic counters alone. False when the entry left \a published meanwhile, and the slot may be another's. Any thread.
	bool ReadPublishedStatistics(const ConnectedSystem &system, RakNetStatistics *rns, const std::shared_ptr<const ConnectedSystems> &published);
	/// Whether \a systems, sorted by guid, still holds \a system: the same guid and generation.
	static bool IsPublished(const ConnectedSystems &systems, const ConnectedSystem &system);
	/// The datagram counts of an entry of connectedSystems the caller loaded. False, \a out left alone, when the connection ended meanwhile, and the slot may be another's. Any thread.
	bool ReadPublishedDatagramStatistics(const ConnectedSystem &system, DatagramStatistics &out);
	PlayerId RetirePlayer(const RemoteSystemStruct &system);

	// Use a hash, with binaryAddress plus port mod length as the index
	RemoteSystemIndex **remoteSystemLookup;
	unsigned int RemoteSystemLookupHashIndex(const SystemAddress &sa) const;
	void ReferenceRemoteSystem(const SystemAddress &sa, unsigned int remoteSystemListIndex);
	void DereferenceRemoteSystem(const SystemAddress &sa);
	RemoteSystemStruct *GetRemoteSystem(const SystemAddress &sa) const;
	unsigned int GetRemoteSystemIndex(const SystemAddress &sa) const;
	void ClearRemoteSystemLookup(void);
	// Gives the table the bucket count maximumNumberOfPeers calls for, once that was raised. Network thread.
	void GrowRemoteSystemLookup(void);
	// Bucket count of remoteSystemLookup; each bucket is a singly linked chain of new'd RemoteSystemIndex.
	unsigned int remoteSystemLookupSize;
	// RemoteSystemIndex entries allocated and not yet freed. GetLiveRemoteSystemIndexEntriesForTesting().
	unsigned int liveRemoteSystemIndexEntries;

	void AddToActiveSystemList(unsigned int remoteSystemListIndex);
	void RemoveFromActiveSystemList(const SystemAddress &sa);

	//	unsigned int LookupIndexUsingHashIndex(const SystemAddress &sa) const;
	//	unsigned int RemoteSystemListIndexUsingHashIndex(const SystemAddress &sa) const;
	//	unsigned int FirstFreeRemoteSystemLookupIndex(const SystemAddress &sa) const;

	enum
	{
		// Only put these mutexes in user thread functions!
		requestedConnectionList_Mutex,
		offlinePingResponse_Mutex,
		sessionConfig_Mutex,
		NUMBER_OF_RAKPEER_MUTEXES
	};

	SimpleMutex rakPeerMutexes[NUMBER_OF_RAKPEER_MUTEXES];
	///RunUpdateCycle is not thread safe but we don't need to mutex calls. Just skip calls if it is running already

	bool updateCycleIsRunning;
	///The list of people we have tried to connect to recently

	///Data that both the client and the server needs

	unsigned int bytesSentPerSecond, bytesReceivedPerSecond;
	// bool isSocketLayerBlocking;
	// bool continualPing,isRecvfromThreadActive,isMainLoopThreadActive, endThreads, isSocketLayerBlocking;
	unsigned int validationInteger;
	SimpleMutex banListMutex;

	// BitStream enumerationData;

	struct BanStruct
	{
		char *IP;
		MafiaNet::TimeMS timeout; // 0 for none
	};

	struct RequestedConnectionStruct
	{
		SystemAddress systemAddress;
		MafiaNet::Time nextRequestTime;
		unsigned char requestsMade;
		char *data;
		unsigned short dataLength;
		char outgoingPassword[256];
		unsigned char outgoingPasswordLength;
		unsigned socketIndex;
		unsigned int extraData;
		unsigned sendConnectionAttemptCount;
		unsigned timeBetweenSendConnectionAttemptsMS;
		MafiaNet::TimeMS timeoutTime;
		RakNetSocket2 *socket;
		// Happy Eyeballs: every candidate of one raced Connect() shares a non-zero
		// raceGroup (0 = not racing) and the race's first candidate address. A
		// candidate sends nothing before nextCandidateTime.
		uint32_t raceGroup = 0;
		MafiaNet::Time nextCandidateTime = 0;
		SystemAddress raceFirstAddress;
		// Set by CancelConnectionAttempt (any thread, under requestedConnectionQueueMutex). Only the
		// network thread removes and frees requests: it drops a cancelled one, silently, the next time
		// it looks at it. Every lookup treats a cancelled request as absent.
		bool cancelled = false;

		enum
		{
			CONNECT = 1,
			/*PING=2, PING_OPEN_CONNECTIONS=4,*/ /*ADVERTISE_SYSTEM=2*/
		} actionToTake;

		// This request's ephemeral X25519 key pair and nonce (EncryptionMode::Required only; null in Plaintext).
		// Created in Connect() under requestedConnectionQueueMutex, one per Happy Eyeballs candidate. Never
		// copied: DeriveSessionKeys wipes it when the server's crypt info arrives, and DeleteRequestedConnection
		// wipes and frees it on every other path (failure, cancel, race loser, shutdown).
		EphemeralKeyPair *ephemeral = nullptr;
		// The nonce of the client crypt info this request sends in ID_OPEN_CONNECTION_REQUEST_2, fixed at
		// Connect(): the ephemeral key pair's nonce in mode Required, a random value in mode Plaintext. The server
		// echoes it in ID_OPEN_CONNECTION_REPLY_2, and a REPLY_2 whose echo differs is dropped, so an off-path
		// attacker has to guess 64 bits to forge one.
		uint64_t handshakeNonce = 0;
		// Connect()'s PublicKey*: the server identity this request accepts, copied at Connect(). Every Happy
		// Eyeballs candidate carries the same pin. A REPLY_2 that does not prove it ends the request with
		// ID_PUBLIC_KEY_MISMATCH before any key is derived.
		bool pinnedIdentity = false;
		uint8_t pinnedServerIdentity[32] = {};
	};

	std::vector<BanStruct *> banList;
	// banList.size(), readable without banListMutex. Written under it after every change to banList.
	std::atomic<size_t> banListEntries{0};
	// Bumped under banListMutex by every AddToBanList, the only change that can ban an address that was not
	// banned before. A "not banned" result stays valid for as long as the generation it was computed at.
	std::atomic<uint64_t> banListGeneration{1};
	// Whether a datagram from \a address is refused by the ban list: IsBanned() on the address's string form,
	// without formatting it when the list is empty or \a remoteSystem (the connected system at \a address,
	// or null) was already found not banned at the current generation. Network thread only.
	bool IsBannedOnNetworkThread(const SystemAddress &address, RemoteSystemStruct *remoteSystem);
	// Threadsafe, and not thread safe
	std::vector<PluginInterface2 *> pluginListTS, pluginListNTS;
	// Every attached plugin again, for OnReceiveNetworkThread. The mutex lets AttachPlugin and
	// DetachPlugin run while the update thread is dispatching.
	std::vector<PluginInterface2 *> pluginListNetworkThread;
	SimpleMutex pluginListNetworkThreadMutex;
	// The thread inside DispatchNetworkThreadReceive. AttachPlugin/DetachPlugin called from a hook
	// on it are ignored: they would deadlock on the lock that thread holds, and they also change
	// the plugin lists Receive() walks on the user thread.
	std::atomic<std::thread::id> networkThreadDispatcher;
	// Set once Shutdown() starts telling plugins, cleared again once its update thread has exited.
	// Starts false, so the first Startup() offers messages. Guarded by the mutex above.
	bool networkThreadReceiveStopped;
	bool IsInsideNetworkThreadReceive(void) const;
	void SetNetworkThreadReceiveStopped(bool stopped);

	std::deque<RequestedConnectionStruct *> requestedConnectionQueue;
	SimpleMutex requestedConnectionQueueMutex;
	// The next Happy Eyeballs raceGroup to hand out (never 0). Guarded by requestedConnectionQueueMutex.
	uint32_t nextRaceGroup;
	// Does \a rcs answer to \a address: its own, or its race's first candidate's? Never when cancelled.
	static bool RequestMatches(const RequestedConnectionStruct *rcs, const SystemAddress &address);
	// Frees \a rcs and what it owns. It must already be out of requestedConnectionQueue.
	static void DeleteRequestedConnection(RequestedConnectionStruct *rcs);
	// Requires requestedConnectionQueueMutex. Takes \a rcs out of requestedConnectionQueue without freeing it.
	void RemoveRequestedConnection_NoLock(const RequestedConnectionStruct *rcs);
	// Requires requestedConnectionQueueMutex, network thread only. Removes and frees every other candidate of \a keep's race.
	void CancelRaceSiblings_NoLock(const RequestedConnectionStruct *keep);
	// Network thread only. Silently removes and frees our pending attempt to \a address (and its race), if any:
	// the peer there connected to us with the handshake that won the cross-connection tie-break.
	// Returns whether there was one.
	bool DropConnectionAttemptSupersededBy(const SystemAddress &address);
	// Requires requestedConnectionQueueMutex. A candidate of race \a raceGroup just failed: start the
	// next unstarted one now (later ones keep their spacing). Returns whether any candidate is left.
	bool AdvanceRace_NoLock(uint32_t raceGroup, MafiaNet::Time now);

	// void RunMutexedUpdateCycle(void);

	// A command from a user thread to the network thread. It owns \a data (std::malloc'd) and frees it
	// when destroyed, so a command that is never processed (dropped at shutdown) does not leak it. A
	// consumer that hands \a data to someone else must set it to nullptr first.
	struct BufferedCommandStruct
	{
		BufferedCommandStruct() = default;
		uint64_t generation = 0; // A nonzero value binds this command to a specific connection.

		~BufferedCommandStruct() { std::free(data); }

		BufferedCommandStruct(const BufferedCommandStruct &) = delete;
		BufferedCommandStruct &operator=(const BufferedCommandStruct &) = delete;

		BitSize_t numberOfBitsToSend;
		MafiaNet::Priority priority;
		MafiaNet::Reliability reliability;
		char orderingChannel;
		AddressOrGUID systemIdentifier;
		bool broadcast;
		bool allowFragmentation = true;
		RemoteSystemStruct::ConnectMode connectionMode;
		NetworkID networkID;
		bool blockingCommand; // Only used for RPC
		char *data = nullptr;
		bool haveRakNetCloseSocket;
		unsigned connectionSocketIndex;
		unsigned int extraSocketOptions;
		RakNetSocket2 *socket;
		unsigned short port;
		uint32_t receipt;
		// When an unreliable BCS_SEND or BCS_SEND_TO_MANY message is dropped unsent; 0 never.
		MafiaNet::TimeUS expiresAt = 0;
		// BCS_SEND_TO_MANY: every connection that gets a copy of data, each carrying its slot as a hint.
		std::vector<RakNetGUID> targets;

		// BCS_SESSION_ACCEPT / BCS_SESSION_REJECT carry an application's answer to ID_SESSION_CONFIG_REQUEST
		// from the user thread to the network thread: data holds the payload (accept) or reason (reject) and
		// numberOfBitsToSend its length. The decision must not be applied inline because it sends on the
		// connection and mutates connectMode, both of which belong to the network thread.
		enum
		{
			BCS_SEND,
			BCS_CLOSE_CONNECTION,
			BCS_GET_SOCKET,
			BCS_CHANGE_SYSTEM_ADDRESS,
			/* BCS_USE_USER_SOCKET, BCS_REBIND_SOCKET_ADDRESS, BCS_RPC, BCS_RPC_SHIFT,*/ BCS_SESSION_ACCEPT,
			BCS_SESSION_REJECT,
			BCS_SESSION_STATUS,
			// CloseConnectionForFlood(): data holds the reason and numberOfBitsToSend its length.
			BCS_CLOSE_FOR_FLOOD,
			// SendDatagramToMany(): data, shared by every connection in targets.
			BCS_SEND_TO_MANY,
			BCS_DO_NOTHING
		} command;
	};

	// Network thread: hands a BCS_SEND_TO_MANY command's payload to each target's reliability layer.
	void SendToManyImmediate(BufferedCommandStruct &command, MafiaNet::TimeUS currentTime);

	// User threads push, the network thread pops (RunUpdateCycle drains what was queued when it started).
	LockedQueue<std::unique_ptr<BufferedCommandStruct>> bufferedCommands;

	// Recycled receive buffers; order does not matter, so the most recently freed is reused first.
	std::vector<RNS2RecvStruct *> bufferedPacketsFreePool;
	MafiaNet::SimpleMutex bufferedPacketsFreePoolMutex;
	std::deque<RNS2RecvStruct *> bufferedPacketsQueue;
	MafiaNet::SimpleMutex bufferedPacketsQueueMutex;

	virtual void DeallocRNS2RecvStruct(RNS2RecvStruct *s);
	virtual RNS2RecvStruct *AllocRNS2RecvStruct();
	void SetupBufferedPackets(void);
	void PushBufferedPacket(RNS2RecvStruct *p);
	RNS2RecvStruct *PopBufferedPacket(void);

	struct SocketQueryOutput
	{
		std::vector<RakNetSocket2 *> sockets;
	};

	// The network thread pushes the answer to a BCS_GET_SOCKET command; GetSocket(s) pops it.
	LockedQueue<std::unique_ptr<SocketQueryOutput>> socketQueryOutput;

	bool AllowIncomingConnections(void) const;
	/// Admission for one new remote-initiated peer from  address, by SessionAdmission's rules.
	bool AllowIncomingConnection(const SystemAddress &address) const;
	/// How long  remoteSystem's session handshake may wait: sessionTimeout, or its connection timeout.
	MafiaNet::TimeMS GetSessionTimeoutFor(RemoteSystemStruct *remoteSystem) const;

	void PingInternal(const SystemAddress target, bool performImmediate, MafiaNet::Reliability reliability);
	// This stores the user send calls to be handled by the update thread.  This way we don't have thread contention over systemAddresss
	void CloseConnectionInternal(const AddressOrGUID &systemIdentifier, bool sendDisconnectionNotification, bool performImmediate, unsigned char orderingChannel, MafiaNet::Priority disconnectionNotificationPriority);
	bool SendBuffered(const char *data, BitSize_t numberOfBitsToSend, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, RemoteSystemStruct::ConnectMode connectionMode, uint32_t receipt, bool allowFragmentation = true, uint64_t generation = 0, MafiaNet::TimeUS expiresAt = 0);
	void SendBufferedList(const char **data, const int *lengths, const int numParameters, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, RemoteSystemStruct::ConnectMode connectionMode, uint32_t receipt);
	bool SendImmediate(char *data, BitSize_t numberOfBitsToSend, MafiaNet::Priority priority, MafiaNet::Reliability reliability, char orderingChannel, const AddressOrGUID systemIdentifier, bool broadcast, bool useCallerDataAllocation, MafiaNet::TimeUS currentTime, uint32_t receipt, bool allowFragmentation = true, MafiaNet::TimeUS expiresAt = 0);
	//bool HandleBufferedRPC(BufferedCommandStruct *bcs, MafiaNet::TimeMS time);
	void ClearBufferedCommands(void);
	void ClearBufferedPackets(void);
	void ClearSocketQueryOutput(void);
	void ClearRequestedConnectionList(void);
	void AddPacketToProducer(MafiaNet::Packet *p);
	// Frees a packet AllocPacket() made that never reached the application (DeallocatePacket's legacy single-block
	// branch does not apply to those).
	void FreeUndeliveredPacket(MafiaNet::Packet *p);
	unsigned int GenerateSeedFromGuid(void);
	MafiaNet::Time GetClockDifferentialInt(RemoteSystemStruct *remoteSystem) const;

	int defaultMTUSize;
	bool trackFrequencyTable;

	// Smart pointer so I can return the object to the user
	std::vector<RakNetSocket2 *> socketList;
	void DerefAllSockets(void);
	unsigned int GetRakNetSocketFromUserConnectionSocketIndex(unsigned int userIndex) const;
	// Used for RPC replies
	MafiaNet::BitStream *replyFromTargetBS;
	SystemAddress replyFromTargetPlayer;
	bool replyFromTargetBroadcast;

	MafiaNet::TimeMS defaultTimeoutTime;

	// Generate and store a unique GUID
	void GenerateGUID(void);
	unsigned int GetSystemIndexFromGuid(const RakNetGUID input) const;
	RakNetGUID myGuid;

	unsigned maxOutgoingBPS;

	// Network simulator settings (ApplyNetworkSimulator), applied to every connection.
	double _packetloss;
	unsigned short _minExtraPing, _extraPingVariance;

	///How long it has been since things were updated by a call to receiveUpdate thread uses this to determine how long to sleep for
	//unsigned int lastUserUpdateCycle;
	/// True to allow connection accepted packets from anyone.  False to only allow these packets from servers we requested a connection to.
	bool allowConnectionResponseIPMigration;

	SystemAddress firstExternalID;
	int splitMessageProgressInterval;
	std::atomic<uint64_t> receiveBacklogLimit;
	/// Microseconds, see SetMinimumUpdateInterval(). Read by the network thread after each update.
	std::atomic<unsigned> minimumUpdateInterval;
	MafiaNet::TimeMS unreliableTimeout;

	bool (*incomingDatagramEventHandler)(RNS2RecvStruct *);

	SystemAddress ipList[MAXIMUM_NUMBER_OF_INTERNAL_IDS];

	bool allowInternalRouting;

	void (*userUpdateThreadPtr)(RakPeerInterface *, void *);
	void *userUpdateThreadData;

	SignaledEvent quitAndDataEvents;
	bool limitConnectionFrequencyFromTheSameIP;
	// SetInboundRateLimit() writes inboundRateLimit under its mutex and bumps the version; the network thread
	// copies it into inboundRateLimitInUse when the version changed, so the receive path takes no lock.
	mutable SimpleMutex inboundRateLimitMutex;
	InboundRateLimit inboundRateLimit;
	std::atomic<uint32_t> inboundRateLimitVersion{0};
	InboundRateLimit inboundRateLimitInUse; // Network thread only
	uint32_t inboundRateLimitInUseVersion = 0; // Network thread only
	// SetPeerEvents(): what the network thread collects. Read there with one relaxed load where an event would
	// happen; the queue and its mutex are touched only by an event somebody asked for.
	std::atomic<uint32_t> peerEventKinds{PEER_EVENT_NONE};
	std::atomic<bool> peerEventsQueued{false}; // peerEvents is not empty: TakePeerEvents() locks only then
	std::mutex peerEventsMutex;
	std::vector<PeerEvent> peerEvents;
	// Under peerEventsMutex: events lost to a full queue since the last queued one, and the refusals among them
	// with those they stood for, since the last queued refusal.
	uint32_t peerEventsLost = 0, refusalsLost = 0;
	RefusalReporter refusalReporter; // Network thread only

	static int AveragePing(const RemoteSystemStruct &remoteSystem);

	bool WantsPeerEvent(PeerEventKind kind) const { return (peerEventKinds.load(std::memory_order_relaxed) & kind) != 0; }

	void QueuePeerEvent(PeerEvent event);
	void ReportRefusal(const SystemAddress &address, RefusalReason reason);
	void SampleQuality(RemoteSystemStruct *remoteSystem, MafiaNet::TimeMS now);
	// Key exchanges run in the ID_OPEN_CONNECTION_REQUEST_2 handler (network thread). See GetServerKeyExchangeCountForTesting.
	uint64_t serverKeyExchangeCount = 0;

	// Packets AllocPacket handed out and DeallocatePacket has not freed yet (leak accounting).
	std::atomic<unsigned int> packetsOutstanding;
	// NotifyOnDeallocate: the packets plugins follow until they are deallocated. Few at a time (connection
	// closures), so a list. The count lets DeallocatePacket skip the lock when it is empty, which is nearly always.
	std::vector<std::pair<const Packet *, PluginInterface2 *>> followedPackets;
	std::mutex followedPacketsMutex;
	std::atomic<unsigned int> followedPacketCount{0};
	// Tells the plugins following \a packet that it is being deallocated.
	void ReleaseFollowedPacket(const Packet *packet);
	// Bumped by every Shutdown(), so Receive can tell its dispatch was cut short by one.
	unsigned int shutdownGeneration;

	SimpleMutex packetReturnMutex;
	std::deque<Packet *> packetReturnQueue;
	// CancelConnectionAttempt() for attempts that already hold a connection slot, guarded by packetReturnMutex.
	// cancelledAttempts: targets the network thread has yet to abandon (ApplyCancelledAttempts()).
	// withdrawnConnections: connections whose queued ID_CONNECTION_REQUEST_ACCEPTED the cancel took back before the
	// application read it. AddPacketToProducer() drops their packets until the slot is freed.
	// reportedRaceAttempts: GUID and first address of each Happy Eyeballs attempt whose acceptance was queued, so a
	// cancel by the race's first address finds it.
	std::vector<SystemAddress> cancelledAttempts;
	std::vector<RakNetGUID> withdrawnConnections;
	std::vector<std::pair<RakNetGUID, SystemAddress>> reportedRaceAttempts;
	// Wakes WaitForPackets. Notified under packetReturnMutex at every push and by Shutdown().
	std::condition_variable_any packetReturnCondition;
	Packet *AllocPacket(unsigned dataSize);
	Packet *AllocPacket(unsigned dataSize, unsigned char *data);

	/// This is used to return a number to the user when they call Send identifying the message
	/// This number will be returned back with ID_SND_RECEIPT_ACKED or ID_SND_RECEIPT_LOSS and is only returned
	/// with the reliability types that contain RECEIPT in the name
	SimpleMutex sendReceiptSerialMutex;
	uint32_t sendReceiptSerial;
	void ResetSendReceipt(void);
	void OnConnectedPong(MafiaNet::Time sendPingTime, MafiaNet::Time sendPongTime, RemoteSystemStruct *remoteSystem);
	void CallPluginCallbacks(std::vector<PluginInterface2 *> &pluginList, Packet *packet);
	// Offers a message to the network-thread plugins; true if one of them took it.
	bool DispatchNetworkThreadReceive(Packet *packet);
	// Ticks every plugin's UpdateNetworkThread(), under the same rules as DispatchNetworkThreadReceive.
	void DispatchNetworkThreadUpdate(void);

	// Stateless anti-spoofing challenge sent in ID_OPEN_CONNECTION_REPLY_1 and verified, before anything is
	// allocated, in ID_OPEN_CONNECTION_REQUEST_2. Required in both encryption modes.
	HandshakeChallenge handshakeChallenge;
	// Set before Startup(); see SetEncryptionMode().
	EncryptionMode encryptionMode = EncryptionMode::Required;
	// This peer's Ed25519 server identity key (SetIdentityKey), read by the network thread while started and
	// written only while stopped. Kept across Shutdown(); wiped on replacement, removal and in the destructor.
	bool hasIdentityKey = false;
	uint8_t identitySecretKey[64] = {};
	uint8_t identityPublicKey[32] = {}; // the public half, validated and cached by SetIdentityKey
	void ClearIdentityKey();

	virtual void OnRNS2Recv(RNS2RecvStruct *recvStruct);
	void FillIPList(void);

private:
	RPC rpc{*this};
	// internal helpers
	void CloseConnectionInternal2(const AddressOrGUID &systemIdentifier, bool sendDisconnectionNotification, bool performImmediate, unsigned char orderingChannel, MafiaNet::Priority disconnectionNotificationPriority, RakNetSocket2 &socket, const MafiaNet::BitStream *reasonData = nullptr);
	// Free and null any stashed disconnect-reason payload for the given remote system (safe on null).
	void ClearDisconnectReason(RemoteSystemStruct *remoteSystem);
	/// Free any stashed session payload on this slot.
	void ClearSessionConfig(RemoteSystemStruct *remoteSystem);
	/// Reset the slot's handshake identity state (handshakeLocalIdentity, remoteIdentityKey).
	void ClearHandshakeIdentity(RemoteSystemStruct *remoteSystem);
	/// Store a received session payload on the slot, enforcing MAXIMUM_SESSION_CONFIG_SIZE.
	/// Returns false if the payload is oversized (a protocol violation).
	bool StoreRemoteSessionConfig(RemoteSystemStruct *remoteSystem, const unsigned char *data, unsigned int length);
	/// Send our session payload to a peer that is waiting in EXCHANGING_SESSION_DATA and, on the
	/// server, promote the slot to CONNECTED and surface the withheld ID_NEW_INCOMING_CONNECTION.
	void SendSessionConfigResponse(RemoteSystemStruct *remoteSystem, const char *data, unsigned int length);
	/// Refuse a pending session request and drop the connection once the refusal is acknowledged.
	void SendSessionConfigRejection(RemoteSystemStruct *remoteSystem, const char *reason, unsigned int reasonLength);
	/// Server: tell the application a session request it was holding is gone (ID_SESSION_CONFIG_ABANDONED).
	void ProduceSessionAbandoned(RemoteSystemStruct *remoteSystem);
	SessionAcceptResult QueueSessionCommand(const AddressOrGUID systemIdentifier, detail::SessionDecision decision, const char *data, unsigned int length, uint64_t generation = 0, ConnectionSlot slot = ConnectionSlot::Public);
	/// Counts remote-initiated peers for SessionAdmission; pendingFromAddress is for \a address, or 0 when unassigned.
	void CountRemoteInitiatedPeers(const SystemAddress &address, unsigned int &pending, unsigned int &pendingFromAddress) const;
	/// True when a directed application send must be refused because the target is still running the
	/// session handshake and so has not been reported to the application yet.
	bool IsExchangingSessionData(const AddressOrGUID systemIdentifier);
	/// Produce the connection packet that was withheld while the session handshake ran, then the
	/// application messages held behind it.
	void ProduceWithheldConnectionPacket(RemoteSystemStruct *remoteSystem);
	/// Connecting side, EXCHANGING_SESSION_DATA: take ownership of an application message until the
	/// connection is reported. Returns false, having freed \a data, when holding it would exceed
	/// MAXIMUM_HELD_SESSION_MESSAGES or MAXIMUM_HELD_SESSION_BYTES.
	bool HoldApplicationMessage(RemoteSystemStruct *remoteSystem, unsigned char *data, BitSize_t bitSize);
	/// Free every held application message on the slot without delivering any.
	void FreeHeldApplicationMessages(RemoteSystemStruct *remoteSystem);
	/// Connecting side: end a session handshake the remote broke (held-message limit exceeded). Reports
	/// ID_CONNECTION_ATTEMPT_FAILED, tells the remote it is disconnected and closes the slot.
	void FailSessionHandshakeAsConnectingSide(RemoteSystemStruct *remoteSystem);
	/// Connecting side: drop a connection attempt the application cancelled. Reports nothing, tells the remote it
	/// is disconnected (a server holding the request reports ID_SESSION_CONFIG_ABANDONED) and closes the slot.
	void AbandonConnectionAttempt(RemoteSystemStruct *remoteSystem);
	/// Network thread: abandon the attempts CancelConnectionAttempt() named that hold a slot.
	void ApplyCancelledAttempts(void);
	/// True when CancelConnectionAttempt() named this slot's attempt. Call with packetReturnMutex held.
	bool IsAttemptCancelled_NoLock(const RemoteSystemStruct &remoteSystem) const;
	/// Hand an application message a connected remote sent to the network-thread plugins, then to the
	/// application queue. Takes ownership of \a data.
	void DeliverApplicationMessage(RemoteSystemStruct *remoteSystem, unsigned char *data, BitSize_t bitSize);
	/// Network thread: whether an application message a connected remote sent passes SetInboundRateLimit().
	/// Acts on a flood, closing the connection under FloodAction::Disconnect.
	bool AdmitInboundMessage(RemoteSystemStruct *remoteSystem, const unsigned char *data, unsigned int byteSize, MafiaNet::TimeUS now);
	/// Network thread: close an established connection whose remote flooded this peer, sending \a reason. The
	/// local close notification carries the reason and DisconnectCause::InboundFlood.
	void CloseForInboundFlood(RemoteSystemStruct *remoteSystem, const char *reason, std::size_t reasonLength);
	/// The connection's statistics: the reliability layer's and this peer's own counters.
	void FillStatistics(RemoteSystemStruct &remoteSystem, RakNetStatistics *rns);
};

} // namespace MafiaNet

#endif
