// Copyright (c) 2026, MafiaHub. MIT license.

/// \file ecs_components.h
/// \brief ECS replication: the components, relationships, singletons and phases the game reads and
/// writes. Part of mafianet/ecs.h.

#pragma once

#include "mafianet/delegation.h"
#include "mafianet/inbound_rate_limit.h"
#include "mafianet/interest_grid.h"
#include "mafianet/parallel_executor.h"
#include "mafianet/types.h"
#include "mafianet/virtual_world.h"

#include <flecs.h>

#include <cstdint>
#include <string>
#include <optional>
#include <vector>

namespace MafiaNet
{
class RakPeerInterface;

namespace ecs
{
/// Per-client component masks are one 64-bit word: at most this many replicated components.
constexpr std::size_t MaxReplicatedComponents = 64;

// -------------------------------------------------------------------------------------------
// Phases
// -------------------------------------------------------------------------------------------

/// Replication drains the peer here (after flecs::OnLoad): connections, records, messages,
/// inputs; on a client also the timeline, rollbacks and interpolation.
struct ReceivePhase
{
};

/// The game's fixed-tick simulation (after flecs::OnUpdate). On the server it simulates tick
/// ReplicationTick + 1 with the inputs of that tick. On a client it simulates
/// Timeline::simulationTick, and a rollback runs its systems again for every replayed tick: put
/// here the systems that move predicted entities, and nothing that must run once per frame.
struct SimulatePhase
{
};

/// Replication sends here (after flecs::OnStore): what the frame changed.
struct SendPhase
{
};

// -------------------------------------------------------------------------------------------
// Roles: set one of these singletons to start replicating, remove it to stop
// -------------------------------------------------------------------------------------------

/// Server: whether an entity starts visible to a client that has no VisibleTo / HiddenFrom pair.
enum class VisibilityPolicy : uint8_t
{
	All, ///< Every replicated entity is visible unless hidden with (HiddenFrom, client).
	Whitelist ///< Non-spatial entities are invisible unless revealed with (VisibleTo, client).
};

/// A distance band of ServerConfig::rateBands: entities at \a distance or farther from a client's
/// InterestObserver send their changes to it once every \a everyTicks ticks.
struct RateBand
{
	float distance = 0;
	uint32_t everyTicks = 1;
};

/// A proximity tier of ServerConfig::rankTiers: the next \a count entities of a client's view, by
/// distance (0: all the rest), send their changes to it once every \a everyTicks ticks.
struct RankTier
{
	uint32_t count = 0;
	uint32_t everyTicks = 1;
};

struct ServerConfig
{
	VisibilityPolicy visibility = VisibilityPolicy::All;
	/// Accept every session request (ID_SESSION_CONFIG_REQUEST) with an empty response. When
	/// false, session requests are left in ReceivedPackets for the game to answer.
	bool acceptSessions = true;
	/// Enables interest management over this grid (Spatial, InterestObserver). Zero cellSize: off.
	/// Read when the server starts.
	InterestGridConfig interest{};
	/// Rebuilds the observers' visible sets on these threads (not owned); null: on the caller.
	ParallelExecutor *executor = nullptr;
	/// Defaults of ClientBudget (0: unlimited).
	uint32_t spawnsPerPass = 0;
	uint32_t mutationBytesPerPass = 0;
	/// Bytes of mutation data per unreliable message (one datagram). Zero derives it from the
	/// connection's MTU.
	uint32_t mutationMessageBytes = 0;
	/// Unacknowledged mutation messages are forgotten after this long (their values are resent
	/// anyway while unacknowledged; this only bounds the bookkeeping).
	uint32_t mutationTimeoutMs = 5000;
	/// Passes between two elections of a Delegated entity (staggered by entity).
	uint32_t delegationInterval = 30;
	/// Send every client the pass's tick when nothing else carried it, so its Timeline keeps time.
	bool tickHeartbeat = true;
	/// Inputs further ahead of the server than this many ticks are refused.
	uint32_t maxInputLeadTicks = 128;
	/// Limits the ClientToServer messages (the Message trait, SendToServer()) the server accepts from
	/// each client, with the fields and meaning of the peer's InboundRateLimit, which never counts
	/// them: a token bucket (messages_per_second, burst) and a flood threshold (flood_per_second,
	/// flood_action, flood_reason). Every message a client sends counts, of any type and channel,
	/// before it is decoded: one over the limit costs no decoding and emits no event. It is dropped
	/// without a word to its sender, also on a reliable channel (the transport had delivered it), and
	/// counted in ReplicationStats::messagesRateLimited. A flood is counted in
	/// ReplicationStats::messageFloods; with FloodAction::Disconnect the connection is closed with
	/// flood_reason (RakPeerInterface::CloseConnectionForFlood) and nothing more the client sends is
	/// applied. Owner updates, inputs and acknowledgements are not counted. Each client has its own
	/// budget, which starts full; ClientMessageLimit replaces the limit for one client. A burst
	/// without a rate is ignored. Off at zero (the default); may be changed while the server runs.
	InboundRateLimit messageRateLimit{};
	/// An owner update says when its owner read the values (its origin time, relayed to the other
	/// clients so they present the entity on the owner's time, not on the arrival's). Origin times
	/// older than this many ticks, or in the server's future, are clamped
	/// (ReplicationStats::originAdjusted).
	uint32_t maxOwnerLagTicks = 32;
	/// Ordering channel of the update stream (and of Ordered messages). Read when the server starts.
	char updateChannel = 0;
	/// Mutations are encoded against the value the client acknowledged last (delta compression)
	/// when that is at most this many ticks old, or older and surely still held by the client (values
	/// with strings, collections or a hand-written codec); else (or 0: always) they are encoded in full.
	/// Clients keep this many ticks of received values per component. Read when the server starts.
	uint32_t deltaHistoryTicks = 32;
	/// Send rates by distance (sorted by distance), for entities with Spatial and clients with an
	/// InterestObserver, with or without the interest grid: far entities change less often on the
	/// client, which interpolates between updates. Empty: every tick. Changes keep accumulating and
	/// the latest value goes when the entity is due, staggered by network id.
	std::vector<RateBand> rateBands;
	/// Send rates by proximity rank (with the interest grid): each client's view is ranked by
	/// distance and its tiers updated at their own rates, e.g. {{32, 1}, {64, 2}, {0, 4}}: the 32
	/// nearest every tick, the next 64 every 2nd, the rest every 4th. Unlike distance bands, a crowd
	/// costs the same whatever its size and density. The slowest of bands, tiers and SendInterval
	/// applies; due ticks are staggered by network id.
	std::vector<RankTier> rankTiers;
	/// How much the tiers favour what a client faces (InterestObserver::facing): an entity
	/// straight behind ranks as if 1 + rankFacing times farther, one to the side 1 + rankFacing / 2.
	/// Its own entities rank first, and ReplicationPriority divides the distance (read when the
	/// view next changes). 0: distance only.
	float rankFacing = 0;
	/// Ranks a client's view again once its observer (or camera) moved this far since the last
	/// ranking, so walking up to a crowd brings it into the near tiers at once. 0: never for that.
	float rankMoveDistance = 0;
	/// Ranks each client's view again at least every this many passes (staggered across clients),
	/// so entities walking towards or away from a still observer change tier. Each ranking costs
	/// O(view) for that client: 10 to 30 passes is plenty. 0: only on the other triggers (the view
	/// changing, spawns, ownership, turning, rankMoveDistance, the client's tier scale).
	uint32_t rankIntervalTicks = 0;
	/// Adaptive tier scale: fits each client's tiered update rates to what its connection carries.
	/// Every 16 passes, the update rate of its view is cut by a quarter of the share of its mutation
	/// messages the transport dropped unsent (they expire after two passes in the queue), or by 30%
	/// while the send queue holds more than adaptiveTierQueueBytes, and climbs back by 1/16 of the
	/// full rate when nothing was dropped. The farther tiers pay first: the nearest tier keeps its
	/// interval until the others are stretched by this factor, the most any tier is. Until it stayed
	/// calm for 64 samples, a congested client also gets one mutation message per interval of the
	/// nearest tier (3 passes at most) instead of one a pass, at the same update rates: fewer
	/// datagrams, less of the link spent on their headers. Multiplies ClientBudget::tierScale.
	/// 0 or 1: off.
	uint32_t adaptiveTierScaleMax = 0;
	/// The queued bytes (all priorities, waiting for the congestion window or a bandwidth limit)
	/// above which a client counts as congested for adaptiveTierScaleMax.
	uint32_t adaptiveTierQueueBytes = 16384;
	/// Entropy-code update and mutation messages (an adaptive range coder over their bits), sent
	/// that way only when smaller. Saves bytes at a CPU cost per client and per message: measure
	/// before turning it on for many clients.
	bool compressMessages = false;
	/// Counts the bits each replicated component takes in what every client is sent
	/// (ComponentTraffic): what to quantize harder. Off by default (a little CPU per value).
	bool componentStats = false;
	/// Another poller drains the peer (MafiaNet::Server, or the game): replication then takes its
	/// own packets from the peer through a plugin as that poller receives (they never reach it),
	/// sees connections come and go alongside it, and leaves session admission to it. A closed
	/// connection's ConnectedClient entity is deleted by the first ReceivePhase after that poller
	/// deallocated the closure's packet (MafiaNet::Server: after PlayerLeft and ClientDisconnected,
	/// whatever its PollBudget), never before; while the poller keeps the closure, the entity only
	/// loses AuthorizedClient, and a new connection of the same GUID waits for it to go. Read when
	/// the server starts.
	bool sharedPeer = false;
	/// Replicate to a client only once the game admits it: an authorized client (its protocol hash
	/// matched) is sent nothing, not even what it owns, what is AlwaysRelevant or what has a
	/// (VisibleTo, client) pair, until ecs::Admitted is added to its ConnectedClient entity.
	/// Removing the tag despawns everything on that client (RetainOnClients included). Broadcast
	/// messages skip clients not admitted; a ToClients::Only message reaches them (a login flow).
	/// May be changed while the server runs.
	bool requireAdmission = false;
};

struct ClientConfig
{
	/// Mutations waiting for their update are dropped beyond this many.
	uint32_t maxBufferedMutations = 1024;
	/// Remote entities are presented at least this many ticks (plus measured jitter) behind the
	/// server; an entity whose values arrive later or less often is presented further back.
	double interpolationDelayTicks = 2.0;
	/// An entity is presented this many of its own update intervals behind its newest value, so
	/// that there are two values to interpolate between whatever its send rate (rate bands, tiers,
	/// SendInterval).
	double interpolationIntervalRatio = 1.2;
	/// No entity is presented further back than this many ticks for its own lateness and interval:
	/// beyond, its values are shown as they come (held, then moved over their last ticks). Updates
	/// further apart than this allows for are a pause, not a send rate.
	double interpolationMaxDelayTicks = 16.0;
	/// The interpolation clock and each entity's delay follow their targets by running at most this
	/// much faster or slower than time; they never step, short of a resync.
	double interpolationSlew = 0.05;
	/// Ticks over which what is shown joins a stream of values that restarted somewhere else:
	/// after an extrapolation that guessed wrong, or from a new owner on another time base. The
	/// values are followed at once, offset by what is left of the distance.
	double interpolationBlendTicks = 6.0;
	/// How early (in ticks) the client's inputs should reach the server at worst; the server
	/// reports the actual lead and the simulation tick is steered to it. Each tick of margin
	/// survives one more consecutive lost input datagram, at the cost of one tick of latency.
	uint32_t inputMarginTicks = 2;
	/// Each input message repeats this many past inputs (lost datagrams are covered by later ones).
	uint32_t inputRedundancy = 8;
	/// Input delay, in ticks (0: none): an input made now is for the tick that many ticks ahead.
	/// The client simulates that tick with it then, the server has it that much earlier, and the
	/// client simulates that much less far ahead of the server: mispredictions are fewer and replay
	/// fewer ticks, for that much latency between an input and its effect on screen (what
	/// fighting and racing games do). Between frames the input components hold what the game
	/// wrote; during SimulatePhase they hold the input of the tick simulated. A delay longer than
	/// the client's lead only makes the inputs reach the server earlier (the client stays ahead of
	/// what it receives); keep it below ServerConfig::maxInputLeadTicks.
	uint32_t inputDelayTicks = 0;
	/// Predicted ticks kept for rollback; a correction older than this snaps without replay.
	uint32_t maxRollbackTicks = 64;
	/// Mark Controlled entities Predicted automatically.
	bool predictControlled = false;
	/// Ticks over which what is presented of a Predicted entity joins a corrected prediction
	/// instead of jumping to it (lightyear's correction). With it, the Predict components that also
	/// have Interpolate get Interpolated<T> on Predicted entities: the prediction plus what is left of
	/// the error of the last rollback, which shrinks to nothing over these ticks. Render
	/// Interpolated<T> where an entity has it, T otherwise. 0: off, nothing presented, a rollback
	/// shows at once.
	double correctionTicks = 0;
	/// For a game that renders more often than it ticks: what each tick shows is kept, and
	/// ecs::PresentFrame(world, fraction), called between two ticks, sets every Interpolated<T> to
	/// that fraction of the way from what the tick before showed to what the last one showed
	/// (lightyear's FrameInterpolate; it shows one tick behind, as any fixed-step interpolation).
	/// With it Predicted entities, and the entities this client spawned with PreSpawned, have
	/// Interpolated<T> for their Predict components that have Interpolate, as with correctionTicks.
	bool frameInterpolation = false;
	/// How long the server has to confirm what this client's prediction spawned or despawned: an
	/// entity spawned with PreSpawned is deleted, and one despawned with PredictedDespawn is enabled
	/// again, when the server's spawn or despawn of it has not come once the server is this many
	/// ticks past the tick it happened in (the server did not do it: a misprediction).
	uint32_t predictionTimeoutTicks = 16;
	/// Keep the simulation tick on target by stretching time instead of repeating or skipping a
	/// tick: Timeline::tickScale says how much longer (above 1) or shorter (below 1) the game should
	/// make its next fixed steps, within 10% (lightyear and Unity Netcode do the same). A tick is
	/// still repeated or skipped past a 6-tick drift. Only for games that apply tickScale.
	bool stretchTime = false;
	/// Confirmed and interpolation samples kept per component.
	uint32_t historyCapacity = 64;
	/// Read when the client starts.
	char updateChannel = 0;
	/// Another poller drains the peer (MafiaNet::Client, or the game): see ServerConfig::sharedPeer.
	/// Read when the client starts.
	bool sharedPeer = false;
};

/// Singleton: replicate this world as a server over \a peer (started, accepting connections).
/// Replication starts at the next ReceivePhase and freezes the protocol (the components and
/// messages registered by then). Setting it again updates the configuration; removing it stops
/// replication at once and destroys the client entities; replication then holds nothing of the peer,
/// which may be destroyed before the world. The peer must outlive the removal, or the world when
/// the role is never removed.
struct Server
{
	Server() = default;

	explicit Server(RakPeerInterface *serverPeer, ServerConfig serverConfig = {})
	    : peer(serverPeer), config(serverConfig) {}

	RakPeerInterface *peer = nullptr;
	ServerConfig config;
};

/// Singleton: receive replication into this world as a client over \a peer. Connect the peer
/// yourself; replication starts when the connection is accepted. Removing it stops replication
/// and destroys the remote entities.
struct Client
{
	Client() = default;

	explicit Client(RakPeerInterface *clientPeer, ClientConfig clientConfig = {})
	    : peer(clientPeer), config(clientConfig) {}

	RakPeerInterface *peer = nullptr;
	ClientConfig config;
};

/// Singleton, set when the protocol cannot be built (a replicated type with neither reflection
/// nor a Codec, too many components...). Replication does not start until Server / Client is set
/// again.
struct ProtocolError
{
	std::string message;
};

// -------------------------------------------------------------------------------------------
// Replicated entities and connections
// -------------------------------------------------------------------------------------------

/// Server: replicate this entity (and its replicated components) to authorized clients.
/// Removing the tag despawns the entity on clients without deleting it on the server.
struct Replicated
{
};

/// Server, on every Replicated entity (set by replication, read-only): the id both peers know the
/// entity by; a client finds its copy with FindRemote(). It is an index and a generation. Indices
/// are small and dense, so naming an entity costs a few bits: a freed one is given to a new entity
/// once its quarantine is over, with the next generation. No two entities ever have the same id,
/// so one kept past its entity names nothing (FindByNetworkId) rather than whatever has its index
/// now. \c value is the index for an index never used before (generation 0), and exact in a double.
struct NetworkId
{
	uint64_t value = 0;

	static constexpr unsigned IndexBits = 32;
	static constexpr unsigned GenerationBits = 21;
	/// An index that reached it is not given again.
	static constexpr uint32_t MaxGeneration = (uint32_t(1) << GenerationBits) - 1;

	uint32_t Index() const { return static_cast<uint32_t>(value); }

	uint32_t Generation() const { return static_cast<uint32_t>(value >> IndexBits); }

	static NetworkId Of(uint32_t index, uint32_t generation) { return NetworkId{(static_cast<uint64_t>(generation) << IndexBits) | index}; }

	/// Whether \a value is one an id can have (what a peer sent is checked with it).
	static bool Valid(uint64_t value) { return (value >> (IndexBits + GenerationBits)) == 0; }
};

/// Client: the entity was spawned by replication, from the server entity with this NetworkId.
struct Remote
{
	uint64_t networkId = 0;
};

/// Server: one entity per connected peer, from ID_NEW_INCOMING_CONNECTION to its disconnect (with
/// ServerConfig::sharedPeer, until the peer's poller has handled the disconnect).
/// Client messages are emitted on it as events (see Message). FindClient() finds it by guid.
struct ConnectedClient
{
	PeerGuid guid{};
	SystemAddress address;
};

/// Server: the client's protocol hash matched; replication to it is active.
struct AuthorizedClient
{
};

/// Server, on a ConnectedClient entity, with ServerConfig::requireAdmission: the game admitted the
/// client (it logged in, its player was created); replication to it starts. Removing it despawns
/// everything on the client. Without requireAdmission it changes nothing.
struct Admitted
{
};

/// Server relationship, (VisibleTo, client) on a replicated entity: always visible to that client,
/// whatever interest and the policy say. Does not fragment tables; removed with the client.
struct VisibleTo
{
};

/// Server relationship, (HiddenFrom, client) on a replicated entity: never visible to that client
/// (unless it owns the entity). Does not fragment tables; removed with the client.
struct HiddenFrom
{
};

/// Server, on a replicated entity: which connections may see it, by guid, as a rule replication
/// evaluates for every client, those that connect later included (no pair per client to keep).
/// A client it does not admit is treated as with (HiddenFrom, client): never sent the entity nor
/// its children, unless it owns it, and a RetainOnClients entity is despawned. Interest and the
/// policy still decide for the clients it admits. Set it again to change the rule (a label that
/// follows a player: AllExcept({that player})); remove it to lift it.
struct ViewerFilter
{
	/// Set: only these connections (empty: none).
	std::optional<std::vector<PeerGuid>> only;
	/// Never these connections.
	std::vector<PeerGuid> except;

	static ViewerFilter Only(std::vector<PeerGuid> guids)
	{
		ViewerFilter filter;
		filter.only = std::move(guids);
		return filter;
	}

	static ViewerFilter AllExcept(std::vector<PeerGuid> guids)
	{
		ViewerFilter filter;
		filter.except = std::move(guids);
		return filter;
	}

	bool Admits(PeerGuid guid) const
	{
		auto in = [guid](const std::vector<PeerGuid> &list)
		{
			for (PeerGuid entry : list)
			{
				if (entry == guid)
				{
					return true;
				}
			}
			return false;
		};
		return (!only || in(*only)) && !in(except);
	}
};

/// Singleton. Server: the tick of the last replication pass (incremented by every SendPhase); the
/// frame between two passes simulates tick value + 1. Client: the newest server tick received.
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

/// Client singleton tag: the initial snapshot is applied. Added once per session, when every
/// entity the server found visible to this client at its first pass (after authorization, and
/// after admission with ServerConfig::requireAdmission) has been spawned here with its values,
/// however many passes the spawn budget spread them over. Observe its OnAdd to leave a loading
/// screen. Removed when the session ends (disconnect, or the role removed).
struct SnapshotApplied
{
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
	/// Packet::disconnectCause: on a server's ID_DISCONNECTION_NOTIFICATION, InboundFlood when this
	/// end closed the connection for a flood (the peer's InboundRateLimit or
	/// ServerConfig::messageRateLimit); the configured reason follows the id in \a data.
	DisconnectCause disconnectCause = DisconnectCause::Unspecified;
};

/// Singleton: the packets of the current frame that replication did not consume. Cleared at the
/// start of every ReceivePhase.
struct ReceivedPackets
{
	std::vector<ReceivedPacket> packets;
};

/// The traffic of one replicated component, in ComponentTraffic. Bits are those of its values
/// (before ServerConfig::compressMessages); ids, masks, baselines and headers are not counted.
struct ComponentBytes
{
	flecs::entity_t component = 0;
	uint64_t mutations = 0, mutationBits = 0; // values sent as changes
	uint64_t insertions = 0, insertionBits = 0; // values sent with spawns and insertions (and corrections)
};

/// Server, with ServerConfig::componentStats: what each replicated component took, on each
/// ConnectedClient entity and summed over the clients as a world singleton. Updated every
/// SendPhase; the components in protocol order.
struct ComponentTraffic
{
	std::vector<ComponentBytes> components;

	/// The component's entry, or null when it is not replicated.
	const ComponentBytes *Find(flecs::entity_t component) const
	{
		for (const ComponentBytes &entry : components)
		{
			if (entry.component == component)
			{
				return &entry;
			}
		}
		return nullptr;
	}
};

/// Server singleton, with components using ecs::Token: how many distinct strings the server holds
/// now, and how many ids were given to new strings after their old ones went out of use (strings
/// no recorded value has used for a while are reclaimed). Updated every 64 passes.
struct TokenStats
{
	uint64_t live = 0;
	uint64_t reused = 0;
};

/// Replication counters. Server: on each ConnectedClient entity. Client: a singleton. Updated
/// every SendPhase.
struct ReplicationStats
{
	uint64_t updateMessages = 0, updateBytes = 0;
	uint64_t mutationMessages = 0, mutationBytes = 0;
	uint64_t spawns = 0, despawns = 0, insertions = 0, removals = 0, mutations = 0;
	uint64_t acks = 0, rejected = 0;
	/// Server: spawns and mutations held back by a budget, summed over passes.
	uint64_t deferredSpawns = 0, deferredMutations = 0;
	/// Owner writes: sent (client) or applied (server), and refused by validation or epoch (server).
	uint64_t ownerWrites = 0, ownerWritesRefused = 0;
	/// Inputs: sent (client) or received in time (server), and missed (server: kept the last).
	uint64_t inputs = 0, inputsMissed = 0;
	/// Server: the client's messages dropped by ServerConfig::messageRateLimit (or its
	/// ClientMessageLimit) before they were decoded, and the times it crossed flood_per_second.
	uint64_t messagesRateLimited = 0, messageFloods = 0;
	/// Server: owner updates whose origin time was out of bounds or not newer than the last, and
	/// was adjusted (the values were applied all the same).
	uint64_t originAdjusted = 0;
	/// Client, presentation: entities extrapolated (summed over frames), values placed without a
	/// motion (first values, teleports), and changes of time base taken over by a blend (a new
	/// owner whose values are dated before the last owner's; per component).
	uint64_t presentedExtrapolated = 0, presentedSnaps = 0, presentedHandoffs = 0;
	/// Server: how much this client's tiered update rate is cut now: ClientBudget::tierScale times
	/// the adaptive scale of ServerConfig::adaptiveTierScaleMax (1.25: four fifths of the configured
	/// updates; 1 without tiers).
	float tierScale = 1;
	/// Server: the times this client's proximity tiers were ranked (ServerConfig::rankTiers): its
	/// view changed, the observer turned or walked (rankMoveDistance), the interval came round
	/// (rankIntervalTicks), or tierScale changed.
	uint64_t tierRanks = 0;
};

// -------------------------------------------------------------------------------------------
// Interest management (server)
// -------------------------------------------------------------------------------------------

/// Server, on a replicated entity: its position on the interest grid. With interest enabled
/// (ServerConfig::interest), a spatial entity reaches only the clients whose InterestObserver
/// sees it. An entity without Spatial is not spatial and follows the visibility policy.
struct Spatial
{
	SpatialPoint position;
};

/// Server, on a spatial entity: grid scope beyond its position.
struct InterestScope
{
	VirtualWorldId dimension = VIRTUAL_WORLD_DEFAULT;
	/// Budget category (InterestGrid::SetCategoryLimit); 0 is never limited.
	uint16_t category = 0;
	/// Own streaming range; above 0, seen within max(range, observer radius).
	float range = 0;
	/// Higher first when an observer's visible limit binds.
	int priority = 0;
};

/// Server, on a spatial entity: visible to every observer of its dimension, at any distance.
struct AlwaysRelevant
{
};

/// Server relationship, (RelevantWith, parent) on a spatial entity: visible wherever the parent
/// is visible (a passenger in a car). Exclusive; removed with the parent.
struct RelevantWith
{
};

/// Server, on a ConnectedClient entity: where the client looks from. Without it (and with
/// interest enabled), the client sees no spatial entity.
struct InterestObserver
{
	SpatialPoint position;
	float enterRadius = 100.0f;
	float leaveRadius = 120.0f;
	VirtualWorldId dimension = VIRTUAL_WORLD_DEFAULT;
	/// Most spatial entities visible at once (nearest and highest priority first); 0 unlimited.
	unsigned visibleLimit = 0;
	/// Where the client looks (any length; zero: everywhere), for ServerConfig::rankFacing.
	SpatialPoint facing{};
	/// A second place the client sees from, with the same radii, while set (a free, spectator,
	/// drone or scope camera); distances for rates and tiers are to the nearer of the two.
	std::optional<SpatialPoint> camera{};
};

/// Server, on a ConnectedClient entity: per-pass limits for that client (0: the ServerConfig default).
struct ClientBudget
{
	/// Entities spawned on the client per pass; the rest wait for later passes.
	uint32_t spawnsPerPass = 0;
	/// Bytes of mutation data per pass; entities over it wait, ranked by accumulated priority.
	uint32_t mutationBytesPerPass = 0;
	/// Multiplies each proximity tier's interval (ServerConfig::rankTiers) for this client, at most
	/// 255 ticks: 2 halves its tiered update rates, for a slow or metered link. 0 or 1: as configured.
	uint32_t tierScale = 0;
};

/// Server, on a ConnectedClient entity: the limit on the ClientToServer messages of that client,
/// in place of ServerConfig::messageRateLimit (all of it: a default-constructed one exempts the
/// client). Remove it to return the client to the server's limit. The client's budget carries over.
struct ClientMessageLimit
{
	InboundRateLimit limit{};
};

/// Server, on a replicated entity: when it leaves a client's view (interest, the visibility policy,
/// VisibleTo going away), the client keeps it, paused, instead of despawning it; it resumes from
/// what the client holds when it comes back (replicon's AlwaysPresent lifetime). Worth it for
/// entities that come and go often, or whose spawn is large. HiddenFrom still despawns it.
struct RetainOnClients
{
};

/// Server, on a replicated entity: its changes go to each client at most once every \a ticks ticks
/// (Unity Netcode's MaxSendRate), on top of any distance band.
struct SendInterval
{
	uint32_t ticks = 1;
};

/// Server, on a replicated entity: how fast it gains priority when a byte budget defers it.
/// An entity's priority accumulates every pass it waits and resets when sent.
struct ReplicationPriority
{
	float value = 1.0f;
};

// -------------------------------------------------------------------------------------------
// Authority (lightyear's ControlledBy / Controlled)
// -------------------------------------------------------------------------------------------

/// Server relationship, (OwnedBy, client) on a replicated entity: that ConnectedClient entity
/// controls it. Add, change or remove it at any time; each change starts a new authority epoch,
/// so writes the previous owner still has in flight are refused. The owner always sees the
/// entity. Exclusive; removed when the client disconnects (the server takes the entity back).
struct OwnedBy
{
};

/// Server, on a replicated entity: give it to the connection with this guid, whose ConnectedClient
/// entity may not exist yet (connected at the transport, not yet seen by a ReceivePhase). The next
/// SendPhase that finds the connection's entity replaces it with (OwnedBy, client); it is removed,
/// the entity left as it was, if that connection ends or the server stops first. ecs::SetOwner() sets
/// it when needed.
struct OwnerGuid
{
	PeerGuid guid{};
};

/// Server, on an owned entity: destroy it when its owner disconnects (an avatar), instead of
/// giving it back to the server.
struct DespawnWithOwner
{
};

/// Server, on an owned entity: a command. The next pass starts a new authority epoch and sends the
/// owner the server's values of its Writer::Owner components, which it adopts (a teleport, an
/// anti-cheat correction); then the tag is removed.
struct CorrectOwner
{
};

/// Client: the local client owns this entity: it writes its Writer::Owner components and its
/// inputs.
struct Controlled
{
};

/// Server, on a spatial replicated entity: the server elects its owner among the clients whose
/// InterestObserver is near it (ElectSimulator), re-elected every ServerConfig::delegationInterval
/// passes. Remove it to keep the current owner, and set OwnedBy yourself to choose.
struct Delegated
{
	DelegationPolicy policy;
};

/// Server, on a ConnectedClient entity: the most Delegated weight it may simulate (0 unlimited).
struct SimulationCapacity
{
	uint32_t maxWeight = 0;
};

// -------------------------------------------------------------------------------------------
// Time, inputs, prediction and interpolation
// -------------------------------------------------------------------------------------------

/// Client singleton: the client's view of server time, updated every ReceivePhase.
struct Timeline
{
	/// The newest server tick received.
	uint32_t latestServerTick = 0;
	/// Estimated server tick as received here now (it lags the server by the one-way latency).
	double serverTick = 0;
	/// Remote entities are presented at this tick (Interpolated<T>), or earlier for those whose
	/// values arrive late or seldom. A clock of its own: once synced it advances with time and never
	/// goes back, short of a resync (counted in interpolationResyncs).
	double interpolationTick = 0;
	/// The rate the interpolation clock ran at this frame (1 on target, within
	/// ClientConfig::interpolationSlew).
	double interpolationScale = 1.0;
	/// The tick this frame simulates locally: inputs set now are for it, predicted entities are
	/// at it. Chosen ahead of the server so that inputs arrive before the server simulates them.
	uint32_t simulationTick = 0;
	/// Measured duration of a server tick, in milliseconds.
	double tickMs = 0;
	/// With ClientConfig::stretchTime: multiply the game's fixed step by this (1 on target; up to
	/// 1.1 to let the server catch up, down to 0.9 to catch up with it).
	double tickScale = 1.0;
	/// True once enough ticks were received to estimate the timeline.
	bool synced = false;
	/// True while a rollback replays past ticks (SimulatePhase systems run inside ReceivePhase).
	bool rollingBack = false;
	uint32_t rollbacks = 0;
	/// Times the simulation tick was set to its target instead of steered there.
	uint32_t resyncs = 0;
	/// Times the interpolation clock was set to its target (the server's tick jumped or wrapped,
	/// or the client stalled for long). Remote entities then start again from their newest
	/// values, which are placed (Presentation::snapped).
	uint32_t interpolationResyncs = 0;
	/// Ticks repeated or skipped to stay on target (rarely with stretchTime).
	uint32_t adjustedTicks = 0;
};

/// Server, on an entity that receives inputs: the tick its input components hold, and whether
/// every one of them arrived for it (false: a late or lost input, the previous value is kept).
struct InputStatus
{
	uint32_t tick = 0;
	bool fresh = false;
	/// The server tick the client presented remote entities at when it made these inputs
	/// (its Timeline::interpolationTick; \a tick when it is not known): rewind what it aimed at to
	/// it with ecs::Rewind(). An entity the client presents further back (one written by another
	/// client, or updated seldom: Presentation::delayTicks) is better rewound to the
	/// Presentation::tick the client sends itself, in an input or a message.
	double viewTick = 0;
};

/// Set on an entity spawned by simulation code both peers run (a projectile fired by an input), on
/// the server and on the client that predicts it (lightyear's PreSpawned). The client shows its own
/// entity at once; when the server's spawn of the same entity arrives, the client's becomes it
/// (Remote, Predicted) instead of a second one appearing. The two are matched by the tick being
/// simulated when PreSpawned was set (the server's ReplicationTick + 1, the client's
/// Timeline::simulationTick) and \a salt, which tells apart the entities spawned in one tick: the
/// shooter's network id (NetworkId on the server, Remote on the client), a shot index. A client
/// entity the server did not spawn is deleted once ClientConfig::predictionTimeoutTicks have passed.
struct PreSpawned
{
	uint64_t salt = 0;
};

/// Added where simulation code both peers run despawns an entity (a shot that hit; lightyear's
/// prediction despawn). It comes with flecs::Disabled: no query sees the entity from then on. The
/// server deletes the entity at the end of its tick, which despawns it on the clients as usual. A
/// client keeps it, disabled, until the server's despawn arrives, so a misprediction can bring it
/// back: the client removes the tag and enables the entity when a rollback goes back to before the
/// despawn (the replay despawns it again if it still happens), when the server sends a value of it
/// for that tick or later, or when the server has not despawned it within
/// ClientConfig::predictionTimeoutTicks. An entity replication does not know of (local to the
/// world) is deleted at the end of the frame, as in a world that is neither server nor client.
struct PredictedDespawn
{
};

/// Client: this entity is predicted. Its components with the Predict trait keep the locally
/// simulated value; a confirmed server value that differs from the prediction made for its tick
/// rolls the entity back and replays SimulatePhase.
struct Predicted
{
};

/// Client: the server despawned this entity (or it left this client's view), but what is
/// presented has not reached that moment yet: it stays, still interpolated, until it does, then
/// it is deleted. FindRemote no longer returns it.
struct Despawning
{
};

/// Client, on a remote entity with interpolated components: how it is presented this frame. A
/// game whose engine moves the entity itself (a multiplayer mod: the engine runs physics and
/// animation, the mod steers it) reads Interpolated<T> as the target and this to choose how to
/// get there: place the entity when snapped, steer it otherwise, and trust the target less as
/// staleTicks grows.
struct Presentation
{
	/// The server-tick time presented: Timeline::interpolationTick less the entity's own delay.
	double tick = 0;
	/// The entity's own delay, in ticks (how late and how seldom its values arrive).
	float delayTicks = 0;
	/// How far the presented time is past the entity's newest value, in ticks (0: between values
	/// received; the freshest of its interpolated components). Its owner stalled, values were
	/// lost, or the entity is at rest.
	float staleTicks = 0;
	/// Of staleTicks, the ticks extrapolated (Interpolate::extrapolateTicks), largest of its
	/// components.
	float extrapolatedTicks = 0;
	/// A value was placed this frame, not moved to: the first one, or a discontinuity (teleport,
	/// respawn). Set the entity there instead of steering it.
	bool snapped = false;
	/// A blend is running: from what was shown to a stream of values that restarted (after
	/// extrapolation, or from a new owner).
	bool blending = false;
};

/// Client: the value of T to present for a remote entity, interpolated at
/// Timeline::interpolationTick (T has the Interpolate trait).
template <class T>
struct Interpolated
{
	T value{};
};
} // namespace ecs
} // namespace MafiaNet
