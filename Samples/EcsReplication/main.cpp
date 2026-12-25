/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication (mafianet/ecs.h): a small arena game written as Flecs modules.
 *
 *    EcsReplication                     server and two clients in one process, for 5 seconds
 *    EcsReplication server [port]       a server
 *    EcsReplication client host [port]  a client
 *
 *  arena::Protocol is imported by both peers: the replicated types, their traits, and the
 *  simulation (a SimulatePhase system). arena::ServerGame and arena::ClientGame add each side's
 *  rules. Every client gets an avatar it owns and drives with inputs: the server simulates it
 *  from the inputs, the client predicts it (rolling back on a misprediction), and the other
 *  clients see it interpolated. Crates are streamed by distance (interest management), each
 *  client writes its own nickname, which the server validates, and the server greets every
 *  client with a message.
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

using namespace MafiaNet;

namespace arena
{
struct Position
{
	float x = 0, y = 0;
};

// Written by the owning client (Writer::Owner), validated by the server.
struct Nickname
{
	std::string text;
};

struct Crate
{
};

// An input: where the owner wants its avatar to go this tick.
struct Drive
{
	float dx = 0, dy = 0;
};

// A message the server sends each client when it joins.
struct Welcome
{
	std::string text;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

// The protocol and the simulation, imported by both peers.
struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();

		// Positions travel as centimetres within the arena's bounds (17 bits an axis), each change
		// as a few bits against what the client acknowledged.
		world.component<Position>()
		    .member<float>("x")
		    .range(-200, 1200)
		    .member<float>("y")
		    .range(-200, 1200)
		    .set(ecs::Quantize{0.01})
		    .add<ecs::Replicate>()
		    .add<ecs::Predict>()
		    .set(ecs::Interpolate::With(&Lerp));
		world.component<Nickname>().member<std::string>("text").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner});
		world.component<Crate>().add<ecs::Replicate>();
		world.component<Drive>().member<float>("dx").member<float>("dy").add<ecs::Input>();
		world.component<Welcome>().member<std::string>("text").set(ecs::Message{ecs::Direction::ServerToClient});

		// The game rule: an avatar moves by its driver's input, 2 units a tick at most. The server
		// runs it for every avatar; a client runs it for the avatar it predicts, and again for
		// every tick a rollback replays.
		world.system<Position, const Drive>("Move").kind<ecs::SimulatePhase>().each([](flecs::entity avatar, Position &p, const Drive &drive)
		                                                                            {
			p.x += std::fmax(-2.0f, std::fmin(2.0f, drive.dx));
			p.y += std::fmax(-2.0f, std::fmin(2.0f, drive.dy));
			avatar.modified<Position>(); });
	}
};

// The server's rules.
struct ServerGame
{
	ServerGame(flecs::world &world)
	{
		world.module<ServerGame>();
		world.import <Protocol>();
		world.component<Nickname>().set(ecs::Validate::With<Nickname>([](flecs::entity, const Nickname &proposed, flecs::entity)
		                                                              { return !proposed.text.empty() && proposed.text.size() <= 16; }));

		// Each new client gets an avatar it owns (gone when it leaves), a point of view, and a greeting.
		world.observer("Join").with<ecs::AuthorizedClient>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                              {
			flecs::entity client = it.entity(row);
			flecs::world w = it.world();
			w.entity()
			    .add<ecs::Replicated>()
			    .set(Position{500, 500})
			    .set(ecs::Spatial{{500, 500}})
			    .set(Nickname{"player"})
			    .add<ecs::OwnedBy>(client)
			    .add<ecs::DespawnWithOwner>();
			client.set(ecs::InterestObserver{{500, 500}, 250, 300});
			ecs::SendToClients(w, Welcome{"welcome to the arena"}, ecs::ToClients::Only(client)); });

		// After the simulation: avatars move on the interest grid, and their owners look from them.
		world.system<const Position>("Follow").with<ecs::OwnedBy>(flecs::Wildcard).kind(flecs::PostUpdate).each([](flecs::entity avatar, const Position &p)
		                                                                                                        {
			avatar.set(ecs::Spatial{{p.x, p.y}});
			flecs::entity client = avatar.target<ecs::OwnedBy>();
			if (const auto *observer = client.try_get<ecs::InterestObserver>())
			{
				ecs::InterestObserver moved = *observer;
				moved.position = {p.x, p.y};
				client.set(moved);
			} });
	}
};

// The level: crates on a grid, streamed by distance. (Entities belong outside the module scope.)
void SpawnCrates(flecs::world &world)
{
	for (int x = 0; x < 10; ++x)
	{
		for (int y = 0; y < 10; ++y)
		{
			const Position p{x * 100.0f, y * 100.0f};
			world.entity().add<ecs::Replicated>().add<Crate>().set(p).set(ecs::Spatial{{p.x, p.y}});
		}
	}
}

// Singleton read by ClientGame: which seat this client is (its name and driving pattern).
struct Seat
{
	int index = 0;
};

// A client's rules.
struct ClientGame
{
	ClientGame(flecs::world &world)
	{
		world.module<ClientGame>();
		world.import <Protocol>();

		// Once we control an avatar: give it our input, and write our nickname.
		world.observer("TakeControl").with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
		                                                                               {
			const int seat = it.world().get<Seat>().index;
			it.entity(row).set(Drive{}).set(Nickname{"seat-" + std::to_string(seat)}); });

		// The input: drive in a circle, each seat its own way. Written in place, before SimulatePhase.
		world.system<Drive>("Steer").with<ecs::Controlled>().kind(flecs::OnUpdate).each([](flecs::iter &it, size_t, Drive &drive)
		                                                                                {
			flecs::world w = it.world();
			const float angle = static_cast<float>(w.get<ecs::Timeline>().simulationTick) * 0.05f + static_cast<float>(w.get<Seat>().index);
			drive = Drive{2.0f * std::cos(angle), 2.0f * std::sin(angle)}; });

		world.observer<const ecs::Client>("Greeting").event<Welcome>().each([](flecs::iter &it, size_t, const ecs::Client &)
		                                                                    { std::printf("seat-%d: server says \"%s\"\n", it.world().get<Seat>().index, it.param<Welcome>()->text.c_str()); });
	}
};
} // namespace arena

namespace main_detail
{
void Report(const char *label, flecs::world &world)
{
	int crates = 0, avatars = 0;
	std::string names;
	world.each([&](flecs::entity e, const ecs::Remote &)
	           {
		if (e.has<arena::Crate>()){
			++crates;
}
		else if (const auto *name = e.try_get<arena::Nickname>())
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
	{
		return nullptr;
	}
	peer->SetMaximumIncomingConnections(static_cast<unsigned short>(port ? connections : 0));
	return peer;
}

ecs::ServerConfig ArenaConfig()
{
	ecs::ServerConfig config;
	config.interest = {{-100, -100}, {1100, 1100}, 50};
	return config;
}

ecs::ClientConfig PredictingConfig()
{
	ecs::ClientConfig config;
	config.predictControlled = true;
	return config;
}

// A client world: the seat first, then the game module, then the role.
void SetUpClient(flecs::world &world, RakPeerInterface &peer, int seat)
{
	world.set(arena::Seat{seat});
	world.import <arena::ClientGame>();
	world.set(ecs::Client{&peer, PredictingConfig()});
}

int RunServer(unsigned short port)
{
	PeerPtr peer = StartPeer(port, 32);
	if (!peer)
	{
		return 1;
	}
	flecs::world world;
	world.import <arena::ServerGame>();
	arena::SpawnCrates(world);
	world.set(ecs::Server{peer.get(), ArenaConfig()});
	std::printf("Server on port %u\n", port);
	for (;;)
	{
		world.progress();
		RakSleep(16);
	}
}

int RunClient(const char *host, unsigned short port, int seconds)
{
	PeerPtr peer = StartPeer(0, 1);
	if (!peer)
	{
		return 1;
	}
	flecs::world world;
	SetUpClient(world, *peer, 0);
	peer->Connect(host, port, nullptr, 0);
	for (int frame = 0; seconds <= 0 || frame < seconds * 60; ++frame)
	{
		world.progress();
		if (frame % 60 == 59)
		{
			Report("client", world);
		}
		RakSleep(16);
	}
	return 0;
}

int RunDemo()
{
	const unsigned short port = 61234;
	PeerPtr serverPeer = StartPeer(port, 4);
	PeerPtr peers[2] = {StartPeer(0, 1), StartPeer(0, 1)};
	if (!serverPeer || !peers[0] || !peers[1])
	{
		return 1;
	}
	{
		flecs::world server;
		server.import <arena::ServerGame>();
		arena::SpawnCrates(server);
		server.set(ecs::Server{serverPeer.get(), ArenaConfig()});
		flecs::world clients[2];
		for (int i = 0; i < 2; ++i)
		{
			SetUpClient(clients[i], *peers[i], i);
			peers[i]->Connect("127.0.0.1", port, nullptr, 0);
		}
		for (int frame = 0; frame < 300; ++frame)
		{
			server.progress();
			for (auto &client : clients)
			{
				client.progress();
			}
			if (frame % 60 == 59)
			{
				Report("seat-0", clients[0]);
				Report("seat-1", clients[1]);
			}
			RakSleep(16);
		}
	} // the worlds go before the peers they replicate over
	return 0;
}
} // namespace main_detail

using namespace main_detail;

int main(int argc, char **argv)
{
	if (argc >= 2 && std::strcmp(argv[1], "server") == 0)
	{
		return RunServer(static_cast<unsigned short>(argc >= 3 ? std::atoi(argv[2]) : 61234));
	}
	if (argc >= 3 && std::strcmp(argv[1], "client") == 0)
	{
		return RunClient(argv[2], static_cast<unsigned short>(argc >= 4 ? std::atoi(argv[3]) : 61234), 0);
	}
	return RunDemo();
}
