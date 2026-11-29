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
/// \brief Contains the third iteration of the ReplicaManager class.
///


#include "mafianet/native_feature_includes.h"

#ifndef __REPLICA_MANAGER_3
#define __REPLICA_MANAGER_3

#include "mafianet/types.h"
#include "mafianet/time.h"
#include "mafianet/bit_stream.h"
#include "mafianet/packet_priority.h"

#include "mafianet/network_id_object.h"
#include "mafianet/simple_mutex.h"
#include "mafianet/virtual_world.h"

#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <map>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

/// \defgroup REPLICA_MANAGER_GROUP3 ReplicaManager3
/// \brief Third implementation of object replication
/// \details


namespace MafiaNet
{
class Connection_RM3;
class Replica3;
class RakPeerInterface;
class VirtualWorldReplica3;
struct RM3ConnectionLock;
struct DeserializeParameters;

/// \ingroup REPLICA_MANAGER_GROUP3
/// Used for multiple worlds. World 0 is created automatically by default
typedef uint8_t WorldId;

/// \brief Runs the independent iterations of a loop on several threads, for ReplicaManager3::SetSerializeExecutor().
/// \details Implement it over whatever thread pool the application already has.
class RAK_DLL_EXPORT RM3SerializeExecutor
{
public:
	virtual ~RM3SerializeExecutor() {}

	/// Call fn(context, index) once for every index in [0, count), on any threads, several at once, and return only when every call has returned and its effects are visible to the calling thread (as joining or waiting on a condition variable makes them). If ParallelFor() itself throws, it must also do so only after every call it started has returned.
	virtual void ParallelFor(unsigned int count, void (*fn)(void *context, unsigned int index), void *context) = 0;
};


/// \internal
/// \ingroup REPLICA_MANAGER_GROUP3
struct PRO
{
	/// Passed to RakPeerInterface::Send(). Defaults to ReplicaManager3::SetDefaultPacketPriority().
	MafiaNet::Priority priority;

	/// Passed to RakPeerInterface::Send(). Defaults to ReplicaManager3::SetDefaultPacketReliability().
	MafiaNet::Reliability reliability;

	/// Passed to RakPeerInterface::Send(). Defaults to ReplicaManager3::SetDefaultOrderingChannel().
	char orderingChannel;

	/// Passed to RakPeerInterface::Send(). Defaults to 0.
	uint32_t sendReceipt;

	bool operator==(const PRO &right) const;
	bool operator!=(const PRO &right) const;
};


static const int RM3_NUM_OUTPUT_BITSTREAM_CHANNELS = 16;

/// \brief System to help automate game object construction, destruction, and serialization
/// \details ReplicaManager3 tracks your game objects and automates the networking for replicating them across the network<BR>
/// As objects are created, destroyed, or serialized differently, those changes are pushed out to other systems.<BR>
/// Games register object types on RakPeerInterface::GetReplication().
/// \ingroup REPLICA_MANAGER_GROUP3
class RAK_DLL_EXPORT ReplicaManager3
{
public:
	explicit ReplicaManager3(RakPeerInterface &peer);
	virtual ~ReplicaManager3();
	RakPeerInterface *GetRakPeerInterface() const { return rakPeerInterface; }

	/// \brief Implement to return a game specific derivation of Connection_RM3
	/// \details The connection object represents a remote system connected to you that is using the ReplicaManager3 system.<BR>
	/// It has functions to perform operations per-connection.<BR>
	/// AllocConnection() and DeallocConnection() are factory functions to create and destroy instances of the connection object.<BR>
	/// It is used if autoCreate is true via SetAutoManageConnections() (true by default). Otherwise, the function is not called, and you will have to call PushConnection() manually<BR>
	/// \note If you do not want a new network connection to immediately download game objects, SetAutoManageConnections() and PushConnection() are how you do this.
	/// \sa SetAutoManageConnections()
	/// \param[in] systemAddress Address of the system you are adding
	/// \param[in] rakNetGUID GUID of the system you are adding. See Packet::rakNetGUID or RakPeerInterface::GetGUIDFromSystemAddress()
	/// \return The new connection instance.
	virtual Connection_RM3 *AllocConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID) const = 0;

	/// \brief Implement to destroy a class instanced returned by AllocConnection()
	/// \details Most likely just implement as {delete connection;}<BR>
	/// It is used if autoDestroy is true via SetAutoManageConnections() (true by default). Otherwise, the function is not called and you would then be responsible for deleting your own connection objects.
	/// \param[in] connection The pointer instance to delete
	virtual void DeallocConnection(Connection_RM3 *connection) const = 0;

	/// \brief Enable or disable automatically assigning connections to new instances of Connection_RM3
	/// \details ReplicaManager3 can automatically create and/or destroy Connection_RM3 as systems connect or disconnect from RakPeerInterface.<BR>
	/// By default this is on, to make the system easier to learn and setup.<BR>
	/// If you don't want all connections to take part in the game, or you want to delay when a connection downloads the game, set \a autoCreate to false.<BR>
	/// If you want to delay deleting a connection that has dropped, set \a autoDestroy to false. If you do this, then you must call PopConnection() to remove that connection from being internally tracked. You'll also have to delete the connection instance on your own.<BR>
	/// \param[in] autoCreate Automatically call ReplicaManager3::AllocConnection() for each new connection. Defaults to true. Also see AutoCreateConnectionList()
	/// \param[in] autoDestroy Automatically call ReplicaManager3::DeallocConnection() for each dropped connection. Defaults to true.
	void SetAutoManageConnections(bool autoCreate, bool autoDestroy);

	/// \return What was passed to the autoCreate parameter of SetAutoManageConnections()
	bool GetAutoCreateConnections(void) const;

	/// \return What was passed to the autoDestroy parameter of SetAutoManageConnections()
	bool GetAutoDestroyConnections(void) const;

	/// \brief Call AllocConnection() and PushConnection() for each connection in \a participantList
	/// \param[in] participantListIn The list of connections to allocate
	/// \param[in] participantListOut The connections allocated, if any
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void AutoCreateConnectionList(
	    std::vector<RakNetGUID> &participantListIn,
	    std::vector<Connection_RM3 *> &participantListOut,
	    WorldId worldId = 0);

	/// \brief Track a new Connection_RM3 instance
	/// \details If \a autoCreate is false for SetAutoManageConnections(), then you need this function to add new instances of Connection_RM3 yourself.<BR>
	/// You don't need to track this pointer yourself, you can get it with GetConnectionAtIndex(), GetConnectionByGUID(), or GetConnectionBySystemAddress().<BR>
	/// \param[in] newConnection The new connection instance to track.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	bool PushConnection(MafiaNet::Connection_RM3 *newConnection, WorldId worldId = 0);

	/// \brief Stop tracking a connection
	/// \details On call, for each replica returned by GetReplicasCreatedByGuid(), QueryActionOnPopConnection() will be called. Depending on the return value, this may delete the corresponding replica.<BR>
	/// If autoDestroy is true in the call to SetAutoManageConnections() (true by default) then this is called automatically when the connection is lost. In that case, the returned connection instance is deleted.<BR>
	/// \param[in] guid of the connection to get. Passed to ReplicaManager3::AllocConnection() originally.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	MafiaNet::Connection_RM3 *PopConnection(RakNetGUID guid, WorldId worldId = 0);

	/// \brief Adds a replicated object to the system.
	/// \details Anytime you create a new object that derives from Replica3, and you want ReplicaManager3 to use it, pass it to Reference().<BR>
	/// Remote systems already connected will potentially download this object the next time ReplicaManager3::Update() is called, which happens every time you call RakPeerInterface::Receive().<BR>
	/// You can also call ReplicaManager3::Update() manually to send referenced objects right away
	/// \param[in] replica3 The object to start tracking
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void Reference(MafiaNet::Replica3 *replica3, WorldId worldId = 0);

	/// \brief Removes a replicated object from the system.
	/// \details The object is not deallocated, it is up to the caller to do so.<BR>
	/// This is called automatically from the destructor of Replica3, so you don't need to call it manually unless you want to stop tracking an object before it is destroyed, or unless another thread receives (see Update()): the destructor of the derived class has run by then.<BR>
	/// Dereferenced from its last world, the object also leaves the NetworkIDManager that Reference() gave it. It keeps its NetworkID, and gets back in when it is referenced again.
	/// \param[in] replica3 The object to stop tracking
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void Dereference(MafiaNet::Replica3 *replica3, WorldId worldId = 0);

	/// \brief Removes multiple replicated objects from the system.
	/// \details Same as Dereference(), but for a list of objects.<BR>
	/// Useful with the lists returned by GetReplicasCreatedByGuid(), GetReplicasCreatedByMe(), or GetReferencedReplicaList().<BR>
	/// \param[in] replicaListIn List of objects
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void DereferenceList(std::vector<Replica3 *> &replicaListIn, WorldId worldId = 0);

	/// \brief Returns all objects originally created by a particular system
	/// \details Originally created is defined as the value of Replica3::creatingSystemGUID, which is automatically assigned in ReplicaManager3::Reference().<BR>
	/// You do not have to be directly connected to that system to get the objects originally created by that system.<BR>
	/// \param[in] guid GUID of the system we are referring to. Originally passed as the \a guid parameter to ReplicaManager3::AllocConnection()
	/// \param[out] List of Replica3 instances to be returned
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void GetReplicasCreatedByGuid(RakNetGUID guid, std::vector<Replica3 *> &replicaListOut, WorldId worldId = 0);

	/// \brief Returns all objects originally created by your system
	/// \details Calls GetReplicasCreatedByGuid() for your own system guid.
	/// \param[out] List of Replica3 instances to be returned
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void GetReplicasCreatedByMe(std::vector<Replica3 *> &replicaListOut, WorldId worldId = 0);

	/// \brief Returns the entire list of Replicas that we know about.
	/// \details This is all Replica3 instances passed to Reference, as well as instances we downloaded and created via Connection_RM3::AllocReference()
	/// \param[out] List of Replica3 instances to be returned
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void GetReferencedReplicaList(std::vector<Replica3 *> &replicaListOut, WorldId worldId = 0);

	/// \brief Returns the number of replicas known about
	/// \details Returns the size of the list that would be returned by GetReferencedReplicaList()
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \return How many replica objects are in the list of replica objects
	unsigned GetReplicaCount(WorldId worldId = 0) const;

	/// \brief Returns a replica by index
	/// \details Returns one of the items in the list that would be returned by GetReferencedReplicaList()
	/// \param[in] index An index, from 0 to GetReplicaCount()-1.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \return A Replica3 instance
	Replica3 *GetReplicaAtIndex(unsigned index, WorldId worldId = 0) const;

	/// \brief Returns the number of connections
	/// \details Returns the number of connections added with ReplicaManager3::PushConnection(), minus the number removed with ReplicaManager3::PopConnection()
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \return The number of registered connections
	unsigned int GetConnectionCount(WorldId worldId = 0) const;

	/// \brief Returns a connection pointer previously added with PushConnection()
	/// \param[in] index An index, from 0 to GetConnectionCount()-1.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \return A Connection_RM3 pointer
	Connection_RM3 *GetConnectionAtIndex(unsigned index, WorldId worldId = 0) const;

	/// \brief Returns a connection pointer previously added with PushConnection()
	/// \param[in] sa The system address of the connection to return
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \return A Connection_RM3 pointer, or 0 if not found
	Connection_RM3 *GetConnectionBySystemAddress(const SystemAddress &sa, WorldId worldId = 0) const;

	/// \brief Returns a connection pointer previously added with PushConnection.()
	/// \param[in] guid The guid of the connection to return
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \return A Connection_RM3 pointer, or 0 if not found
	Connection_RM3 *GetConnectionByGUID(RakNetGUID guid, WorldId worldId = 0) const;

	/// \brief Return the connections (observers) currently in a given virtual world.
	/// \details Recipient-filter helper for scoping non-replica traffic (chat, RPC,
	/// raw Send) by virtual world. See virtual_world.h for the dimension model.
	/// \param[in] virtualWorld The virtual world to match. See SetPlayerVirtualWorld() and Connection_RM3::SetVirtualWorld()
	/// \param[out] connectionsOut Populated with the matching connections (cleared first)
	/// \param[in] includeGlobal If true, also include observers in VIRTUAL_WORLD_GLOBAL
	/// \param[in] worldId Which RM3 world to look in. World 0 by default. See AddWorld()
	void GetConnectionsInVirtualWorld(VirtualWorldId virtualWorld, std::vector<Connection_RM3 *> &connectionsOut, bool includeGlobal = true, WorldId worldId = 0) const;

	/// \brief Return the guids of the connections (observers) currently in a given virtual world.
	/// \details Same as GetConnectionsInVirtualWorld() but returns guids, convenient for addressing RakPeerInterface::Send().
	/// \param[in] virtualWorld The virtual world to match
	/// \param[out] guidsOut Populated with the matching guids (cleared first)
	/// \param[in] includeGlobal If true, also include observers in VIRTUAL_WORLD_GLOBAL
	/// \param[in] worldId Which RM3 world to look in. World 0 by default. See AddWorld()
	void GetGuidsInVirtualWorld(VirtualWorldId virtualWorld, std::vector<RakNetGUID> &guidsOut, bool includeGlobal = true, WorldId worldId = 0) const;

	/// \brief Convenience to move a player to a virtual world: sets both the observer's
	/// virtual world (what they see) and their avatar entity's virtual world (how others see them).
	/// \details RM3 spawns the new world in and the old world out automatically on the next Update()
	/// (in the default construction mode). \a avatar may be 0 if the player has no avatar entity yet.
	/// \param[in] connection The player's connection (observer side)
	/// \param[in] avatar The player's avatar entity, or 0
	/// \param[in] virtualWorld The virtual world to move them to
	void SetPlayerVirtualWorld(Connection_RM3 *connection, VirtualWorldReplica3 *avatar, VirtualWorldId virtualWorld);

	/// \param[in] Default ordering channel to use for object creation, destruction, and serializations
	void SetDefaultOrderingChannel(char def);

	/// \param[in] Default packet priority to use for object creation, destruction, and serializations
	void SetDefaultPacketPriority(MafiaNet::Priority def);

	/// \param[in] Default packet reliability to use for object creation, destruction, and serializations
	void SetDefaultPacketReliability(MafiaNet::Reliability def);

	/// \details Every \a intervalMS milliseconds, Connection_RM3::OnAutoserializeInterval() will be called.<BR>
	/// Defaults to 30.<BR>
	/// Pass with <0 to disable. Pass 0 to Serialize() every time RakPeer::Recieve() is called<BR>
	/// If you want to control the update interval with more granularity, use the return values from Replica3::Serialize().<BR>
	/// \param[in] intervalMS How frequently to autoserialize all objects. This controls the maximum number of game object updates per second.
	void SetAutoSerializeInterval(MafiaNet::Time intervalMS);

	/// \brief Serve connections on several threads during the serialize pass.
	/// \details Each connection's share of the pass is independent once every replica that broadcasts identically (Replica3::BroadcastsIdentically()) has been serialized, which Update() does first, on the calling thread. The connections are then handed to \a executor, and only the replicas that broadcast identically are served there: everything else is served afterwards on the calling thread, as without an executor.
	/// While the executor runs, Connection_RM3::SendSerializeIfChanged() and Connection_RM3::SendSerialize() (overrides included), and Replica3::QuerySerialization() and Replica3::OnSerializeTransmission() of those replicas, are called from its threads, several at once for different connections. None of them may call into this ReplicaManager3 (Reference(), Dereference(), PushConnection(), PopConnection(), BroadcastDestruction(), Update() ...) or touch another connection. The bitstreams, indicesToSend and sendParameters handed to SendSerialize() are shared by every connection receiving that replica: read them without changing them (take the bytes with GetData(); Read() from a stream or Write(&stream) moves its read offset). RakPeerInterface::Send() is thread-safe.
	/// Within one connection, its broadcasts are then sent ahead of its other replicas, and SerializeParameters::bitsWrittenSoFar starts again from 0 for those others. Connections that choose their own list (Connection_RM3::QuerySerializationList()) are served whole on the calling thread,
	/// except those of the built-in replication service (ReplicationManager), which are served whole on the executor while every replica of the world broadcasts identically: each one's list, ranking, budget and state, in the same order as on one thread. Their replicas are then serialized (Replica3::Serialize()) by the first worker to reach them, once per pass, several replicas at once, and their QuerySerialization() and OnSerializeTransmission() run there too; the same rules apply to all of them.
	/// That service also runs each connection's construction pass (AutoConstructByQuery(): its visible set, QueryConstruction(), QueryDestruction(), SerializeConstruction() and SerializeConstructionExisting()) on the executor, and the interest grid rebuilds the visible sets on it first, calling its audience predicate there. The bytes each connection is sent, their order and the statistics are those one thread would produce.
	/// Nothing runs on the executor in a world with fewer than two connections. A built-in connection's state pass stays on the calling thread when ReplicationManager::SetSerializationList() is set, when the connection has no schedule (no state budget, update interval or distance bands), or while a replica of the world does not broadcast identically; its construction pass stays there while a removal it queued is still waiting to be sent. Callbacks of a pass that stays on the calling thread run there, as without an executor.
	/// An exception a callback throws on the executor is rethrown from Update(), the first in connection order, once every worker has returned; what the other connections did that pass stands, and the next Update() runs normally. Like any ParallelFor(), the executor must have returned from every call before it returns or throws.
	/// \param[in] executor Not owned. 0, the default, serves every connection on the calling thread.
	void SetSerializeExecutor(RM3SerializeExecutor *executor);

	/// \internal Changes whenever a replica is dereferenced or a connection popped: whatever a serialize pass
	/// holds across a game callback is checked again when it moved.
	uint32_t GetMembershipGeneration(void) const { return membershipGeneration; }

	/// \internal Whether \a connection is still in the world. Compares pointers only, so it is safe to ask about
	/// a connection a game callback may have freed.
	bool HoldsConnection(const Connection_RM3 *connection, WorldId worldId) const;

	/// \brief Return the connections that we think have an instance of the specified Replica3 instance
	/// \details This can be wrong, for example if that system locally deleted the outside the scope of ReplicaManager3, if QueryRemoteConstruction() returned false, or if DeserializeConstruction() returned false.
	/// \param[in] replica The replica to check against.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	/// \param[out] connectionsThatHaveConstructedThisReplica Populated with connection instances that we believe have \a replica allocated
	void GetConnectionsThatHaveReplicaConstructed(Replica3 *replica, std::vector<Connection_RM3 *> &connectionsThatHaveConstructedThisReplica, WorldId worldId = 0);


	/// \brief ReplicaManager3 can support multiple worlds, where each world has a separate NetworkIDManager, list of connections, replicas, etc
	/// A world with id 0 is created automatically. If you want multiple worlds, use this function, and ReplicaManager3::SetNetworkIDManager() to have a different NetworkIDManager instance per world
	/// \param[in] worldId A unique identifier for this world. User-defined
	void AddWorld(WorldId worldId);

	/// \brief Deallocate a world added with AddWorld, or the default world with id 0
	/// Deallocating a world will also stop tracking and updating all connections and replicas associated with that world.
	/// \param[in] worldId A \a worldId value previously added with AddWorld()
	void RemoveWorld(WorldId worldId);

	/// \brief Get one of the WorldId values added with AddWorld()
	/// \details WorldId 0 is created by default. Worlds will not necessarily be in the order added with AddWorld(). Edit RemoveWorld() changing RemoveAtIndexFast() to RemoveAtIndex() to preserve order.
	/// \param[in] index A value between 0 and GetWorldCount()-1
	/// \return One of the WorldId values added with AddWorld()
	WorldId GetWorldIdAtIndex(unsigned int index);

	/// \brief Returns the number of world id specifiers in memory, added with AddWorld() and removed with RemoveWorld()
	/// \return The number of worlds added
	unsigned int GetWorldCount(void) const;

	/// \details Sets the networkIDManager instance that the manager uses.<BR>
	/// Uses whatever instance is attached to RakPeerInterface if unset.<BR>
	/// To support multiple worlds, you should set it to a different manager for each world
	/// \param[in] _networkIDManager The externally allocated NetworkIDManager instance for this world.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void SetNetworkIDManager(NetworkIDManager *_networkIDManager, WorldId worldId = 0);

	/// Returns what was passed to SetNetworkIDManager(), or the instance on RakPeerInterface if unset.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	NetworkIDManager *GetNetworkIDManager(WorldId worldId = 0) const;

	/// \details Send a network command to destroy one or more Replica3 instances
	/// Usually you won't need this, but use Replica3::BroadcastDestruction() instead.
	/// The objects are unaffected locally
	/// \param[in] replicaList List of Replica3 objects to tell other systems to destroy.
	/// \param[in] exclusionAddress Which system to not send to. UNASSIGNED_SYSTEM_ADDRESS to send to all.
	/// \param[in] worldId Used for multiple worlds. World 0 is created automatically by default. See AddWorld()
	void BroadcastDestructionList(std::vector<Replica3 *> &replicaListSource, const SystemAddress &exclusionAddress, WorldId worldId = 0);

	/// \internal
	/// \details Tell other systems that have this replica to destroy this replica.<BR>
	/// You shouldn't need to call this, as it happens in the Replica3 destructor
	void BroadcastDestruction(Replica3 *replica, const SystemAddress &exclusionAddress);

	/// \internal
	/// \details Frees internal lists.<BR>
	/// \param[in] deleteWorlds True to also delete the worlds added with AddWorld()
	/// Externally allocated pointers are not deallocated
	void Clear(bool deleteWorlds = false);

	/// \internal
	PRO GetDefaultSendParameters(void) const;

	/// Call interfaces, send data
	/// \details One thread may run Update() while another is inside RakPeerInterface::Receive(), which is where the peer handles what connections send and where they open and close. Five locks make that safe, always taken in this order:
	/// <OL>
	/// <LI>The world (WorldGuard), held for the whole of Update() and by everything that changes which connections and replicas exist or what a connection holds, with every callback those make: PushConnection(), PopConnection(), AutoCreateConnectionList(), Reference(), Dereference(), DereferenceList(), BroadcastDestruction() and BroadcastDestructionList() (Replica3::BroadcastDestruction() included), Clear(), AddWorld(), RemoveWorld(), Replica3::SetNetworkID() and Replica3::SetNetworkIDManager() on a referenced replica, the destructor of a referenced replica, a WorldGuard, an incoming construction or destruction message, and the peer shutting down. Nothing else in this class takes it.
	/// <LI>One lock per connection, held while Update() serves that connection (its construction queries and its serialize pass) and while a state, download or validation message from it is handled, Replica3::Deserialize() included. So Deserialize() from a connection never runs at the same time as a Serialize() made for that same connection, and waits for nothing else in the pass.
	/// <LI>The replica set, held shared by the receive thread from the moment it looks up the replica a state message names until that replica's Deserialize() returns, and exclusively, for an instant and with the world, by whatever changes the NetworkIDManager's table or takes a replica out: Reference(), Dereference(), the destructor of a referenced Replica3 and its SetNetworkID() and SetNetworkIDManager(). So Dereference() returns only once no Deserialize() of that replica is running, with the replica out of the table: none starts afterwards and no lookup passes over it, and a replica can be dereferenced, then deleted, on one thread while another receives state. Nothing waits for the world or for a connection's lock while it holds it.
	/// <LI>The list lock, around each edit and lookup of the connection and replica lists, never across a callback.
	/// <LI>One more per connection, around each edit of the list of replicas it has constructed and each lookup in it made without the world: Connection_RM3::HasReplicaConstructed(), Connection_RM3::GetConstructedReplicas() and GetConnectionsThatHaveReplicaConstructed(). Never across a callback.
	/// </OL>
	/// A replica is still serialized to one connection while another connection's state is deserialized into it, and a replica that broadcasts identically is serialized once for every connection, under no connection's lock: with two threads, a replica guards its own state unless a single connection both sends and is sent it.
	/// A replica that is deleted while still referenced is only dereferenced by ~Replica3(), after its derived class's destructor has run and with the receive thread still able to reach it: with two threads, call Dereference() before deleting it. An object given this manager's NetworkIDManager without being referenced here changes that table under no lock of this class: leave that to Reference().
	/// Replica3::Deserialize(), Connection_RM3::DeserializeOnDownloadStarted() and Connection_RM3::DeserializeOnDownloadComplete() are called holding the sender's lock but not the world. While another thread may be running Update(), they must not call what takes the world (the list above, or deleting a replica): Update() would be waiting for the connection they hold. Update() does nothing when it is called, directly or through RakPeerInterface::Receive(), from a callback made under a connection's lock (while one of its messages is handled, or while it is pushed or popped): the next call covers it.
	/// The queries do not take the world, so a Deserialize() may call them: the getters of connections and replicas, GetConnectionsThatHaveReplicaConstructed(), Connection_RM3::HasReplicaConstructed() and Connection_RM3::GetConstructedReplicas(). A pointer they return is good for as long as the caller keeps that connection from being popped or that replica from being dereferenced: inside a callback of Update(), under a WorldGuard, or, for the sender of the message being handled, until its callback returns.
	virtual void Update(void);
	Time GetSimulationTick() const { return simulationTick; }

	/// \brief Holds the world of a ReplicaManager3 for a scope: its connections and replicas stay as they are, for any thread.
	/// \details While one exists no other thread starts Update(), pushes or pops a connection, or references or dereferences a replica, so its owner can walk the connections and read their replica lists, as after a pass. The thread holding one may hold more, and may call Update() and everything else on the manager. State from a connection still arrives meanwhile (see Update()).
	/// While holding one, do not:
	/// <UL>
	/// <LI>wait for the thread that calls RakPeerInterface::Receive() (joining it, or taking a lock it holds across Receive()): a connection opening or closing, or a construction message, has it waiting for the world;
	/// <LI>have taken it under a lock that a Replica3::Deserialize() takes: the world comes first, then the connection, then the replica's own;
	/// <LI>keep it across anything slow: no connection opens or closes until it is gone;
	/// <LI>let it outlive the manager.
	/// </UL>
	class RAK_DLL_EXPORT WorldGuard
	{
	public:
		explicit WorldGuard(ReplicaManager3 &replicaManager);
		~WorldGuard();
		WorldGuard(const WorldGuard &) = delete;
		WorldGuard &operator=(const WorldGuard &) = delete;

	private:
		ReplicaManager3 &replicaManager;
	};

	/// \internal
	struct RM3World
	{
		RM3World();
		void Clear(ReplicaManager3 *replicaManager3);

		std::vector<Connection_RM3 *> connectionList;
		/// Every entry of connectionList by GUID, edited with it under the list lock. The list keeps the order; this makes a lookup by GUID constant time.
		std::unordered_map<uint64_t, Connection_RM3 *> connectionsByGuid;
		std::vector<Replica3 *> userReplicaList;
		WorldId worldId;
		NetworkIDManager *networkIDManager;
	};

protected:
	Time simulationTick = 0;
	/// \brief Deliver state while holding the sender and replica lifetime locks.
	/// \details Holds the sender's lock for its scope, and never the world: the state waits only while Update() serves that same connection (see Update()). Each Deserialize() holds the replica set from the lookup of the replica until its Replica3::Deserialize() returns, so a replica dereferenced on another thread is either delivered to in full or not at all.
	/// What Replica3::Deserialize() must not do under a connection's lock applies here unchanged. Make one per message, on the stack, and let it go before the message is handed on.
	class RAK_DLL_EXPORT StateDelivery
	{
	public:
		/// \param[in] sender The connection the message came from (Packet::guid).
		StateDelivery(ReplicaManager3 &replicaManager, RakNetGUID sender, WorldId worldId = 0);
		~StateDelivery();
		StateDelivery(const StateDelivery &) = delete;
		StateDelivery &operator=(const StateDelivery &) = delete;

		/// The sender's connection, or 0 when it is not in that world: nothing is delivered then.
		Connection_RM3 *GetConnection() const;

		/// Calls Replica3::Deserialize() on the replica of that id, with DeserializeParameters::sourceConnection set to the sender.
		/// \return false, having called nothing, if there is no sender, or no replica of that id referenced by this manager.
		bool Deserialize(NetworkID networkId, DeserializeParameters *parameters, uint32_t referenceIndex = UINT32_MAX);

	private:
		ReplicaManager3 &replicaManager;
		Connection_RM3 *connection;
		RM3ConnectionLock *lock;
		NetworkIDManager *networkIDManager;
	};

	bool HoldsConnectionLock() const;
	virtual void OnFinalDereference(Replica3 &) {}
	/// \internal Around the construction pass of the connections whose Connection_RM3::ConstructsInParallel() is true, which runs on the executor: called before it on the thread
	/// running Update(), with those connections in list order, and after it, once the executor has returned.
	virtual void BeginParallelConstruction(const std::vector<Connection_RM3 *> &connections, RM3SerializeExecutor &executor)
	{
		(void) connections;
		(void) executor;
	}
	virtual void EndParallelConstruction(const std::vector<Connection_RM3 *> &connections) { (void) connections; }

	/// \internal Serve each connection's construction pass and its share of the serialize pass on one Update() in every \a passes, about connectionCount / passes connections per
	/// Update(). Each connection keeps a phase in [0, passes): a new one takes the phase that serves the fewest connections, the soonest of those on a tie, so its first construction
	/// pass comes within \a passes Update() calls; leaving connections free their phase without moving the others. Construction passes count Update() calls and serialize passes count
	/// the serialize passes SetAutoSerializeInterval() lets through, each in its own count. 0 is 1, the default: every connection on every pass. Takes effect at the next Update(),
	/// which then spreads the connections over the phases again. Only correct for connections that keep their own change baselines (Connection_RM3::independentStateCache): a
	/// connection served on another pass would otherwise miss a change a replica broadcast to the others.
	void SetSendInterval(unsigned int passes);
	unsigned int GetSendInterval(void) const { return requestedSendInterval; }
	/// \internal Called at the start of the Update() that applies a new send interval, before any connection is served with it.
	virtual void OnSendIntervalApplied(unsigned int passes) { (void) passes; }


	MafiaNet::Connection_RM3 *PopConnection(unsigned int index, WorldId worldId);
	unsigned int ReferenceInternal(MafiaNet::Replica3 *replica3, WorldId worldId);

	PRO defaultSendParameters;
	MafiaNet::Time autoSerializeInterval;
	MafiaNet::Time lastAutoSerializeOccurance;
	bool autoCreateConnections, autoDestroyConnections;
	// Set on the first call to ReferenceInternal(), and should never be changed after that
	// Used to lookup in Replica3LSRComp. I don't want to rely on GetNetworkID() in case it changes at runtime
	uint32_t nextReferenceIndex;

	// For O(1) lookup. One slot per WorldId value: an id read off the wire indexes it before it is checked.
	RM3World *worldsArray[256];
	// For fast traversal
	std::vector<RM3World *> worldsList;

private:
	friend class ReplicationManager;
	RakPeerInterface *rakPeerInterface = nullptr;
	// #med - reconsider visibility here --- should be properly encapsulated so to not allow access to worldsList by derived classes (which could bypass the mutex)
	// The list lock: around every edit of worldsList, worldsArray and a world's connectionList and userReplicaList,
	// which also needs worldMutex, and around every read of them made without worldMutex. Never held across a callback.
	mutable SimpleMutex m_WorldListMutex;
	// The world; see Update(). Taken before a connection's lock, which is taken before replicaSetMutex, which is
	// taken before m_WorldListMutex.
	std::recursive_mutex worldMutex;
	// The replica set; see Update(). Shared while a state message is delivered. Exclusive, with worldMutex, around
	// every change to a NetworkIDManager's table made through this manager and around a replica leaving the set:
	// the table is read under either.
	std::shared_mutex replicaSetMutex;
	// Hold replicaSetMutex for a scope, unless the thread is already inside one for this manager.
	class ReplicaSetDelivery;
	class ReplicaSetChange;

	// A connection's lock, taken. The caller holds worldMutex, or the pass does while it waits for its workers.
	RM3ConnectionLock *LockConnection(Connection_RM3 *connection) const;
	// The connection a packet came from, with its lock taken into \a lock, or 0 and no lock if it is not in the world.
	Connection_RM3 *LockConnectionByGUID(RakNetGUID guid, WorldId worldId, RM3ConnectionLock *&lock) const;
	// Whether \a connection is the one the world holds under \a guid. Constant time, and compares pointers only.
	bool HoldsConnectionByGuid(const Connection_RM3 *connection, RakNetGUID guid, WorldId worldId) const;

	// The serialize pass of one world, connection by connection on this thread.
	void SerializeConnections(RM3World *world, WorldId worldId, MafiaNet::Time time);
	// The same pass with the replicas that broadcast identically served across serializeExecutor.
	void SerializeConnectionsParallel(RM3World *world, WorldId worldId, MafiaNet::Time time);
	// Serializes a replica that broadcasts identically once for the current pass; see Replica3::BroadcastsIdentically().
	void PrepareBroadcast(Replica3 *replica, MafiaNet::Time time);
	// Bodies are shared for one world pass. Each connection writes its own wire header.
	struct BroadcastBody
	{
		size_t offset;
		BitSize_t bits;
		PRO pro;
		std::array<BitSize_t, RM3_NUM_OUTPUT_BITSTREAM_CHANNELS> channelBits;
		bool primaryOnly, last;
	};
	bool shareBroadcastBodies = false;
	std::vector<BroadcastBody> broadcastBodies;
	std::vector<unsigned char> broadcastBytes;
	void CacheBroadcastBodies(Replica3 &replica);
	// One connection's prepared broadcasts, from serializeExecutor's threads.
	static void ServePreparedBroadcasts(void *context, unsigned int index);
	// The construction pass with the connections that ConstructsInParallel() run across serializeExecutor.
	void ConstructConnectionsParallel(RM3World *world, WorldId worldId);
	static void ConstructInParallel(void *context, unsigned int index);
	// One connection's own list (Connection_RM3::SerializesOwnListInParallel()), whole, from serializeExecutor's threads.
	static void ServeOwnListInParallel(void *context, unsigned int index);
	// While workers serve own lists, each broadcast is prepared by the first one to reach it (PrepareBroadcastOnce),
	// under one of broadcastLocks, and encoded per connection: nothing appends to the shared bodies meanwhile.
	bool lazyBroadcasts = false;
	void PrepareBroadcastOnce(Replica3 &replica, MafiaNet::Time time);
	std::array<std::mutex, 64> broadcastLocks;
	std::vector<Connection_RM3 *> parallelConstructions;
	std::vector<std::vector<Replica3 *>> ownLists;
	// Counts Update() calls that construct with an executor, so a connection can tell it was set aside for this one.
	uint32_t constructPass = 0;
	// SetSendInterval(): the interval in effect and the one asked for, applied at the start of the next Update().
	unsigned int sendInterval = 1, requestedSendInterval = 1;
	// Update() calls and serialize passes so far; a connection is served when its phase is the count modulo sendInterval.
	uint64_t constructRound = 0, serializeRound = 0;
	bool ServedThisRound(const Connection_RM3 &connection, uint64_t round) const;
	// Gives every connection of every world a phase, in list order, starting with the one the next Update() serves.
	void ApplySendInterval();
	// The phase for a connection joining \a world: the least loaded, the soonest served of those.
	unsigned int ChooseSendPhase(const RM3World &world) const;

	RM3SerializeExecutor *serializeExecutor;
	uint32_t membershipGeneration;
	// Set for the length of Update(), which a game callback inside it must not start again. Under worldMutex.
	bool inUpdate;
	// Counts serialize passes, so a replica can tell whether it was prepared for this one. Never 0 inside a pass.
	uint32_t serializePass;
	bool inSerializePass;
	std::vector<Connection_RM3 *> parallelConnections;

	friend class Connection_RM3;
	friend class Replica3;
};

/// \ingroup REPLICA_MANAGER_GROUP3
struct LastSerializationResultBS
{
	MafiaNet::BitStream bitStream[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];
	bool indicesToSend[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];
};

/// Represents the serialized data for an object the last time it was sent. Used by Connection_RM3::OnAutoserializeInterval() and Connection_RM3::SendSerializeIfChanged()
/// \ingroup REPLICA_MANAGER_GROUP3
struct LastSerializationResult
{
	LastSerializationResult();
	~LastSerializationResult();

	/// The replica instance we serialized
	/// \note replica MUST be the first member of this struct because I cast from replica to LastSerializationResult in Update()
	MafiaNet::Replica3 *replica;
	//bool neverSerialize;
	//	bool isConstructed;
	MafiaNet::Time whenLastSerialized;

	void AllocBS(void);
	LastSerializationResultBS *lastSerializationResultBS;

	/// \internal The serialize pass that last served this record, so a pass picking up again after a game
	/// callback changed the lists does not serve it twice.
	uint32_t servedPass;
	/// \internal Identifies this use of a connection's record slot across callbacks that can recycle it.
	uint32_t allocationNumber = 0;
	uint64_t broadcastRevision = 0;
};

/// Parameters passed to Replica3::Serialize()
/// \ingroup REPLICA_MANAGER_GROUP3
struct SerializeParameters
{
	/// Write your output for serialization here
	/// If nothing is written, the serialization will not occur
	/// Write to any or all of the NUM_OUTPUT_BITSTREAM_CHANNELS channels available. Channels can hold independent data
	MafiaNet::BitStream outputBitstream[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];

	/// Last bitstream we sent for this replica to this system.
	/// Read, but DO NOT MODIFY
	MafiaNet::BitStream *lastSentBitstream[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];

	/// Set to non-zero to transmit a timestamp with this message.
	/// Defaults to 0
	/// Use MafiaNet::GetTime() for this
	MafiaNet::Time messageTimestamp;

	/// Passed to RakPeerInterface::Send(). Defaults to ReplicaManager3::SetDefaultPacketPriority().
	/// Passed to RakPeerInterface::Send(). Defaults to ReplicaManager3::SetDefaultPacketReliability().
	/// Passed to RakPeerInterface::Send(). Defaults to ReplicaManager3::SetDefaultOrderingChannel().
	PRO pro[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];

	/// Passed to RakPeerInterface::Send().
	MafiaNet::Connection_RM3 *destinationConnection;

	/// For prior serializations this tick, for the same connection, how many bits have we written so far?
	/// Use this to limit how many objects you send to update per-tick if desired
	BitSize_t bitsWrittenSoFar;

	/// When this object was last serialized to the connection
	/// 0 means never
	MafiaNet::Time whenLastSerialized;

	/// Current time, in milliseconds.
	/// curTime - whenLastSerialized is how long it has been since this object was last sent
	MafiaNet::Time curTime;
};

/// \ingroup REPLICA_MANAGER_GROUP3
struct DeserializeParameters
{
	MafiaNet::BitStream serializationBitstream[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];
	bool bitstreamWrittenTo[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS];
	MafiaNet::Time timeStamp;
	MafiaNet::Connection_RM3 *sourceConnection;
};

/// \ingroup REPLICA_MANAGER_GROUP3
enum SendSerializeIfChangedResult
{
	SSICR_SENT_DATA,
	SSICR_DID_NOT_SEND_DATA,
	SSICR_NEVER_SERIALIZE,
};

/// \brief Each remote system is represented by Connection_RM3. Used to allocate Replica3 and track which instances have been allocated
/// \ingroup REPLICA_MANAGER_GROUP3
class RAK_DLL_EXPORT Connection_RM3
{
public:
	Connection_RM3(const SystemAddress &_systemAddress, RakNetGUID _guid);
	virtual ~Connection_RM3();


	/// \brief Get list of all replicas that are constructed for this connection
	/// \param[out] objectsTheyDoHave Destination list. Returned in sorted ascending order, sorted on the value of the Replica3 pointer.
	virtual void GetConstructedReplicas(std::vector<Replica3 *> &objectsTheyDoHave);

	/// Returns true if we think this remote connection has this replica constructed
	/// \param[in] replica3 Which replica we are querying
	/// \return True if constructed, false othewise
	bool HasReplicaConstructed(MafiaNet::Replica3 *replica);


	/// \return The system address passed to the constructor of this object
	SystemAddress GetSystemAddress(void) const { return systemAddress; }

	/// \return Returns the RakNetGUID passed to the constructor of this object
	RakNetGUID GetRakNetGUID(void) const { return guid; }

	/// \brief Set the virtual world (dimension) this observer perceives.
	/// \details Entities (VirtualWorldReplica3) are only constructed/serialized to this
	/// connection when they share this virtual world (or either side is VIRTUAL_WORLD_GLOBAL).
	/// See virtual_world.h and ReplicaManager3::SetPlayerVirtualWorld().
	void SetVirtualWorld(VirtualWorldId vw) { virtualWorld = vw; }

	/// \return The virtual world this observer perceives. Defaults to VIRTUAL_WORLD_DEFAULT.
	VirtualWorldId GetVirtualWorld(void) const { return virtualWorld; }


	/// List of enumerations for how to get the list of valid objects for other systems
	enum ConstructionMode
	{
		/// For every object that does not exist on the remote system, call Replica3::QueryConstruction() every tick.
		/// Do not call Replica3::QueryDestruction()
		/// Do not call Connection_RM3::QueryReplicaList()
		QUERY_REPLICA_FOR_CONSTRUCTION,

		/// For every object that does not exist on the remote system, call Replica3::QueryConstruction() every tick. Based on the call, the object may be sent to the other system.
		/// For every object that does exist on the remote system, call Replica3::QueryDestruction() every tick. Based on the call, the object may be deleted on the other system.
		/// Do not call Connection_RM3::QueryReplicaList()
		QUERY_REPLICA_FOR_CONSTRUCTION_AND_DESTRUCTION,

		/// Do not call Replica3::QueryConstruction() or Replica3::QueryDestruction()
		/// Call Connection_RM3::QueryReplicaList() to determine which objects exist on remote systems
		/// This can be faster than QUERY_REPLICA_FOR_CONSTRUCTION and QUERY_REPLICA_FOR_CONSTRUCTION_AND_DESTRUCTION for large worlds
		/// See grid_sectorizer.h under /Source for code that can help with this
		QUERY_CONNECTION_FOR_REPLICA_LIST
	};


	/// \brief Queries how to get the list of objects that exist on remote systems
	/// \details The default of calling QueryConstruction for every known object is easy to use, but not efficient, especially for large worlds where many objects are outside of the player's circle of influence.<BR>
	/// QueryDestruction is also not necessarily useful or efficient, as object destruction tends to happen in known cases, and can be accomplished by calling Replica3::BroadcastDestruction()
	/// QueryConstructionMode() allows you to specify more efficient algorithms than the default when overriden.
	/// \return How to get the list of objects that exist on the remote system. You should always return the same value for a given connection
	virtual ConstructionMode QueryConstructionMode(void) const { return QUERY_REPLICA_FOR_CONSTRUCTION_AND_DESTRUCTION; }

	/// \brief Callback used when QueryConstructionMode() returns QUERY_CONNECTION_FOR_REPLICA_LIST
	/// \details This advantage of this callback is if that there are many objects that a particular connection does not have, then we do not have to iterate through those
	/// objects calling QueryConstruction() for each of them.<BR>
	///<BR>
	/// See GridSectorizer in the Source directory as a method to find all objects within a certain radius in a fast way.<BR>
	///<BR>
	/// \param[out] newReplicasToCreate Anything in this list will be created on the remote system
	/// \param[out] existingReplicasToDestroy Anything in this list will be destroyed on the remote system
	virtual void QueryReplicaList(
	    std::vector<Replica3 *> &newReplicasToCreate,
	    std::vector<Replica3 *> &existingReplicasToDestroy)
	{
		(void) newReplicasToCreate;
		(void) existingReplicasToDestroy;
	}

	/// \brief Override which replicas to serialize and in what order for a connection for a ReplicaManager3::Update() cycle
	/// \details By default, Connection_RM3 will iterate through queryToSerializeReplicaList and call QuerySerialization() on each Replica in that list
	/// queryToSerializeReplicaList is populated in the order in which ReplicaManager3::Reference() is called for those objects.
	/// If you write to to \a replicasToSerialize and return true, you can control in what order and for which replicas to call QuerySerialization()
	/// Example use case:
	/// We have more data to send then the bandwidth supports, so want to prioritize sends. For example enemies shooting are more important than animation effects
	/// When QuerySerializationList(), sort objects by priority, and write the list to \a replicasToSerialize, optionally skipping objects with a lower serialization frequency
	/// If you hit your bandwidth limit when checking SerializeParameters::bitsWrittenSoFar, you can return RM3SR_DO_NOT_SERIALIZE for all remaining items
	/// \note Only replicas written to replicasToSerialize are transmitted. Even if you returned RM3SR_SERIALIZED_ALWAYS a prior ReplicaManager3::Update() cycle, the replica will not be transmitted if it is not in replicasToSerialize
	/// \note If you do not know what objects are candidates for serialization, you can use queryToSerializeReplicaList as a source for your filtering or sorting operations
	/// \param[in] replicasToSerialize List of replicas to call QuerySerialization() on
	/// \return Return true to use replicasToSerialize (replicasToSerialize may be empty if desired). Otherwise return false.
	virtual bool QuerySerializationList(std::vector<Replica3 *> &replicasToSerialize)
	{
		(void) replicasToSerialize;
		return false;
	}

	/// \internal This is used internally - however, you can also call it manually to send a data update for a remote replica.<BR>
	/// \brief Sends over a serialization update for \a replica.<BR>
	/// NetworkID::GetNetworkID() is written automatically, serializationData is the object data.<BR>
	/// \param[in] replica Which replica to serialize
	/// \param[in] serializationData Serialized object data
	/// \param[in] timestamp 0 means no timestamp. Otherwise message is prepended with ID_TIMESTAMP
	/// \param[in] sendParameters Parameters on how to send
	/// \param[in] rakPeer Instance of RakPeerInterface to send on
	/// \param[in] worldId Which world, see ReplicaManager3::AddWorld()
	/// \param[in] curTime The current time
	virtual SendSerializeIfChangedResult SendSerialize(MafiaNet::Replica3 *replica, bool indicesToSend[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS], MafiaNet::BitStream serializationData[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS], MafiaNet::Time timestamp, PRO sendParameters[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS], MafiaNet::RakPeerInterface *rakPeer, unsigned char worldId, MafiaNet::Time curTime);

	/// \internal
	/// \details Calls Connection_RM3::SendSerialize() if Replica3::Serialize() returns a different result than what is contained in \a lastSerializationResult.<BR>
	/// Used by autoserialization in Connection_RM3::OnAutoserializeInterval()
	/// \param[in] lsr Item in the queryToSerializeReplicaList
	/// \param[in] sp Controlling parameters over the serialization
	/// \param[in] rakPeer Instance of RakPeerInterface to send on
	/// \param[in] worldId Which world, see ReplicaManager3::AddWorld()
	/// \param[in] curTime The current time
	virtual SendSerializeIfChangedResult SendSerializeIfChanged(LastSerializationResult *lsr, SerializeParameters *sp, MafiaNet::RakPeerInterface *rakPeer, unsigned char worldId, ReplicaManager3 *replicaManager, MafiaNet::Time curTime);

	/// \internal
	/// \brief Given a list of objects that were created and destroyed, serialize and send them to another system.
	/// \param[in] newObjects Objects to serialize construction
	/// \param[in] deletedObjects Objects to serialize destruction
	/// \param[in] sendParameters Controlling parameters over the serialization
	/// \param[in] rakPeer Instance of RakPeerInterface to send on
	/// \param[in] worldId Which world, see ReplicaManager3::AddWorld()
	/// \param[in] replicaManager3 ReplicaManager3 instance
	virtual void SendConstruction(std::vector<Replica3 *> &newObjects, std::vector<Replica3 *> &deletedObjects, PRO sendParameters, MafiaNet::RakPeerInterface *rakPeer, unsigned char worldId, ReplicaManager3 *replicaManager3);

	/// \internal
	void SendRemoval(Replica3 &replica, bool destroyed, RakPeerInterface &peer);

	/// \internal
	void AutoConstructByQuery(ReplicaManager3 *replicaManager3, WorldId worldId);


	// Internal - does the other system have this connection too? Validated means we can now use it
	bool isValidated;
	// Internal - the serialize pass in which this connection was served its own QuerySerializationList.
	uint32_t ownSerializationListPass;
	// Internal - the serialize pass in which this connection's QuerySerializationList was asked, and in which
	// it was served, so a pass picking up again after a game callback changed the lists does neither twice.
	uint32_t listQueriedPass;
	uint32_t servedPass;
	// Internal - the construction pass (ReplicaManager3::constructPass) and serialize pass in which this connection
	// was set aside for the executor.
	uint32_t parallelConstructPass = 0;
	uint32_t parallelListPass = 0;
	// Internal - which Update() of every send interval serves this connection (ReplicaManager3::SetSendInterval()), in [0, interval).
	unsigned int sendPhase = 0;

	/// \internal Whether \a lsr is still one of this connection's records. Compares pointers only, so it is safe
	/// to ask about a record a game callback may have freed.
	bool HoldsRecord(const LastSerializationResult *lsr) const;

	static int Replica3LSRComp(Replica3 *const &replica3, LastSerializationResult *const &data);

	// Internal

protected:
	bool independentStateCache = false;
	uint64_t clientToken = 0, serverToken = 0, outgoingSnapshotContext = 0;
	virtual void ConstructionFailed(NetworkID) {}
	virtual void RecordScopeMessage(unsigned int, bool, bool) {}
	/// \internal With an executor (ReplicaManager3::SetSerializeExecutor()), whether AutoConstructByQuery() for this connection may run on its threads, several connections at
	/// once. Asked on the thread running Update(), with the connection locked. The connection's construction pass must then touch nothing shared but what it only reads.
	virtual bool ConstructsInParallel() { return false; }
	/// \internal With an executor, whether this connection's whole share of the serialize pass (QuerySerializationList(), then the replicas it lists) may run on its threads,
	/// several connections at once. Asked on the thread running Update(); QuerySerializationList() must then return true and call nothing that is not safe there.
	virtual bool SerializesOwnListInParallel() { return false; }
	/// \internal Called on the executor's thread after a share that SerializesOwnListInParallel() handed it.
	virtual void OnParallelSerializationDone() {}
	/// \internal Called on the thread running Update() for a serialize pass that the send interval (ReplicaManager3::SetSendInterval()) does not serve this connection.
	virtual void OnSendPassSkipped() {}
	virtual void TransmitState(Replica3 &object, BitStream &out, PRO pro, RakPeerInterface &peer);
	uint64_t nextVisit = 0, nextState = 0;
	std::map<NetworkID, uint64_t> outgoingVisits;
	// Existing-object arrivals for this construction pass; true requests a baseline.
	std::map<NetworkID, bool> existingArrivals;
	struct Removal
	{
		NetworkID id;
		uint64_t visit;
		bool destroyed;
	};
	std::deque<Removal> pendingRemovals;
	bool TryRemoval(const Removal &removal, RakPeerInterface &peer);
	SystemAddress systemAddress;
	RakNetGUID guid;

	// The virtual world (dimension) this observer perceives. See virtual_world.h.
	VirtualWorldId virtualWorld;

	/*
		Operations:

		Locally reference a new replica:
		Add to queryToConstructReplicaList for all objects

		Add all objects to queryToConstructReplicaList

		Download:
		Add to constructedReplicaList for connection that send the object to us
		Add to queryToSerializeReplicaList for connection that send the object to us
		Add to queryToConstructReplicaList for all other connections

		Never construct for this connection:
		Remove from queryToConstructReplicaList

		Construct to this connection
		Remove from queryToConstructReplicaList
		Add to constructedReplicaList for this connection
		Add to queryToSerializeReplicaList for this connection

		Serialize:
		Iterate through queryToSerializeReplicaList

		Never serialize for this connection
		Remove from queryToSerializeReplicaList

		Reference (this system has this object already)
		Remove from queryToConstructReplicaList
		Add to constructedReplicaList for this connection
		Add to queryToSerializeReplicaList for this connection

		Downloaded an existing object
		if replica is in queryToConstructReplicaList, OnConstructToThisConnection()
		else ignore

		Send destruction from query
		Remove from queryToDestructReplicaList
		Remove from queryToSerializeReplicaList
		Remove from constructedReplicaList
		Add to queryToConstructReplicaList

		Do not query destruction again
		Remove from queryToDestructReplicaList
	*/
	void OnLocalReference(Replica3 *replica3, ReplicaManager3 *replicaManager);
	void OnDereference(Replica3 *replica3, ReplicaManager3 *replicaManager);
	void OnNeverConstruct(unsigned int queryToConstructIdx, ReplicaManager3 *replicaManager);
	void OnConstructToThisConnection(unsigned int queryToConstructIdx, ReplicaManager3 *replicaManager);
	void OnConstructToThisConnection(Replica3 *replica, ReplicaManager3 *replicaManager);
	void OnNeverSerialize(LastSerializationResult *lsr, ReplicaManager3 *replicaManager);
	void OnReplicaAlreadyExists(unsigned int queryToConstructIdx, ReplicaManager3 *replicaManager);
	void OnSendDestructionFromQuery(unsigned int queryToDestructIdx, ReplicaManager3 *replicaManager);
	void OnDoNotQueryDestruction(unsigned int queryToDestructIdx, ReplicaManager3 *replicaManager);
	void ValidateLists(ReplicaManager3 *replicaManager) const;
	void SendSerializeHeader(MafiaNet::Replica3 *replica, MafiaNet::Time timestamp, MafiaNet::BitStream *bs, bool primaryOnly);

	// The list of objects that our local system and this remote system both have
	// Either we sent this object to them, or they sent this object to us
	// A given Replica can be either in queryToConstructReplicaList or constructedReplicaList but not both at the same time
	// Sorted by Replica3LSRComp (the replica's referenceIndex): the order replicas were first referenced
	// Edited through the On*() operations below, which keep the index HasReplicaConstructed() reads in step. A list
	// whose length a subclass changed directly is searched instead, until the two agree again.
	std::vector<LastSerializationResult *> constructedReplicaList;

	// Objects that we have, but this system does not, and we will query each tick to see if it should be sent to them
	// If we do send it to them, the replica is moved to constructedReplicaList
	// A given Replica can be either in queryToConstructReplicaList or constructedReplicaList but not both at the same time
	std::vector<LastSerializationResult *> queryToConstructReplicaList;

	// Objects that this system has constructed are added at the same time to queryToSerializeReplicaList
	// This list is used to serialize all objects that this system has to this connection
	std::vector<LastSerializationResult *> queryToSerializeReplicaList;

	// Worker result is valid only for this pass/world and the exact serialization membership.
	uint64_t serializationListRevision = 0;
	uint64_t restSummaryRevision = 0;
	uint32_t restSummaryPass = 0;
	uint32_t restSkippedPass = 0;
	WorldId restSummaryWorld = 0;
	bool restPending = true;

	// Objects that are constructed on this system are also queried if they should be destroyed to this system
	std::vector<LastSerializationResult *> queryToDestructReplicaList;

	// Working lists
	std::vector<Replica3 *> constructedReplicasCulled, destroyedReplicasCulled;

	friend class ReplicaManager3;

private:
	Connection_RM3()
	    : lock(0) {};
	Connection_RM3(const Connection_RM3 &) = delete;
	Connection_RM3 &operator=(const Connection_RM3 &) = delete;

	// See ReplicaManager3::Update(). Its own allocation: a holder may still have it when the connection is freed.
	RM3ConnectionLock *lock;

	// Never read: the mode is always obtained from QueryConstructionMode(). Kept so the
	// layout of this user-subclassed class does not change.
	[[maybe_unused]] ConstructionMode constructionMode;
};

/// \brief Return codes for Connection_RM3::GetConstructionState() and Replica3::QueryConstruction()
/// \details Indicates what state the object should be in for the remote system
/// \ingroup REPLICA_MANAGER_GROUP3
enum RM3ConstructionState
{
	/// This object should exist on the remote system. Send a construction message if necessary
	/// If the NetworkID is already in use, it will not do anything
	/// If it is not in use, it will create the object, and then call DeserializeConstruction
	RM3CS_SEND_CONSTRUCTION,

	/// This object should exist on the remote system.
	/// The other system already has the object, and the object will never be deleted.
	/// This is true of objects that are loaded with the level, for example.
	/// Treat it as if it existed, without sending a construction message.
	/// Will call Serialize() and SerializeConstructionExisting() to the object on the remote system
	RM3CS_ALREADY_EXISTS_REMOTELY,

	/// Same as RM3CS_ALREADY_EXISTS_REMOTELY but does not call SerializeConstructionExisting()
	RM3CS_ALREADY_EXISTS_REMOTELY_DO_NOT_CONSTRUCT,

	/// This object will never be sent to the target system
	/// This object will never be serialized from this system to the target system
	RM3CS_NEVER_CONSTRUCT,

	/// Don't do anything this tick. Will query again next tick
	RM3CS_NO_ACTION,

	/// Max enum
	RM3CS_MAX,
};

/// If this object already exists for this system, should it be removed?
/// \ingroup REPLICA_MANAGER_GROUP3
enum RM3DestructionState
{
	/// This object should not exist on the remote system. Send a destruction message if necessary.
	RM3DS_SEND_DESTRUCTION,

	/// This object will never be destroyed by a per-tick query. Don't call again
	RM3DS_DO_NOT_QUERY_DESTRUCTION,

	/// Don't do anything this tick. Will query again next tick
	RM3DS_NO_ACTION,

	/// Max enum
	RM3DS_MAX,
};

/// Return codes when constructing an object
/// \ingroup REPLICA_MANAGER_GROUP3
enum RM3SerializationResult
{
	/// This object serializes identically no matter who we send to
	/// We also send it to every connection (broadcast).
	/// Efficient for memory, speed, and bandwidth but only if the object is always broadcast identically.
	RM3SR_BROADCAST_IDENTICALLY,

	/// Same as RM3SR_BROADCAST_IDENTICALLY, but assume the object needs to be serialized, do not check with a memcmp
	/// Assume the object changed, and serialize it
	/// Use this if you know exactly when your object needs to change. Can be faster than RM3SR_BROADCAST_IDENTICALLY.
	/// An example of this is if every member variable has an accessor, changing a member sets a flag, and you check that flag in Replica3::QuerySerialization()
	/// The opposite of this is RM3SR_DO_NOT_SERIALIZE, in case the object did not change
	RM3SR_BROADCAST_IDENTICALLY_FORCE_SERIALIZATION,

	/// Either this object serializes differently depending on who we send to or we send it to some systems and not others.
	/// Inefficient for memory and speed, but efficient for bandwidth
	/// However, if you don't know what to return, return this
	RM3SR_SERIALIZED_UNIQUELY,

	/// Do not compare against last sent value. Just send even if the data is the same as the last tick
	/// If the data is always changing anyway, or you want to send unreliably, this is a good method of serialization
	/// Can send unique data per connection if desired. If same data is sent to all connections, use RM3SR_SERIALIZED_ALWAYS_IDENTICALLY for even better performance
	/// Efficient for memory and speed, but not necessarily bandwidth
	RM3SR_SERIALIZED_ALWAYS,

	/// \deprecated, use RM3SR_BROADCAST_IDENTICALLY_FORCE_SERIALIZATION
	RM3SR_SERIALIZED_ALWAYS_IDENTICALLY,

	/// Do not serialize this object this tick, for this connection. Will query again next autoserialize timer
	RM3SR_DO_NOT_SERIALIZE,

	/// Never serialize this object for this connection
	/// Useful for objects that are downloaded, and never change again
	/// Efficient
	RM3SR_NEVER_SERIALIZE_FOR_THIS_CONNECTION,

	/// Max enum
	RM3SR_MAX,
};

/// First pass at topology to see if an object should be serialized
/// \ingroup REPLICA_MANAGER_GROUP3
enum RM3QuerySerializationResult
{
	/// Call Serialize() to see if this object should be serializable for this connection
	RM3QSR_CALL_SERIALIZE,
	/// Do not call Serialize() this tick to see if this object should be serializable for this connection
	RM3QSR_DO_NOT_CALL_SERIALIZE,
	/// Never call Serialize() for this object and connection. This system will not serialize this object for this topology
	RM3QSR_NEVER_CALL_SERIALIZE,
	/// Max enum
	RM3QSR_MAX,
};

/// \ingroup REPLICA_MANAGER_GROUP3
enum RM3ActionOnPopConnection
{
	RM3AOPC_DO_NOTHING,
	RM3AOPC_DELETE_REPLICA,
	RM3AOPC_DELETE_REPLICA_AND_BROADCAST_DESTRUCTION,
	RM3AOPC_MAX,
};

/// \ingroup REPLICA_MANAGER_GROUP3
/// Used for Replica3::QueryConstruction_PeerToPeer() and Replica3::QuerySerialization_PeerToPeer() to describe how the object replicates between hosts
enum Replica3P2PMode
{
	/// The Replica3 instance is constructed and serialized by one system only.
	/// Example: Your avatar. No other player serializes or can create your avatar.
	R3P2PM_SINGLE_OWNER,
	/// The Replica3 instance is constructed and/or serialized by different systems
	/// This system is currently in charge of construction and/or serialization
	/// Example: A pickup. When an avatar holds it, that avatar controls it. When it is on the ground, the host controls it.
	R3P2PM_MULTI_OWNER_CURRENTLY_AUTHORITATIVE,
	/// The Replica3 instance is constructed and/or serialized by different systems
	/// Another system is in charge of construction and/or serialization, but this system may be in charge at a later time
	/// Example: A pickup held by another player. That player sends creation of that object to new connections, and serializes it until it is dropped.
	R3P2PM_MULTI_OWNER_NOT_CURRENTLY_AUTHORITATIVE,
	/// The Replica3 instance is a static object (already exists on the remote system).
	/// This system is currently in charge of construction and/or serialization
	R3P2PM_STATIC_OBJECT_CURRENTLY_AUTHORITATIVE,
	/// The Replica3 instance is a static object (already exists on the remote system).
	/// Another system is in charge of construction and/or serialization, but this system may be in charge at a later time
	R3P2PM_STATIC_OBJECT_NOT_CURRENTLY_AUTHORITATIVE,

};

/// \brief Base class for your replicated objects for the ReplicaManager3 system.
/// \details To use, derive your class, or a member of your class, from Replica3.<BR>
/// \ingroup REPLICA_MANAGER_GROUP3
class RAK_DLL_EXPORT Replica3 : public NetworkIDObject
{
public:
	Replica3();

	/// Before deleting a local instance of Replica3, call Replica3::BroadcastDestruction() for the deletion notification to go out on the network.
	/// It is not necessary to call ReplicaManager3::Dereference(), as this happens automatically in the destructor
	virtual ~Replica3();


	/// \brief Ask if this object, which does not exist on \a destinationConnection should (now) be sent to that system.
	/// \details If ReplicaManager3::QueryConstructionMode() returns QUERY_CONNECTION_FOR_REPLICA_LIST or QUERY_REPLICA_FOR_CONSTRUCTION_AND_DESTRUCTION (default),
	/// then QueyrConstruction() is called once per tick from ReplicaManager3::Update() to determine if an object should exist on a given system.<BR>
	/// Based on the return value, a network message may be sent to the other system to create the object.<BR>
	/// If QueryConstructionMode() is overriden to return QUERY_CONNECTION_FOR_REPLICA_LIST, this function is unused.<BR>
	/// \note Defaults are provided: QueryConstruction_PeerToPeer(), QueryConstruction_ServerConstruction(), QueryConstruction_ClientConstruction(). Return one of these functions for a working default for the relevant topology.
	/// \param[in] destinationConnection Which system we will send to
	/// \param[in] replicaManager3 Manager for this replica
	/// \return What action to take
	virtual RM3ConstructionState QueryConstruction(MafiaNet::Connection_RM3 *destinationConnection, ReplicaManager3 *replicaManager3) = 0;

	/// \brief Ask if this object, which does exist on \a destinationConnection should be removed from the remote system
	/// \details If ReplicaManager3::QueryConstructionMode() returns QUERY_REPLICA_FOR_CONSTRUCTION_AND_DESTRUCTION (default),
	/// then QueryDestruction() is called once per tick from ReplicaManager3::Update() to determine if an object that exists on a remote system should be destroyed for a given system.<BR>
	/// Based on the return value, a network message may be sent to the other system to destroy the object.<BR>
	/// Note that you can also destroy objects with BroadcastDestruction(), so this function is not useful unless you plan to delete objects for only a particular connection.<BR>
	/// If QueryConstructionMode() is overriden to return QUERY_CONNECTION_FOR_REPLICA_LIST, this function is unused.<BR>
	/// \param[in] destinationConnection Which system we will send to
	/// \param[in] replicaManager3 Manager for this replica
	/// \return What action to take. Only RM3CS_SEND_DESTRUCTION does anything at this time.
	virtual RM3DestructionState QueryDestruction(MafiaNet::Connection_RM3 *destinationConnection, ReplicaManager3 *replicaManager3)
	{
		(void) destinationConnection;
		(void) replicaManager3;
		return RM3DS_DO_NOT_QUERY_DESTRUCTION;
	}

	/// \brief We're about to call DeserializeConstruction() on this Replica3. If QueryRemoteConstruction() returns false, this object is deleted instead.
	/// \details By default, QueryRemoteConstruction_ServerConstruction() does not allow clients to create objects. The client will get Replica3::DeserializeConstructionRequestRejected().<BR>
	/// If you want the client to be able to potentially create objects for client/server, override accordingly.<BR>
	/// Other variants of QueryRemoteConstruction_* just return true.
	/// \note Defaults are provided: QueryRemoteConstruction_PeerToPeer(), QueryRemoteConstruction_ServerConstruction(), QueryRemoteConstruction_ClientConstruction(). Return one of these functions for a working default for the relevant topology.
	/// \param[in] sourceConnection Which system sent us the object creation request message.
	/// \return True to allow the object to pass onto DeserializeConstruction() (where it may also be rejected), false to immediately reject the remote construction request
	virtual bool QueryRemoteConstruction(MafiaNet::Connection_RM3 *sourceConnection) = 0;

	/// \brief We got a message from a connection to destroy this replica
	/// Return true to automatically relay the destruction message to all our other connections
	/// For a client in client/server, it does not matter what this funtion returns
	/// For a server in client/server, this should normally return true
	/// For a peer in peer to peer, you can normally return false since the original destroying peer would have told all other peers about the destruction
	/// If a system gets a destruction command for an object that was already destroyed, the destruction message is ignored
	virtual bool QueryRelayDestruction(Connection_RM3 *sourceConnection) const
	{
		(void) sourceConnection;
		return true;
	}

	/// \brief Write data to be sent only when the object is constructed on a remote system.
	/// \details SerializeConstruction is used to write out data that you need to create this object in the context of your game, such as health, score, name. Use it for data you only need to send when the object is created.<BR>
	/// After SerializeConstruction() is called, Serialize() will be called immediately thereafter. However, they are sent in different messages, so Serialize() may arrive a later frame than SerializeConstruction()
	/// For that reason, the object should be valid after a call to DeserializeConstruction() for at least a short time.<BR>
	/// \note The object's NetworkID and allocation id are handled by the system automatically, you do not need to write these values to \a constructionBitstream
	/// \param[out] constructionBitstream Destination bitstream to write your data to
	/// \param[in] destinationConnection System that will receive this network message.
	virtual void SerializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) = 0;

	/// \brief Read data written by Replica3::SerializeConstruction()
	/// \details Reads whatever data was written to \a constructionBitstream in Replica3::SerializeConstruction()
	/// \param[out] constructionBitstream Bitstream written to in Replica3::SerializeConstruction()
	/// \param[in] sourceConnection System that sent us this network message.
	/// \return true to accept construction of the object. false to reject, in which case the object will be deleted via Replica3::DeallocReplica()
	virtual bool DeserializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) = 0;

	/// Same as SerializeConstruction(), but for an object that already exists on the remote system.
	/// Used if you return RM3CS_ALREADY_EXISTS_REMOTELY from QueryConstruction
	virtual void SerializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection)
	{
		(void) constructionBitstream;
		(void) destinationConnection;
	};

	/// Same as DeserializeConstruction(), but for an object that already exists on the remote system.
	/// Used if you return RM3CS_ALREADY_EXISTS_REMOTELY from QueryConstruction
	virtual void DeserializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection)
	{
		(void) constructionBitstream;
		(void) sourceConnection;
	};

	/// \brief Write extra data to send with the object deletion event, if desired
	/// \details Replica3::SerializeDestruction() will be called to write any object destruction specific data you want to send with this event.
	/// \a destructionBitstream can be read in DeserializeDestruction()
	/// \param[out] destructionBitstream Bitstream for you to write to
	/// \param[in] destinationConnection System that will receive this network message.
	virtual void SerializeDestruction(MafiaNet::BitStream *destructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) = 0;

	/// \brief Read data written by Replica3::SerializeDestruction()
	/// \details Return true to delete the object. BroadcastDestruction() will be called automatically, followed by ReplicaManager3::Dereference.<BR>
	/// Return false to not delete it. If you delete it at a later point, you are responsible for calling BroadcastDestruction() yourself.
	virtual bool DeserializeDestruction(MafiaNet::BitStream *destructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) = 0;

	/// \brief The system is asking what to do with this replica when the connection is dropped
	/// \details Return QueryActionOnPopConnection_Client, QueryActionOnPopConnection_Server, or QueryActionOnPopConnection_PeerToPeer
	virtual MafiaNet::RM3ActionOnPopConnection QueryActionOnPopConnection(MafiaNet::Connection_RM3 *droppedConnection) const = 0;

	/// Notification called for each of our replicas when a connection is popped
	virtual void OnPoppedConnection(MafiaNet::Connection_RM3 *droppedConnection) { (void) droppedConnection; }

	/// \brief Override with {delete this;}
	/// \details
	/// <OL>
	/// <LI>Got a remote message to delete this object which passed DeserializeDestruction(), OR
	/// <LI>ReplicaManager3::SetAutoManageConnections() was called autoDestroy true (which is the default setting), and a remote system that owns this object disconnected) OR
	/// <\OL>
	/// <BR>
	/// Override with {delete this;} to actually delete the object (and any other processing you wish).<BR>
	/// If you don't want to delete the object, just do nothing, however, the system will not know this. You may wish to call Dereference() if the object should no longer be networked, but remain in memory. You are responsible for deleting it yoruself later.<BR>
	/// destructionBitstream may be 0 if the object was deleted locally
	virtual void DeallocReplica(MafiaNet::Connection_RM3 *sourceConnection) = 0;

	/// \brief Implement with QuerySerialization_ClientSerializable(), QuerySerialization_ServerSerializable(), or QuerySerialization_PeerToPeer()
	/// \details QuerySerialization() is a first pass query to check if a given object should serializable to a given system. The intent is that the user implements with one of the defaults for client, server, or peer to peer.<BR>
	/// Without this function, a careless implementation would serialize an object anytime it changed to all systems. This would give you feedback loops as the sender gets the same message back from the recipient it just sent to.<BR>
	/// If more than one system can serialize the same object then you will need to override to return true, and control the serialization result from Replica3::Serialize(). Be careful not to send back the same data to the system that just sent to you!
	/// \return True to allow calling Replica3::Serialize() for this connection, false to not call.
	virtual MafiaNet::RM3QuerySerializationResult QuerySerialization(MafiaNet::Connection_RM3 *destinationConnection) = 0;

	/// \brief Called for each replica owned by the user, once per Serialization tick, before Serialize() is called.
	/// If you want to do some kind of operation on the Replica objects that you own, just before Serialization(), then overload this function
	virtual void OnUserReplicaPreSerializeTick(void) {}

	/// \brief Serialize our class to a bitstream
	/// \details User should implement this function to write the contents of this class to SerializationParamters::serializationBitstream.<BR>
	/// If data only needs to be written once, you can write it to SerializeConstruction() instead for efficiency.<BR>
	/// Transmitted over the network if it changed from the last time we called Serialize().<BR>
	/// Called every time the time interval to ReplicaManager3::SetAutoSerializeInterval() elapses and ReplicaManager3::Update is subsequently called.
	/// \param[in/out] serializeParameters Parameters controlling the serialization, including destination bitstream to write to
	/// \return Whether to serialize, and if so, how to optimize the results
	virtual RM3SerializationResult Serialize(MafiaNet::SerializeParameters *serializeParameters) = 0;

	/// \brief Whether this replica writes the same bytes for every connection, every time.
	/// \details Return true, once and for all (it is read when the replica is referenced), when Serialize() only ever returns RM3SR_BROADCAST_IDENTICALLY, RM3SR_BROADCAST_IDENTICALLY_FORCE_SERIALIZATION or RM3SR_DO_NOT_SERIALIZE, and what it writes does not depend on the connection.
	/// ReplicaManager3 then calls Serialize() once per serialize pass, before any connection is served, with no destinationConnection and with whenLastSerialized being the last time this replica sent anything. Connections that hold the replica are only handed it when it has something to send, and with ReplicaManager3::SetSerializeExecutor() they are served in parallel.
	/// Construction is unchanged: a connection the replica is constructed on is still sent a first Serialize() of its own, with that destinationConnection and whenLastSerialized 0, on the thread running Update().
	/// Defaults to false: Serialize() is called per connection, as the pass reaches each.
	virtual bool BroadcastsIdentically(void) const { return false; }

	/// Number of local serialization attempts exceeding the per-channel wire limit.
	uint64_t GetRejectedStateCount() const { return rejectedStateCount.load(std::memory_order_relaxed); }
	/// Called when the class is transmitted via Serialize(), with the per-channel bit counts.
	virtual void OnSerializeTransmission(MafiaNet::BitStream *bitStream, MafiaNet::Connection_RM3 *destinationConnection, BitSize_t bitsPerChannel[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS], MafiaNet::Time curTime)
	{
		(void) bitStream;
		(void) destinationConnection;
		(void) bitsPerChannel;
		(void) curTime;
	}

	/// \brief Read what was written in Serialize()
	/// \details Reads the contents of the class from SerializationParamters::serializationBitstream.<BR>
	/// Called whenever Serialize() is called with different data from the last send.
	/// \param[in] serializationBitstream Bitstream passed to Serialize()
	/// \param[in] timeStamp 0 if unused, else contains the time the message originated on the remote system
	/// \param[in] sourceConnection Which system sent to us
	virtual void Deserialize(MafiaNet::DeserializeParameters *deserializeParameters) = 0;

	/// \brief Called after SerializeConstruction completes for all objects in a given update tick.<BR>
	/// Writes to PostDeserializeConstruction(), which is called after all objects are created for a given Construction tick().
	/// Override to send data to PostDeserializeConstruction(), such as the NetworkID of other objects to resolve pointers to
	virtual void PostSerializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection)
	{
		(void) constructionBitstream;
		(void) destinationConnection;
	}

	/// Called after DeserializeConstruction completes for all objects in a given update tick.<BR>
	/// This is used to resolve dependency chains, where two objects would refer to each other in DeserializeConstruction, yet one had not been constructed yet
	/// In PostDeserializeConstruction(), you know that all objects have already been created, so can resolve NetworkIDs to pointers safely.
	/// You can also use it to trigger some sort of event when you know the object has completed deserialization.
	/// \param[in] constructionBitstream BitStream written in PostSerializeConstruction()
	/// \param[in] sourceConnection System that sent us this network message.
	virtual void PostDeserializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection)
	{
		(void) constructionBitstream;
		(void) sourceConnection;
	}

	/// Same as PostSerializeConstruction(), but for objects that returned RM3CS_ALREADY_EXISTS_REMOTELY from QueryConstruction
	virtual void PostSerializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection)
	{
		(void) constructionBitstream;
		(void) destinationConnection;
	}

	/// Same as PostDeserializeConstruction(), but for objects that returned RM3CS_ALREADY_EXISTS_REMOTELY from QueryConstruction
	virtual void PostDeserializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection)
	{
		(void) constructionBitstream;
		(void) sourceConnection;
	}

	/// Called after DeserializeDestruction completes for the object successfully, but obviously before the object is deleted.<BR>
	/// Override to trigger some sort of event when you know the object has completed destruction.
	/// \param[in] sourceConnection System that sent us this network message.
	virtual void PreDestruction(MafiaNet::Connection_RM3 *sourceConnection) { (void) sourceConnection; }

	/// \brief Default call for QueryConstruction().
	/// \details Both the client and the server is allowed to create this object. The network topology is client/server
	/// \param[in] destinationConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] isThisTheServer True if this system is the server, false if not.
	virtual RM3ConstructionState QueryConstruction_ClientConstruction(MafiaNet::Connection_RM3 *destinationConnection, bool isThisTheServer);

	/// Default call for QueryRemoteConstruction().
	/// \details Both the client and the server is allowed to create this object. The network topology is client/server
	/// The code means on the client or the server, allow creation of Replica3 instances
	/// \param[in] sourceConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] isThisTheServer True if this system is the server, false if not.
	virtual bool QueryRemoteConstruction_ClientConstruction(MafiaNet::Connection_RM3 *sourceConnection, bool isThisTheServer);

	/// \brief Default call for QueryConstruction().
	/// \details Only the server is allowed to create this object. The network topology is client/server
	/// \param[in] destinationConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] isThisTheServer True if this system is the server, false if not.
	virtual RM3ConstructionState QueryConstruction_ServerConstruction(MafiaNet::Connection_RM3 *destinationConnection, bool isThisTheServer);

	/// \brief Default call for QueryRemoteConstruction(). Allow the server to create this object, but not the client.
	/// \details Only the server is allowed to create this object. The network topology is client/server
	/// The code means if this is the server, and I got a command to create a Replica3 to ignore it. If this is the client, to allow it.
	/// \param[in] sourceConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] isThisTheServer True if this system is the server, false if not.
	virtual bool QueryRemoteConstruction_ServerConstruction(MafiaNet::Connection_RM3 *sourceConnection, bool isThisTheServer);

	/// \brief Default call for QueryConstruction().
	/// \details All clients are allowed to create all objects. The object is not relayed when remotely created
	/// \param[in] destinationConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] p2pMode If controlled only by this system ever, pass R3P2PM_SINGLE_OWNER. Otherwise pass R3P2PM_MULTI_OWNER_CURRENTLY_AUTHORITATIVE or R3P2PM_MULTI_OWNER_NOT_CURRENTLY_AUTHORITATIVE
	virtual RM3ConstructionState QueryConstruction_PeerToPeer(MafiaNet::Connection_RM3 *destinationConnection, Replica3P2PMode p2pMode = R3P2PM_SINGLE_OWNER);
	/// \brief Default call for QueryRemoteConstruction().
	/// \details All clients are allowed to create all objects. The object is not relayed when remotely created
	/// \param[in] sourceConnection destinationConnection parameter passed to QueryConstruction()
	virtual bool QueryRemoteConstruction_PeerToPeer(MafiaNet::Connection_RM3 *sourceConnection);

	/// \brief Default call for QuerySerialization().
	/// \details Use if the values you are serializing are generated by the client that owns the object. The serialization will be relayed through the server to the other clients.
	/// \param[in] destinationConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] isThisTheServer True if this system is the server, false if not.
	virtual MafiaNet::RM3QuerySerializationResult QuerySerialization_ClientSerializable(MafiaNet::Connection_RM3 *destinationConnection, bool isThisTheServer);
	/// \brief Default call for QuerySerialization().
	/// \details Use if the values you are serializing are generated only by the server. The serialization will be sent to all clients, but the clients will not send back to the server.
	/// \param[in] destinationConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] isThisTheServer True if this system is the server, false if not.
	virtual MafiaNet::RM3QuerySerializationResult QuerySerialization_ServerSerializable(MafiaNet::Connection_RM3 *destinationConnection, bool isThisTheServer);
	/// \brief Default call for QuerySerialization().
	/// \details Use if the values you are serializing are on a peer to peer network. The peer that owns the object will send to all. Remote peers will not send.
	/// \param[in] destinationConnection destinationConnection parameter passed to QueryConstruction()
	/// \param[in] p2pMode If controlled only by this system ever, pass R3P2PM_SINGLE_OWNER. Otherwise pass R3P2PM_MULTI_OWNER_CURRENTLY_AUTHORITATIVE or R3P2PM_MULTI_OWNER_NOT_CURRENTLY_AUTHORITATIVE
	virtual MafiaNet::RM3QuerySerializationResult QuerySerialization_PeerToPeer(MafiaNet::Connection_RM3 *destinationConnection, Replica3P2PMode p2pMode = R3P2PM_SINGLE_OWNER);

	/// Default: If we are a client, and the connection is lost, delete the server's objects
	virtual RM3ActionOnPopConnection QueryActionOnPopConnection_Client(MafiaNet::Connection_RM3 *droppedConnection) const;
	/// Default: If we are a server, and the connection is lost, delete the client's objects and broadcast the destruction
	virtual RM3ActionOnPopConnection QueryActionOnPopConnection_Server(MafiaNet::Connection_RM3 *droppedConnection) const;
	/// Default: If we are a peer, and the connection is lost, delete the peer's objects
	virtual RM3ActionOnPopConnection QueryActionOnPopConnection_PeerToPeer(MafiaNet::Connection_RM3 *droppedConnection) const;

	/// Call to send a network message to delete this object on other systems.<BR>
	/// Call it before deleting the object
	virtual void BroadcastDestruction(void);

	/// creatingSystemGUID is set the first time Reference() is called, or if we get the object from another system
	/// \return System that originally created this object
	RakNetGUID GetCreatingSystemGUID(void) const;

	/// \return If ReplicaManager3::Reference() was called on this object.
	bool WasReferenced(void) const { return replicaManager != 0; }

	/// Changes the NetworkIDManager's table, which the thread receiving state for a referenced replica reads: see ReplicaManager3::Update().
	virtual void SetNetworkIDManager(NetworkIDManager *manager);
	virtual void SetNetworkID(NetworkID id);

	/// GUID of the system that first called Reference() on this object.
	/// Transmitted automatically when the object is constructed
	friend class ManagedReplication;
	friend class ReplicationManager;
	uint32_t registeredType = 0;
	bool replaceableSnapshot = false;
	// The pre-serialize pass visits this flag and the virtual hook on every replica.
	bool forceSendUntilNextUpdate;
	bool CheckStateSize(const SerializeParameters &parameters);
	std::atomic<uint64_t> rejectedStateCount{0};
	bool staticBinding = false;
	RakNetGUID creatingSystemGUID;
	/// GUID of the system that caused the item to send a deletion command over the network
	RakNetGUID deletingSystemGUID;

	/// \internal
	/// Replica manager associated with this object
	ReplicaManager3 *replicaManager;

	LastSerializationResultBS lastSentSerialization;
	/// \deprecated Not maintained: shared by every connection, it could only ever name one of them, and
	/// that connection's record is freed when the replica leaves it. Look records up per connection.
	LastSerializationResult *lsr;
	uint32_t referenceIndex;
	/// \internal How many worlds reference it, under the manager's replica set lock: state is delivered to it only while one does.
	uint32_t referencingWorlds;

	/// \internal
	/// BroadcastsIdentically(), read when referenced, and what this pass prepared for every connection.
	enum PreparedBroadcast
	{
		PB_SERIALIZE_PER_CONNECTION,
		PB_NOTHING_TO_SEND,
		PB_SEND,
		PB_UNCHANGED
	};
	bool broadcastsIdentically;
	uint32_t preparedPass;
	// The pass in which an executor's workers serve this replica, set only before they start.
	uint32_t parallelPass;
	uint32_t neededPass;
	// The pass whose broadcast PrepareBroadcastOnce() has finished for workers: everything above is then published.
	std::atomic<uint32_t> readyPass{0};
	PreparedBroadcast prepared;
	/// \internal Index into the current world pass's shared channel bodies.
	uint32_t firstBroadcastBody = UINT32_MAX;
	MafiaNet::Time preparedTimestamp;
	PRO preparedPro[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS]{};
	uint64_t broadcastRevision = 0;
	uint64_t channelRevision[RM3_NUM_OUTPUT_BITSTREAM_CHANNELS]{};
	MafiaNet::Time lastBroadcast;
};

/// \brief Use Replica3 through composition instead of inheritance by containing an instance of this templated class
/// Calls to parent class for all functions
/// Parent class must still define and functions though!
/// \pre Parent class must call SetCompositeOwner() on this object
template <class parent_type>
class RAK_DLL_EXPORT Replica3Composite : public Replica3
{
protected:
	parent_type *r3CompositeOwner;

public:
	void SetCompositeOwner(parent_type *p) { r3CompositeOwner = p; }
	parent_type *GetCompositeOwner(void) const { return r3CompositeOwner; };
	virtual MafiaNet::RM3ConstructionState QueryConstruction(MafiaNet::Connection_RM3 *destinationConnection, MafiaNet::ReplicaManager3 *replicaManager3) { return r3CompositeOwner->QueryConstruction(destinationConnection, replicaManager3); }
	virtual MafiaNet::RM3DestructionState QueryDestruction(MafiaNet::Connection_RM3 *destinationConnection, MafiaNet::ReplicaManager3 *replicaManager3) { return r3CompositeOwner->QueryDestruction(destinationConnection, replicaManager3); }
	virtual bool QueryRemoteConstruction(MafiaNet::Connection_RM3 *sourceConnection) { return r3CompositeOwner->QueryRemoteConstruction(sourceConnection); }
	virtual bool QueryRelayDestruction(MafiaNet::Connection_RM3 *sourceConnection) const { return r3CompositeOwner->QueryRelayDestruction(sourceConnection); }
	virtual void SerializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) { r3CompositeOwner->SerializeConstruction(constructionBitstream, destinationConnection); }
	virtual bool DeserializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) { return r3CompositeOwner->DeserializeConstruction(constructionBitstream, sourceConnection); }
	virtual void SerializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) { r3CompositeOwner->SerializeConstructionExisting(constructionBitstream, destinationConnection); }
	virtual void DeserializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) { r3CompositeOwner->DeserializeConstructionExisting(constructionBitstream, sourceConnection); }
	virtual void SerializeDestruction(MafiaNet::BitStream *destructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) { r3CompositeOwner->SerializeDestruction(destructionBitstream, destinationConnection); }
	virtual bool DeserializeDestruction(MafiaNet::BitStream *destructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) { return r3CompositeOwner->DeserializeDestruction(destructionBitstream, sourceConnection); }
	virtual MafiaNet::RM3ActionOnPopConnection QueryActionOnPopConnection(MafiaNet::Connection_RM3 *droppedConnection) const { return r3CompositeOwner->QueryActionOnPopConnection(droppedConnection); }
	virtual void OnPoppedConnection(MafiaNet::Connection_RM3 *droppedConnection) { r3CompositeOwner->OnPoppedConnection(droppedConnection); }
	virtual void DeallocReplica(MafiaNet::Connection_RM3 *sourceConnection) { r3CompositeOwner->DeallocReplica(sourceConnection); }
	virtual MafiaNet::RM3QuerySerializationResult QuerySerialization(MafiaNet::Connection_RM3 *destinationConnection) { return r3CompositeOwner->QuerySerialization(destinationConnection); }
	virtual void OnUserReplicaPreSerializeTick(void) { r3CompositeOwner->OnUserReplicaPreSerializeTick(); }
	virtual MafiaNet::RM3SerializationResult Serialize(MafiaNet::SerializeParameters *serializeParameters) { return r3CompositeOwner->Serialize(serializeParameters); }
	virtual void OnSerializeTransmission(MafiaNet::BitStream *bitStream, MafiaNet::Connection_RM3 *destinationConnection, MafiaNet::BitSize_t bitsPerChannel[MafiaNet::RM3_NUM_OUTPUT_BITSTREAM_CHANNELS], MafiaNet::Time curTime) { r3CompositeOwner->OnSerializeTransmission(bitStream, destinationConnection, bitsPerChannel, curTime); }
	virtual void Deserialize(MafiaNet::DeserializeParameters *deserializeParameters) { r3CompositeOwner->Deserialize(deserializeParameters); }
	virtual void PostSerializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) { r3CompositeOwner->PostSerializeConstruction(constructionBitstream, destinationConnection); }
	virtual void PostDeserializeConstruction(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) { r3CompositeOwner->PostDeserializeConstruction(constructionBitstream, sourceConnection); }
	virtual void PostSerializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *destinationConnection) { r3CompositeOwner->PostSerializeConstructionExisting(constructionBitstream, destinationConnection); }
	virtual void PostDeserializeConstructionExisting(MafiaNet::BitStream *constructionBitstream, MafiaNet::Connection_RM3 *sourceConnection) { r3CompositeOwner->PostDeserializeConstructionExisting(constructionBitstream, sourceConnection); }
	virtual void PreDestruction(MafiaNet::Connection_RM3 *sourceConnection) { r3CompositeOwner->PreDestruction(sourceConnection); }
};

} // namespace MafiaNet


#endif
