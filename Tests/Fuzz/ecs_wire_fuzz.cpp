/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Fuzzes the ECS replication records (ID_ECS_REPLICATION, mafianet/ecs.h) on both sides of an
 *  established session. Each input starts a server world and a client world on the
 *  SimulatedNetwork, connects them, replicates a few entities (one owned by the client, which
 *  writes it every frame; another with an interpolated owner-written value and no owner), then
 *  feeds the input as records:
 *
 *    u8 target | u16 length (little endian) | length bytes
 *
 *  An even target delivers the bytes to the client world as if the server sent them, an odd one
 *  to the server world as if the client did. The bytes follow the ID_ECS_REPLICATION byte (the
 *  first one is the record kind). Every eighth record runs a frame of both worlds, so applied
 *  records are replicated, acknowledged and timed out like real ones. The server limits the
 *  client's messages (ServerConfig::messageRateLimit): a long run of message records is dropped by
 *  the token bucket, a longer one is a flood that closes the client, and the records after it
 *  come from a client being closed. The harness only needs every record to be refused or applied
 *  without asserting, crashing or leaking.
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/ecs.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace fuzz_protocol
{
struct Position
{
	float x = 0, y = 0;
};

struct Name
{
	std::string text;
};

struct Link
{
	flecs::entity_t target = 0;
};

struct Steer
{
	int32_t value = 0;
};

struct Secret
{
	int32_t value = 0;
};

struct Frozen
{
};

struct Bag
{
	std::vector<int32_t> items;
	std::string label;
};

struct Score
{
	int32_t points = 0;
	std::string holder;

	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & points & holder;
	}
};

struct Chat
{
	std::string text;
};

struct Notice
{
	uint32_t code = 0;
};

struct Move
{
	int32_t dx = 0;
};

// Quantized lanes: ranged floats and ints, smallest-three, unbounded quantization, extrapolation.
struct Rotation
{
	float x = 0, y = 0, z = 0, w = 1;
};

struct Body
{
	float x = 0, y = 0;
	int32_t health = 0;
	Rotation rotation;
	double altitude = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

Steer LerpSteer(const Steer &a, const Steer &b, float t)
{
	return {t < 0.5f ? a.value : b.value};
}

// Every kind of value and trait the wire carries.
struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		ecs::ReflectVector<int32_t>(world);
		world.component<Position>().member<float>("x").member<float>("y").add<ecs::Replicate>().add<ecs::Predict>().set(ecs::Interpolate::With(&Lerp).Smooth().ExtrapolateFor(3));
		world.component<Name>().member<std::string>("text").add<ecs::Replicate>().add<ecs::Token>();
		world.component<Link>().member(flecs::Entity, "target").add<ecs::Replicate>();
		world.component<Steer>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::All, ecs::Writer::Owner}).set(ecs::Interpolate::With(&LerpSteer));
		world.component<Secret>().member<int32_t>("value").set(ecs::Replicate{ecs::Audience::Owner, ecs::Writer::Server});
		world.component<Frozen>().add<ecs::Replicate>();
		world.component<Bag>().member<std::vector<int32_t>>("items").member<std::string>("label").add<ecs::Replicate>();
		world.component<Score>().set(ecs::Replicate{}).set(ecs::Codec::Archive<Score>());
		world.component<Chat>().member<std::string>("text").set(ecs::Message{ecs::Direction::ClientToServer});
		world.component<Notice>().member<uint32_t>("code").set(ecs::Message{ecs::Direction::ServerToClient, ecs::Channel::Unordered});
		world.component<Move>().member<int32_t>("dx").add<ecs::Input>();
		world.component<Rotation>().member<float>("x").member<float>("y").member<float>("z").member<float>("w").set(ecs::SmallestThree{9});
		world.component<Body>()
		    .member<float>("x")
		    .range(-1000, 1000)
		    .member<float>("y")
		    .range(-1000, 1000)
		    .member<int32_t>("health")
		    .range(0, 100)
		    .member<Rotation>("rotation")
		    .member<double>("altitude")
		    .set(ecs::Quantize{0.01})
		    .add<ecs::Replicate>()
		    .add<ecs::Extrapolate>();
	}
};
} // namespace fuzz_protocol

using namespace fuzz_protocol;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	SimulatedNetwork net(1);
	net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
	RakPeer *serverPeer = net.AddPeer(4, 4);
	RakPeer *clientPeer = net.AddPeer(1);
	net.SetReceiveEnabled(serverPeer, false);
	net.SetReceiveEnabled(clientPeer, false);

	flecs::world server, client;
	server.import <Protocol>();
	client.import <Protocol>();
	// The client simulates what it predicts, so rollbacks replay a real system.
	client.system<Position, const Move>("Simulate").kind<ecs::SimulatePhase>().each([](flecs::entity e, Position &p, const Move &move)
	                                                                                {
		p.x += static_cast<float>(move.dx);
		e.modified<Position>(); });
	client.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
	                                                                   { it.entity(row).set(Move{1}); });
	ecs::ServerConfig config;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	config.compressMessages = true; // compressed and plain records both reach the client
	config.rateBands = {{300, 2}};
	// Eight records per 10 ms frame: 64 messages in a row empty the bucket, 200 are a flood.
	config.messageRateLimit.messages_per_second = 400;
	config.messageRateLimit.burst = 64;
	config.messageRateLimit.flood_per_second = 200;
	config.messageRateLimit.flood_action = FloodAction::Disconnect;
	config.messageRateLimit.flood_reason = "flood";
	ecs::ClientConfig clientConfig;
	clientConfig.predictControlled = true;
	server.set(ecs::Server{serverPeer, config});
	client.set(ecs::Client{clientPeer, clientConfig});
	flecs::entity a = server.entity().add<ecs::Replicated>().set(Position{1, 2}).set(Name{"a"}).add<Frozen>().set(Bag{{1, 2, 3}, "bag"}).set(Score{5, "x"}).set(Steer{2});
	flecs::entity b = server.entity().add<ecs::Replicated>().set(Position{3, 4}).set(Link{a.id()}).set(Steer{1}).set(Secret{9});
	server.entity().add<ecs::Replicated>().set(Position{500, 500}).set(ecs::Spatial{{500, 500}});
	flecs::entity body = server.entity().add<ecs::Replicated>().set(Body{});

	// Every frame the body moves, so mutations carry deltas against acknowledged (and
	// extrapolated) baselines, and messages get compressed.
	uint32_t frames = 0;
	auto frame = [&]
	{
		++frames;
		Body moved;
		moved.x = static_cast<float>(frames % 200) * 1.5f;
		moved.health = static_cast<int32_t>(frames % 100);
		moved.rotation = {0, 0, 0.6f, 0.8f};
		moved.altitude = frames * 0.25;
		body.set(moved);
		if (frames % 16 == 0)
		{
			a.set(Name{"name " + std::to_string(frames / 16)}); // new token definitions
		}
		if (frames % 5 == 0)
		{
			a.set(Bag{{1, static_cast<int32_t>(frames), 3, static_cast<int32_t>(frames % 3)}, "bag"}); // vector element deltas
		}
		// The client's game steers what it owns: owner updates with their origin time.
		const flecs::entity mine(client, ecs::FindRemote(client, b));
		if (mine.is_valid() && mine.is_alive() && mine.has<ecs::Controlled>())
		{
			mine.set(Steer{static_cast<int32_t>(frames)});
		}
		net.Step(10);
		server.progress();
		client.progress();
	};
	net.StartConnect(clientPeer, serverPeer);
	for (int i = 0; i < 100; ++i)
	{
		frame();
		const auto *status = client.try_get<ecs::ClientStatus>();
		if (status && status->state == ecs::ClientStatus::State::Authorized && ecs::FindRemote(client, b))
		{
			break;
		}
	}
	std::vector<flecs::entity> connected;
	server.each([&](flecs::entity e, const ecs::ConnectedClient &)
	            { connected.push_back(e); });
	for (flecs::entity e : connected)
	{
		b.add<ecs::OwnedBy>(e);
		e.set(ecs::InterestObserver{{500, 500}, 100, 120});
	}
	for (int i = 0; i < 10; ++i)
	{
		frame();
	}

	Packet packet{};
	std::vector<unsigned char> buffer;
	size_t offset = 0;
	unsigned records = 0;
	while (offset + 3 <= size)
	{
		const uint8_t target = data[offset];
		size_t length = (size_t) data[offset + 1] | ((size_t) data[offset + 2] << 8);
		offset += 3;
		if (length > size - offset)
		{
			length = size - offset;
		}
		buffer.assign(1, static_cast<unsigned char>(ID_ECS_REPLICATION));
		buffer.insert(buffer.end(), data + offset, data + offset + length);
		offset += length;
		const bool toClient = (target & 1) == 0;
		packet.data = buffer.data();
		packet.length = static_cast<unsigned int>(buffer.size());
		packet.bitSize = BYTES_TO_BITS(packet.length);
		packet.guid = toClient ? serverPeer->GetMyGUID() : clientPeer->GetMyGUID();
		packet.systemAddress = net.AddressOf(toClient ? serverPeer : clientPeer);
		ecs::detail::HandlePacket(toClient ? client : server, packet);
		if (++records % 8 == 0)
		{
			frame();
		}
	}
	for (int i = 0; i < 20; ++i)
	{
		frame();
	}
	return 0;
}
