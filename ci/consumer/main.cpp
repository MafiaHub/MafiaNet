// Links against an installed MafiaNet and exercises it once: create a peer,
// start it (which initialises libsodium), shut it down. Exit code 0 on success.
#include "mafianet/remote_procedure_call.h"
#include "mafianet/ecs.h"
#include "mafianet/mmsg_batch.h"
#include "mafianet/peer_interface.h"
#include "mafianet/server.h"
#include "mafianet/statistics.h"

#include <cstdint>
#include <cstdio>

namespace consumer
{
struct Position
{
	float x{}, y{};
};

// The protocol: a Flecs module both peers import.
struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <MafiaNet::ecs::Replication>();
		world.component<Position>().member<float>("x").member<float>("y").add<MafiaNet::ecs::Replicate>();
	}
};
}

int main()
{
	MafiaNet::RakPeerInterface *peer = MafiaNet::RakPeerInterface::GetInstance();
	if (peer == nullptr)
		return 1;
	// Exported data, not just functions: on Windows these need dllimport (MAFIANET_DATA_API).
	const MafiaNet::AddressOrGUID unassigned;
	if (!unassigned.IsUndefined() || MafiaNet::UNASSIGNED_RAKNET_GUID.g != (uint64_t) -1)
	{
		std::printf("UNASSIGNED_* globals have unexpected values\n");
		return 1;
	}
	MafiaNet::SocketDescriptor descriptor;
	const MafiaNet::StartupResult result = peer->Startup(1, &descriptor, 1);
	const bool registered = peer->GetRPC().RegisterFunction("probe", [](MafiaNet::BitStream *, MafiaNet::Packet *, void *) {}, nullptr);
	bool replication = false;
	{
		flecs::world world;
		world.import <consumer::Protocol>();
		world.set(MafiaNet::ecs::Server{peer});
		world.entity().add<MafiaNet::ecs::Replicated>().set(consumer::Position{1, 2});
		world.progress();
		replication = !world.has<MafiaNet::ecs::ProtocolError>() && MafiaNet::ecs::ProtocolHash(world) != 0 &&
		              world.get<MafiaNet::ecs::ReplicationTick>().value == 1;
		world.remove<MafiaNet::ecs::Server>();
		world.progress();
	}
	// Out-of-line functions an application calls, which a shared library must export: the counts of a system that is
	// not connected, and the results a SendBatch override reports (DriveBatchedSend reports them too).
	MafiaNet::DatagramStatistics counts;
	const bool countsOfNobody = peer->GetDatagramStatistics(MafiaNet::UNASSIGNED_SYSTEM_ADDRESS, &counts);
	MafiaNet::RNS2_SendParameters sends[3];
	uint64_t accepted = 0;
	{
		const MafiaNet::RNS2SendBatchResults results(sends, 3);
		const int sent = MafiaNet::DriveBatchedSend(sends, 3, [](unsigned offset, unsigned) -> int
		                                            { return offset == 1 ? -1 : 1; });
		MafiaNet::RNS2SendBatchResults::Report(sends + 2, 1, true);
		accepted = results.Accepted(sent);
	}
	if (countsOfNobody || accepted != 0b101)
	{
		std::printf("datagram counts or batch results are wrong: %d %llu\n", (int) countsOfNobody, (unsigned long long) accepted);
		return 1;
	}
	peer->Shutdown(0);
	MafiaNet::RakPeerInterface::DestroyInstance(peer);
	if (result != MafiaNet::RAKNET_STARTED)
	{
		std::printf("Startup failed: %d\n", (int) result);
		return 1;
	}
	if (!registered || !replication)
		return 1;
	auto server = MafiaNet::Server::listen(0, {1});
	if (!server)
		return 1;
	server->on<MafiaNet::PlayerJoined>([](MafiaNet::Player player)
	                                   { player.disconnect(); });
	server->poll();
	if (!server->players().empty())
		return 1;
	std::printf("MafiaNet consumer OK\n");
	return 0;
}
