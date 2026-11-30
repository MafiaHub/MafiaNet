/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication (mafianet/ecs.h): a small arena game written as Flecs systems.
 *
 *    EcsReplication                     server and two clients in one process, for 5 seconds
 *    EcsReplication server [port]       a server
 *    EcsReplication client host [port]  a client
 *
 *  Every client gets an avatar it owns and drives with inputs: the server simulates it from the
 *  inputs, the client predicts it (rolling back on a misprediction), and the other clients see
 *  it interpolated. Crates are streamed by distance (interest management), and each client
 *  writes its own nickname, which the server validates and replicates to everyone.
 */

#include "mafianet/ecs.h"
#include "mafianet/peer_interface.h"
#include "mafianet/sleep.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace MafiaNet;

namespace
{
// ---- The shared protocol: both peers register the same names ----

struct Position
{
	float x = 0, y = 0;
};

// Written by the owning client (Writer::Owner), validated by the server.
struct Nickname
{
	std::string text;
	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & text;
	}
};

struct Crate
{
};

struct Drive
{
	float dx = 0, dy = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

void RegisterProtocol(flecs::world &world)
{
	ecs::Replicate<Position>(world, "Position");
	ecs::Replicate<Crate>(world, "Crate");
	ecs::Replicate<Nickname>(world, "Nickname", ecs::RuleOptions{ecs::Audience::All, ecs::Writer::Owner});
	ecs::AddInput<Drive>(world, "Drive");
}

// The game rule both sides run: an avatar moves by its driver's input, 2 units a tick at most.
void Step(flecs::entity avatar, const Drive &drive)
{
	Position p = avatar.get<Position>();
	p.x += std::fmax(-2.0f, std::fmin(2.0f, drive.dx));
	p.y += std::fmax(-2.0f, std::fmin(2.0f, drive.dy));
	avatar.set(p);
}

// ---- Server ----

void SetUpServer(flecs::world &world)
{
	RegisterProtocol(world);
	ecs::ValidateOwnerWrites<Nickname>(world, [](flecs::entity, const Nickname &proposed, flecs::entity)
	                                   { return !proposed.text.empty() && proposed.text.size() <= 16; });

	// Crates on a grid, streamed by distance.
	for (int x = 0; x < 10; ++x)
		for (int y = 0; y < 10; ++y)
		{
			const Position p{x * 100.0f, y * 100.0f};
			world.entity().add<ecs::Replicated>().add<Crate>().set(p).set(ecs::Spatial{{p.x, p.y}});
		}

	// Each new client gets an avatar it owns, and observes from it.
	world.observer().with<ecs::AuthorizedClient>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
	                                                                        {
		flecs::entity client = it.entity(row);
		flecs::world w = client.world();
		w.entity().add<ecs::Replicated>().set(Position{500, 500}).set(ecs::Spatial{{500, 500}}).set(Nickname{"player"}).set(ecs::Owner{client.id()});
		client.set(ecs::InterestObserver{{500, 500}, 250, 300}); });

	// Simulate avatars from their owner's input; observers follow their avatar.
	world.system<const ecs::Owner, const Position>("MoveAvatars").kind(flecs::OnUpdate).each([](flecs::entity avatar, const ecs::Owner &owner, const Position &)
	                                                                                         {
		flecs::entity client(avatar.world(), owner.client);
		if (!client.is_alive())
			return;
		if (const auto *drive = client.try_get<ecs::ActionState<Drive>>())
			Step(avatar, drive->value);
		const Position &p = avatar.get<Position>();
		avatar.set(ecs::Spatial{{p.x, p.y}});
		if (const auto *observer = client.try_get<ecs::InterestObserver>())
		{
			ecs::InterestObserver moved = *observer;
			moved.position = {p.x, p.y};
			client.set(moved);
		} });
}

// ---- Client ----

void SetUpClient(flecs::world &world, int seat)
{
	RegisterProtocol(world);
	ecs::Interpolate<Position>(world, &Lerp);
	ecs::Predict<Position>(world);

	// One prediction step, also used to replay ticks after a misprediction.
	auto step = [](flecs::world &w, uint32_t)
	{
		const Drive drive = ecs::GetInput<Drive>(w);
		std::vector<flecs::entity> mine;
		ecs_iter_t it = ecs_each_id(w, w.id<ecs::Predicted>());
		while (ecs_each_next(&it))
			for (int32_t i = 0; i < it.count; ++i)
				mine.push_back(flecs::entity(w, it.entities[i]));
		for (auto &avatar : mine)
			if (avatar.has<Position>())
				Step(avatar, drive);
	};
	ecs::SetRollbackStep(world, step);

	// Input: drive in a circle, each seat its own way.
	world.system("Drive").kind(flecs::OnUpdate).run([seat](flecs::iter &it)
	                                                {
		flecs::world w = it.world();
		const float angle = static_cast<float>(w.get<ecs::Timeline>().simulationTick) * 0.05f + static_cast<float>(seat);
		ecs::SetInput(w, Drive{2.0f * std::cos(angle), 2.0f * std::sin(angle)}); });
	world.system("Predict").kind(flecs::OnUpdate).run([step](flecs::iter &it)
	                                                  {
		flecs::world w = it.world();
		step(w, w.get<ecs::Timeline>().simulationTick); });

	// Write our nickname once we control an avatar.
	world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([seat](flecs::iter &it, size_t row)
	                                                                  { it.entity(row).set(Nickname{"seat-" + std::to_string(seat)}); });
}

void Report(const char *label, flecs::world &world)
{
	int crates = 0, avatars = 0;
	std::string names;
	world.each([&](flecs::entity e, const ecs::Remote &)
	           {
		if (e.has<Crate>())
			++crates;
		else if (const auto *name = e.try_get<Nickname>())
		{
			++avatars;
			names += " " + name->text + (e.has<ecs::Controlled>() ? "(me)" : "");
		} });
	const auto &timeline = world.get<ecs::Timeline>();
	std::printf("%s: %d crates in view, %d avatars:%s | tick %u, sim %u, %.1f ms/tick, %u rollbacks\n", label, crates, avatars, names.c_str(), timeline.latestServerTick,
	            timeline.simulationTick, timeline.tickMs, timeline.rollbacks);
}

struct PeerDeleter
{
	void operator()(RakPeerInterface *peer) const
	{
		peer->Shutdown(100);
		RakPeerInterface::DestroyInstance(peer);
	}
};
using PeerPtr = std::unique_ptr<RakPeerInterface, PeerDeleter>;

PeerPtr StartPeer(unsigned short port, unsigned connections)
{
	PeerPtr peer(RakPeerInterface::GetInstance());
	SocketDescriptor socket(port, nullptr);
	if (peer->Startup(connections, &socket, 1) != RAKNET_STARTED)
		return nullptr;
	peer->SetMaximumIncomingConnections(static_cast<unsigned short>(port ? connections : 0));
	return peer;
}

int RunServer(unsigned short port)
{
	PeerPtr peer = StartPeer(port, 32);
	if (!peer)
		return 1;
	flecs::world world;
	SetUpServer(world);
	ecs::StartServer(world, *peer, ecs::ServerConfig{ecs::VisibilityPolicy::All, true, {{-100, -100}, {1100, 1100}, 50}});
	std::printf("Server on port %u\n", port);
	for (;;)
	{
		world.progress();
		RakSleep(16);
	}
}

int RunClient(const char *host, unsigned short port, int seat, int seconds)
{
	PeerPtr peer = StartPeer(0, 1);
	if (!peer)
		return 1;
	flecs::world world;
	SetUpClient(world, seat);
	ecs::StartClient(world, *peer);
	peer->Connect(host, port, nullptr, 0);
	for (int frame = 0; seconds <= 0 || frame < seconds * 60; ++frame)
	{
		world.progress();
		if (frame % 60 == 59)
			Report("client", world);
		RakSleep(16);
	}
	return 0;
}

int RunDemo()
{
	const unsigned short port = 61234;
	PeerPtr serverPeer = StartPeer(port, 4);
	if (!serverPeer)
		return 1;
	flecs::world server;
	SetUpServer(server);
	ecs::StartServer(server, *serverPeer, ecs::ServerConfig{ecs::VisibilityPolicy::All, true, {{-100, -100}, {1100, 1100}, 50}});

	PeerPtr peers[2] = {StartPeer(0, 1), StartPeer(0, 1)};
	flecs::world clients[2];
	for (int i = 0; i < 2; ++i)
	{
		SetUpClient(clients[i], i);
		ecs::StartClient(clients[i], *peers[i]);
		peers[i]->Connect("127.0.0.1", port, nullptr, 0);
	}
	for (int frame = 0; frame < 300; ++frame)
	{
		server.progress();
		for (auto &client : clients)
			client.progress();
		if (frame % 60 == 59)
		{
			Report("seat-0", clients[0]);
			Report("seat-1", clients[1]);
		}
		RakSleep(16);
	}
	for (auto &client : clients)
		ecs::Stop(client);
	ecs::Stop(server);
	return 0;
}
}

int main(int argc, char **argv)
{
	if (argc >= 2 && std::strcmp(argv[1], "server") == 0)
		return RunServer(static_cast<unsigned short>(argc >= 3 ? std::atoi(argv[2]) : 61234));
	if (argc >= 3 && std::strcmp(argv[1], "client") == 0)
		return RunClient(argv[2], static_cast<unsigned short>(argc >= 4 ? std::atoi(argv[3]) : 61234), 0, 0);
	return RunDemo();
}
