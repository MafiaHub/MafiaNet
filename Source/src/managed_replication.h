// Copyright (c) 2026, MafiaHub. MIT license.
#pragma once
#include "mafianet/replica_manager3.h"
#include "mafianet/replication_manager.h"
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>
#include "replication_wire.h"
#include "replication_clock.h"
#include "delegation_service.h"

namespace MafiaNet
{
class ManagedReplication final : public ReplicaManager3
{
public:
	ManagedReplication(ReplicationManager &owner, RakPeerInterface &peer)
	    : ReplicaManager3(peer), owner(owner)
	{
		interest.SetTrackingListener([this](NetworkID id, bool tracked)
		                             { Tracked(id, tracked); });
	}
	bool Register(ReplicaTypeId id, uint16_t version, std::type_index type, bool snapshot, bool timed, std::function<Replica3 *()> create, std::function<void(Replica3 *)> release);
	bool Policy(ReplicaTypeId id, ChangeDetection detection, SnapshotDelivery delivery);
	bool Mark(Replica3 &object);
	void MarkAll();
	bool SetRegisteredType(Replica3 &replica) const;
	void Connected(PeerGuid guid, const SystemAddress &address, bool incoming);
	void Disconnected(PeerGuid guid);
	void Reset();
	bool Release(NetworkID id, ReplicaEventKind reason = ReplicaEventKind::Released);
	void DispatchEvents();
	using ReplicaCallback = std::function<void(const ReplicaEvent &)>;
	std::shared_ptr<ReplicaCallback> replicaChanged;
	bool Admit(PeerGuid guid);
	ReplicationPeerStatus Status(PeerGuid guid) const;
	void Receive(Packet &packet);
	void Destroy(Replica3 &replica);
	InterestGrid interest;
	/// Replicas referenced without a scope (and static bindings): every eligible connection sees them unless the grid tracks them.
	std::map<NetworkID, Replica3 *> ordinary;
	/// The ordinary replicas the grid does not track, which QueryReplicaList() adds to each connection's visible set.
	/// Kept in step with ordinary and the grid (Track/Remove/Clear), so a connection never walks the tracked ones.
	std::map<NetworkID, Replica3 *> untracked;
	void AddOrdinary(NetworkID id, Replica3 *replica);
	void EraseOrdinary(NetworkID id);
	void Tracked(NetworkID id, bool tracked);
	void OnFinalDereference(Replica3 &replica) override;
	std::map<NetworkID, Replica3 *> staticObjects;
	bool automaticAdmission = true;
	std::function<bool(PeerGuid, std::vector<Replica3 *> &)> serializationList;
	std::function<void()> beforeTick, afterTick;
	std::function<void(PeerGuid, bool)> connectionChanged;
	bool Tick(Time requested = 0);
	using ReplicaManager3::GetSendInterval;
	using ReplicaManager3::SetSendInterval;
	std::optional<double> RenderTick(PeerGuid source, unsigned delay) const;
	bool ConfigureObserver(PeerGuid observer, Replica3 *object, unsigned value);
	struct Report
	{
		std::type_index cppType;
		uint16_t version;
		std::function<bool(Replica3 &, PeerGuid, BitStream &)> accept;
		// SetOwnerUpdateRateLimit(): reports per second and burst per grant. Zero accepts every report.
		uint32_t perSecond = 0, burst = 0;
	};
	ReplicationStatistics Statistics(PeerGuid guid);
	bool RegisterReport(std::type_index object, Report report);
	bool LimitReports(ReplicaTypeId id, uint32_t perSecond, uint32_t burst);
	bool Assign(Replica3 &object, PeerGuid guid, bool force = false);
	bool Correct(Replica3 &object);
	bool Owns(Replica3 &object) const;
	OwnerInputStamp LocalStamp(Replica3 &object) const;
	bool Submit(Replica3 &object, std::type_index type, const BitStream &payload, OwnerInputStamp *sent);
	bool IsDownload(NetworkID id) const { return downloads.count(id) != 0; }
	bool HasSessions() const { return !sessions.empty(); }
	/// Server: tracked in the interest grid, with an owner report, and not a static binding.
	bool Delegable(Replica3 &replica) const;
	PeerGuid HolderOf(NetworkID id) const;
	/// Client: asks the server that sent \a replica not to elect this client to simulate it, or withdraws that.
	bool Decline(Replica3 &replica, bool declined);
	DelegationService delegation{*this};

private:
	friend class DelegationService;
	class Connection;
	// The connections each replica is constructed on, so that Mark() costs the replica's observers and not
	// every connection. It mirrors their constructed lists and, like Mark(), is only used under the world:
	// Update() records what each connection gains and loses (QueryReplicaList(), ConstructionFailed()), a final
	// dereference drops the replica and Disconnected() the connection. Keys are only compared, never followed.
	struct Observers
	{
		std::vector<Connection *> connections;
		// The markGeneration of the replica's last Mark(): marked again in the same generation, every one of its
		// observers already has it dirty.
		uint64_t marked = 0;
	};
	std::unordered_map<const Replica3 *, Observers> observers;
	// Advances on everything that can take a replica out of an observer's dirty set or change its observers: a Tick()
	// (its passes consume the sets), Observe(), Unobserve() and a final dereference.
	uint64_t markGeneration = 1;
	void Observe(const Replica3 &replica, Connection &connection);
	void Unobserve(const Replica3 &replica, Connection &connection, NetworkID id);
	void Notify(ReplicaEventKind kind, NetworkID id, PeerGuid source, OwnerInputStamp input = {});
	std::deque<ReplicaEvent> events;
	bool dispatching = false;
	using Kind = ReplicationWire::Kind;
	struct Type
	{
		std::type_index cppType;
		uint16_t version;
		std::function<Replica3 *()> create;
		std::function<void(Replica3 *)> release;
		bool snapshot, timed;
		ChangeDetection detection = ChangeDetection::Compare;
		SnapshotDelivery delivery = SnapshotDelivery::Reliable;
	};
	struct Session
	{
		SystemAddress address;
		ReplicationPeerStatus status = ReplicationPeerStatus::Waiting;
		uint64_t clientToken = 0, serverToken = 0;
		uint64_t localSnapshotContext = 0, remoteSnapshotContext = 0;
		bool initiator = false;
		bool admitted = false, helloReceived = false;
	};
	Connection_RM3 *AllocConnection(const SystemAddress &, RakNetGUID) const override { return nullptr; }
	void DeallocConnection(Connection_RM3 *connection) const override { delete connection; }
	uint64_t Schema() const;
	void Handshake(PeerGuid guid, Session &session, Kind kind);
	void RetryControl();
	void PublishClock();
	bool hasTimedTypes = false;
	TimeUS nextClockSample = 0;
	// Render and serialization callbacks may query the clock while holding a connection lock.
	mutable std::mutex clockMutex;
	std::map<PeerGuid, ReplicationClock> clocks;
	PeerGuid clockServer = UNASSIGNED_PEER_GUID;
	std::map<PeerGuid, Kind> pendingHandshakes;
	struct Revocation
	{
		PeerGuid holder;
		NetworkID id;
		uint64_t epoch;
	};
	std::vector<Revocation> pendingRevocations;
	bool SendRevoke(const Revocation &revocation);
	Connection *Activate(PeerGuid guid, Session &session);
	bool Send(PeerGuid guid, BitStream &packet);
	void WriteHeader(BitStream &out, Kind kind, const Session &session) const;
	void ReadState(Connection &connection, StateDelivery &delivery, BitStream &in, ReplicationWire::SnapshotAcks *acks, uint64_t seq = 0, Time timestamp = 0);
	void Apply(Connection &connection, Kind kind, BitStream &in);

	ReplicationManager &owner;
	std::map<ReplicaTypeId, Type> types;
	bool explicitScheduling = false;
	std::map<std::type_index, ReplicaTypeId> typeIds;
	// Never reset or recycle a receive context while this manager exists.
	uint64_t lastSnapshotContext = 0;
	std::map<PeerGuid, Session> sessions;
	struct Download
	{
		ReplicaTypeId type;
		PeerGuid source;
	};
	std::map<NetworkID, Download> downloads;
	struct Grant
	{
		PeerGuid holder;
		uint64_t epoch;
		uint64_t sequence = 0;
		uint64_t publishedEpoch = 0;
		uint64_t requestedFeedback = 0, publishedFeedback = 0;
		bool stateChanged = false;
		// Owner report budget, in millionths of a report: Report::perSecond refills it, up to the burst.
		bool reportBudgetStarted = false;
		uint64_t reportBudget = 0;
		TimeUS reportBudgetRefilled = 0;
		bool Ready() const { return publishedEpoch == epoch; }
		bool SpendReport(const Report &limit, TimeUS now);
	};
	std::map<ReplicaTypeId, Report> reports;
	std::map<NetworkID, Grant> grants;
	uint64_t nextEpoch = 0;
	void UpdateGrants(bool publish);
	void UpdateGrant(NetworkID id, bool publish);
	// The grants UpdateGrants() visits besides those its eligibility check catches: every grant not yet published or
	// with feedback requested (a correction can be due on any pass), and a published one whose holder lost its
	// construction (Unobserve). Any other grant is published, constructed for its holder and has nothing to send, so
	// a pass leaves it alone unless its holder became ineligible. Ids of grants gone since are dropped when visited.
	std::set<NetworkID> grantChecks;
	// The grid's EligibilityRevision() at the last pass; another value makes the next pass check every grant.
	uint64_t grantEligibility = UINT64_MAX;
	// While UpdateGrants() runs: the grants created during it, which a pass over every grant would not have reached,
	// and the ones it erased that existed when it began, which it would have (a callback can re-create one).
	bool updatingGrants = false;
	std::set<NetworkID> grantsCreatedInPass, grantsErasedInPass;
	void OwnerPacket(Connection &connection, Kind kind, BitStream &in);
	void DeclinePacket(Connection &connection, BitStream &in);
	void FinishTick();
	struct TickScope
	{
		ManagedReplication &manager;
		~TickScope() { manager.FinishTick(); }
	};
	std::set<PeerGuid> closing;
	// While the server's connections construct on the executor (Begin/EndParallelConstruction): what they change
	// outside themselves waits, and they read their visible sets without refreshing them.
	bool parallelConstruction = false;
	void BeginParallelConstruction(const std::vector<Connection_RM3 *> &connections, RM3SerializeExecutor &executor) override;
	void EndParallelConstruction(const std::vector<Connection_RM3 *> &connections) override;
	void OnSendIntervalApplied(unsigned passes) override;
	bool resetRequested = false;
	bool ticking = false;
	uint64_t generation = 0;
};
}
