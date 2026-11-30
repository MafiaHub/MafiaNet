/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  Fuzzes the ECS replication records (ID_ECS_REPLICATION, mafianet/ecs.h) on both sides of an
 *  established session. Each input starts a server world and a client world on the
 *  SimulatedNetwork, connects them, replicates a few entities (one owned by the client), then
 *  feeds the input as records:
 *
 *    u8 target | u16 length (little endian) | length bytes
 *
 *  An even target delivers the bytes to the client world as if the server sent them, an odd one
 *  to the server world as if the client did. The bytes follow the ID_ECS_REPLICATION byte (the
 *  first one is the record kind). Every eighth record runs a frame of both worlds, so applied
 *  records are replicated, acknowledged and timed out like real ones. The harness only needs
 *  every record to be refused or applied without asserting, crashing or leaking.
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/ecs.h"
#include "mafianet/message_identifiers.h"

using namespace MafiaNet;

namespace
{
struct Position
{
	float x = 0, y = 0;
};
struct Name
{
	std::string text;
	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & text;
	}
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
struct Chat
{
	std::string text;
	template <class Ar>
	void serialize(Ar &ar)
	{
		ar & text;
	}
};
struct Move
{
	int32_t dx = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

void Register(flecs::world &world)
{
	ecs::Codec<Link> link;
	link.id = "link";
	link.write = [](const Link &value, BitStream &out, const ecs::WriteContext &context)
	{ ecs::WriteEntity(out, value.target, context); };
	link.read = [](Link &value, BitStream &in, ecs::ReadContext &context)
	{ return ecs::ReadEntity(in, context, value.target); };
	ecs::Replicate<Position>(world, "Position");
	ecs::Replicate<Name>(world, "Name");
	ecs::Replicate<Link>(world, "Link", link);
	ecs::Replicate<Steer>(world, "Steer", ecs::RuleOptions{ecs::Audience::All, ecs::Writer::Owner});
	ecs::Replicate<Secret>(world, "Secret", ecs::RuleOptions{ecs::Audience::Owner, ecs::Writer::Server});
	ecs::Replicate<Frozen>(world, "Frozen");
	ecs::AddClientMessage<Chat>(world, "Chat");
	ecs::AddServerMessage<Chat>(world, "Notice");
	ecs::AddInput<Move>(world, "Move");
	ecs::Interpolate<Position>(world, &Lerp);
}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	SimulatedNetwork net(1);
	net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
	RakPeer *serverPeer = net.AddPeer(4, 4);
	RakPeer *clientPeer = net.AddPeer(1);
	net.SetReceiveEnabled(serverPeer, false);
	net.SetReceiveEnabled(clientPeer, false);

	flecs::world server, client;
	Register(server);
	Register(client);
	ecs::ServerConfig config;
	config.interest = {{0, 0}, {1000, 1000}, 50};
	ecs::ClientConfig clientConfig;
	clientConfig.predictControlled = true;
	ecs::Predict<Position>(client);
	ecs::StartServer(server, *serverPeer, config);
	ecs::StartClient(client, *clientPeer, clientConfig);
	flecs::entity a = server.entity().add<ecs::Replicated>().set(Position{1, 2}).set(Name{"a"}).add<Frozen>();
	flecs::entity b = server.entity().add<ecs::Replicated>().set(Position{3, 4}).set(Link{a.id()}).set(Steer{1}).set(Secret{9});
	server.entity().add<ecs::Replicated>().set(Position{500, 500}).set(ecs::Spatial{{500, 500}});

	auto frame = [&]
	{
		net.Step(10);
		server.progress();
		client.progress();
	};
	net.StartConnect(clientPeer, serverPeer);
	for (int i = 0; i < 100; ++i)
	{
		frame();
		const auto *status = client.try_get<ecs::ClientStatus>();
		if (status && status->state == ecs::ClientStatus::State::Authorized && ecs::FindRemote(client, b.id()))
			break;
	}
	std::vector<flecs::entity> connected;
	server.each([&](flecs::entity e, const ecs::ConnectedClient &)
	            { connected.push_back(e); });
	for (flecs::entity e : connected)
	{
		b.set(ecs::Owner{e.id()});
		e.set(ecs::InterestObserver{{500, 500}, 100, 120});
	}
	for (int i = 0; i < 10; ++i)
		frame();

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
			length = size - offset;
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
			frame();
	}
	for (int i = 0; i < 20; ++i)
		frame();
	ecs::Stop(client);
	ecs::Stop(server);
	return 0;
}
