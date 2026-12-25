/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Soak test of ECS replication (mafianet/ecs.h) on the SimulatedNetwork: one server world and
 *  dozens of client worlds over minutes of virtual time, on lossy, jittery, reordering links.
 *  The server world lives through every wave; each wave:
 *
 *    1. churn: entities spawn and despawn, values change, spatial entities move, a tag comes and
 *       goes, (HiddenFrom, client) / (VisibleTo, client) toggle, vehicles change owner; every
 *       client has an avatar it owns and steers (Writer::Owner, validated, some writes refused),
 *       sends inputs and chat messages; some clients crash (their peer restarted without a word)
 *       or leave and come back;
 *    2. quiesce: the links turn clean and the churn stops; every client must converge on what it
 *       may see (non-spatial entities, its interest view, its own entities, the overrides) with
 *       the server's values, owner-only components on the owner only, Controlled on what it owns,
 *       every chat message of the connection received, no orphan mirror, nothing rejected;
 *    3. live operator-new allocations (the replication bookkeeping on both sides) are recorded;
 *
 *    4. everybody leaves: every client entity, avatar and per-client relationship must be gone;
 *       the next wave reconnects them all at once.
 *
 *  From the third wave on, the number of live allocations must not grow, with every client gone
 *  (what the server keeps) or connected (both sides' bookkeeping).
 *
 *  Knobs (environment): MAFIANET_SOAK_SEED (default 1), MAFIANET_SOAK_ECS_CLIENTS (default 64),
 *  MAFIANET_SOAK_ECS_WAVES (default 8), MAFIANET_SOAK_ECS_PHASE_SECONDS (churn per wave, default 20).
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

#include "SimulatedNetwork.h"
#include "SoakSupport.h"

#include "mafianet/ecs.h"

using namespace MafiaNet;

namespace ecs_soak
{
struct Position
{
	float x = 0, y = 0;
};

struct Health
{
	int32_t value = 0;
};

// Written by the owner, validated by the server (|value| <= 100).
struct Steer
{
	int32_t value = 0;
};

// Seen by the owner only.
struct Wallet
{
	int32_t coins = 0;
};

struct Marked
{
};

struct Drive
{
	float dx = 0, dy = 0;
};

struct Chat
{
	uint32_t sequence = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>();
		world.component<Health>().member<int32_t>("value").add<ecs::Replicate>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
		world.component<Wallet>().member<int32_t>("coins").set(ecs::Replicate{ecs::Audience::Owner, ecs::Writer::Server});
		world.component<Marked>().add<ecs::Replicate>();
		world.component<Drive>().member<float>("dx").member<float>("dy").add<ecs::Input>();
		world.component<Chat>().member<uint32_t>("sequence").set(ecs::Message{ecs::Direction::ClientToServer});
	}
};
} // namespace ecs_soak

using namespace ecs_soak;

namespace ecs_soak_tests_detail
{
constexpr float MapSize = 2000;
constexpr float EnterRadius = 200, LeaveRadius = 240;
constexpr uint32_t FrameMs = 10;
constexpr uint32_t TimeoutMs = 5000;

struct Node
{
	RakPeer *peer = nullptr;
	std::unique_ptr<flecs::world> world;
	uint32_t chatsSent = 0; // this connection
	uint64_t awayUntilMs = 0;
	bool connecting = false;
};

class EcsSoak
{
public:
	EcsSoak(uint32_t seed, int clientCount)
	    : net(seed), random(seed)
	{
		// Slots for every client and its crashed predecessor still timing out, plus the handshakes in
		// flight (attempts beyond them are refused and retried). A connection slot keeps its
		// transport buffers once used, so the slots are all warm after the first waves.
		serverPeer = net.AddPeer(128, 96);
		serverPeer->SetMaximumPendingSessions(32, 0);
		serverPeer->SetTimeoutTime(TimeoutMs, UNASSIGNED_SYSTEM_ADDRESS);
		net.SetReceiveEnabled(serverPeer, false);
		server = std::make_unique<flecs::world>();
		SetUpServer();
		for (int i = 0; i < clientCount; ++i)
		{
			Node node;
			node.peer = net.AddPeer(1);
			PreparePeer(node.peer);
			nodes.push_back(std::move(node));
		}
	}

	~EcsSoak()
	{
		// The worlds go before the peers they replicate over (the network owns the peers).
		for (Node &node : nodes)
		{
			node.world.reset();
		}
		replicated = flecs::query<>();
		server.reset();
	}

	void Run(int waves, uint32_t phaseSeconds)
	{
		const auto wallStart = std::chrono::steady_clock::now();
		std::vector<Soak::AllocationSnapshot> quiesced, afterWave;
		for (int wave = 0; wave < waves; ++wave)
		{
			SCOPED_TRACE(testing::Message() << "wave " << wave);
			Lossy(true);
			for (Node &node : nodes)
			{
				if (!node.world && !node.connecting)
				{
					Connect(node);
				}
			}
			Churn(phaseSeconds * 1000 / FrameMs);
			Quiesce();
			quiesced.push_back(Soak::Allocations());
			const int authorized = Authorized();
			LeaveAndCheckRelease();
			afterWave.push_back(Soak::Allocations());
			std::printf("[ecs soak] wave %d: %zu entities, %d clients; quiesced: new blocks %" PRId64 " (%" PRId64 " bytes); all gone: %" PRId64 " (%" PRId64 " bytes)\n", wave,
			            Replicated().size(), authorized, quiesced.back().newBlocks, quiesced.back().newBytes, afterWave.back().newBlocks, afterWave.back().newBytes);
			if (HasFatalFailure())
			{
				return;
			}
		}
		const double wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - wallStart).count();
		std::printf("[ecs soak] %zu clients, %d waves, %" PRIu64 " s virtual in %.1f s wall: crashes %u, departures %u, connect retries %u, spawns %u, despawns %u, owner changes %u, "
		            "chats %u, owner writes refused %" PRIu64 ", datagrams sent %" PRIu64 " dropped %" PRIu64 "\n",
		            nodes.size(), waves, nowMs / 1000, wallSeconds, crashes, departures, retries, spawned, despawned, ownerChanges, chatsReceivedTotal, ownerWritesRefused,
		            net.DatagramsSent(), net.DatagramsDropped());
		EXPECT_GT(crashes + departures, 0u);
		EXPECT_GT(ownerChanges, 0u);
		EXPECT_GT(chatsReceivedTotal, 0u);
		EXPECT_GT(ownerWritesRefused, 0u) << "the validator never refused a write: it did not run";

		// The first waves warm every container and connection slot up. After that the live
		// allocations must not pile up, with every client gone (what the server keeps) or connected
		// (both sides' bookkeeping): each per-client set entry, pending mutation, client record or
		// grid record is a block of its own, so a leak of any of them shows here. Bytes are not
		// compared: transport buffers keep the capacity of their largest burst (the transport soak
		// covers those), which says nothing about leaks.
		// A snapshot holds what is in flight at that moment too (unacknowledged mutations, queued
		// and resent datagrams): with clients connected it swings by up to 10% from wave to wave,
		// with them all gone by about 1%. A leak shows as a rising floor: the lowest of the first
		// warm waves is compared with the lowest of the last ones (2% with every client gone, the
		// strict check; 10% connected, which catches per-client or per-entity leaks only).
		if (afterWave.size() >= 4 && Soak::CountsOperatorNew())
		{
			const size_t warm = 2, window = std::min<size_t>(3, afterWave.size() - warm);
			auto floor = [window](const auto &waves, size_t first)
			{
				int64_t lowest = waves[first].newBlocks;
				for (size_t i = first + 1; i < first + window; ++i)
				{
					lowest = std::min(lowest, waves[i].newBlocks);
				}
				return lowest;
			};
			const size_t last = afterWave.size() - window;
			EXPECT_LE(floor(afterWave, last) - floor(afterWave, warm), std::max<int64_t>(500, floor(afterWave, warm) / 50)) << "server blocks grew across waves";
			EXPECT_LE(floor(quiesced, last) - floor(quiesced, warm), std::max<int64_t>(2000, floor(quiesced, warm) / 10)) << "connected blocks grew across waves";
		}
		else if (!Soak::CountsOperatorNew())
		{
			std::printf("[ecs soak] sanitizer build: operator new is not counted (LSan reports leaks)\n");
		}
	}

private:
	// --- Setup ---------------------------------------------------------------------------------

	void SetUpServer()
	{
		flecs::world &w = *server;
		w.import <Protocol>();
		w.component<Steer>().set(ecs::Validate::With<Steer>([](flecs::entity, const Steer &proposed, flecs::entity)
		                                                    { return std::abs(proposed.value) <= 100; }));
		// Every client gets an avatar it owns, gone when it leaves, and looks from it.
		w.observer().with<ecs::AuthorizedClient>().event(flecs::OnAdd).each([this](flecs::iter &it, size_t row)
		                                                                    {
			flecs::entity client = it.entity(row);
			const Position p = RandomPoint();
			it.world().entity().add<ecs::Replicated>().set(p).set(ecs::Spatial{{p.x, p.y}}).set(Health{100}).set(Steer{0}).set(Wallet{0}).add<ecs::OwnedBy>(client).add<ecs::DespawnWithOwner>();
			client.set(ecs::InterestObserver{{p.x, p.y}, EnterRadius, LeaveRadius}); });
		w.observer<const ecs::ConnectedClient>().event<Chat>().each([this](flecs::iter &it, size_t row, const ecs::ConnectedClient &)
		                                                            {
			++chatsReceived[it.entity(row).id()];
			++chatsReceivedTotal; });
		replicated = w.query_builder().with<ecs::Replicated>().build();

		for (int i = 0; i < 300; ++i)
		{
			props.push_back(SpawnProp());
		}
		for (int i = 0; i < 40; ++i)
		{
			vehicles.push_back(props[static_cast<size_t>(i)].set(Steer{0}).set(Wallet{static_cast<int32_t>(i)}));
		}
		for (int i = 0; i < 1500; ++i)
		{
			spatials.push_back(SpawnSpatial());
		}

		ecs::ServerConfig config;
		config.interest = {{0, 0}, {MapSize, MapSize}, 50};
		w.set(ecs::Server{serverPeer, config});
		ASSERT_FALSE(w.has<ecs::ProtocolError>());
	}

	flecs::entity SpawnProp()
	{
		++spawned;
		return server->entity().add<ecs::Replicated>().set(Health{Int(0, 100)});
	}

	flecs::entity SpawnSpatial()
	{
		++spawned;
		const Position p = RandomPoint();
		return server->entity().add<ecs::Replicated>().set(p).set(ecs::Spatial{{p.x, p.y}}).set(Health{Int(0, 100)});
	}

	void PreparePeer(RakPeer *peer)
	{
		net.SetReceiveEnabled(peer, false);
		peer->SetTimeoutTime(TimeoutMs, UNASSIGNED_SYSTEM_ADDRESS);
	}

	void Connect(Node &node)
	{
		node.world = std::make_unique<flecs::world>();
		flecs::world &w = *node.world;
		w.import <Protocol>();
		// What we control gets our input.
		w.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                              { it.entity(row).set(Drive{}); });
		w.set(ecs::Client{node.peer});
		node.chatsSent = 0;
		node.connecting = true;
		if (net.StartConnect(node.peer, serverPeer) != CONNECTION_ATTEMPT_STARTED)
		{
			node.world.reset(); // still closing: retried shortly
			node.connecting = false;
			node.awayUntilMs = nowMs + 100;
		}
	}

	// --- Frames --------------------------------------------------------------------------------

	void Frame(bool churn)
	{
		net.Step(FrameMs);
		nowMs += FrameMs;
		if (churn)
		{
			ChurnServer();
		}
		server->progress();
		for (Node &node : nodes)
		{
			if (!node.world)
			{
				if (nowMs >= node.awayUntilMs)
				{
					Connect(node);
				}
				continue;
			}
			if (churn && IsAuthorized(*node.world))
			{
				ChurnClient(node);
			}
			node.world->progress();
			if (IsAuthorized(*node.world))
			{
				node.connecting = false;
			}
			else if (node.connecting)
			{
				// A refused or failed attempt (the server may still hold a crashed predecessor at
				// this address): start over shortly.
				const ConnectionState state = node.peer->GetConnectionState(net.AddressOf(serverPeer));
				if (state == IS_DISCONNECTED || state == IS_NOT_CONNECTED)
				{
					node.world.reset();
					node.connecting = false;
					node.awayUntilMs = nowMs + 500;
					++retries;
				}
			}
		}
	}

	void Churn(uint32_t frames)
	{
		// Each client may crash or leave once this wave, at a random frame.
		std::map<uint32_t, std::vector<size_t>> crashAt, leaveAt;
		for (size_t i = 0; i < nodes.size(); ++i)
		{
			const int roll = Int(0, 99);
			if (roll < 10)
			{
				crashAt[static_cast<uint32_t>(Int(frames / 4, frames * 3 / 4))].push_back(i);
			}
			else if (roll < 20)
			{
				leaveAt[static_cast<uint32_t>(Int(frames / 4, frames * 3 / 4))].push_back(i);
			}
		}
		for (uint32_t frame = 0; frame < frames; ++frame)
		{
			for (size_t i : crashAt[frame])
			{
				Crash(nodes[i]);
			}
			for (size_t i : leaveAt[frame])
			{
				Leave(nodes[i]);
			}
			Frame(true);
		}
	}

	void Crash(Node &node)
	{
		if (!node.world)
		{
			return;
		}
		++crashes;
		node.world.reset(); // no goodbye: the server times the connection out
		node.peer = net.RestartPeer(node.peer, 1);
		PreparePeer(node.peer);
		node.awayUntilMs = nowMs + static_cast<uint64_t>(Int(0, 2000));
		node.connecting = false;
	}

	void Leave(Node &node)
	{
		if (!node.world)
		{
			return;
		}
		++departures;
		node.peer->CloseConnection(net.AddressOf(serverPeer), true);
		node.world.reset();
		node.awayUntilMs = nowMs + static_cast<uint64_t>(Int(500, 3000));
		node.connecting = false;
	}

	void ChurnServer()
	{
		flecs::world &w = *server;
		// Values.
		for (int i = 0; i < 5; ++i)
		{
			RandomEntity().set(Health{Int(0, 100)});
		}
		// Spatial entities move.
		for (int i = 0; i < 20; ++i)
		{
			flecs::entity e = spatials[Index(spatials.size())];
			Position p = e.get<Position>();
			p.x = std::clamp(p.x + static_cast<float>(Int(-10, 10)), 0.0f, MapSize - 1);
			p.y = std::clamp(p.y + static_cast<float>(Int(-10, 10)), 0.0f, MapSize - 1);
			e.set(p).set(ecs::Spatial{{p.x, p.y}});
		}
		// Avatars follow their owner's steering; owners look from them.
		std::vector<std::pair<flecs::entity, flecs::entity>> avatars;
		w.query_builder().with<ecs::DespawnWithOwner>().with<ecs::OwnedBy>(flecs::Wildcard).build().each([&](flecs::entity e)
		                                                                                                 { avatars.emplace_back(e, e.target<ecs::OwnedBy>()); });
		for (auto &[avatar, client] : avatars)
		{
			Position p = avatar.get<Position>();
			const float steer = static_cast<float>(avatar.get<Steer>().value) / 50.0f;
			p.x = std::clamp(p.x + steer, 0.0f, MapSize - 1);
			p.y = std::clamp(p.y - steer, 0.0f, MapSize - 1);
			avatar.set(p).set(ecs::Spatial{{p.x, p.y}});
			if (frame % 10 == 0 && client.is_alive())
			{
				client.set(ecs::InterestObserver{{p.x, p.y}, EnterRadius, LeaveRadius});
			}
		}
		// Spawns and despawns.
		if (frame % 10 == 0)
		{
			const size_t prop = vehicles.size() + Index(props.size() - vehicles.size());
			props[prop].destruct();
			props[prop] = SpawnProp();
			const size_t s = Index(spatials.size());
			spatials[s].destruct();
			spatials[s] = SpawnSpatial();
			despawned += 2;
		}
		// Insertions and removals.
		if (frame % 5 == 0)
		{
			flecs::entity e = RandomEntity();
			if (e.has<Marked>())
			{
				e.remove<Marked>();
			}
			else
			{
				e.add<Marked>();
			}
		}
		// Per-client overrides.
		const std::vector<flecs::entity> clients = ClientEntities();
		if (!clients.empty() && frame % 20 == 0)
		{
			flecs::entity e = props[Index(props.size())];
			flecs::entity c = clients[Index(clients.size())];
			if (e.has<ecs::HiddenFrom>(c))
			{
				e.remove<ecs::HiddenFrom>(c);
			}
			else
			{
				e.add<ecs::HiddenFrom>(c);
			}
		}
		if (!clients.empty() && frame % 30 == 0)
		{
			flecs::entity e = spatials[Index(spatials.size())];
			flecs::entity c = clients[Index(clients.size())];
			if (e.has<ecs::VisibleTo>(c))
			{
				e.remove<ecs::VisibleTo>(c);
			}
			else
			{
				e.add<ecs::VisibleTo>(c);
			}
		}
		// Vehicles change hands.
		if (!clients.empty() && frame % 50 == 0)
		{
			flecs::entity v = vehicles[Index(vehicles.size())];
			if (Int(0, 2) == 0)
			{
				v.remove<ecs::OwnedBy>(flecs::Wildcard);
			}
			else
			{
				v.add<ecs::OwnedBy>(clients[Index(clients.size())]);
			}
			v.set(Wallet{Int(0, 1000)});
			++ownerChanges;
		}
		++frame;
	}

	void ChurnClient(Node &node)
	{
		flecs::world &w = *node.world;
		std::vector<flecs::entity> controlled;
		w.query_builder().with<ecs::Controlled>().build().each([&](flecs::entity e)
		                                                       { controlled.push_back(e); });
		for (flecs::entity e : controlled)
		{
			if (Int(0, 4) == 0)
			{
				e.set(Steer{Int(0, 99) == 0 ? 500 : Int(-100, 100)}); // 1 in 100 is refused
			}
			e.set(Drive{static_cast<float>(Int(-1, 1)), static_cast<float>(Int(-1, 1))});
		}
		if (Int(0, 49) == 0)
		{
			ecs::SendToServer(w, Chat{++node.chatsSent});
		}
	}

	// --- Quiesce and checks --------------------------------------------------------------------

	void Lossy(bool lossy)
	{
		SimulatedNetwork::LinkRule rule;
		if (lossy)
		{
			rule.lossPercent = 5;
			rule.delayMs = 30;
			rule.jitterMs = 20;
			rule.reorderPerThousand = 20;
			rule.reorderDelayMs = 40;
		}
		else
		{
			rule.delayMs = 5;
		}
		net.SetDefaultLink(rule);
		for (Node &node : nodes)
		{
			net.SetLinkBothWays(node.peer, serverPeer, rule);
		}
	}

	void Quiesce()
	{
		Lossy(false);
		// The observers settle where the avatars stopped.
		for (flecs::entity client : ClientEntities())
		{
			for (auto &[avatar, owner] : AvatarsOf(client))
			{
				(void) owner;
				const Position p = avatar.get<Position>();
				client.set(ecs::InterestObserver{{p.x, p.y}, EnterRadius, LeaveRadius});
			}
		}
		bool converged = false;
		for (uint32_t ms = 0; ms < 60000 && !converged; ms += FrameMs)
		{
			Frame(false);
			converged = ms % 500 == 0 && Mismatches(false) == 0;
		}
		// A few more frames, so the server's per-client counters reflect the quiet state.
		for (int i = 0; i < 20; ++i)
		{
			Frame(false);
		}
		EXPECT_TRUE(converged) << "clients did not converge after the churn";
		if (!converged)
		{
			Mismatches(true);
		}
		CheckCounters();
	}

	// What \a client may see of \a e: 1 must, 0 must not, -1 either (between the interest radii).
	int Expected(flecs::entity e, flecs::entity client, const ecs::InterestObserver *observer)
	{
		const flecs::entity owner = e.target<ecs::OwnedBy>();
		if (owner == client)
		{
			return 1;
		}
		if (e.has<ecs::HiddenFrom>(client))
		{
			return 0;
		}
		if (e.has<ecs::VisibleTo>(client))
		{
			return 1;
		}
		const auto *spatial = e.try_get<ecs::Spatial>();
		if (!spatial)
		{
			return 1;
		}
		if (!observer)
		{
			return 0;
		}
		const float dx = spatial->position.x - observer->position.x, dy = spatial->position.y - observer->position.y;
		const float distance = std::sqrt(dx * dx + dy * dy);
		if (distance < EnterRadius * 0.95f)
		{
			return 1;
		}
		if (distance > LeaveRadius * 1.05f)
		{
			return 0;
		}
		return -1;
	}

	// Mismatches between every authorized client and what the server says it should hold.
	uint64_t Mismatches(bool report)
	{
		uint64_t count = 0;
		int reported = 0;
		auto mismatch = [&](const std::string &what)
		{
			++count;
			if (report && reported++ < 20)
			{
				ADD_FAILURE() << what;
			}
		};
		const std::vector<flecs::entity> entities = Replicated();
		std::unordered_set<uint64_t> liveIds;
		for (flecs::entity e : entities)
		{
			liveIds.insert(e.get<ecs::NetworkId>().value);
		}
		for (Node &node : nodes)
		{
			if (!node.world || !IsAuthorized(*node.world))
			{
				mismatch("a client is not authorized");
				continue;
			}
			flecs::world &w = *node.world;
			const flecs::entity client = ClientEntityOf(node);
			if (!client.is_valid())
			{
				mismatch("an authorized client has no client entity");
				continue;
			}
			const auto *observer = client.try_get<ecs::InterestObserver>();
			for (flecs::entity e : entities)
			{
				const flecs::entity_t mirrorId = ecs::FindRemote(w, e);
				const flecs::entity mirror(w, mirrorId);
				const bool mirrored = mirrorId && mirror.is_alive() && mirror.has<ecs::Remote>();
				const int expected = Expected(e, client, observer);
				if (expected == 1 && !mirrored)
				{
					mismatch("entity " + std::to_string(e.id()) + " missing on client " + std::to_string(client.id()));
				}
				if (expected == 0 && mirrored)
				{
					mismatch("entity " + std::to_string(e.id()) + " shown to client " + std::to_string(client.id()));
				}
				if (!mirrored)
				{
					continue;
				}
				const bool owned = e.target<ecs::OwnedBy>() == client;
				if (mirror.get<Health>().value != e.get<Health>().value)
				{
					mismatch("health differs on entity " + std::to_string(e.id()));
				}
				if (e.has<Position>() && (!mirror.has<Position>() || mirror.get<Position>().x != e.get<Position>().x || mirror.get<Position>().y != e.get<Position>().y))
				{
					mismatch("position differs on entity " + std::to_string(e.id()));
				}
				if (mirror.has<Marked>() != e.has<Marked>())
				{
					mismatch("tag differs on entity " + std::to_string(e.id()));
				}
				if (mirror.has<Wallet>() != (owned && e.has<Wallet>()))
				{
					mismatch("wallet on the wrong client for entity " + std::to_string(e.id()));
				}
				else if (owned && e.has<Wallet>() && mirror.get<Wallet>().coins != e.get<Wallet>().coins)
				{
					mismatch("wallet differs on entity " + std::to_string(e.id()));
				}
				if (!owned && e.has<Steer>() && (!mirror.has<Steer>() || mirror.get<Steer>().value != e.get<Steer>().value))
				{
					mismatch("steering differs on entity " + std::to_string(e.id()));
				}
				if (mirror.has<ecs::Controlled>() != owned)
				{
					mismatch("Controlled wrong on entity " + std::to_string(e.id()));
				}
			}
			// No orphan: every mirror stands for a live replicated server entity.
			w.each([&](flecs::entity mirror, const ecs::Remote &remote)
			       {
				if (!liveIds.count(remote.networkId)){
					mismatch("orphan mirror " + std::to_string(mirror.id()));
} });
			// Every chat message of this connection arrived.
			if (chatsReceived[client.id()] != node.chatsSent)
			{
				mismatch("client " + std::to_string(client.id()) + " sent " + std::to_string(node.chatsSent) + " chats, server got " + std::to_string(chatsReceived[client.id()]));
			}
		}
		return count;
	}

	void CheckCounters()
	{
		for (Node &node : nodes)
		{
			if (node.world)
			{
				if (const auto *stats = node.world->try_get<ecs::ReplicationStats>())
				{
					EXPECT_EQ(0u, stats->rejected) << "a client rejected what the server sent";
				}
			}
		}
		server->each([&](flecs::entity, const ecs::ConnectedClient &, const ecs::ReplicationStats &stats)
		             { EXPECT_EQ(0u, stats.rejected) << "the server rejected what a client sent"; });
		uint64_t refused = 0;
		server->each([&](flecs::entity, const ecs::ConnectedClient &, const ecs::ReplicationStats &stats)
		             { refused += stats.ownerWritesRefused; });
		ownerWritesRefused = std::max(ownerWritesRefused, refused);
	}

	void LeaveAndCheckRelease()
	{
		for (Node &node : nodes)
		{
			if (node.world)
			{
				node.peer->CloseConnection(net.AddressOf(serverPeer), true);
			}
		}
		for (uint32_t ms = 0; ms < 3 * TimeoutMs && server->count<ecs::ConnectedClient>() > 0; ms += FrameMs)
		{
			Frame(false);
		}
		EXPECT_EQ(0, server->count<ecs::ConnectedClient>()) << "client entities left behind";
		int owned = 0, avatars = 0, overrides = 0;
		for (flecs::entity e : Replicated())
		{
			owned += e.has<ecs::OwnedBy>(flecs::Wildcard) ? 1 : 0;
			avatars += e.has<ecs::DespawnWithOwner>() ? 1 : 0;
			overrides += e.has<ecs::HiddenFrom>(flecs::Wildcard) || e.has<ecs::VisibleTo>(flecs::Wildcard) ? 1 : 0;
		}
		EXPECT_EQ(0, owned) << "entities still owned by a gone client";
		EXPECT_EQ(0, avatars) << "avatars outlived their owner";
		EXPECT_EQ(0, overrides) << "per-client relationships outlived their client";
		for (Node &node : nodes)
		{
			node.world.reset();
			node.connecting = false;
			node.awayUntilMs = 0;
		}
		chatsReceived.clear();
		// Let the closed connections go before the next wave reconnects.
		for (int i = 0; i < 100; ++i)
		{
			Frame(false);
		}
	}

	// --- Helpers -------------------------------------------------------------------------------

	static bool IsAuthorized(flecs::world &w)
	{
		const auto *status = w.try_get<ecs::ClientStatus>();
		return status && status->state == ecs::ClientStatus::State::Authorized;
	}

	int Authorized()
	{
		int count = 0;
		for (Node &node : nodes)
		{
			count += node.world && IsAuthorized(*node.world) ? 1 : 0;
		}
		return count;
	}

	flecs::entity ClientEntityOf(Node &node)
	{
		const PeerGuid guid = ToPeerGuid(node.peer->GetMyGUID());
		flecs::entity found;
		server->each([&](flecs::entity e, const ecs::ConnectedClient &connected)
		             {
			if (connected.guid == guid){
				found = e;
} });
		return found;
	}

	std::vector<flecs::entity> ClientEntities()
	{
		std::vector<flecs::entity> out;
		server->query_builder().with<ecs::AuthorizedClient>().build().each([&](flecs::entity e)
		                                                                   { out.push_back(e); });
		return out;
	}

	std::vector<std::pair<flecs::entity, flecs::entity>> AvatarsOf(flecs::entity client)
	{
		std::vector<std::pair<flecs::entity, flecs::entity>> out;
		server->query_builder().with<ecs::DespawnWithOwner>().with<ecs::OwnedBy>(client).build().each([&](flecs::entity e)
		                                                                                              { out.emplace_back(e, client); });
		return out;
	}

	std::vector<flecs::entity> Replicated()
	{
		std::vector<flecs::entity> out;
		replicated.each([&](flecs::entity e)
		                { out.push_back(e); });
		return out;
	}

	flecs::entity RandomEntity() { return Int(0, 1) == 0 ? props[Index(props.size())] : spatials[Index(spatials.size())]; }

	Position RandomPoint() { return {static_cast<float>(Int(0, static_cast<int>(MapSize) - 1)), static_cast<float>(Int(0, static_cast<int>(MapSize) - 1))}; }

	int Int(int low, int high) { return std::uniform_int_distribution<int>(low, high)(random); }

	size_t Index(size_t size) { return static_cast<size_t>(Int(0, static_cast<int>(size) - 1)); }

	static bool HasFatalFailure() { return testing::Test::HasFatalFailure(); }

	// Declared first: the network owns the peers, which outlive the worlds.
	SimulatedNetwork net;
	std::mt19937 random;
	RakPeer *serverPeer = nullptr;
	std::unique_ptr<flecs::world> server;
	flecs::query<> replicated;
	std::vector<Node> nodes;
	std::vector<flecs::entity> props, vehicles, spatials;
	std::map<flecs::entity_t, uint32_t> chatsReceived;
	uint64_t nowMs = 0;
	uint32_t frame = 0;
	uint32_t crashes = 0, departures = 0, retries = 0, spawned = 0, despawned = 0, ownerChanges = 0, chatsReceivedTotal = 0;
	uint64_t ownerWritesRefused = 0;
};

TEST(EcsSoak, ReplicationUnderLossChurnAndReconnects)
{
	const uint32_t seed = Soak::EnvUInt("MAFIANET_SOAK_SEED", 1);
	SCOPED_TRACE(testing::Message() << "seed " << seed << " (rerun with MAFIANET_SOAK_SEED=" << seed << ")");
	EcsSoak soak(seed, static_cast<int>(Soak::EnvUInt("MAFIANET_SOAK_ECS_CLIENTS", 64)));
	soak.Run(static_cast<int>(Soak::EnvUInt("MAFIANET_SOAK_ECS_WAVES", 8)), Soak::EnvUInt("MAFIANET_SOAK_ECS_PHASE_SECONDS", 20));
}
} // namespace ecs_soak_tests_detail

using namespace ecs_soak_tests_detail;
