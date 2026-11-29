// Copyright (c) 2026, MafiaHub. MIT license.

#include <gtest/gtest.h>

#include "mafianet/peer_handle.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/replication_manager.h"
#include "mafianet/replica_manager3.h"

#include "mafianet/snapshot_replica.h"
#include "SimulatedNetwork.h"
#include "../../Source/src/replication_wire.h"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <type_traits>

using namespace MafiaNet;

TEST(BuiltinReplication, EachPeerOwnsAServiceBeforeStartup)
{
	Peer server, client;
	ReplicationManager &replication = server->GetReplication();
	EXPECT_NE(&replication, &client->GetReplication());
	EXPECT_EQ(&server->GetReplication(), &replication);
	EXPECT_TRUE(replication.SetRole(ReplicationRole::Server));
	EXPECT_EQ(replication.GetRole(), ReplicationRole::Server);
	EXPECT_EQ(client->GetReplication().GetRole(), ReplicationRole::Unconfigured);
}

TEST(BuiltinReplication, ConfigurationSurvivesPeerRestart)
{
	Peer peer;
	auto &replication = peer->GetReplication();
	ASSERT_TRUE(replication.SetRole(ReplicationRole::Client));
	for (unsigned int cycle = 0; cycle < 2; ++cycle)
	{
		SocketDescriptor socket(0, "127.0.0.1");
		ASSERT_EQ(peer->Startup(1, &socket, 1), RAKNET_STARTED);
		EXPECT_EQ(&peer->GetReplication(), &replication);
		peer->Shutdown(0);
		EXPECT_EQ(replication.GetRole(), ReplicationRole::Client);
		EXPECT_EQ(replication.GetReplicaCount(), 0u);
	}
}

TEST(BuiltinReplication, BothReplicationInterfacesAreIndependentOfPlugins)
{
	EXPECT_FALSE((std::is_base_of_v<PluginInterface2, ReplicationManager>) );
	EXPECT_FALSE((std::is_base_of_v<PluginInterface2, ReplicaManager3>) );
}

namespace
{
constexpr ReplicaTypeId doorType{17};
struct DoorState
{
	bool open = false;
	void Write(BitStream &out) const { out.Write(open); }
	bool Read(BitStream &in) { return in.Read(open); }
};
struct Door : SnapshotReplica<DoorState>
{
};
}

TEST(BuiltinReplication, RegistersStableTypesAndDeliversDoorThroughThePeer)
{
	SimulatedNetwork net(17);
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication();
	auto &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	ASSERT_TRUE(host.RegisterReplica<Door>(doorType, 1));
	EXPECT_FALSE(host.RegisterReplica<Door>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<Door>(doorType, 1));
	Door door;
	door.state.open = true;
	ASSERT_TRUE(host.Reference(&door));
	const auto id = door.GetNetworkID();
	ASSERT_TRUE(net.Connect(client, server));
	auto copy = [&]
	{ return dynamic_cast<Door *>(view.FindReplica(id)); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() && copy()->state.open; }, 5000));
	door.state.open = false;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() && !copy()->state.open; }, 5000));
	EXPECT_TRUE(host.Destroy(&door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !copy(); }, 5000));
	EXPECT_FALSE(door.WasReferenced());
}

TEST(BuiltinReplication, IncompatibleSchemaWithholdsConstruction)
{
	SimulatedNetwork net(18);
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication();
	auto &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	ASSERT_TRUE(host.RegisterReplica<Door>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<Door>(doorType, 2));
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetPeerStatus(ToPeerGuid(server->GetMyGUID())) == ReplicationPeerStatus::SchemaMismatch; }, 5000));
	EXPECT_EQ(view.GetReplicaCount(), 0u);
}

TEST(BuiltinReplication, StaticBindingsUpdateExistingObjects)
{
	struct Room : Door
	{
		bool publishes = false;
		RM3ConstructionState QueryConstruction(Connection_RM3 *, ReplicaManager3 *) override { return publishes ? RM3CS_ALREADY_EXISTS_REMOTELY : RM3CS_NEVER_CONSTRUCT; }
		void SerializeConstructionExisting(BitStream *out, Connection_RM3 *connection) override { SerializeConstruction(out, connection); }
		void DeserializeConstructionExisting(BitStream *in, Connection_RM3 *connection) override { EXPECT_TRUE(DeserializeConstruction(in, connection)); }
		bool QueryRemoteConstruction(Connection_RM3 *) override { return !publishes; }
	};
	std::vector<ReplicaEventKind> events;
	SimulatedNetwork net(21);
	auto *one = net.AddPeer(1, 1);
	auto *two = net.AddPeer(1);
	Room source, sink;
	source.publishes = source.state.open = true;
	for (auto *peer : {one, two})
	{
		auto &service = peer->GetReplication();
		ASSERT_TRUE(service.SetRole(ReplicationRole::Peer));
		ASSERT_TRUE(service.RegisterReplica<Room>(doorType, 1));
		if (peer == one)
		{
			source.SetNetworkID(0);
			ASSERT_TRUE(service.Reference(&source));
		}
		else
		{
			ASSERT_TRUE(service.ReferenceStatic(&sink, 0));
		}
	}
	two->GetReplication().SetReplicaCallback([&](const ReplicaEvent &e)
	                                         { events.push_back(e.kind); });
	ASSERT_TRUE(net.Connect(two, one));
	EXPECT_TRUE(net.RunUntil([&]
	                         { return sink.state.open; }, 5000));
	EXPECT_EQ(two->GetReplication().FindReplica(0), &sink);
	ASSERT_TRUE(one->GetReplication().Destroy(&source));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return events.size() == 2; }, 5000));
	EXPECT_EQ(events, (std::vector<ReplicaEventKind>{ReplicaEventKind::EnteredScope, ReplicaEventKind::Destroyed}));
	EXPECT_EQ(two->GetReplication().FindReplica(0), &sink);
}

TEST(BuiltinReplication, RadiusAndRoomSubscribersStreamIndependentlyAcrossReentry)
{
	SimulatedNetwork net(42);
	auto *server = net.AddPeer(2, 2);
	auto *camera = net.AddPeer(1);
	auto *room = net.AddPeer(1);
	for (auto *peer : {server, camera, room})
	{
		auto &service = peer->GetReplication();
		ASSERT_TRUE(service.SetRole(peer == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(service.RegisterReplica<Door>(doorType, 1));
	}
	auto &host = server->GetReplication();
	auto &grid = host.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {160, 64}, 64}));
	const auto cameraGuid = ToPeerGuid(camera->GetMyGUID());
	const auto roomGuid = ToPeerGuid(room->GetMyGUID());
	ASSERT_TRUE(grid.SetObserverRadius(cameraGuid, {63, 20}, 10, 15));
	ASSERT_TRUE(grid.SetObserverCells(roomGuid, {{1, 0}}));
	Door door;
	ASSERT_TRUE(host.Reference(&door, SpatialScope{{72, 20}}));
	const auto id = door.GetNetworkID();
	auto cameraCopy = [&]
	{ return static_cast<Door *>(camera->GetReplication().FindReplica(id)); };
	auto roomCopy = [&]
	{ return static_cast<Door *>(room->GetReplication().FindReplica(id)); };
	ASSERT_TRUE(net.Connect(camera, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return cameraCopy() != nullptr; }, 5000));
	ASSERT_TRUE(net.Connect(room, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return roomCopy() != nullptr; }, 5000));
	ASSERT_TRUE(grid.SetPosition(id, {79, 20}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return cameraCopy() == nullptr; }, 5000));
	door.state.open = true;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return roomCopy() && roomCopy()->state.open; }, 5000));
	EXPECT_EQ(cameraCopy(), nullptr);
	ASSERT_TRUE(grid.SetPosition(id, {72, 20}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return cameraCopy() && cameraCopy()->state.open; }, 5000));
	grid.SetObserverWorld(cameraGuid, 1, 0);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return cameraCopy() == nullptr; }, 5000));
	EXPECT_NE(roomCopy(), nullptr);
	ASSERT_TRUE(host.Destroy(&door));
	EXPECT_FALSE(grid.Contains(id));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return roomCopy() == nullptr; }, 5000));
}

TEST(BuiltinReplication, ManualTickBudgetsConstructionAndCancelsPendingEntries)
{
	SimulatedNetwork net(56);
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	auto &service = server->GetReplication();
	auto &remote = client->GetReplication();
	ASSERT_TRUE(service.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(remote.SetRole(ReplicationRole::Client));
	ASSERT_TRUE(service.RegisterReplica<Door>(doorType, 1));
	ASSERT_TRUE(remote.RegisterReplica<Door>(doorType, 1));
	service.SetTickMode(ReplicationTickMode::Manual);
	const auto observer = ToPeerGuid(client->GetMyGUID());
	auto &grid = service.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {100, 100}, 10}));
	ASSERT_TRUE(grid.SetObserverCells(observer, {{0, 0}}));
	grid.SetObserverLimits(observer, 0, 1);
	Door first, second;
	ASSERT_TRUE(service.Reference(&first, SpatialScope{{2, 3}, 0, 0, 5}));
	ASSERT_TRUE(service.Reference(&second, SpatialScope{{2, 3}}));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return remote.GetPeerStatus(ToPeerGuid(server->GetMyGUID())) == ReplicationPeerStatus::Active; }, 5000));
	EXPECT_EQ(remote.GetReplicaCount(), 0u);
	service.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return remote.FindReplica(first.GetNetworkID()) != nullptr; }, 5000));
	EXPECT_EQ(remote.GetReplicaCount(), 1u);
	const auto stats = service.GetStatistics(observer);
	EXPECT_EQ(stats.constructed, 1u);
	EXPECT_EQ(stats.deferred, 1u);
	EXPECT_EQ(stats.enters, 1u);
	EXPECT_GT(stats.lifecycleBytes, 0u);
	ASSERT_TRUE(grid.SetPosition(second.GetNetworkID(), {50, 50}));
	ASSERT_TRUE(grid.SetPosition(first.GetNetworkID(), {50, 50}));
	service.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return remote.GetReplicaCount() == 0; }, 5000));
}

namespace
{
struct SwitchReport
{
	uint8_t value = 0;
	void Write(BitStream &out) const { out.Write(value); }
	bool Read(BitStream &in) { return in.Read(value); }
};
struct ControlledDoor : Door
{
	unsigned accepted = 0;
	bool ApplyReport(PeerGuid, const SwitchReport &report)
	{
		if (report.value > 1)
			return false;
		++accepted;
		state.open = report.value == 1;
		return true;
	}
};
}

namespace
{
class RefusingPeer final : public RakPeer
{
public:
	using RakPeer::Send;
	using RakPeer::SendDatagram;
	unsigned payloadLimit = std::numeric_limits<unsigned>::max();
	unsigned GetMaxUnfragmentedPayload(const AddressOrGUID target, Reliability reliability) const override
	{
		return std::min(payloadLimit, RakPeer::GetMaxUnfragmentedPayload(target, reliability));
	}
	std::set<ReplicationWire::Kind> refuseOnce;
	bool refuseState = false;
	std::function<void(const ReplicationWire::Header &, const BitStream &, PRO, PeerGuid)> inspect;
	DatagramSendResult SendDatagram(const BitStream &data, Priority priority, Reliability reliability, char channel, const AddressOrGUID target) override
	{
		BitStream input(data.GetData(), data.GetNumberOfBytesUsed(), false);
		ReplicationWire::Header header{};
		if (ReplicationWire::ReadHeader(input, header))
		{
			if (inspect)
				inspect(header, data, {priority, reliability, channel, 0}, ToPeerGuid(target.rakNetGuid));
			if (refuseOnce.erase(header.kind))
				return {DatagramSendStatus::TooLarge};
		}
		return RakPeer::SendDatagram(data, priority, reliability, channel, target);
	}
	bool delayGrant = false, otherVersion = false;
	BitStream delayedGrant;
	uint32_t Send(const BitStream *data, Priority priority, Reliability reliability, char channel, const AddressOrGUID destination, bool broadcast, uint32_t receipt) override
	{
		BitStream input(data->GetData(), data->GetNumberOfBytesUsed(), false);
		ReplicationWire::Header header;
		if (ReplicationWire::ReadHeader(input, header))
		{
			if (inspect)
				inspect(header, *data, {priority, reliability, channel, receipt}, ToPeerGuid(destination.rakNetGuid));
			if (refuseOnce.erase(header.kind) || (refuseState && header.kind == ReplicationWire::Kind::State))
				return 0;
			if (delayGrant && header.kind == ReplicationWire::Kind::Grant)
			{
				delayedGrant.WriteBits(data->GetData(), data->GetNumberOfBitsUsed(), false);
				return 1;
			}
			if (otherVersion && (header.kind == ReplicationWire::Kind::Hello || header.kind == ReplicationWire::Kind::Reject))
			{
				BitStream translated(data->GetData(), data->GetNumberOfBytesUsed(), true);
				translated.SetWriteOffset(data->GetNumberOfBitsUsed());
				translated.GetData()[1] = ReplicationWire::Version + 1;
				return RakPeer::Send(&translated, priority, reliability, channel, destination, broadcast, receipt);
			}
		}
		return RakPeer::Send(data, priority, reliability, channel, destination, broadcast, receipt);
	}
};
}

TEST(BuiltinReplication, ControlAndRemovalSurviveLocalEnqueueRefusal)
{
	using Kind = ReplicationWire::Kind;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	auto &host = server->GetReplication();
	auto &remote = client->GetReplication();
	for (auto *p : {server, client})
	{
		auto &r = p->GetReplication();
		ASSERT_TRUE(r.SetRole(p == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(r.RegisterReplica<ControlledDoor>(doorType, 1));
		ASSERT_TRUE((r.RegisterOwnerUpdate<ControlledDoor, SwitchReport>(1, &ControlledDoor::ApplyReport)));
	}
	client->refuseOnce = {Kind::Hello, Kind::OwnerUpdate};
	server->refuseOnce = {Kind::Accept, Kind::Grant, Kind::Revoke, Kind::Destroy};
	ControlledDoor door;
	ASSERT_TRUE(host.Reference(&door));
	const auto id = door.GetNetworkID();
	auto copy = [&]
	{ return static_cast<ControlledDoor *>(remote.FindReplica(id)); };
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy(); }, 5000));
	ASSERT_TRUE(host.SetAuthority(door, ToPeerGuid(client->GetMyGUID())));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return remote.HasLocalAuthority(*copy()); }, 5000));
	EXPECT_FALSE(remote.SendOwnerUpdate(*copy(), SwitchReport{1}));
	EXPECT_TRUE(remote.SendOwnerUpdate(*copy(), SwitchReport{1}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return door.accepted == 1; }, 5000));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy()->state.open; }, 5000));
	server->refuseOnce.insert(Kind::State);
	door.state.open = false;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !copy()->state.open; }, 5000));
	// A correction can be revoked before its replacement grant was published.
	ASSERT_TRUE(host.CorrectAuthority(door));
	ASSERT_TRUE(host.RevokeAuthority(door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !remote.HasLocalAuthority(*copy()); }, 5000));
	ASSERT_TRUE(host.Destroy(&door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !copy(); }, 5000));
	EXPECT_TRUE(server->refuseOnce.empty());
	EXPECT_TRUE(client->refuseOnce.empty());
}

TEST(BuiltinReplication, AuthorityTransferRejectsReportsFromAnEarlierGrant)
{
	SimulatedNetwork net(57);
	auto *server = net.AddPeer(2, 2), *alice = net.AddPeer(1), *bob = net.AddPeer(1);
	const auto a = ToPeerGuid(alice->GetMyGUID()), b = ToPeerGuid(bob->GetMyGUID());
	auto &host = server->GetReplication();
	for (auto *p : {server, alice, bob})
	{
		auto &r = p->GetReplication();
		ASSERT_TRUE(r.SetRole(p == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(r.RegisterReplica<ControlledDoor>(doorType, 1));
		ASSERT_TRUE((r.RegisterOwnerUpdate<ControlledDoor, SwitchReport>(1, &ControlledDoor::ApplyReport)));
	}
	auto &grid = host.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {100, 100}, 10}));
	ControlledDoor door;
	ASSERT_TRUE(host.Reference(&door, SpatialScope{{90, 90}}));
	const auto id = door.GetNetworkID();
	auto copy = [&](RakPeer *p)
	{ return static_cast<ControlledDoor *>(p->GetReplication().FindReplica(id)); };
	auto owns = [&](RakPeer *p)
	{ return copy(p) && p->GetReplication().HasLocalAuthority(*copy(p)); };
	ASSERT_TRUE(net.Connect(alice, server));
	ASSERT_TRUE(net.Connect(bob, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return host.GetPeerStatus(a) == ReplicationPeerStatus::Active && host.GetPeerStatus(b) == ReplicationPeerStatus::Active; }, 5000));
	EXPECT_EQ(copy(alice), nullptr);
	ASSERT_TRUE(host.SetAuthority(door, a));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return owns(alice); }, 5000));
	ASSERT_TRUE(alice->GetReplication().SendOwnerUpdate(*copy(alice), SwitchReport{1}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return door.state.open; }, 5000));
	// Queue input, then transfer away and back before any networking runs.
	ASSERT_TRUE(alice->GetReplication().SendOwnerUpdate(*copy(alice), SwitchReport{0}));
	ASSERT_TRUE(host.SetAuthority(door, b));
	ASSERT_TRUE(host.SetAuthority(door, a));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return owns(alice) && copy(alice)->state.open; }, 5000));
	net.RunUntil([]
	             { return false; }, 300);
	EXPECT_EQ(door.accepted, 1u);
	ASSERT_TRUE(host.SetAuthority(door, b));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return owns(bob) && !copy(alice); }, 5000));
	ASSERT_TRUE(bob->GetReplication().SendOwnerUpdate(*copy(bob), SwitchReport{42}));
	ASSERT_TRUE(bob->GetReplication().SendOwnerUpdate(*copy(bob), SwitchReport{0}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !door.state.open; }, 5000));
	EXPECT_EQ(door.accepted, 2u);
	grid.SetObserverWorld(b, 0, 55);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !copy(bob); }, 5000));
	EXPECT_FALSE(host.SetAuthority(door, b));
	grid.SetObserverWorld(b, 0, 0);
	ASSERT_TRUE(host.SetAuthority(door, b));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return owns(bob); }, 5000));
	bob->CloseConnection(server->GetMyGUID(), true);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return host.GetConnectionCount() == 1 && !copy(bob); }, 5000));
	EXPECT_FALSE(host.SetAuthority(door, b));
	ASSERT_TRUE(host.SetAuthority(door, a));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return owns(alice); }, 5000));
	EXPECT_TRUE(door.WasReferenced());
}

static void CheckDelayedStateFromPreviousCellVisit(SnapshotDelivery delivery)
{
	struct Recorder : Door
	{
		BitStream earlier;
		void OnSerializeTransmission(BitStream *packet, Connection_RM3 *, BitSize_t *, Time) override
		{
			if (state.open && packet->GetNumberOfBitsUsed() && !earlier.GetNumberOfBitsUsed())
				earlier.WriteBits(packet->GetData(), packet->GetNumberOfBitsUsed(), false);
		}
	};
	SimulatedNetwork net(62);
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	ASSERT_TRUE(host.RegisterReplica<Recorder>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<Recorder>(doorType, 1));
	for (auto *side : {&host, &view})
		ASSERT_TRUE(side->SetSnapshotPolicy(doorType, ChangeDetection::Compare, delivery));
	auto &grid = host.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {100, 100}, 10}));
	ASSERT_TRUE(grid.SetObserverCells(ToPeerGuid(client->GetMyGUID()), {{1, 1}}));
	Recorder door;
	ASSERT_TRUE(host.Reference(&door, SpatialScope{{15, 15}}));
	const auto id = door.GetNetworkID();
	auto copy = [&]
	{ return static_cast<Recorder *>(view.FindReplica(id)); };
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	door.state.open = true;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy()->state.open && door.earlier.GetNumberOfBitsUsed(); }, 5000));
	ASSERT_TRUE(grid.SetPosition(id, {80, 80}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !copy(); }, 5000));
	door.state.open = false;
	ASSERT_TRUE(grid.SetPosition(id, {15, 15}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	ASSERT_FALSE(copy()->state.open);
	host.SetTickMode(ReplicationTickMode::Manual);
	net.Step(300);
	ASSERT_TRUE(server->Send(&door.earlier, Priority::High, Reliability::ReliableOrdered, 0, client->GetMyGUID(), false));
	BitStream marker;
	marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
	ASSERT_TRUE(server->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, client->GetMyGUID(), false));
	ASSERT_TRUE(net.RunUntilReceived(client, ID_USER_PACKET_ENUM, 5000));
	EXPECT_FALSE(copy()->state.open);
}

TEST(BuiltinReplication, DelayedStateFromPreviousCellVisitCannotOverwriteFreshBaseline)
{
	CheckDelayedStateFromPreviousCellVisit(SnapshotDelivery::Reliable);
}
TEST(BuiltinReplication, DelayedSnapshotFromPreviousCellVisitCannotOverwriteFreshBaseline)
{
	CheckDelayedStateFromPreviousCellVisit(SnapshotDelivery::Replaceable);
}

TEST(BuiltinReplication, MarkedSnapshotsConvergeAfterFinalDatagramLoss)
{
	SimulatedNetwork net(91);
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	for (auto *p : {server, client})
	{
		auto &r = p->GetReplication();
		r.SetRole(p == server ? ReplicationRole::Server : ReplicationRole::Client);
		ASSERT_TRUE(r.RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(r.SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	}
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	auto copy = [&]
	{ return static_cast<Door *>(view.FindReplica(door.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	door.state.open = true;
	net.Step(300);
	EXPECT_FALSE(copy()->state.open);
	SimulatedNetwork::LinkRule loss;
	loss.dark = true;
	net.SetLink(server, client, loss);
	ASSERT_TRUE(host.MarkDirty(door));
	net.Step(100);
	EXPECT_FALSE(copy()->state.open);
	net.SetLink(server, client, {});
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy()->state.open; }, 5000));
}

TEST(BuiltinReplication, ShutdownInsideTickReleasesBorrowedObjectsAndAllowsRestart)
{
	SimulatedNetwork net(65);
	auto *server = net.AddPeer(1, 1);
	auto &service = server->GetReplication();
	ASSERT_TRUE(service.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(service.RegisterReplica<Door>(doorType, 1));
	Door door;
	ASSERT_TRUE(service.Reference(&door));
	bool after = false;
	service.SetTickCallbacks([&]
	                         { server->Shutdown(0); }, [&]
	                         { after = true; });
	service.Tick();
	EXPECT_FALSE(door.WasReferenced());
	EXPECT_EQ(service.GetConnectionCount(), 0u);
	EXPECT_FALSE(after);
	service.SetTickCallbacks({}, {});
	SocketDescriptor socket(0, "10.0.0.1");
	ASSERT_EQ(server->Startup(1, &socket, 1), RAKNET_STARTED);
	ASSERT_TRUE(service.Reference(&door));
	service.Tick();
	EXPECT_TRUE(door.WasReferenced());
}

TEST(BuiltinReplication, AdmissionAndRemotePoolOwnThePeerCreatedCopy)
{
	unsigned allocated = 0, released = 0;
	SimulatedNetwork net(104);
	auto *publisher = net.AddPeer(1, 1), *subscriber = net.AddPeer(1);
	auto &source = publisher->GetReplication(), &sink = subscriber->GetReplication();
	source.SetRole(ReplicationRole::Peer);
	sink.SetRole(ReplicationRole::Peer);
	source.SetAutomaticAdmission(false);
	ASSERT_TRUE(source.RegisterReplica<Door>(doorType, 1));
	ASSERT_TRUE(sink.RegisterReplica<Door>(doorType, 1, [&]
	                                       {++allocated;return new Door; }, [&](Door *door)
	                                       {++released;delete door; }));
	Door door;
	ASSERT_TRUE(source.Reference(&door));
	ASSERT_TRUE(net.Connect(subscriber, publisher));
	net.Step(100);
	ASSERT_EQ(allocated, 0u);
	ASSERT_TRUE(source.Admit(ToPeerGuid(subscriber->GetMyGUID())));
	auto copy = [&]
	{ return sink.FindReplica(door.GetNetworkID()); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	EXPECT_FALSE(sink.Destroy(copy()));
	EXPECT_EQ(allocated, 1u);
	ASSERT_TRUE(source.Destroy(&door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return released == 1; }, 5000));
	EXPECT_EQ(copy(), nullptr);
}

TEST(BuiltinReplication, GrantedBaselinePrecedesTheOrdinaryConstructionBacklog)
{
	SimulatedNetwork net(114);
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	for (auto *peer : {server, client})
	{
		auto &r = peer->GetReplication();
		r.SetRole(peer == server ? ReplicationRole::Server : ReplicationRole::Client);
		ASSERT_TRUE(r.RegisterReplica<ControlledDoor>(doorType, 1));
		ASSERT_TRUE((r.RegisterOwnerUpdate<ControlledDoor, SwitchReport>(1, &ControlledDoor::ApplyReport)));
	}
	const auto guid = ToPeerGuid(client->GetMyGUID());
	host.SetTickMode(ReplicationTickMode::Manual);
	auto &grid = host.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {100, 100}, 10}));
	ASSERT_TRUE(grid.SetObserverCells(guid, {{0, 0}}));
	grid.SetObserverLimits(guid, 0, 1);
	ControlledDoor nearby[3], controlled;
	for (auto &door : nearby)
		ASSERT_TRUE(host.Reference(&door, SpatialScope{{5, 5}}));
	ASSERT_TRUE(host.Reference(&controlled, SpatialScope{{95, 95}}));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetPeerStatus(ToPeerGuid(server->GetMyGUID())) == ReplicationPeerStatus::Active; }, 5000));
	host.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == 1; }, 5000));
	ASSERT_TRUE(host.SetAuthority(controlled, guid));
	host.Tick();
	auto copy = [&]
	{ return static_cast<ControlledDoor *>(view.FindReplica(controlled.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() && view.HasLocalAuthority(*copy()); }, 5000));
	ASSERT_TRUE(view.SendOwnerUpdate(*copy(), SwitchReport{1}));
	ASSERT_TRUE(host.CorrectAuthority(controlled));
	host.Tick();
	net.Step(300);
	EXPECT_EQ(controlled.accepted, 0u);
	EXPECT_FALSE(copy()->state.open);
	EXPECT_TRUE(host.RevokeAuthority(controlled));
	host.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !copy(); }, 5000));
}

TEST(BuiltinReplication, OversizedConstructionRetriesWithTheCurrentSnapshot)
{
	struct LargeDoor : Door
	{
		bool oversize = true;
		void SerializeConstruction(BitStream *out, Connection_RM3 *connection) override
		{
			if (oversize)
			{
				const std::vector<unsigned char> data(1024 * 1024 + 1, 0);
				out->WriteAlignedBytes(data.data(), static_cast<unsigned int>(data.size()));
			}
			else
				Door::SerializeConstruction(out, connection);
		}
	};
	SimulatedNetwork net(117);
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	host.SetTickMode(ReplicationTickMode::Manual);
	ASSERT_TRUE(host.RegisterReplica<LargeDoor>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<LargeDoor>(doorType, 1));
	LargeDoor door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return host.GetConnectionCount() == 1 && view.GetConnectionCount() == 1; }, 5000));
	host.Tick();
	door.oversize = false;
	door.state.open = true;
	host.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.FindReplica(door.GetNetworkID()) != nullptr; }, 5000));
	EXPECT_TRUE(static_cast<LargeDoor *>(view.FindReplica(door.GetNetworkID()))->state.open);
}

TEST(BuiltinReplication, ApplicationFilterSeesNativeEnvelopesBeforeTheService)
{
	struct Gate : PluginInterface2
	{
		unsigned envelopes = 0;
		PluginReceiveResult OnReceive(Packet *packet) override
		{
			if (packet->length && packet->data[0] == ID_REPLICATION)
			{
				++envelopes;
				return RR_STOP_PROCESSING_AND_DEALLOCATE;
			}
			return RR_CONTINUE_PROCESSING;
		}
	} gate;
	SimulatedNetwork net(118);
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	server->AttachPlugin(&gate);
	server->GetReplication().SetRole(ReplicationRole::Server);
	client->GetReplication().SetRole(ReplicationRole::Client);
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return gate.envelopes != 0; }, 5000));
	EXPECT_EQ(server->GetReplication().GetConnectionCount(), 0u);
	EXPECT_FALSE(net.Received(server, ID_REPLICATION));
	server->DetachPlugin(&gate);
}

TEST(BuiltinReplication, LifecycleEventsDescribeCommittedStateAcrossReentryTransferAndRelease)
{
	using E = ReplicaEventKind;
	std::vector<E> seen;
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &remote = client->GetReplication();
	for (auto *p : {server, client})
	{
		auto &r = p->GetReplication();
		ASSERT_TRUE(r.SetRole(p == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(r.RegisterReplica<ControlledDoor>(doorType, 1));
		ASSERT_TRUE((r.RegisterOwnerUpdate<ControlledDoor, SwitchReport>(1, &ControlledDoor::ApplyReport)));
	}
	ControlledDoor door;
	auto &grid = host.GetInterestGrid();
	const auto guid = ToPeerGuid(client->GetMyGUID());
	ASSERT_TRUE(grid.Configure({{0, 0}, {20, 10}, 10}));
	ASSERT_TRUE(grid.SetObserverCells(guid, {{0, 0}}));
	ASSERT_TRUE(host.Reference(&door, SpatialScope{{2, 2}}));
	const auto id = door.GetNetworkID();
	bool releaseOnEnter = false;
	remote.SetReplicaCallback([&, count = size_t{0}](const ReplicaEvent &event) mutable
	                          {
		EXPECT_EQ(++count, seen.size() + 1);
		seen.push_back(event.kind);
		EXPECT_EQ(event.id, id);
		EXPECT_EQ(event.source, ToPeerGuid(server->GetMyGUID()));
		if (event.kind == E::EnteredScope)
		{
			EXPECT_NE(remote.FindReplica(id), nullptr);
			if (releaseOnEnter)
			{
				EXPECT_TRUE(remote.ReleaseRemote(id));
			}
		}
		else if (event.kind == E::Released || event.kind == E::LeftScope)
		{
			EXPECT_EQ(remote.FindReplica(id), nullptr);
		} });
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !seen.empty(); }, 5000));
	ASSERT_TRUE(host.SetAuthority(door, guid));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return seen.back() == E::AuthorityGranted; }, 5000));
	ASSERT_TRUE(host.CorrectAuthority(door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return seen.back() == E::AuthorityCorrected; }, 5000));
	ASSERT_TRUE(host.RevokeAuthority(door));
	ASSERT_TRUE(grid.SetPosition(id, {12, 2}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return seen.back() == E::LeftScope; }, 5000));
	releaseOnEnter = true;
	ASSERT_TRUE(grid.SetPosition(id, {2, 2}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return seen.back() == E::Released; }, 5000));
	EXPECT_EQ(seen, (std::vector<E>{E::EnteredScope, E::AuthorityGranted, E::AuthorityCorrected, E::AuthorityLost, E::LeftScope, E::EnteredScope, E::Released}));
	remote.SetReplicaCallback({});
}

TEST(BuiltinReplication, FailedDecodePublishesNoVisitAndDisconnectReleasesOnlyCommittedCopies)
{
	struct CheckedDoor : Door
	{
		bool valid = true;
		void SerializeConstruction(BitStream *out, Connection_RM3 *connection) override
		{
			if (valid)
				Door::SerializeConstruction(out, connection);
		}
	};
	using E = ReplicaEventKind;
	std::vector<ReplicaEvent> seen;
	unsigned released = 0;
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &remote = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(remote.SetRole(ReplicationRole::Client));
	ASSERT_TRUE(host.RegisterReplica<CheckedDoor>(doorType, 1));
	ASSERT_TRUE(remote.RegisterReplica<CheckedDoor>(doorType, 1, []
	                                                { return new CheckedDoor; }, [&](CheckedDoor *door)
	                                                {++released; delete door; }));
	CheckedDoor good, bad;
	bad.valid = false;
	ASSERT_TRUE(host.Reference(&good));
	ASSERT_TRUE(host.Reference(&bad));
	remote.SetReplicaCallback([&](const ReplicaEvent &event)
	                          {
		seen.push_back(event);
		if(event.kind==E::Disconnected)
		{
			EXPECT_EQ(released,2u);
			EXPECT_EQ(remote.FindReplica(event.id),nullptr);
		} });
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return released == 1 && seen.size() == 1; }, 5000));
	ASSERT_EQ(seen[0].kind, E::EnteredScope);
	EXPECT_EQ(seen[0].id, good.GetNetworkID());
	client->CloseConnection(server->GetMyGUID(), true);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return seen.size() == 2; }, 5000));
	EXPECT_EQ(seen[1].kind, E::Disconnected);
	EXPECT_EQ(seen[1].id, good.GetNetworkID());
}

TEST(BuiltinReplication, BlockedConnectionResumesWithLatestExplicitState)
{
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &remote = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	remote.SetRole(ReplicationRole::Client);
	for (auto *r : {&host, &remote})
	{
		ASSERT_TRUE(r->RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(r->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Reliable));
	}
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return host.GetConnectionCount() == 1; }, 5000));
	host.Tick();
	auto copy = [&]
	{ return static_cast<Door *>(remote.FindReplica(door.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy(); }, 5000));
	unsigned passes = 0;
	host.SetSerializationList([&](PeerGuid, std::vector<Replica3 *> &)
	                          {++passes;return false; });
	server->refuseState = true;
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	const auto blockedAt = passes;
	ASSERT_GT(blockedAt, 0u);
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	for (unsigned i = 0; i < 10; ++i)
		host.Tick();
	EXPECT_EQ(passes, blockedAt);
	server->refuseState = false;
	host.Tick();
	EXPECT_GT(passes, blockedAt);
	// An extra tick of network progress delivers both the queued and superseding state.
	net.Step(100);
	EXPECT_FALSE(copy()->state.open);
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy()->state.open; }, 5000));
}

TEST(BuiltinReplication, MarkedStateReachesExactlyTheObserversThatHaveTheObject)
{
	SimulatedNetwork net(91);
	auto *server = net.AddPeer(3, 3);
	std::array<RakPeer *, 3> clients{net.AddPeer(1), net.AddPeer(1), net.AddPeer(1)};
	auto &host = server->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	for (auto *client : clients)
		ASSERT_TRUE(client->GetReplication().SetRole(ReplicationRole::Client));
	for (auto *peer : {server, clients[0], clients[1], clients[2]})
	{
		ASSERT_TRUE(peer->GetReplication().RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(peer->GetReplication().SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Reliable));
	}
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	auto &grid = host.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {2, 1}, 1}));
	Door door, other;
	ASSERT_TRUE(host.Reference(&door, SpatialScope{{0.5f, 0.5f}}));
	ASSERT_TRUE(host.Reference(&other, SpatialScope{{1.5f, 0.5f}}));
	for (auto *client : clients)
		ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return host.GetConnectionCount() == 3; }, 5000));
	// Clients 0 and 1 watch the door's cell, client 2 the other one.
	ASSERT_TRUE(grid.SetObserverCells(ToPeerGuid(clients[0]->GetMyGUID()), {{0, 0}}));
	ASSERT_TRUE(grid.SetObserverCells(ToPeerGuid(clients[1]->GetMyGUID()), {{0, 0}}));
	ASSERT_TRUE(grid.SetObserverCells(ToPeerGuid(clients[2]->GetMyGUID()), {{1, 0}}));
	auto copy = [&](unsigned client, Door &object)
	{ return static_cast<Door *>(clients[client]->GetReplication().FindReplica(object.GetNetworkID())); };
	auto stateBytes = [&](unsigned client)
	{ return host.GetStatistics(ToPeerGuid(clients[client]->GetMyGUID())).stateBytes; };
	auto settle = [&](const std::function<bool()> &done)
	{ return net.RunUntil([&]
		                  { host.Tick();
		                    return done(); }, 5000, 16); };
	auto holders = [&](std::array<bool, 3> expected)
	{
		for (unsigned i = 0; i < clients.size(); ++i)
			if ((copy(i, door) != nullptr) != expected[i])
				return false;
		return true;
	};
	ASSERT_TRUE(settle([&]
	                   { return holders({true, true, false}) && copy(2, other); }));

	// A mark reaches the two observers that have the door and nobody else.
	std::array<uint64_t, 3> before{stateBytes(0), stateBytes(1), stateBytes(2)};
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(settle([&]
	                   { return copy(0, door)->state.open && copy(1, door)->state.open; }));
	EXPECT_GT(stateBytes(0), before[0]);
	EXPECT_GT(stateBytes(1), before[1]);
	EXPECT_EQ(stateBytes(2), before[2]);

	// Leaving and entering scope moves the door's observers.
	ASSERT_TRUE(grid.SetPosition(door.GetNetworkID(), {1.5f, 0.5f}));
	ASSERT_TRUE(settle([&]
	                   { return holders({false, false, true}); }));
	before = {stateBytes(0), stateBytes(1), stateBytes(2)};
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(settle([&]
	                   { return !copy(2, door)->state.open; }));
	EXPECT_EQ(stateBytes(0), before[0]);
	EXPECT_EQ(stateBytes(1), before[1]);
	EXPECT_GT(stateBytes(2), before[2]);

	ASSERT_TRUE(grid.SetPosition(door.GetNetworkID(), {0.5f, 0.5f}));
	ASSERT_TRUE(settle([&]
	                   { return holders({true, true, false}); }));
	before = {stateBytes(0), stateBytes(1), stateBytes(2)};
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(settle([&]
	                   { return copy(0, door)->state.open && copy(1, door)->state.open; }));
	EXPECT_GT(stateBytes(0), before[0]);
	EXPECT_GT(stateBytes(1), before[1]);
	EXPECT_EQ(stateBytes(2), before[2]);

	// A disconnected observer leaves the others marked.
	clients[1]->CloseConnection(server->GetMyGUID(), true);
	ASSERT_TRUE(settle([&]
	                   { return host.GetConnectionCount() == 2; }));
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(settle([&]
	                   { return !copy(0, door)->state.open; }));

	// A destroyed object is no longer marked; its replacement reaches its own observers.
	ASSERT_TRUE(host.Destroy(&door));
	EXPECT_FALSE(host.MarkDirty(door));
	Door replacement;
	ASSERT_TRUE(host.Reference(&replacement, SpatialScope{{1.5f, 0.5f}}));
	ASSERT_TRUE(settle([&]
	                   { return copy(2, replacement) && !copy(0, door); }));
	before = {stateBytes(0), stateBytes(1), stateBytes(2)};
	replacement.state.open = true;
	ASSERT_TRUE(host.MarkDirty(replacement));
	ASSERT_TRUE(settle([&]
	                   { return copy(2, replacement)->state.open; }));
	EXPECT_EQ(stateBytes(0), before[0]);
	EXPECT_GT(stateBytes(2), before[2]);
}

// Marks made between two ticks send the state once; a mark made after a tick, even before the next change goes out,
// marks again: a tick consumes the marks, and Mark() of an already marked replica only skips work while none did.
TEST(BuiltinReplication, MarksBetweenTicksSendOnceAndAMarkAfterATickSendsAgain)
{
	SimulatedNetwork net(92);
	auto *server = net.AddPeer(1, 1);
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(client->GetReplication().SetRole(ReplicationRole::Client));
	for (auto *peer : {server, client})
	{
		ASSERT_TRUE(peer->GetReplication().RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(peer->GetReplication().SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Reliable));
	}
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	auto copy = [&]
	{ return static_cast<Door *>(client->GetReplication().FindReplica(door.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { host.Tick();
	                           return copy() != nullptr; }, 5000, 16));
	const auto stateBytes = [&]
	{ return host.GetStatistics().stateBytes; };
	auto tick = [&]
	{
		const auto before = stateBytes();
		host.Tick();
		net.Step(30);
		return stateBytes() - before;
	};
	tick();
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(host.MarkDirty(door));
	const auto thrice = tick();
	EXPECT_GT(thrice, 0u);
	EXPECT_TRUE(copy()->state.open);
	EXPECT_EQ(tick(), 0u);
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	EXPECT_EQ(tick(), thrice);
	EXPECT_FALSE(copy()->state.open);
	// Marked before and after a tick: both ticks send.
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	EXPECT_EQ(tick(), thrice);
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	EXPECT_EQ(tick(), thrice);
	EXPECT_FALSE(copy()->state.open);
}

TEST(BuiltinReplication, AFailedConstructionIsNotMarkedUntilItsRetrySucceeds)
{
	SimulatedNetwork net(92);
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	for (auto *r : {&host, &view})
	{
		ASSERT_TRUE(r->RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(r->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Reliable));
	}
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return host.GetConnectionCount() == 1; }, 5000));
	const auto observer = ToPeerGuid(client->GetMyGUID());
	server->refuseOnce.insert(ReplicationWire::Kind::Spawn);
	host.Tick();
	ASSERT_TRUE(server->refuseOnce.empty());
	EXPECT_EQ(host.GetStatistics(observer).constructed, 0u);
	// The refused construction left no observer behind to mark.
	ASSERT_TRUE(host.MarkDirty(door));
	auto copy = [&]
	{ return static_cast<Door *>(view.FindReplica(door.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { host.Tick();
	                           return copy() != nullptr; }, 5000, 16));
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { host.Tick();
	                           return copy()->state.open; }, 5000, 16));
}

TEST(BuiltinReplication, AGrantOvertakenByANewerSnapshotPreservesTheNewState)
{
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	for (auto *r : {&host, &view})
	{
		ASSERT_TRUE(r->RegisterReplica<ControlledDoor>(doorType, 1));
		ASSERT_TRUE((r->RegisterOwnerUpdate<ControlledDoor, SwitchReport>(1, &ControlledDoor::ApplyReport)));
		ASSERT_TRUE(r->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	}
	host.SetSerializeInterval(0);
	ControlledDoor door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	auto copy = [&]
	{ return static_cast<ControlledDoor *>(view.FindReplica(door.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy(); }, 5000));
	server->delayGrant = true;
	ASSERT_TRUE(host.SetAuthority(door, ToPeerGuid(client->GetMyGUID())));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return server->delayedGrant.GetNumberOfBitsUsed() != 0; }, 5000));
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy()->state.open; }, 5000));
	server->delayGrant = false;
	ASSERT_TRUE(server->RakPeer::Send(&server->delayedGrant, Priority::High, Reliability::ReliableOrdered, 0, client->GetMyGUID(), false));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.HasLocalAuthority(*copy()); }, 5000));
	EXPECT_TRUE(copy()->state.open);
}

TEST(BuiltinReplication, DifferentEnvelopeVersionReportsMismatchOnBothPeers)
{
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	server->otherVersion = client->otherVersion = true;
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetPeerStatus(ToPeerGuid(server->GetMyGUID())) == ReplicationPeerStatus::ProtocolMismatch; }, 5000));
	EXPECT_EQ(host.GetPeerStatus(ToPeerGuid(client->GetMyGUID())), ReplicationPeerStatus::ProtocolMismatch);
}

TEST(BuiltinReplication, PreexistingObjectCanSkipItsBaselineAndStillReceiveState)
{
	struct Existing : Door
	{
		unsigned baselines = 0;
		RM3ConstructionState QueryConstruction(Connection_RM3 *, ReplicaManager3 *) override { return RM3CS_ALREADY_EXISTS_REMOTELY_DO_NOT_CONSTRUCT; }
		void DeserializeConstructionExisting(BitStream *, Connection_RM3 *) override { ++baselines; }
	};
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	ASSERT_TRUE(host.RegisterReplica<Existing>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<Existing>(doorType, 1));
	Existing source, sink;
	ASSERT_TRUE(host.Reference(&source));
	ASSERT_TRUE(view.ReferenceStatic(&sink, source.GetNetworkID()));
	ASSERT_TRUE(net.Connect(client, server));
	source.state.open = true;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return sink.state.open; }, 5000));
	EXPECT_EQ(sink.baselines, 0u);
}

TEST(BuiltinReplication, OversizedStateIsReportedBeforeUpdatingTheSendCache)
{
	struct LargeState : Door
	{
		bool oversize = false;
		RM3SerializationResult Serialize(SerializeParameters *params) override
		{
			if (oversize)
			{
				std::vector<unsigned char> bytes(1024 * 1024 + 1);
				params->outputBitstream[0].WriteAlignedBytes(bytes.data(), static_cast<unsigned>(bytes.size()));
				return RM3SR_BROADCAST_IDENTICALLY;
			}
			return Door::Serialize(params);
		}
	};
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	ASSERT_TRUE(host.RegisterReplica<LargeState>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<LargeState>(doorType, 1));
	LargeState source;
	ASSERT_TRUE(host.Reference(&source));
	ASSERT_TRUE(net.Connect(client, server));
	auto copy = [&]
	{ return static_cast<Door *>(view.FindReplica(source.GetNetworkID())); };
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy(); }, 5000));
	source.state.open = source.oversize = true;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return source.GetRejectedStateCount() > 0; }, 5000));
	EXPECT_FALSE(copy()->state.open);
	source.oversize = false;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy()->state.open; }, 5000));
}

TEST(BuiltinReplication, StateCallbackCannotStartANestedWorldTick)
{
	struct TickDoor : Door
	{
		std::function<void()> attempt;
		void Deserialize(DeserializeParameters *parameters) override
		{
			Door::Deserialize(parameters);
			if (attempt)
				attempt();
		}
	};
	unsigned callbacks = 0, ticks = 0;
	SimulatedNetwork net;
	auto *server = net.AddPeer(1, 1), *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	view.SetTickMode(ReplicationTickMode::Manual);
	view.SetTickCallbacks([&]
	                      { ++ticks; }, {});
	ASSERT_TRUE(host.RegisterReplica<TickDoor>(doorType, 1));
	ASSERT_TRUE(view.RegisterReplica<TickDoor>(doorType, 1, [&]
	                                           {
		auto *door=new TickDoor;
		door->attempt=[&]{++callbacks;view.Tick();};
		return door; }, [](TickDoor *door)
	                                           { delete door; }));
	TickDoor door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.FindReplica(door.GetNetworkID()); }, 5000));
	door.state.open = true;
	ASSERT_TRUE(net.RunUntil([&]
	                         { return callbacks > 0; }, 5000));
	EXPECT_EQ(ticks, 0u);
	view.Tick();
	EXPECT_EQ(ticks, 1u);
}

TEST(BuiltinReplication, ARefusedBatchRetainsOnlyObjectsStillInScope)
{
	using Kind = ReplicationWire::Kind;
	unsigned batches = 0, retriedStates = 0;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	for (auto *service : {&host, &view})
	{
		ASSERT_TRUE(service->RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(service->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Reliable));
	}
	// Two adjacent one-bit updates exercise the sub-byte record boundaries.
	Door first, second;
	ASSERT_TRUE(host.Reference(&first));
	ASSERT_TRUE(host.Reference(&second));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == 2; }, 5000));
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	server->inspect = [&](const ReplicationWire::Header &header, const BitStream &, PRO, PeerGuid)
	{
		if (header.kind == Kind::StateBatch)
			++batches;
		if (header.kind == Kind::State)
			++retriedStates;
	};
	server->refuseOnce.insert(Kind::StateBatch);
	first.state.open = second.state.open = true;
	ASSERT_TRUE(host.MarkDirty(first));
	ASSERT_TRUE(host.MarkDirty(second));
	host.Tick();
	ASSERT_EQ(batches, 1u);
	ASSERT_TRUE(host.Destroy(&first));
	host.Tick();
	auto received = [&]
	{
		auto *copy = static_cast<Door *>(view.FindReplica(second.GetNetworkID()));
		return view.GetReplicaCount() == 1 && copy && copy->state.open;
	};
	ASSERT_TRUE(net.RunUntil(received, 5000));
	EXPECT_EQ(retriedStates, 1u);
}

TEST(BuiltinReplication, LostBatchRepairsEveryReplaceableSnapshot)
{
	using Kind = ReplicationWire::Kind;
	unsigned batches = 0, repairs = 0;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	host.SetRole(ReplicationRole::Server);
	view.SetRole(ReplicationRole::Client);
	for (auto *r : {&host, &view})
	{
		ASSERT_TRUE(r->RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(r->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	}
	std::array<Door, 3> doors;
	for (auto &door : doors)
	{
		ASSERT_TRUE(host.Reference(&door));
	}
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == doors.size(); }, 5000));
	net.Step(300);
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	server->inspect = [&](const ReplicationWire::Header &header, const BitStream &, PRO pro, PeerGuid)
	{
		if (header.kind == Kind::SnapshotBatch)
		{
			++batches;
			EXPECT_EQ(pro.reliability, Reliability::Unreliable);
		}
		if (header.kind == Kind::Snapshot && pro.reliability == Reliability::ReliableOrdered)
			++repairs;
	};
	SimulatedNetwork::LinkRule loss;
	loss.dark = true;
	net.SetLink(server, client, loss);
	for (auto &door : doors)
	{
		door.state.open = true;
		ASSERT_TRUE(host.MarkDirty(door));
	}
	host.Tick();
	ASSERT_EQ(batches, 1u);
	net.Step(300);
	net.SetLink(server, client, {});
	host.Tick();
	ASSERT_EQ(repairs, doors.size());
	auto openOnClient = [&](Door &door)
	{
		auto *copy = static_cast<Door *>(view.FindReplica(door.GetNetworkID()));
		return copy && copy->state.open;
	};
	ASSERT_TRUE(net.RunUntil([&]
	                         { return std::all_of(doors.begin(), doors.end(), openOnClient); }, 5000));
}

namespace
{
struct AckDoor : ControlledDoor
{
	bool truncateNext = false;
	bool separateChannels = false;
	Time stamp = 0;
	bool extra = false, writeExtra = false;
	RM3SerializationResult Serialize(SerializeParameters *params) override
	{
		params->messageTimestamp = stamp;
		if (separateChannels)
			params->pro[0].priority = Priority::Immediate;
		if (writeExtra)
			params->outputBitstream[2].Write(extra);
		return Door::Serialize(params);
	}
	void Deserialize(DeserializeParameters *params) override
	{
		stamp = params->timeStamp;
		if (params->bitstreamWrittenTo[2])
		{
			EXPECT_EQ(params->serializationBitstream[2].GetNumberOfUnreadBits(), 1u);
			EXPECT_TRUE(params->serializationBitstream[2].Read(extra));
		}
		if (truncateNext)
		{
			truncateNext = false;
			params->serializationBitstream[0].SetWriteOffset(0);
		}
		Door::Deserialize(params);
	}
};

class SnapshotAcknowledgments : public ::testing::Test
{
protected:
	using Kind = ReplicationWire::Kind;
	std::array<AckDoor, 3> doors;
	unsigned batches = 0, repairs = 0, replies = 0, snapshotBytes = 0;
	BitStream saved;
	std::set<uint64_t> confirmed;
	SimulatedNetwork net;
	RefusingPeer *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	RefusingPeer *client = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	ReplicationManager &host = server->GetReplication(), &view = client->GetReplication();

	void SetUp() override
	{
		ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
		ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
		for (auto *side : {&host, &view})
		{
			ASSERT_TRUE(side->RegisterReplica<AckDoor>(doorType, 1));
			ASSERT_TRUE((side->RegisterOwnerUpdate<AckDoor, SwitchReport>(1, &ControlledDoor::ApplyReport)));
			ASSERT_TRUE(side->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
		}
		for (auto &door : doors)
			ASSERT_TRUE(host.Reference(&door));
		ASSERT_TRUE(net.Connect(client, server));
		ASSERT_TRUE(net.RunUntil([&]
		                         { return view.GetReplicaCount() == doors.size(); }, 5000));
		net.Step(300);
		host.SetTickMode(ReplicationTickMode::Manual);
		view.SetTickMode(ReplicationTickMode::Manual);
		host.SetSerializeInterval(0);
		server->inspect = [&](const ReplicationWire::Header &header, const BitStream &data, PRO pro, PeerGuid)
		{
			batches += header.kind == Kind::SnapshotBatch;
			if (header.kind == Kind::SnapshotBatch || header.kind == Kind::Snapshot)
				snapshotBytes += data.GetNumberOfBytesUsed();
			repairs += header.kind == Kind::Snapshot && pro.reliability == Reliability::ReliableOrdered;
		};
		client->inspect = [&](const ReplicationWire::Header &header, const BitStream &data, PRO pro, PeerGuid)
		{
			if (!ReplicationWire::IsSnapshotAck(header.kind))
				return;
			EXPECT_EQ(pro.reliability, Reliability::Unreliable);
			ASSERT_LE(data.GetNumberOfBytesUsed(), client->payloadLimit);
			if (++replies == 1)
				saved.WriteBits(data.GetData(), data.GetNumberOfBitsUsed(), false);
			BitStream input(data.GetData(), data.GetNumberOfBytesUsed(), false);
			ReplicationWire::Header parsed;
			ASSERT_TRUE(ReplicationWire::ReadHeader(input, parsed));
			ReplicationWire::SnapshotAckWindow window;
			ASSERT_TRUE(window.Read(input, parsed.kind));
			for (uint64_t seq = window.first; window.mask; ++seq, window.mask >>= 1)
				if (window.mask & 1u)
					confirmed.insert(seq);
		};
	}
	AckDoor &Copy(AckDoor &door)
	{
		return *static_cast<AckDoor *>(view.FindReplica(door.GetNetworkID()));
	}
	void Publish(bool open)
	{
		for (auto &door : doors)
		{
			door.state.open = open;
			ASSERT_TRUE(host.MarkDirty(door));
		}
		host.Tick();
		net.Step(32);
	}
	void ReplayFirstAck()
	{
		ASSERT_GT(saved.GetNumberOfBitsUsed(), ReplicationWire::WireHeaderBytes(Kind::SnapshotAck, 1) * 8);
		ASSERT_NE(client->RakPeer::Send(&saved, Priority::High, Reliability::Unreliable, 0, server->GetMyGUID(), false), 0u);
	}
	void RunRepair()
	{
		net.Step(300);
		host.Tick();
		net.Step(32);
	}
};
}

TEST(BuiltinReplication, EachObserverAcknowledgesInTheContextAssignedByItsReceiver)
{
	using namespace ReplicationWire;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 2, 2));
	auto *alice = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	auto *bob = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	for (auto *peer : {server, alice, bob})
	{
		auto &service = peer->GetReplication();
		ASSERT_TRUE(service.SetRole(peer == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(service.RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(service.SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	}
	Door door;
	auto &host = server->GetReplication();
	ASSERT_TRUE(host.Reference(&door));
	for (auto *observer : {alice, bob})
	{
		ASSERT_TRUE(net.Connect(observer, server));
		ASSERT_TRUE(net.RunUntil([&]
		                         { return observer->GetReplication().FindReplica(door.GetNetworkID()) != nullptr; }, 5000));
	}
	net.Step(300);
	std::map<PeerGuid, uint64_t> forward, reverse;
	unsigned repairs = 0;
	server->inspect = [&](const Header &header, const BitStream &, PRO pro, PeerGuid recipient)
	{
		if (header.kind == Kind::Snapshot)
		{
			forward[recipient] = header.snapshotContext;
			repairs += pro.reliability == Reliability::ReliableOrdered;
		}
	};
	for (auto *observer : {alice, bob})
		observer->inspect = [&, observer](const Header &header, const BitStream &, PRO, PeerGuid)
		{
			if (ReplicationWire::IsSnapshotAck(header.kind))
				reverse[ToPeerGuid(observer->GetMyGUID())] = header.snapshotContext;
		};
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return reverse.size() == 2; }, 5000));
	const auto a = ToPeerGuid(alice->GetMyGUID()), b = ToPeerGuid(bob->GetMyGUID());
	ASSERT_EQ(forward.size(), 2u);
	EXPECT_NE(forward.at(a), 0u);
	EXPECT_EQ(forward.at(a), forward.at(b));
	EXPECT_NE(reverse.at(a), reverse.at(b));
	net.Step(500);
	EXPECT_EQ(repairs, 0u);
}

TEST(BuiltinReplication, ChannelFiveOnlySnapshotReachesBothObserversOnChannelFive)
{
	struct SideChannelDoor : Door
	{
		RM3SerializationResult Serialize(SerializeParameters *params) override
		{
			state.Write(params->outputBitstream[5]);
			return RM3SR_BROADCAST_IDENTICALLY;
		}
		void Deserialize(DeserializeParameters *params) override
		{
			EXPECT_FALSE(params->bitstreamWrittenTo[0]);
			ASSERT_TRUE(params->bitstreamWrittenTo[5]);
			EXPECT_TRUE(state.Read(params->serializationBitstream[5]));
		}
	};

	SideChannelDoor door;
	SimulatedNetwork net;
	auto *server = net.AddPeer(2, 2);
	auto *alice = net.AddPeer(1);
	auto *bob = net.AddPeer(1);
	for (auto *peer : {server, alice, bob})
	{
		auto &service = peer->GetReplication();
		ASSERT_TRUE(service.SetRole(peer == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(service.RegisterReplica<SideChannelDoor>(doorType, 1));
		ASSERT_TRUE(service.SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	}
	auto &host = server->GetReplication();
	ASSERT_TRUE(host.Reference(&door));
	for (auto *observer : {alice, bob})
	{
		ASSERT_TRUE(net.Connect(observer, server));
		ASSERT_TRUE(net.RunUntil([&]
		                         { return observer->GetReplication().FindReplica(door.GetNetworkID()) != nullptr; }, 5000));
	}
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	auto isOpen = [&](RakPeerInterface *peer)
	{
		auto *copy = static_cast<SideChannelDoor *>(peer->GetReplication().FindReplica(door.GetNetworkID()));
		return copy && copy->state.open;
	};
	EXPECT_TRUE(net.RunUntil([&]
	                         { return isOpen(alice) && isOpen(bob); }, 5000));
}

TEST(BuiltinReplication, PlaintextSnapshotsAndRepliesUseBothHandshakeTokens)
{
	using namespace ReplicationWire;
	SimulatedNetwork net;
	net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	auto &host = server->GetReplication(), &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	for (auto *side : {&host, &view})
	{
		ASSERT_TRUE(side->RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(side->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	}
	Header accepted{};
	unsigned snapshots = 0, replies = 0;
	auto inspect = [&](const Header &header, const BitStream &, PRO, PeerGuid)
	{
		if (header.kind == Kind::Accept)
			accepted = header;
		if (IsSnapshotMessage(header.kind))
		{
			EXPECT_EQ(header.snapshotContext, 0u);
			EXPECT_EQ(header.clientToken, accepted.clientToken);
			EXPECT_EQ(header.serverToken, accepted.serverToken);
			snapshots += header.kind == Kind::Snapshot;
			replies += ReplicationWire::IsSnapshotAck(header.kind);
		}
	};
	server->inspect = client->inspect = inspect;
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.FindReplica(door.GetNetworkID()) != nullptr; }, 5000));
	ASSERT_NE(accepted.clientToken, 0u);
	ASSERT_NE(accepted.serverToken, 0u);
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return replies && static_cast<Door *>(view.FindReplica(door.GetNetworkID()))->state.open; }, 5000));
	EXPECT_GE(snapshots, 1u);
}

TEST_F(SnapshotAcknowledgments, OneSmallSnapshotAndItsApplicationAckFitElevenBytes)
{
	auto &door = doors.front();
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_TRUE(Copy(door).state.open);
	ASSERT_EQ(replies, 1u);
	EXPECT_LE(snapshotBytes + saved.GetNumberOfBytesUsed(), 11u);
	RunRepair();
	EXPECT_EQ(repairs, 0u);
}

TEST_F(SnapshotAcknowledgments, OneBatchConfirmsEveryDeliveredObjectWithoutAClientTick)
{
	Publish(true);
	ASSERT_EQ(batches, 1u);
	EXPECT_EQ(replies, 1u);
	EXPECT_EQ(confirmed.size(), doors.size());
	for (auto &door : doors)
	{
		EXPECT_TRUE(Copy(door).state.open);
	}
	ReplayFirstAck();
	RunRepair();
	EXPECT_EQ(repairs, 0u);
}

TEST_F(SnapshotAcknowledgments, SmallUpdatesFitOneCompactBatchAndOneCompactReply)
{
	Publish(true);
	ASSERT_EQ(batches, 1u);
	ASSERT_EQ(replies, 1u);
	// Three one-bit updates, their visit handles and framing, plus one shared session header.
	EXPECT_LE(snapshotBytes, ReplicationWire::WireHeaderBytes(Kind::SnapshotBatch, 1) + 11u);
	EXPECT_LE(saved.GetNumberOfBytesUsed(), ReplicationWire::WireHeaderBytes(Kind::SnapshotAck, 1) + 8u);
}

TEST(BuiltinReplication, SharedSnapshotRepairsOnlyTheObserverThatMissedIt)
{
	using namespace ReplicationWire;
	Door door;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 2, 2));
	auto *fast = net.AddPeer(1);
	auto *slow = net.AddPeer(1);
	auto &host = server->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(host.RegisterReplica<Door>(doorType, 1));
	ASSERT_TRUE(host.SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	ASSERT_TRUE(host.Reference(&door));
	for (auto *observer : {fast, slow})
	{
		auto &view = observer->GetReplication();
		ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
		ASSERT_TRUE(view.RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(view.SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
		ASSERT_TRUE(net.Connect(observer, server));
		ASSERT_TRUE(net.RunUntil([&]
		                         { return view.FindReplica(door.GetNetworkID()) != nullptr; }, 5000));
	}
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	SimulatedNetwork::LinkRule shortPath, longPath;
	shortPath.delayMs = 20;
	longPath.delayMs = 150;
	net.SetLinkBothWays(server, fast, shortPath);
	net.SetLinkBothWays(server, slow, longPath);
	auto advance = [&](unsigned ms)
	{
		for (unsigned elapsed = 0; elapsed < ms; elapsed += 5)
		{
			net.Step(5);
			host.Tick();
		}
	};
	auto isOpen = [&](RakPeer *peer)
	{ return static_cast<Door *>(peer->GetReplication().FindReplica(door.GetNetworkID()))->state.open; };
	for (unsigned i = 0; i < 10; ++i)
	{
		door.state.open = i % 2 != 0;
		ASSERT_TRUE(host.MarkDirty(door));
		host.Tick();
		advance(400);
	}
	ASSERT_TRUE(isOpen(fast));
	ASSERT_TRUE(isOpen(slow));
	std::map<PeerGuid, unsigned> repairs;
	server->inspect = [&](const Header &header, const BitStream &, PRO pro, PeerGuid recipient)
	{
		if (header.kind == Kind::Snapshot && pro.reliability == Reliability::ReliableOrdered)
			++repairs[recipient];
	};
	shortPath.dark = true;
	net.SetLink(server, fast, shortPath);
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	advance(25);
	shortPath.dark = false;
	net.SetLink(server, fast, shortPath);
	advance(120);
	EXPECT_FALSE(isOpen(fast));
	EXPECT_TRUE(isOpen(slow));
	advance(300);
	EXPECT_FALSE(isOpen(slow));
	EXPECT_EQ(repairs[ToPeerGuid(fast->GetMyGUID())], 1u);
	EXPECT_EQ(repairs[ToPeerGuid(slow->GetMyGUID())], 0u);
}

TEST_F(SnapshotAcknowledgments, WarmShortPathRepairsFinalLossWithin150Ms)
{
	SimulatedNetwork::LinkRule link;
	link.delayMs = 20;
	net.SetLinkBothWays(server, client, link);
	auto &door = doors.front();
	// Publish faster than the RTT so the ACKs refer to superseded snapshots.
	for (unsigned i = 0; i < 120; ++i)
	{
		door.state.open = i % 2 != 0;
		ASSERT_TRUE(host.MarkDirty(door));
		host.Tick();
		net.Step(16);
	}
	net.Step(80);
	ASSERT_TRUE(Copy(door).state.open);
	ASSERT_EQ(repairs, 0u);
	link.dark = true;
	net.SetLink(server, client, link);
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(25);
	link.dark = false;
	net.SetLink(server, client, link);
	for (unsigned ms = 25; ms < 145; ms += 10)
	{
		host.Tick();
		net.Step(10);
	}
	EXPECT_FALSE(Copy(door).state.open);
	EXPECT_EQ(repairs, 1u);
}

TEST_F(SnapshotAcknowledgments, WarmLongPathWaitsForTheOriginalAck)
{
	SimulatedNetwork::LinkRule link;
	link.delayMs = 150;
	net.SetLinkBothWays(server, client, link);
	auto &door = doors.front();
	for (unsigned i = 0; i < 9; ++i)
	{
		door.state.open = i % 2 == 0;
		ASSERT_TRUE(host.MarkDirty(door));
		host.Tick();
		for (unsigned ms = 0; ms < 400; ms += 10)
		{
			net.Step(10);
			host.Tick();
		}
		ASSERT_EQ(Copy(door).state.open, door.state.open);
		if (i == 7)
			repairs = 0; // Measure the next update on the warmed path.
	}
	EXPECT_EQ(repairs, 0u);
}

TEST_F(SnapshotAcknowledgments, SecondaryAckLeavesLostPrimaryEligibleForRepair)
{
	auto &door = doors.front();
	door.separateChannels = true;
	door.writeExtra = true;
	door.state.open = door.extra = true;
	server->refuseOnce.insert(Kind::Snapshot);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_TRUE(Copy(door).extra);
	ASSERT_FALSE(Copy(door).state.open);
	ASSERT_EQ(replies, 1u);
	RunRepair();
	EXPECT_TRUE(Copy(door).state.open);
	EXPECT_EQ(repairs, 1u);
}

TEST_F(SnapshotAcknowledgments, PrimaryUpdateSupersedesOnlyItsPartOfALostCombinedSnapshot)
{
	auto &door = doors.front();
	door.writeExtra = true;
	door.state.open = door.extra = true;
	server->refuseOnce.insert(Kind::Snapshot);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_FALSE(Copy(door).extra);

	door.writeExtra = false;
	door.state.open = false;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_EQ(replies, 1u);
	RunRepair();
	EXPECT_TRUE(Copy(door).extra);
	EXPECT_FALSE(Copy(door).state.open);
	EXPECT_EQ(repairs, 1u);
}

TEST_F(SnapshotAcknowledgments, OvertakenAuthorityGrantKeepsMissingChannelEligibleForRepair)
{
	auto &door = doors.front();
	door.writeExtra = door.extra = true;
	server->refuseOnce.insert(Kind::Snapshot);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_FALSE(Copy(door).extra);

	server->delayGrant = true;
	ASSERT_TRUE(host.SetAuthority(door, ToPeerGuid(client->GetMyGUID())));
	host.Tick();
	ASSERT_GT(server->delayedGrant.GetNumberOfBitsUsed(), 0u);
	door.writeExtra = false;
	door.state.open = true;
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_TRUE(Copy(door).state.open);

	ASSERT_TRUE(server->RakPeer::Send(&server->delayedGrant, Priority::High, Reliability::ReliableOrdered, 0, client->GetMyGUID(), false));
	net.Step(32);
	ASSERT_TRUE(view.HasLocalAuthority(Copy(door)));
	ASSERT_TRUE(Copy(door).state.open);
	RunRepair();
	EXPECT_EQ(repairs, 1u);
	EXPECT_TRUE(Copy(door).extra);
	EXPECT_TRUE(Copy(door).state.open);
}

TEST_F(SnapshotAcknowledgments, PartialRepairOmitsSupersededPrimaryEvenBeforeItsReplacementArrives)
{
	auto &door = doors.front();
	door.writeExtra = true;
	door.state.open = door.extra = true;
	server->refuseOnce.insert(Kind::Snapshot);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(120);

	door.writeExtra = false;
	door.stamp = 42;
	door.state.open = false;
	server->refuseOnce.insert(Kind::Snapshot);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(150);
	host.Tick(); // Only the original record is due.
	net.Step(32);
	ASSERT_EQ(repairs, 1u);
	EXPECT_TRUE(Copy(door).extra);
	EXPECT_FALSE(Copy(door).state.open);
	RunRepair();
	EXPECT_EQ(repairs, 2u);
	EXPECT_EQ(Copy(door).stamp, door.stamp);
}

TEST_F(SnapshotAcknowledgments, AckOfPartiallySupersededSequenceLeavesNewerPrimaryPending)
{
	auto &door = doors.front();
	door.writeExtra = true;
	door.state.open = door.extra = true;
	client->refuseOnce.insert(Kind::SnapshotSingleAck);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	ASSERT_TRUE(Copy(door).state.open && Copy(door).extra);

	door.writeExtra = false;
	door.state.open = false;
	server->refuseOnce.insert(Kind::Snapshot);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	ReplayFirstAck();
	net.Step(32);
	RunRepair();
	EXPECT_FALSE(Copy(door).state.open);
	EXPECT_TRUE(Copy(door).extra);
	EXPECT_EQ(repairs, 1u);
}

TEST_F(SnapshotAcknowledgments, DestroyCancelsAllPendingChannelRepairs)
{
	auto &door = doors.front();
	door.separateChannels = true;
	door.writeExtra = true;
	door.state.open = door.extra = true;
	SimulatedNetwork::LinkRule drop;
	drop.dark = true;
	net.SetLink(server, client, drop);
	ASSERT_TRUE(host.MarkDirty(door));
	host.Tick();
	net.Step(32);
	net.SetLink(server, client, {});
	const auto id = door.GetNetworkID();
	ASSERT_TRUE(host.Destroy(&door));
	net.Step(32);
	ASSERT_EQ(view.FindReplica(id), nullptr);
	RunRepair();
	EXPECT_EQ(repairs, 0u);
}

TEST_F(SnapshotAcknowledgments, SharesOnlyEqualTimestampsAndPreservesSecondaryChannelBits)
{
	host.SetSerializationList([&](PeerGuid, std::vector<Replica3 *> &out)
	                          {
		for (auto &door : doors)
			out.push_back(&door);
		return true; });
	doors[0].stamp = doors[1].stamp = 16384;
	doors[2].stamp = 16385;
	for (auto &door : doors)
		door.writeExtra = door.extra = true;
	Publish(true);
	EXPECT_EQ(batches, 1u);
	EXPECT_EQ(replies, 2u);
	for (auto &door : doors)
	{
		const auto &copy = Copy(door);
		EXPECT_TRUE(copy.state.open);
		EXPECT_TRUE(copy.extra);
		EXPECT_EQ(copy.stamp, door.stamp);
	}
	RunRepair();
	EXPECT_EQ(repairs, 0u);
}

TEST_F(SnapshotAcknowledgments, SplitsConfirmationMasksAtTheReversePathBudget)
{
	std::array<AckDoor, 5> extra;
	for (auto &door : extra)
		ASSERT_TRUE(host.Reference(&door));
	host.Tick();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == doors.size() + extra.size(); }, 5000));
	net.Step(300);
	host.Tick();
	net.Step(32);
	replies = batches = repairs = 0;
	confirmed.clear();
	client->payloadLimit = ReplicationWire::WireHeaderBytes(Kind::SnapshotAck, 1) + 2;
	for (auto &door : extra)
	{
		door.state.open = true;
		ASSERT_TRUE(host.MarkDirty(door));
	}
	Publish(true);
	EXPECT_EQ(batches, 1u);
	EXPECT_EQ(replies, 2u);
	EXPECT_EQ(confirmed.size(), doors.size() + extra.size());
	RunRepair();
	EXPECT_EQ(repairs, 0u);
	for (auto &door : extra)
		EXPECT_TRUE(host.Destroy(&door));
}

TEST_F(SnapshotAcknowledgments, UnsendableReplyLeavesTheSnapshotsEligibleForRepair)
{
	client->payloadLimit = ReplicationWire::WireHeaderBytes(Kind::SnapshotAck, 1);
	Publish(true);
	EXPECT_EQ(batches, 1u);
	EXPECT_EQ(replies, 0u);
	RunRepair();
	EXPECT_EQ(repairs, doors.size());
}

TEST_F(SnapshotAcknowledgments, LosingOneReplyRepairsEveryObject)
{
	SimulatedNetwork::LinkRule drop;
	drop.dark = true;
	net.SetLink(client, server, drop);
	Publish(true);
	EXPECT_EQ(replies, 1u);
	net.SetLink(client, server, {});
	RunRepair();
	EXPECT_EQ(repairs, doors.size());
	for (auto &door : doors)
		EXPECT_TRUE(Copy(door).state.open);
}

TEST_F(SnapshotAcknowledgments, TruncatedReplyCannotConfirmItsValidPrefix)
{
	client->refuseOnce.insert(Kind::SnapshotAck);
	Publish(true);
	ASSERT_GT(saved.GetNumberOfBitsUsed(), ReplicationWire::WireHeaderBytes(Kind::SnapshotAck, 1) * 8);
	saved.SetWriteOffset(saved.GetNumberOfBitsUsed() - 1);
	ReplayFirstAck();
	RunRepair();
	EXPECT_EQ(repairs, doors.size());
}

TEST_F(SnapshotAcknowledgments, ReconnectRejectsOldSnapshotsAndAcksAtTheSameSequence)
{
	BitStream oldSnapshot;
	const auto inspect = server->inspect;
	server->inspect = [&](const ReplicationWire::Header &header, const BitStream &packet, PRO pro, PeerGuid guid)
	{
		inspect(header, packet, pro, guid);
		if (header.kind == Kind::SnapshotBatch && !oldSnapshot.GetNumberOfBitsUsed())
			oldSnapshot.WriteBits(packet.GetData(), packet.GetNumberOfBitsUsed(), false);
	};
	Publish(true);
	ASSERT_GT(oldSnapshot.GetNumberOfBitsUsed(), 0u);
	ASSERT_EQ(confirmed.size(), doors.size());
	const auto firstSequences = confirmed;
	server->inspect = inspect;
	Publish(false);
	client->CloseConnection(server->GetMyGUID(), true);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return !host.GetConnectionCount() && !view.GetConnectionCount(); }, 5000));
	host.SetTickMode(ReplicationTickMode::Automatic);
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == doors.size(); }, 5000));
	net.Step(300);
	host.SetTickMode(ReplicationTickMode::Manual);

	ASSERT_NE(server->RakPeer::Send(&oldSnapshot, Priority::High, Reliability::ReliableOrdered, 0, client->GetMyGUID(), false), 0u);
	net.Step(32);
	for (auto &door : doors)
		EXPECT_FALSE(Copy(door).state.open);

	confirmed.clear();
	client->refuseOnce.insert(Kind::SnapshotAck);
	Publish(true);
	ASSERT_EQ(confirmed, firstSequences);
	ReplayFirstAck();
	RunRepair();
	EXPECT_EQ(repairs, doors.size());
}

TEST_F(SnapshotAcknowledgments, DelayedReplyCannotConfirmNewerSequences)
{
	client->refuseOnce.insert(Kind::SnapshotAck);
	Publish(true);
	client->refuseOnce.insert(Kind::SnapshotAck);
	Publish(false);
	ReplayFirstAck();
	RunRepair();
	EXPECT_EQ(repairs, doors.size());
}

TEST_F(SnapshotAcknowledgments, RejectingOneDecodeConfirmsItsNeighborsAndAllowsSameSequenceRepair)
{
	Copy(doors.front()).truncateNext = true;
	Publish(true);
	EXPECT_EQ(replies, 1u);
	EXPECT_FALSE(Copy(doors.front()).state.open);
	EXPECT_EQ(confirmed.size(), doors.size() - 1);
	RunRepair();
	EXPECT_EQ(repairs, 1u);
	EXPECT_TRUE(Copy(doors.front()).state.open);
	EXPECT_EQ(replies, 2u);
	EXPECT_EQ(confirmed.size(), doors.size());
}

TEST(BuiltinReplication, BatchesAdjacentCompatibleRecordsAndPreservesIndividualSendOptions)
{
	using namespace ReplicationWire;
	struct RoutedDoor : Door
	{
		PRO route{Priority::High, Reliability::ReliableOrdered, 0, 0};
		std::vector<unsigned char> payload;
		bool BroadcastsIdentically() const override { return false; }
		RM3SerializationResult Serialize(SerializeParameters *params) override
		{
			params->pro[0] = route;
			params->outputBitstream[0].Write(state.open);
			if (!payload.empty())
				params->outputBitstream[0].WriteAlignedBytes(payload.data(), static_cast<unsigned>(payload.size()));
			return RM3SR_SERIALIZED_UNIQUELY;
		}
		void Deserialize(DeserializeParameters *params) override
		{
			auto &in = params->serializationBitstream[0];
			ASSERT_TRUE(in.Read(state.open));
			if (in.GetNumberOfUnreadBits())
			{
				in.AlignReadToByteBoundary();
				payload.resize(in.GetNumberOfUnreadBits() / 8);
				ASSERT_TRUE(in.ReadAlignedBytes(payload.data(), static_cast<unsigned>(payload.size())));
			}
		}
	};
	std::vector<Kind> kinds;
	std::vector<PRO> options;
	std::array<RoutedDoor, 13> doors;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = net.AddPeer(1);
	auto &host = server->GetReplication(), &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	for (auto *service : {&host, &view})
		ASSERT_TRUE(service->RegisterReplica<RoutedDoor>(doorType, 1));
	for (auto &door : doors)
		ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == doors.size(); }, 5000));
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	host.SetSerializationList([&](PeerGuid, std::vector<Replica3 *> &out)
	                          {
		for (auto &door : doors)
			out.push_back(&door);
		return true; });
	for (auto &door : doors)
		door.state.open = true;
	for (unsigned i : {2u, 3u, 4u, 5u})
		doors[i].route.orderingChannel = 1;
	doors[4].route.priority = doors[5].route.priority = Priority::Medium;
	doors[6].route = {Priority::High, Reliability::ReliableOrderedWithAckReceipt, 0, 413};
	doors[7].route = {Priority::High, Reliability::ReliableOrderedWithAckReceipt, 0, 414};
	doors[8].route.reliability = doors[9].route.reliability = Reliability::ReliableSequenced;
	doors[8].route.orderingChannel = doors[9].route.orderingChannel = 2;
	doors[10].route.priority = Priority::Immediate;
	doors[11].payload.assign(2048, 0x3c);
	server->inspect = [&](const Header &header, const BitStream &data, PRO pro, PeerGuid)
	{
		if (header.kind != Kind::State && header.kind != Kind::StateBatch)
			return;
		kinds.push_back(header.kind);
		options.push_back(pro);
		if (header.kind == Kind::StateBatch)
		{
			EXPECT_LE(data.GetNumberOfBytesUsed(), MaxBatchBytes);
		}
	};
	host.Tick();
	const std::vector<Kind> expected{Kind::StateBatch, Kind::StateBatch, Kind::StateBatch, Kind::State, Kind::State, Kind::State, Kind::State, Kind::State, Kind::State, Kind::State};
	EXPECT_EQ(kinds, expected);
	ASSERT_EQ(options.size(), expected.size());
	unsigned index = 0;
	for (unsigned leader : {0u, 2u, 4u, 6u, 7u, 8u, 9u, 10u, 11u, 12u})
		EXPECT_TRUE(options[index++] == doors[leader].route);
	ASSERT_TRUE(net.RunUntil([&]
	                         {
		for (auto &door : doors)
		{
			if (door.route.reliability == Reliability::ReliableSequenced)
				continue;
			auto *copy = static_cast<RoutedDoor *>(view.FindReplica(door.GetNetworkID()));
			if (!copy || !copy->state.open || copy->payload != door.payload)
				return false;
		}
		return true; }, 5000));
}

TEST(BuiltinReplication, EachObserversCellUsesItsOwnPathMtu)
{
	using namespace ReplicationWire;
	std::array<Door, 80> doors;
	std::map<PeerGuid, std::set<NetworkID>> expected, received;
	std::map<PeerGuid, unsigned> largestBatch;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 2, 2));
	std::array<RakPeer *, 2> clients{net.AddPeer(1), net.AddPeer(1)};
	auto &host = server->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(host.RegisterReplica<Door>(doorType, 1));
	ASSERT_TRUE(host.GetInterestGrid().Configure({{0, 0}, {2, 1}, 1}));
	SimulatedNetwork::LinkRule narrow;
	narrow.maxDatagramBytes = 650;
	net.SetLinkBothWays(server, clients[0], narrow);
	for (int cell = 0; cell < 2; ++cell)
	{
		auto *client = clients[cell];
		auto &view = client->GetReplication();
		ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
		ASSERT_TRUE(view.RegisterReplica<Door>(doorType, 1));
		ASSERT_TRUE(net.Connect(client, server, 20000));
		const auto guid = ToPeerGuid(client->GetMyGUID());
		ASSERT_TRUE(host.GetInterestGrid().SetObserverCells(guid, {{cell, 0}}));
		for (unsigned i = static_cast<unsigned>(cell); i < doors.size(); i += 2)
		{
			ASSERT_TRUE(host.Reference(&doors[i], SpatialScope{{static_cast<float>(cell) + 0.5f, 0.5f}}));
			expected[guid].insert(doors[i].GetNetworkID());
		}
	}
	auto ready = [&]
	{ return clients[0]->GetReplication().GetReplicaCount() == 40 && clients[1]->GetReplication().GetReplicaCount() == 40; };
	ASSERT_TRUE(net.RunUntil(ready, 5000));
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	server->inspect = [&](const Header &header, const BitStream &packet, PRO, PeerGuid recipient)
	{
		if (header.kind != Kind::State && header.kind != Kind::StateBatch)
			return;
		BitStream in(packet.GetData(), packet.GetNumberOfBytesUsed(), false);
		in.SetWriteOffset(packet.GetNumberOfBitsUsed());
		in.SetReadOffset(HeaderBytes * 8);
		auto collect = [&](BitStream &body)
		{
			NetworkID id;
			ASSERT_TRUE(body.Read(id));
			EXPECT_TRUE(received[recipient].insert(id).second);
		};
		if (header.kind == Kind::State)
			collect(in);
		else
		{
			largestBatch[recipient] = std::max(largestBatch[recipient], packet.GetNumberOfBytesUsed());
			StateBatchView view;
			ASSERT_TRUE(view.Read(in));
			for (unsigned i = 0; i < view.count; ++i)
			{
				const auto record = view.records[i];
				BitStream body(record.data, BITS_TO_BYTES(record.bits), false);
				collect(body);
			}
		}
	};
	for (auto &door : doors)
		door.state.open = true;
	host.Tick();
	EXPECT_EQ(expected, received);
	const auto narrowPeer = ToPeerGuid(clients[0]->GetMyGUID());
	const auto widePeer = ToPeerGuid(clients[1]->GetMyGUID());
	const int mtu = server->GetMTUSize(net.AddressOf(clients[0]));
	EXPECT_GT(largestBatch[narrowPeer], 0u);
	EXPECT_LE(largestBatch[narrowPeer], server->GetMaxUnfragmentedPayload(net.AddressOf(clients[0]), Reliability::ReliableOrdered));
	EXPECT_GT(largestBatch[widePeer], static_cast<unsigned>(mtu));
}

TEST(BuiltinReplication, ClosingTheClientInAStateCallbackEndsBatchDelivery)
{
	struct ClosingDoor : Door
	{
		RakPeer *client = nullptr;
		unsigned *delivered = nullptr;
		void Deserialize(DeserializeParameters *params) override
		{
			Door::Deserialize(params);
			if (state.open)
			{
				if (++*delivered == 1)
					return;
				client->Shutdown(0);
				EXPECT_EQ(client->Receive(), nullptr);
				EXPECT_TRUE(state.open);
			}
		}
	};
	unsigned callbacks = 0, acknowledgments = 0, batches = 0;
	std::array<ClosingDoor, 3> doors;
	SimulatedNetwork net;
	auto *server = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1, 1));
	auto *client = static_cast<RefusingPeer *>(net.AddCustomPeer(std::make_unique<RefusingPeer>(), 1));
	auto &host = server->GetReplication(), &view = client->GetReplication();
	ASSERT_TRUE(host.SetRole(ReplicationRole::Server));
	ASSERT_TRUE(view.SetRole(ReplicationRole::Client));
	ASSERT_TRUE(host.RegisterReplica<ClosingDoor>(doorType, 1));
	auto create = [&]
	{
		auto *door = new ClosingDoor;
		door->client = client;
		door->delivered = &callbacks;
		return door;
	};
	ASSERT_TRUE(view.RegisterReplica<ClosingDoor>(doorType, 1, create, [](ClosingDoor *door)
	                                              { delete door; }));
	for (auto *service : {&host, &view})
		ASSERT_TRUE(service->SetSnapshotPolicy(doorType, ChangeDetection::Explicit, SnapshotDelivery::Replaceable));
	for (auto &door : doors)
		ASSERT_TRUE(host.Reference(&door));
	ASSERT_TRUE(net.Connect(client, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return view.GetReplicaCount() == doors.size(); }, 5000));
	net.Step(300);
	host.SetTickMode(ReplicationTickMode::Manual);
	host.SetSerializeInterval(0);
	server->inspect = [&](const ReplicationWire::Header &header, const BitStream &, PRO, PeerGuid)
	{
		if (header.kind == ReplicationWire::Kind::SnapshotBatch)
			++batches;
	};
	client->inspect = [&](const ReplicationWire::Header &header, const BitStream &, PRO, PeerGuid)
	{
		if (ReplicationWire::IsSnapshotAck(header.kind))
			++acknowledgments;
	};
	for (auto &door : doors)
	{
		door.state.open = true;
		ASSERT_TRUE(host.MarkDirty(door));
	}
	host.Tick();
	ASSERT_EQ(batches, 1u);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return callbacks > 0; }, 5000));
	EXPECT_EQ(callbacks, 2u);
	EXPECT_EQ(acknowledgments, 0u);
	EXPECT_EQ(view.GetReplicaCount(), 0u);
}

// A replica referenced without a scope streams to every connection until the grid tracks it, and again once the
// grid drops it (Remove, Clear), across a Configure.
TEST(BuiltinReplication, UnscopedReplicasStreamUntilTheGridTracksThem)
{
	SimulatedNetwork net(43);
	auto *server = net.AddPeer(1, 1);
	auto *camera = net.AddPeer(1);
	for (auto *peer : {server, camera})
	{
		auto &service = peer->GetReplication();
		ASSERT_TRUE(service.SetRole(peer == server ? ReplicationRole::Server : ReplicationRole::Client));
		ASSERT_TRUE(service.RegisterReplica<Door>(doorType, 1));
	}
	auto &host = server->GetReplication();
	auto &grid = host.GetInterestGrid();
	ASSERT_TRUE(grid.Configure({{0, 0}, {160, 64}, 64}));
	const auto cameraGuid = ToPeerGuid(camera->GetMyGUID());
	ASSERT_TRUE(grid.SetObserverRadius(cameraGuid, {10, 10}, 10, 15));
	Door door;
	ASSERT_TRUE(host.Reference(&door));
	const auto id = door.GetNetworkID();
	auto copy = [&]
	{ return camera->GetReplication().FindReplica(id); };
	ASSERT_TRUE(net.Connect(camera, server));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	ASSERT_TRUE(grid.Track(id, {{150, 50}}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() == nullptr; }, 5000));
	grid.Remove(id);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	ASSERT_TRUE(grid.Track(id, {{150, 50}}));
	ASSERT_TRUE(grid.Configure({{0, 0}, {320, 64}, 32}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() == nullptr; }, 5000));
	grid.Remove(id);
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	ASSERT_TRUE(grid.Track(id, {{150, 50}}));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() == nullptr; }, 5000));
	grid.Clear();
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() != nullptr; }, 5000));
	ASSERT_TRUE(host.Destroy(&door));
	ASSERT_TRUE(net.RunUntil([&]
	                         { return copy() == nullptr; }, 5000));
}
