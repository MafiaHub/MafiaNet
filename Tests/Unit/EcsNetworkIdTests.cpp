/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  The network id as the id both peers share: ecs::GetNetworkId and ecs::FindByNetworkId answer the
 *  same on the server (its replicated entity) and on a client (its mirror). And what tells an entity
 *  from the one that had its index before: the generation, part of the id on both peers and wherever
 *  an id travels alone.
 */

#include "EcsFixture.h"
#include "../../Source/src/ecs_internal.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace ecs_network_id_tests_detail
{
struct Health
{
	float value = 0;
};

// Names another entity: reflected, so it travels as a lane.
struct Target
{
	flecs::entity_t entity = 0;
};

// Names another entity through a hand-written codec.
struct Link
{
	flecs::entity_t entity = 0;
};

// A client names an entity to the server.
struct Pointed
{
	flecs::entity_t entity = 0;
};

// Written by the entity's owner.
struct Aim
{
	float angle = 0;
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Health>().member<float>("value").add<ecs::Replicate>();
		world.component<Target>().member(flecs::Entity, "entity").add<ecs::Replicate>();
		world.component<Link>().set(ecs::Replicate{}).set(ecs::Codec::Of<Link>([](const Link &value, BitStream &out, const ecs::WriteContext &context)
		                                                                       { ecs::WriteEntity(out, value.entity, context); }, [](Link &value, BitStream &in, ecs::ReadContext &context)
		                                                                       { return ecs::ReadEntity(in, context, value.entity); }, "link", 1));
		world.component<Pointed>().member(flecs::Entity, "entity").set(ecs::Message{ecs::Direction::ClientToServer});
		ecs::Replicate owned;
		owned.writer = ecs::Writer::Owner;
		world.component<Aim>().member<float>("angle").set(owned);
	}
};

class NetworkIds : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	// Longer than a freed index is kept from being given again (256 passes with the default history).
	static constexpr int PastQuarantine = 300;

	flecs::entity Spawn() { return server.entity().add<ecs::Replicated>().set(Health{1}); }

	ecs::NetworkId IdOf(flecs::entity entity) { return ecs::GetNetworkId(server, entity); }

	MafiaNet::ecs::detail::ServerSide &Side() { return *ecs::detail::FindState(server)->server; }

	// Destroys \a first and returns the entity given its index next, with the old id in \a freed.
	flecs::entity Recycle(flecs::entity first, ecs::NetworkId &freed)
	{
		freed = IdOf(first);
		Frame();
		first.destruct();
		Frames(PastQuarantine);
		flecs::entity second = Spawn();
		EXPECT_EQ(freed.Index(), IdOf(second).Index());
		return second;
	}
};
} // namespace ecs_network_id_tests_detail

using namespace ecs_network_id_tests_detail;

TEST_F(NetworkIds, TheServerKnowsAnEntitysIdFromTheMomentItIsReplicated)
{
	StartServer();
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	const ecs::NetworkId id = ecs::GetNetworkId(server, entity);
	ASSERT_NE(0u, id.value); // before the pass that sets the NetworkId component
	EXPECT_EQ(entity.id(), ecs::FindByNetworkId(server, id));
	Frame();
	EXPECT_EQ(id.value, entity.get<ecs::NetworkId>().value);
	entity.remove<ecs::Replicated>();
	EXPECT_EQ(0u, ecs::GetNetworkId(server, entity).value);
	EXPECT_EQ(0u, ecs::FindByNetworkId(server, id));
}

TEST_F(NetworkIds, AClientAnswersWithItsMirror)
{
	StartServer();
	flecs::entity entity = server.entity().add<ecs::Replicated>().set(Health{1});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, entity); }));
	const ecs::NetworkId id = ecs::GetNetworkId(server, entity);
	const flecs::entity mirror = Mirror(client, entity);
	EXPECT_EQ(id.value, ecs::GetNetworkId(client, mirror).value);
	EXPECT_EQ(mirror.id(), ecs::FindByNetworkId(client, id));
	EXPECT_EQ(0u, ecs::GetNetworkId(client, client.entity()).value); // a local entity has none
}

TEST_F(NetworkIds, NothingOutsideARunningRole)
{
	flecs::world world;
	world.import <Protocol>();
	flecs::entity entity = world.entity().add<ecs::Replicated>();
	EXPECT_EQ(0u, ecs::GetNetworkId(world, entity).value);
	EXPECT_EQ(0u, ecs::FindByNetworkId(world, ecs::NetworkId{1}));
}

TEST_F(NetworkIds, AnIdIsAnIndexAndAGeneration)
{
	StartServer();
	const ecs::NetworkId first = IdOf(Spawn());
	EXPECT_EQ(1u, first.Index());
	EXPECT_EQ(0u, first.Generation());
	EXPECT_EQ(1u, first.value) << "an index never used before is the whole id";
	const ecs::NetworkId made = ecs::NetworkId::Of(7, 3);
	EXPECT_EQ(7u, made.Index());
	EXPECT_EQ(3u, made.Generation());
	EXPECT_LT(ecs::NetworkId::Of(0xffffffffu, ecs::NetworkId::MaxGeneration).value, uint64_t(1) << 53) << "exact in a double";
}

TEST_F(NetworkIds, AFreedIndexIsGivenAgainWithTheNextGeneration)
{
	StartServer();
	flecs::entity first = Spawn();
	const ecs::NetworkId freed = IdOf(first);
	Frame();
	first.destruct();
	EXPECT_NE(freed.Index(), IdOf(Spawn()).Index()) << "still quarantined";
	Frames(PastQuarantine);
	flecs::entity second = Spawn();
	const ecs::NetworkId id = IdOf(second);
	EXPECT_EQ(freed.Index(), id.Index());
	EXPECT_EQ(freed.Generation() + 1, id.Generation());
	EXPECT_NE(freed.value, id.value);
	Frame();
	EXPECT_EQ(id.value, second.get<ecs::NetworkId>().value);
	ecs::NetworkId again;
	EXPECT_EQ(2u, IdOf(Recycle(second, again)).Generation());
}

TEST_F(NetworkIds, AnIdKeptPastItsEntityFindsNothingOnTheServer)
{
	StartServer();
	ecs::NetworkId freed;
	flecs::entity second = Recycle(Spawn(), freed);
	EXPECT_EQ(0u, ecs::FindByNetworkId(server, freed));
	EXPECT_EQ(second.id(), ecs::FindByNetworkId(server, IdOf(second)));
	EXPECT_EQ(0u, ecs::FindByNetworkId(server, ecs::NetworkId::Of(freed.Index(), 2))) << "nor one not given yet";
}

TEST_F(NetworkIds, AClientKnowsTheSameIdAndFindsNothingByTheOldOne)
{
	StartServer();
	flecs::entity first = Spawn();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, first); }));
	const flecs::entity_t oldMirror = Mirror(client, first).id();
	ecs::NetworkId freed;
	flecs::entity second = Recycle(first, freed);
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, second); }));
	const ecs::NetworkId id = IdOf(second);
	ASSERT_EQ(1u, id.Generation());
	flecs::entity mirror = Mirror(client, second);
	EXPECT_FALSE(client.is_alive(oldMirror));
	EXPECT_EQ(id.value, mirror.get<ecs::Remote>().networkId);
	EXPECT_EQ(id.value, ecs::GetNetworkId(client, mirror).value);
	EXPECT_EQ(mirror.id(), ecs::FindByNetworkId(client, id));
	EXPECT_EQ(mirror.id(), ecs::FindRemote(client, id));
	EXPECT_EQ(0u, ecs::FindByNetworkId(client, freed));
	EXPECT_EQ(0u, ecs::FindRemote(client, freed));
}

TEST_F(NetworkIds, AClientThatJoinsLaterIsToldTheGeneration)
{
	StartServer();
	ecs::NetworkId freed;
	flecs::entity second = Recycle(Spawn(), freed);
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, second); }));
	EXPECT_EQ(IdOf(second).value, ecs::GetNetworkId(client, Mirror(client, second)).value);
	EXPECT_EQ(0u, ecs::FindByNetworkId(client, freed));
}

TEST_F(NetworkIds, AValueNamingAnEntityNamesItsGenerationToo)
{
	StartServer();
	ecs::NetworkId freed;
	flecs::entity second = Recycle(Spawn(), freed);
	// Neither is replicated to the client before the values naming it are: each is first a
	// placeholder made from the reference alone.
	flecs::entity later = server.entity().set(Health{2});
	flecs::entity reflected = server.entity().add<ecs::Replicated>().set(Target{second.id()});
	flecs::entity coded = server.entity().add<ecs::Replicated>().set(Link{second.id()});
	flecs::entity early = server.entity().add<ecs::Replicated>().set(Target{later.id()});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, reflected) && Spawned(client, coded) && Spawned(client, second) && Spawned(client, early); }));
	flecs::entity mirror = Mirror(client, second);
	EXPECT_EQ(mirror.id(), Mirror(client, reflected).get<Target>().entity);
	EXPECT_EQ(mirror.id(), Mirror(client, coded).get<Link>().entity);
	const flecs::entity_t placeholder = Mirror(client, early).get<Target>().entity;
	ASSERT_NE(0u, placeholder);
	EXPECT_EQ(ecs::detail::WireEntity(server.c_ptr(), later.id()), ecs::GetNetworkId(client, placeholder).value);
	// Once it is replicated, the placeholder is its remote entity, and no placeholder any more.
	later.add<ecs::Replicated>();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, later); }));
	EXPECT_EQ(placeholder, Mirror(client, later).id());
	EXPECT_FALSE(Mirror(client, later).has<ecs::detail::Placeholder>());
	EXPECT_EQ(later.get<ecs::NetworkId>().value, ecs::GetNetworkId(client, placeholder).value);
}

TEST_F(NetworkIds, AnIdReservedForAnEntityNotYetReplicatedHasItsGeneration)
{
	StartServer();
	ecs::NetworkId freed;
	flecs::entity second = Recycle(Spawn(), freed);
	Frame();
	second.destruct();
	Frames(PastQuarantine);
	flecs::entity named = server.entity();
	const ecs::NetworkId reserved{ecs::detail::WireEntity(server.c_ptr(), named.id())};
	EXPECT_EQ(freed.Index(), reserved.Index());
	EXPECT_EQ(2u, reserved.Generation());
	named.add<ecs::Replicated>();
	EXPECT_EQ(reserved.value, IdOf(named).value);
	// One that dies before it is replicated gives its index back, for the generation after.
	flecs::entity dropped = server.entity();
	const ecs::NetworkId droppedId{ecs::detail::WireEntity(server.c_ptr(), dropped.id())};
	dropped.destruct();
	Frames(PastQuarantine);
	const ecs::NetworkId next = IdOf(Spawn());
	EXPECT_EQ(droppedId.Index(), next.Index());
	EXPECT_EQ(droppedId.Generation() + 1, next.Generation());
}

TEST_F(NetworkIds, AClientNamingAnEntityThatIsGoneNamesNothing)
{
	StartServer();
	std::vector<flecs::entity_t> pointed;
	server.observer<const ecs::ConnectedClient>().event<Pointed>().each([&](flecs::iter &it, size_t, const ecs::ConnectedClient &)
	                                                                    { pointed.push_back(it.param<Pointed>()->entity); });
	flecs::entity first = Spawn();
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, first); }));
	// The client goes on believing in the first entity: it hears nothing of what follows.
	const flecs::entity_t stale = Mirror(client, first).id();
	ASSERT_TRUE(ecs::SendToServer(client, Pointed{stale}));
	ASSERT_TRUE(RunUntil([&]
	                     { return pointed.size() == 1; }));
	EXPECT_EQ(first.id(), pointed[0]);

	// What the client would send for it, as the server reads it once the index is another entity's.
	const ecs::WriteContext writing{client.c_ptr(), 0};
	BitStream sent;
	ecs::WriteEntity(sent, stale, writing);
	ecs::NetworkId freed;
	flecs::entity second = Recycle(first, freed);
	ecs::ReadContext reading = ecs::detail::State::MakeReadContext(server.c_ptr(), nullptr, 0, &Side());
	flecs::entity_t read = 1;
	ASSERT_TRUE(ecs::ReadEntity(sent, reading, read));
	EXPECT_EQ(0u, read);
	EXPECT_EQ(second.id(), reading.MapEntity(IdOf(second).value));
	EXPECT_EQ(0u, reading.MapEntity(freed.value));
}

TEST_F(NetworkIds, AnIndexWhoseGenerationsAreSpentIsNotGivenAgain)
{
	StartServer();
	flecs::entity first = Spawn();
	const uint32_t index = IdOf(first).Index();
	Frame();
	first.destruct();
	ASSERT_EQ(1u, Side().freedNetIds.size());
	Side().freedNetIds.back().generation = ecs::NetworkId::MaxGeneration;
	Frames(PastQuarantine);
	flecs::entity last = Spawn();
	ASSERT_EQ(index, IdOf(last).Index());
	ASSERT_EQ(ecs::NetworkId::MaxGeneration, IdOf(last).Generation());
	Frame();
	last.destruct();
	Frames(PastQuarantine);
	EXPECT_NE(index, IdOf(Spawn()).Index());
	EXPECT_TRUE(Side().freedNetIds.empty());
}

// A reference to an entity not replicated yet makes a placeholder on the client. When that entity
// dies before it is replicated, the placeholder is not the next entity given its index.

TEST_F(NetworkIds, APlaceholderDoesNotBecomeTheNextEntityWithItsIndex)
{
	StartServer();
	flecs::entity never = server.entity();
	flecs::entity pointer = server.entity().add<ecs::Replicated>().set(Target{never.id()});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, pointer); }));
	const flecs::entity_t placeholder = Mirror(client, pointer).get<Target>().entity;
	ASSERT_TRUE(client.is_alive(placeholder));
	const ecs::NetworkId reserved = ecs::GetNetworkId(client, placeholder);
	never.destruct();
	Frames(PastQuarantine);
	flecs::entity next = Spawn();
	ASSERT_EQ(reserved.Index(), IdOf(next).Index());
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, next); }));
	EXPECT_NE(placeholder, Mirror(client, next).id());
	EXPECT_FALSE(client.is_alive(placeholder));
	EXPECT_EQ(0u, ecs::FindByNetworkId(client, reserved));
}

TEST_F(NetworkIds, APlaceholderMakesWayForOneNamingALaterEntityWithItsIndex)
{
	StartServer();
	flecs::entity never = server.entity();
	flecs::entity pointer = server.entity().add<ecs::Replicated>().set(Target{never.id()});
	flecs::world &client = AddClient();
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, pointer); }));
	const flecs::entity_t stale = Mirror(client, pointer).get<Target>().entity;
	const ecs::NetworkId reserved = ecs::GetNetworkId(client, stale);
	never.destruct();
	Frames(PastQuarantine);
	// Named before it is replicated, as the first was: it gets the index back.
	flecs::entity later = server.entity();
	ASSERT_EQ(ecs::NetworkId::Of(reserved.Index(), reserved.Generation() + 1).value, ecs::detail::WireEntity(server.c_ptr(), later.id()));
	flecs::entity other = server.entity().add<ecs::Replicated>().set(Target{later.id()});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, other); }));
	const flecs::entity_t placeholder = Mirror(client, other).get<Target>().entity;
	ASSERT_NE(0u, placeholder);
	EXPECT_NE(stale, placeholder);
	EXPECT_FALSE(client.is_alive(stale));
	const ecs::NetworkId id = ecs::GetNetworkId(client, placeholder);
	EXPECT_EQ(reserved.Index(), id.Index());
	EXPECT_EQ(reserved.Generation() + 1, id.Generation());
	later.add<ecs::Replicated>().set(Health{3});
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(client, later); }));
	EXPECT_EQ(placeholder, Mirror(client, later).id());
}

// What a peer sends is checked: a generation no id has is no id.
TEST_F(NetworkIds, AnIdWithAGenerationPastTheLastIsRefused)
{
	BitStream out;
	ecs::detail::WriteNetworkId(out, ecs::NetworkId::Of(5, ecs::NetworkId::MaxGeneration).value);
	uint64_t read = 0;
	ASSERT_TRUE(ecs::detail::ReadNetworkId(out, read));
	EXPECT_EQ(ecs::NetworkId::Of(5, ecs::NetworkId::MaxGeneration).value, read);
	BitStream hostile;
	ecs::detail::WriteVarBits(hostile, 5);
	hostile.Write(true);
	ecs::detail::WriteVarBits(hostile, uint64_t(ecs::NetworkId::MaxGeneration) + 1);
	EXPECT_FALSE(ecs::detail::ReadNetworkId(hostile, read));
	BitStream zero; // a generation is written only when there is one
	ecs::detail::WriteVarBits(zero, 5);
	zero.Write(true);
	ecs::detail::WriteVarBits(zero, 0);
	EXPECT_FALSE(ecs::detail::ReadNetworkId(zero, read));
	StartServer();
	EXPECT_EQ(0u, ecs::FindByNetworkId(server, ecs::NetworkId{uint64_t(1) << 60}));
}

// A game observer of NetworkId that replicates more entities while the server names the new ones:
// those get their NetworkId too (the list being named grows under the loop).
TEST_F(NetworkIds, EntitiesReplicatedByANetworkIdObserverAreNamedToo)
{
	StartServer();
	int spawned = 0;
	server.observer<const ecs::NetworkId>().event(flecs::OnSet).each([&](flecs::entity, const ecs::NetworkId &)
	                                                                 {
		if (spawned == 0)
		{
			for (; spawned < 64; ++spawned)
			{
				server.entity().add<ecs::Replicated>().set(Health{2});
			}
		} });
	Spawn();
	Frames(3);
	ASSERT_EQ(64, spawned);
	int unnamed = 0;
	server.query_builder().with<ecs::Replicated>().build().each([&](flecs::entity entity)
	                                                            {
		if (!entity.has<ecs::NetworkId>())
		{
			++unnamed;
		} });
	EXPECT_EQ(0, unnamed);
}
