/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  A server flecs::world and client worlds over the in-process SimulatedNetwork, for the ECS
 *  replication tests. Each world drains its own peer (the harness's Receive is disabled), and a
 *  Frame() advances the virtual clock then runs every world's pipeline once.
 */

#pragma once

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/ecs.h"

namespace MafiaNet
{
namespace ecstest
{
struct ClientNode
{
	RakPeer *peer = nullptr;
	std::unique_ptr<flecs::world> world;
};

class EcsNet : public ::testing::Test
{
protected:
	// Declared first: the peers outlive the worlds that replicate over them.
	SimulatedNetwork net;
	RakPeer *serverPeer = nullptr;
	flecs::world server;
	std::vector<ClientNode> clients;
	uint32_t frameMs = 10;

	// Imports the protocol module (both peers must agree).
	virtual void Register(flecs::world &world) = 0;

	// What a client imports; the same protocol by default.
	virtual void RegisterClient(flecs::world &world) { Register(world); }

	// Server-only setup before the server starts (validators, systems).
	virtual void SetUpServer(flecs::world &) {}

	void StartServer(ecs::ServerConfig config = {})
	{
		serverPeer = net.AddPeer(32, 32);
		net.SetReceiveEnabled(serverPeer, false);
		Register(server);
		SetUpServer(server);
		server.set(ecs::Server{serverPeer, config});
		ASSERT_FALSE(server.has<ecs::ProtocolError>()) << server.get<ecs::ProtocolError>().message;
	}

	// A client world whose peer is connecting; \a setUp runs before the client starts.
	flecs::world &AddClient(ecs::ClientConfig config = {}, const std::function<void(flecs::world &)> &setUp = {})
	{
		ClientNode node;
		node.peer = net.AddPeer(1);
		net.SetReceiveEnabled(node.peer, false);
		node.world = std::make_unique<flecs::world>();
		RegisterClient(*node.world);
		if (setUp)
		{
			setUp(*node.world);
		}
		node.world->set(ecs::Client{node.peer, config});
		EXPECT_FALSE(node.world->has<ecs::ProtocolError>());
		EXPECT_EQ(CONNECTION_ATTEMPT_STARTED, net.StartConnect(node.peer, serverPeer));
		clients.push_back(std::move(node));
		return *clients.back().world;
	}

	void Frame()
	{
		net.Step(frameMs);
		server.progress();
		for (auto &client : clients)
		{
			client.world->progress();
		}
	}

	void Frames(int count)
	{
		for (int i = 0; i < count; ++i)
		{
			Frame();
		}
	}

	bool RunUntil(const std::function<bool()> &condition, uint32_t maxMs = 5000)
	{
		for (uint32_t elapsed = 0; elapsed < maxMs; elapsed += frameMs)
		{
			if (condition())
			{
				return true;
			}
			Frame();
		}
		return condition();
	}

	static bool Authorized(flecs::world &client)
	{
		const auto *status = client.try_get<ecs::ClientStatus>();
		return status && status->state == ecs::ClientStatus::State::Authorized;
	}

	bool AllAuthorized()
	{
		for (auto &client : clients)
		{
			if (!Authorized(*client.world))
			{
				return false;
			}
		}
		return true;
	}

	static flecs::entity Mirror(flecs::world &client, flecs::entity serverEntity)
	{
		return flecs::entity(client, ecs::FindRemote(client, serverEntity));
	}

	// The mirror exists and was spawned (not only a placeholder).
	static bool Spawned(flecs::world &client, flecs::entity serverEntity)
	{
		flecs::entity mirror = Mirror(client, serverEntity);
		return mirror.is_valid() && mirror.is_alive() && mirror.has<ecs::Remote>();
	}

	flecs::entity ClientEntity(size_t index)
	{
		const PeerGuid guid = ToPeerGuid(clients[index].peer->GetMyGUID());
		flecs::entity found;
		server.each([&](flecs::entity entity, const ecs::ConnectedClient &connected)
		            {
			if (connected.guid == guid){
				found = entity;
} });
		return found;
	}

	// The server's counters for client \a index (zero before its first pass).
	ecs::ReplicationStats ServerStats(size_t index)
	{
		flecs::entity entity = ClientEntity(index);
		const auto *stats = entity.is_valid() ? entity.try_get<ecs::ReplicationStats>() : nullptr;
		return stats ? *stats : ecs::ReplicationStats{};
	}

	static ecs::ReplicationStats ClientStats(flecs::world &client)
	{
		const auto *stats = client.try_get<ecs::ReplicationStats>();
		return stats ? *stats : ecs::ReplicationStats{};
	}
};
} // namespace ecstest
} // namespace MafiaNet
