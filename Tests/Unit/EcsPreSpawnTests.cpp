/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: entities a client spawns in its prediction (PreSpawned), matched with the
 *  server's spawn of the same entity instead of appearing twice, and entities it despawns in its
 *  prediction (PredictedDespawn), hidden until the server despawns them too or says otherwise (a
 *  rollback, a later value, the timeout), which brings them back.
 */

#include "EcsFixture.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/plugin_interface2.h"

#include <algorithm>
#include <memory>

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace prespawn_test
{
struct Position
{
	float x = 0;
};

// A projectile, moving by its speed every tick.
struct Shot
{
	float speed = 0;
};

// Predicted, written by nothing but the server's Bump: a misprediction that leaves positions alone.
struct Fuel
{
	float value = 0;
};

// The shot a shooter fired first, on the shooter: an entity reference the server sends in the
// same update as the shot's spawn, before it (the shooter's network id is lower).
struct LastShot
{
	flecs::entity_t shot = 0;
};

// The client's own relationship to the shot its shooter last fired (not replicated).
struct Aims
{
};

// An input: fire at this simulation tick (0: no).
struct Fire
{
	uint32_t at = 0;
};

Position Lerp(const Position &a, const Position &b, float t)
{
	return {a.x + (b.x - a.x) * t};
}

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Position>().member<float>("x").add<ecs::Replicate>().add<ecs::Predict>().set(ecs::Interpolate::With(&Lerp));
		world.component<Shot>().member<float>("speed").add<ecs::Replicate>();
		world.component<Fuel>().member<float>("value").add<ecs::Replicate>().add<ecs::Predict>();
		world.component<LastShot>().member(flecs::Entity, "shot").add<ecs::Replicate>();
		world.component<Fire>().member<uint32_t>("at").add<ecs::Input>();
	}
};

// The tick being simulated: the server's next pass, the client's simulation tick.
uint32_t SimulatedTick(flecs::world world)
{
	if (const auto *timeline = world.try_get<ecs::Timeline>(); timeline && world.has<ecs::Client>())
	{
		return timeline->simulationTick;
	}
	return world.get<ecs::ReplicationTick>().value + 1;
}

// The shooter's id on both peers: the salt that tells its shots from another shooter's.
uint64_t ShooterId(flecs::entity shooter)
{
	if (const auto *id = shooter.try_get<ecs::NetworkId>())
	{
		return id->value;
	}
	return shooter.get<ecs::Remote>().networkId;
}

// A shield is up while some entity has this much Fuel: shots go through the wall.
constexpr float ShieldFuel = 50;

bool Shielded(flecs::world world)
{
	bool shielded = false;
	world.each([&](const Fuel &fuel)
	           { shielded = shielded || fuel.value >= ShieldFuel; });
	return shielded;
}

// The game simulation, run by both peers: a shooter fires at the tick its input says, shots move.
// \a speed: of the shots this peer fires (a server that disagrees with the client's prediction).
// \a link: the shooter gets LastShot with its first shot.
// \a wall: a shot that reaches it is despawned (PredictedDespawn), unless a shield is up (0: none).
void AddSimulation(flecs::world &world, float speed = 1, bool link = false, float wall = 0)
{
	world.system<const Fire, const Position>("FireShots").kind<ecs::SimulatePhase>().each([speed, link](flecs::entity shooter, const Fire &fire, const Position &p)
	                                                                                      {
		flecs::world w = shooter.world();
		if (fire.at == 0 || fire.at != SimulatedTick(w)){
			return;
}
		flecs::entity shot = w.entity().add<ecs::Replicated>().set(ecs::PreSpawned{ShooterId(shooter)}).set(Position{p.x}).set(Shot{speed});
		if (link && !shooter.has<LastShot>()){
			shooter.set(LastShot{shot.id()});
} });
	world.system<Position, const Shot>("MoveShots").kind<ecs::SimulatePhase>().each([](flecs::entity e, Position &p, const Shot &shot)
	                                                                                {
		p.x += shot.speed;
		e.modified<Position>(); });
	if (wall > 0)
	{
		world.system<const Position>("HitWall").with<Shot>().kind<ecs::SimulatePhase>().each([wall](flecs::entity e, const Position &p)
		                                                                                     {
			if (p.x >= wall && !Shielded(e.world())){
				e.add<ecs::PredictedDespawn>();
} });
	}
}
} // namespace prespawn_test

using namespace prespawn_test;

namespace ecs_prespawn_tests_detail
{
class EcsPreSpawn : public EcsNet
{
protected:
	flecs::entity avatar;
	uint32_t fireAt = 0; // the client fires at this simulation tick
	std::vector<flecs::entity_t> made; // the shots the client spawned itself
	bool bump = false; // the server alone refuels the avatar (a rollback)
	std::function<void(flecs::world &)> clientSetUp; // more of the client's game
	bool linkShots = false; // AddSimulation's link
	float serverWall = 0, clientWall = 0; // AddSimulation's wall
	float bumpBy = 100; // what Bump adds (ShieldFuel or more: a shield)
	// The client's PredictedDespawn tags as they are added: the entity, and whether a replay ran.
	std::vector<std::pair<flecs::entity_t, bool>> hitsInReplay;

	void Register(flecs::world &world) override { world.import <Protocol>(); }

	void StartGame(bool serverFires = true, float serverSpeed = 1, ecs::ClientConfig config = {})
	{
		StartServer();
		if (serverFires)
		{
			AddSimulation(server, serverSpeed, linkShots, serverWall);
		}
		server.system("Bump").kind<ecs::SimulatePhase>().run([this](flecs::iter &)
		                                                     {
			if (!bump){
				return;
}
			avatar.set(Fuel{avatar.get<Fuel>().value + bumpBy});
			bump = false; });
		avatar = server.entity().add<ecs::Replicated>().set(Position{}).set(Fuel{});
		config.predictControlled = true;
		AddClient(config, [this](flecs::world &world)
		          {
			AddSimulation(world, 1, linkShots, clientWall);
			if (clientSetUp){
				clientSetUp(world);
}
			world.observer().with<ecs::Controlled>().event(flecs::OnAdd).each([](flecs::iter &it, size_t row)
			                                                                  { it.entity(row).set(Fire{}); });
			world.system<Fire>("Trigger").with<ecs::Controlled>().kind(flecs::OnUpdate).each([this](Fire &fire)
			                                                                                { fire.at = fireAt; });
			world.observer<const ecs::PreSpawned>().event(flecs::OnAdd).each([this](flecs::entity e, const ecs::PreSpawned &)
			                                                                 { made.push_back(e.id()); });
			world.observer().with<ecs::PredictedDespawn>().event(flecs::OnAdd).query_flags(EcsQueryMatchDisabled).each([this](flecs::iter &it, size_t row)
			                                                                                                            { hitsInReplay.emplace_back(it.entity(row).id(), it.world().get<ecs::Timeline>().rollingBack); }); });
		flecs::world &client = Client();
		ASSERT_TRUE(RunUntil([&]
		                     { return Spawned(client, avatar) && client.get<ecs::Timeline>().synced; }));
		avatar.add<ecs::OwnedBy>(ClientEntity(0));
		ASSERT_TRUE(RunUntil([&]
		                     { return Mirror(client, avatar).has<ecs::Predicted>(); }));
		Frames(60);
	}

	flecs::world &Client() { return *clients[0].world; }

	// Fires a few ticks from now and runs until the client simulated that tick.
	void FireSoon()
	{
		fireAt = Client().get<ecs::Timeline>().simulationTick + 3;
		ASSERT_TRUE(RunUntil([&]
		                     { return static_cast<int32_t>(Client().get<ecs::Timeline>().simulationTick - fireAt) > 0; }));
	}

	static int Count(flecs::world &world)
	{
		int count = 0;
		world.each([&](flecs::entity, const Shot &)
		           { ++count; });
		return count;
	}

	flecs::entity ServerShot()
	{
		flecs::entity found;
		server.each([&](flecs::entity e, const Shot &)
		            { found = e; });
		return found;
	}
};
} // namespace ecs_prespawn_tests_detail

using namespace ecs_prespawn_tests_detail;

TEST_F(EcsPreSpawn, ThePredictedSpawnBecomesTheServersEntity)
{
	StartGame();
	FireSoon();
	ASSERT_EQ(1u, made.size()) << "the client predicted the shot";
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	Frames(20);
	EXPECT_EQ(1, Count(server));
	EXPECT_EQ(1, Count(Client())) << "one shot, not the prediction and the server's";
	EXPECT_EQ(made[0], ecs::FindRemote(Client(), ServerShot())) << "the predicted entity is the server's";
	EXPECT_TRUE(flecs::entity(Client(), made[0]).has<ecs::Predicted>());
}

TEST_F(EcsPreSpawn, APredictedSpawnTheServerNeverMadeIsDeleted)
{
	StartGame(false);
	FireSoon();
	ASSERT_EQ(1u, made.size());
	EXPECT_EQ(1, Count(Client())) << "shown at once";
	Frames(60);
	EXPECT_EQ(0, Count(Client()));
	EXPECT_FALSE(flecs::entity(Client(), made[0]).is_alive());
}

TEST_F(EcsPreSpawn, ARollbackDoesNotSpawnThePredictionTwice)
{
	StartGame();
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	FireSoon();
	bump = true; // the replay runs the tick the shot was fired in again
	Frames(60);
	ASSERT_GT(Client().get<ecs::Timeline>().rollbacks, before);
	EXPECT_EQ(1, Count(server));
	EXPECT_EQ(1, Count(Client()));
	// A replay from before the shot spawns it again (the prediction it made then is gone): the
	// server's is the last one predicted.
	ASSERT_FALSE(made.empty());
	EXPECT_EQ(made.back(), ecs::FindRemote(Client(), ServerShot()));
}

TEST_F(EcsPreSpawn, AnUnconfirmedPredictedSpawnIsRolledBackWithTheRest)
{
	// The client mispredicts while its shot waits for the server: the replay moves the shot again
	// from where it was at the restored tick, not from where it had got to.
	StartGame(false);
	fireAt = Client().get<ecs::Timeline>().simulationTick + 3;
	ASSERT_TRUE(RunUntil([&]
	                     { return Count(Client()) == 1; }));
	Frames(3);
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	bump = true;
	ASSERT_TRUE(RunUntil([&]
	                     { return Client().get<ecs::Timeline>().rollbacks > before; }));
	ASSERT_EQ(1, Count(Client()));
	const uint32_t tick = Client().get<ecs::Timeline>().simulationTick;
	// One unit per tick since it was fired at the shooter's position (x = 0, never moved).
	Client().each([&](flecs::entity, const Position &p, const Shot &)
	              { EXPECT_NEAR(static_cast<float>(tick - 1 - fireAt), p.x, 1.01f); });
}

TEST_F(EcsPreSpawn, TheServersValuesCorrectAnAdoptedPrediction)
{
	// The server's shots are twice as fast as the client predicts: once adopted, the shot rolls
	// back to the server's speed and stays ahead of it like any prediction.
	StartGame(true, 2);
	FireSoon();
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	Frames(40);
	flecs::entity shot = Mirror(Client(), ServerShot());
	EXPECT_EQ(2.0f, shot.get<Shot>().speed);
	const float ahead = static_cast<float>(Client().get<ecs::Timeline>().simulationTick) - static_cast<float>(server.get<ecs::ReplicationTick>().value);
	EXPECT_NEAR(ServerShot().get<Position>().x + 2 * ahead, shot.get<Position>().x, 4.0f);
}

TEST_F(EcsPreSpawn, AReplayOfAnAdoptedSpawnSpawnsNothing)
{
	// A rollback to before the shot's tick, once the server's spawn adopted it, runs FireShots for
	// that tick again: what it spawns has a key the client already holds.
	StartGame();
	FireSoon();
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	const uint32_t now = Client().get<ecs::Timeline>().simulationTick;
	Client().ensure<ecs::Timeline>().simulationTick = fireAt; // what a replay of that tick sees
	const uint64_t salt = ShooterId(Mirror(Client(), avatar));
	flecs::entity again;
	// Spawned from a system, as a replay's ecs_run of FireShots does (deferred).
	Client().system("ReplayedFire").kind(0).run([&](flecs::iter &it)
	                                            { again = it.world().entity().add<ecs::Replicated>().set(ecs::PreSpawned{salt}).set(Position{}).set(Shot{1}); })
	    .run();
	Client().ensure<ecs::Timeline>().simulationTick = now;
	Frame(); // a replay is over by the end of the ReceivePhase it runs in
	EXPECT_FALSE(again.is_alive());
	EXPECT_EQ(1, Count(Client()));
}

TEST_F(EcsPreSpawn, AnUnadoptedPredictionGoesWhenTheClientStops)
{
	StartGame(false);
	FireSoon();
	ASSERT_EQ(1, Count(Client()));
	Client().remove<ecs::Client>();
	Frame();
	EXPECT_EQ(0, Count(Client())) << "it belonged to the session";
}

TEST_F(EcsPreSpawn, ObserversSeeAReferenceMovedToTheAdoptedShot)
{
	// The client's game relates the shooter to the one shot its LastShot names now. When the
	// placeholder LastShot named gives way to the adopted shot, the game is told LastShot changed.
	linkShots = true;
	clientSetUp = [](flecs::world &world)
	{
		world.component<Aims>();
		world.observer<const LastShot>().event(flecs::OnSet).each([](flecs::entity e, const LastShot &last)
		                                                          {
			e.remove<Aims>(flecs::Wildcard);
			if (last.shot && e.world().is_alive(last.shot)){
				e.add<Aims>(flecs::entity(e.world(), last.shot));
} });
	};
	StartGame();
	FireSoon();
	ASSERT_EQ(1u, made.size());
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	ASSERT_EQ(made[0], Mirror(Client(), avatar).get<LastShot>().shot);
	EXPECT_TRUE(Mirror(Client(), avatar).has<Aims>(flecs::entity(Client(), made[0]))) << "no OnSet for the moved reference";
}

TEST_F(EcsPreSpawn, PredictionsSpawnedWhileTheClientStopsGoToo)
{
	// A game observer of a shot's removal spawns predictions of its own while the session's are
	// deleted (enough to grow the list being cleaned): they belong to the session too.
	clientSetUp = [](flecs::world &world)
	{
		auto once = std::make_shared<bool>(false);
		world.observer<const Shot>().event(flecs::OnRemove).each([once](flecs::entity e, const Shot &)
		                                                         {
			if (*once){
				return;
}
			*once = true;
			for (uint64_t i = 0; i < 64; ++i){
				e.world().entity().set(ecs::PreSpawned{2000 + i});
} });
	};
	StartGame(false);
	FireSoon();
	ASSERT_EQ(1, Count(Client()));
	Client().remove<ecs::Client>();
	Frame();
	EXPECT_EQ(0, Count(Client()));
	int left = 0;
	Client().each([&](flecs::entity, const ecs::PreSpawned &)
	              { ++left; });
	EXPECT_EQ(0, left) << "predictions spawned by the cleanup outlive the session";
}

TEST_F(EcsPreSpawn, ExpiryRunsObserversThatSpawnPredictions)
{
	// The server never makes the shot: when its prediction expires, a game observer of its removal
	// spawns predictions (enough to grow the list being expired). They expire in turn.
	clientSetUp = [](flecs::world &world)
	{
		auto once = std::make_shared<bool>(false);
		world.observer<const Shot>().event(flecs::OnRemove).each([once](flecs::entity e, const Shot &)
		                                                         {
			if (*once){
				return;
}
			*once = true;
			for (uint64_t i = 0; i < 64; ++i){
				e.world().entity().set(ecs::PreSpawned{4000 + i});
} });
	};
	StartGame(false);
	FireSoon();
	ASSERT_EQ(1, Count(Client()));
	const ecs::ClientConfig config;
	Frames(static_cast<int>(config.predictionTimeoutTicks) * 3 + 20);
	EXPECT_EQ(0, Count(Client()));
	int left = 0;
	Client().each([&](flecs::entity, const ecs::PreSpawned &)
	              { ++left; });
	EXPECT_EQ(0, left);
}

TEST_F(EcsPreSpawn, ARollbackRunsObserversThatSpawnPredictions)
{
	// While the unconfirmed shot is restored for a replay (its Position goes back), a game observer
	// of its Position spawns predictions (enough to grow the list being restored from).
	auto spawned = std::make_shared<bool>(false);
	clientSetUp = [spawned](flecs::world &world)
	{
		auto last = std::make_shared<float>(0.0f);
		world.observer<const Position>().event(flecs::OnSet).each([spawned, last](flecs::entity e, const Position &p)
		                                                          {
			if (!e.has<Shot>()){
				return;
}
			const bool restored = p.x < *last - 0.5f;
			*last = p.x;
			if (*spawned || !restored){
				return;
}
			*spawned = true;
			for (uint64_t i = 0; i < 64; ++i){
				e.world().entity().set(ecs::PreSpawned{5000 + i});
} });
	};
	StartGame(false);
	fireAt = Client().get<ecs::Timeline>().simulationTick + 3;
	ASSERT_TRUE(RunUntil([&]
	                     { return Count(Client()) == 1; }));
	Frames(3);
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	bump = true;
	ASSERT_TRUE(RunUntil([&]
	                     { return Client().get<ecs::Timeline>().rollbacks > before; }));
	ASSERT_TRUE(*spawned) << "the observer never saw the shot restored";
	ASSERT_EQ(1, Count(Client()));
	const uint32_t tick = Client().get<ecs::Timeline>().simulationTick;
	Client().each([&](flecs::entity, const Position &p, const Shot &)
	              { EXPECT_NEAR(static_cast<float>(tick - 1 - fireAt), p.x, 1.01f); });
}

TEST_F(EcsPreSpawn, AdoptionSurvivesObserversOfThePlaceholdersDeletion)
{
	// The client's game relates the shooter to the placeholder LastShot names: deleting the
	// placeholder removes that pair, and a game observer of the removal spawns predictions (enough
	// to grow the list adoption is reading from). The shot must still be adopted for good.
	linkShots = true;
	clientSetUp = [](flecs::world &world)
	{
		world.component<Aims>();
		world.observer<const LastShot>().event(flecs::OnSet).each([](flecs::entity e, const LastShot &last)
		                                                          {
			if (last.shot && e.world().is_alive(last.shot)){
				e.add<Aims>(flecs::entity(e.world(), last.shot));
} });
		auto once = std::make_shared<bool>(false);
		world.observer().with<Aims>(flecs::Wildcard).event(flecs::OnRemove).each([once](flecs::iter &it, size_t)
		                                                                         {
			if (*once){
				return;
}
			*once = true;
			for (uint64_t i = 0; i < 64; ++i){
				it.world().entity().set(ecs::PreSpawned{3000 + i});
} });
	};
	StartGame();
	FireSoon();
	ASSERT_EQ(1u, made.size());
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	const ecs::ClientConfig config;
	Frames(static_cast<int>(config.predictionTimeoutTicks + config.maxRollbackTicks) + 10);
	ASSERT_TRUE(Client().is_alive(made[0])) << "the adopted shot was taken for an expired prediction";
	EXPECT_EQ(made[0], ecs::FindRemote(Client(), ServerShot()));
	EXPECT_EQ(1, Count(Client()));
}

TEST_F(EcsPreSpawn, AdoptionSurvivesObserversThatSpawnPredictions)
{
	// A game observer of Remote runs while the shot is adopted, and spawns predictions of its own
	// (enough to grow the list adoption is reading from).
	clientSetUp = [](flecs::world &world)
	{
		world.observer<const ecs::Remote>().event(flecs::OnSet).each([](flecs::entity e, const ecs::Remote &)
		                                                             {
			if (!e.has<Shot>()){
				return;
}
			for (uint64_t i = 0; i < 64; ++i){
				e.world().entity().set(ecs::PreSpawned{1000 + i});
} });
	};
	StartGame();
	FireSoon();
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	EXPECT_EQ(made.front(), ecs::FindRemote(Client(), ServerShot()));
	EXPECT_TRUE(flecs::entity(Client(), made.front()).has<ecs::Predicted>());
}

TEST_F(EcsPreSpawn, AShotReferencedBeforeItsSpawnIsStillAdopted)
{
	// The shooter's LastShot names the shot in the update that spawns it, before its spawn record:
	// the client makes a placeholder for it first. Its own shot must still become the server's,
	// and the reference must name it.
	linkShots = true;
	StartGame();
	FireSoon();
	ASSERT_EQ(1u, made.size());
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	Frames(5);
	EXPECT_EQ(1, Count(Client())) << "the placeholder and the prediction are one shot";
	EXPECT_EQ(made[0], ecs::FindRemote(Client(), ServerShot()));
	EXPECT_EQ(made[0], Mirror(Client(), avatar).get<LastShot>().shot);
	EXPECT_TRUE(flecs::entity(Client(), made[0]).has<ecs::Predicted>());
}

namespace ecs_prespawn_tests_detail
{
// Holds the replication mutations a client receives while `holding`, to hand them over later:
// mutations from before a spawn arriving after it, as a network that delays some datagrams does.
class MutationHold : public PluginInterface2
{
public:
	bool holding = false;
	std::vector<std::vector<unsigned char>> held;
	Packet sample{};

	PluginReceiveResult OnReceive(Packet *packet) override
	{
		if (!holding || packet->length < 2 || packet->data[0] != ID_ECS_REPLICATION || packet->data[1] != 4 /* Kind::Mutation */)
		{
			return RR_CONTINUE_PROCESSING;
		}
		held.emplace_back(packet->data, packet->data + packet->length);
		sample = *packet;
		return RR_STOP_PROCESSING_AND_DEALLOCATE;
	}

	void Release(flecs::world &world)
	{
		holding = false;
		for (auto &bytes : held)
		{
			Packet packet = sample;
			packet.data = bytes.data();
			packet.length = static_cast<unsigned int>(bytes.size());
			packet.bitSize = BYTES_TO_BITS(packet.length);
			ecs::detail::HandlePacket(world, packet);
		}
		held.clear();
	}
};
} // namespace ecs_prespawn_tests_detail

namespace ecs_prespawn_tests_detail
{
// The hold of the tests that attach one, empty at each use. A static: it outlives the peer it is
// attached to whatever assertion ends the test, and a repeated run starts without the last one's
// packets.
static MutationHold &FreshHold()
{
	static MutationHold hold;
	hold.holding = false;
	hold.held.clear();
	return hold;
}
} // namespace ecs_prespawn_tests_detail

TEST_F(EcsPreSpawn, ARollbackToBeforeAnAdoptedShotWasBornDoesNotMoveItTwice)
{
	// The server's Fuel correction is from before the shot's tick, but reaches the client after the
	// shot was adopted: the rollback replays ticks the shot did not exist in yet.
	StartGame();
	MutationHold hold;
	clients[0].peer->AttachPlugin(&hold);
	FireSoon();
	hold.holding = true;
	bump = true; // at the server's next tick, before the shot's: the server is behind the client
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	ASSERT_FALSE(hold.held.empty());
	hold.Release(Client());
	Frame();
	clients[0].peer->DetachPlugin(&hold);
	ASSERT_GT(Client().get<ecs::Timeline>().rollbacks, before);
	const uint32_t tick = Client().get<ecs::Timeline>().simulationTick;
	// One unit per tick since it was fired at the shooter's position (x = 0, never moved).
	EXPECT_NEAR(static_cast<float>(tick - 1 - fireAt), Mirror(Client(), ServerShot()).get<Position>().x, 1.01f);
	EXPECT_EQ(1, Count(Client()));
}

// --- Predicted despawns ---

TEST_F(EcsPreSpawn, AShotThatHitsIsHiddenAtOnceAndGoesWithTheServersDespawn)
{
	serverWall = clientWall = 5;
	StartGame();
	FireSoon();
	ASSERT_EQ(1u, made.size());
	flecs::entity shot(Client(), made[0]);
	ASSERT_TRUE(RunUntil([&]
	                     { return !shot.is_alive() || shot.has<ecs::PredictedDespawn>(); }));
	ASSERT_TRUE(shot.is_alive()) << "deleted before the server could despawn it";
	EXPECT_TRUE(shot.has(flecs::Disabled)) << "still seen by queries";
	EXPECT_EQ(5.0f, shot.get<Position>().x);
	ASSERT_TRUE(RunUntil([&]
	                     { return !shot.is_alive(); }));
	EXPECT_EQ(0, Count(server));
	Frames(5);
	EXPECT_EQ(0, Count(Client()));
}

TEST_F(EcsPreSpawn, AHitAShieldTheClientDidNotKnowOfStoppedIsUndone)
{
	// The server raises a shield (Fuel) before the shot reaches the wall; the client hears of it
	// only after it predicted the hit. Its rollback undoes the despawn, and the shot flies on.
	serverWall = clientWall = 5;
	StartGame();
	MutationHold &hold = FreshHold();
	clients[0].peer->AttachPlugin(&hold);
	hold.holding = true;
	bump = true;
	ASSERT_NO_FATAL_FAILURE(FireSoon());
	ASSERT_FALSE(made.empty());
	flecs::entity shot(Client(), made.back());
	ASSERT_TRUE(RunUntil([&]
	                     { return shot.has<ecs::PredictedDespawn>(); }));
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	hold.Release(Client());
	Frame();
	clients[0].peer->DetachPlugin(&hold);
	ASSERT_GT(Client().get<ecs::Timeline>().rollbacks, before);
	ASSERT_TRUE(shot.is_alive());
	EXPECT_FALSE(shot.has<ecs::PredictedDespawn>());
	EXPECT_FALSE(shot.has(flecs::Disabled));
	ASSERT_TRUE(RunUntil([&]
	                     { return shot.get<Position>().x > 15; }));
	EXPECT_EQ(shot.id(), ecs::FindRemote(Client(), ServerShot()));
}

TEST_F(EcsPreSpawn, ARollbackToBeforeAHitReplaysIt)
{
	// A correction from before the hit (no shield) replays it: the shot moves to the wall again
	// and is despawned there again, not left where the rollback restored it.
	serverWall = clientWall = 5;
	bumpBy = 10;
	StartGame();
	MutationHold &hold = FreshHold();
	clients[0].peer->AttachPlugin(&hold);
	hold.holding = true;
	bump = true;
	ASSERT_NO_FATAL_FAILURE(FireSoon());
	ASSERT_FALSE(made.empty());
	flecs::entity shot(Client(), made.back());
	ASSERT_TRUE(RunUntil([&]
	                     { return shot.has<ecs::PredictedDespawn>(); }));
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	hold.Release(Client());
	Frame();
	clients[0].peer->DetachPlugin(&hold);
	ASSERT_GT(Client().get<ecs::Timeline>().rollbacks, before);
	ASSERT_TRUE(shot.is_alive());
	EXPECT_TRUE(shot.has<ecs::PredictedDespawn>());
	EXPECT_TRUE(shot.has(flecs::Disabled));
	EXPECT_EQ(5.0f, shot.get<Position>().x) << "the replay did not move it to the wall";
}

TEST_F(EcsPreSpawn, AValueFromTheServerPastADespawnUndoesItAtOnce)
{
	// Only the client's game despawns the shot (as it passes one spot); the server's goes on, and
	// its first value from after that tick brings the shot back, long before the timeout would.
	clientSetUp = [](flecs::world &world)
	{
		world.system<const Position>("Trap").with<Shot>().kind<ecs::SimulatePhase>().each([](flecs::entity e, const Position &p)
		                                                                                  {
			if (p.x == 5.0f){
				e.add<ecs::PredictedDespawn>();
} });
	};
	ecs::ClientConfig config;
	config.predictionTimeoutTicks = 200;
	StartGame(true, 1, config);
	ASSERT_NO_FATAL_FAILURE(FireSoon());
	ASSERT_FALSE(made.empty());
	flecs::entity shot(Client(), made.back());
	ASSERT_TRUE(RunUntil([&]
	                     { return shot.has<ecs::PredictedDespawn>(); }));
	int frames = 0;
	while (frames < 100 && shot.is_alive() && shot.has<ecs::PredictedDespawn>())
	{
		Frame();
		++frames;
	}
	ASSERT_TRUE(shot.is_alive());
	EXPECT_LT(frames, 40) << "not before the timeout";
	EXPECT_FALSE(shot.has(flecs::Disabled));
	EXPECT_EQ(shot.id(), ecs::FindRemote(Client(), ServerShot()));
}

TEST_F(EcsPreSpawn, ADespawnTheServerNeverConfirmsIsUndone)
{
	// The client's game alone makes the avatar vanish; the server's never says otherwise (its
	// values do not change), and does not despawn it either.
	clientSetUp = [](flecs::world &world)
	{
		world.system<const Fire>("Vanish").kind<ecs::SimulatePhase>().each([](flecs::entity e, const Fire &fire)
		                                                                   {
			if (fire.at != 0 && fire.at == SimulatedTick(e.world())){
				e.add<ecs::PredictedDespawn>();
} });
	};
	StartGame(false);
	flecs::entity mirror = Mirror(Client(), avatar);
	ASSERT_NO_FATAL_FAILURE(FireSoon());
	ASSERT_TRUE(mirror.has<ecs::PredictedDespawn>());
	const uint32_t despawned = fireAt;
	fireAt = 0;
	// Hidden while the server is within the timeout of the despawn's tick, back at the first
	// server tick past it.
	const uint32_t last = despawned + ecs::ClientConfig{}.predictionTimeoutTicks;
	int hidden = 0;
	bool back = false;
	for (int i = 0; i < 200 && !back; ++i)
	{
		Frame();
		ASSERT_TRUE(mirror.is_alive());
		if (static_cast<int32_t>(Client().get<ecs::Timeline>().latestServerTick - last) <= 0)
		{
			ASSERT_TRUE(mirror.has<ecs::PredictedDespawn>()) << "back before the timeout";
			++hidden;
		}
		else
		{
			ASSERT_FALSE(mirror.has<ecs::PredictedDespawn>()) << "still hidden at the first tick past the timeout";
			back = true;
		}
	}
	ASSERT_TRUE(back);
	EXPECT_GT(hidden, 0);
	EXPECT_FALSE(mirror.has(flecs::Disabled));
}

TEST_F(EcsPreSpawn, AShotBornAfterTheRestoredTickAndHitInTheReplayStaysHidden)
{
	// The replay starts before the shot existed (it sits out until its first confirmed tick) and
	// it hits the wall within the replay: it ends the replay despawned, not enabled again.
	clientWall = 3;
	serverWall = 8; // the server's despawn comes after the replay
	bumpBy = 10;
	StartGame();
	MutationHold &hold = FreshHold();
	clients[0].peer->AttachPlugin(&hold);
	ASSERT_NO_FATAL_FAILURE(FireSoon());
	ASSERT_FALSE(made.empty());
	hold.holding = true;
	bump = true;
	flecs::entity shot(Client(), made.back());
	ASSERT_TRUE(RunUntil([&]
	                     { return ServerShot().is_valid() && Spawned(Client(), ServerShot()); }));
	ASSERT_TRUE(RunUntil([&]
	                     { return shot.has<ecs::PredictedDespawn>(); }));
	const uint32_t before = Client().get<ecs::Timeline>().rollbacks;
	ASSERT_FALSE(hold.held.empty());
	hitsInReplay.clear();
	hold.Release(Client());
	Frame();
	clients[0].peer->DetachPlugin(&hold);
	ASSERT_GT(Client().get<ecs::Timeline>().rollbacks, before);
	ASSERT_TRUE(shot.is_alive());
	// The replay itself despawned it again (not the frame's own simulation after it).
	// (the replay also spawns, and despawns, a second prediction of the shot, deleted after it)
	int inReplay = 0, outside = 0;
	for (const auto &[entity, replaying] : hitsInReplay)
	{
		if (entity == shot.id())
		{
			++(replaying ? inReplay : outside);
		}
	}
	EXPECT_EQ(1, inReplay);
	EXPECT_EQ(0, outside) << "despawned outside the replay";
	EXPECT_TRUE(shot.has<ecs::PredictedDespawn>());
	EXPECT_TRUE(shot.has(flecs::Disabled)) << "enabled again after the replay despawned it";
}

TEST_F(EcsPreSpawn, AClientDeletesADespawnedEntityReplicationDoesNotKnow)
{
	StartGame(false);
	flecs::entity local = Client().entity().add<ecs::PredictedDespawn>();
	Frame();
	EXPECT_FALSE(local.is_alive());
}

TEST_F(EcsPreSpawn, AServerDeletesADespawnedEntityThatIsNotReplicated)
{
	StartGame(false);
	flecs::entity local = server.entity().add<ecs::PredictedDespawn>();
	Frame();
	EXPECT_FALSE(local.is_alive());
}

TEST(EcsPredictedDespawn, AWorldThatIsNeitherDeletesIt)
{
	flecs::world world;
	world.import <Protocol>();
	flecs::entity shot = world.entity().set(Position{}).set(Shot{1});
	world.system<const Position>("Hit").with<Shot>().each([](flecs::entity e, const Position &)
	                                                      { e.add<ecs::PredictedDespawn>(); });
	world.progress();
	EXPECT_FALSE(shot.is_alive());
}

TEST_F(EcsPreSpawn, AValueFromTheServerBringsBackAnEntityThatIsNotPredictedToo)
{
	// A remote entity the client does not predict (the server moves it): its values past the
	// despawn bring it back as well, long before the timeout.
	ecs::ClientConfig config;
	config.predictionTimeoutTicks = 200;
	StartGame(false, 1, config);
	flecs::entity drone = server.entity().add<ecs::Replicated>().set(Position{});
	server.system("MoveDrone").kind<ecs::SimulatePhase>().run([&](flecs::iter &)
	                                                          { drone.set(Position{drone.get<Position>().x + 1}); });
	ASSERT_TRUE(RunUntil([&]
	                     { return Spawned(Client(), drone); }));
	Frames(10);
	flecs::entity mirror = Mirror(Client(), drone);
	ASSERT_FALSE(mirror.has<ecs::Predicted>());
	mirror.add<ecs::PredictedDespawn>();
	Frame();
	ASSERT_TRUE(mirror.is_alive() && mirror.has(flecs::Disabled));
	int frames = 0;
	while (frames < 100 && mirror.has<ecs::PredictedDespawn>())
	{
		Frame();
		++frames;
	}
	EXPECT_LT(frames, 40) << "not before the timeout";
	EXPECT_FALSE(mirror.has(flecs::Disabled));
}

TEST_F(EcsPreSpawn, AServerStoppedByAnObserverOfADespawnedEntityDoesNotSend)
{
	// The game stops the server from an observer that runs while a despawned entity is deleted.
	StartGame(false);
	bool armed = false;
	server.observer<const Shot>().event(flecs::OnRemove).each([&](flecs::entity e, const Shot &)
	                                                          {
		if (armed){
			e.world().set(ecs::Server{nullptr, {}});
} });
	flecs::entity shot = server.entity().set(Shot{}).add<ecs::PredictedDespawn>();
	armed = true;
	server.progress();
	armed = false;
	EXPECT_FALSE(shot.is_alive());
}

TEST_F(EcsPreSpawn, AClientStoppedByAnObserverOfADespawnedEntityDoesNotSend)
{
	StartGame(false);
	bool armed = false;
	Client().observer<const Shot>().event(flecs::OnRemove).each([&](flecs::entity e, const Shot &)
	                                                            {
		if (armed){
			e.world().set(ecs::Client{nullptr, {}});
} });
	// Two local entities: the client's state is gone when the second is taken.
	flecs::entity first = Client().entity().set(Shot{}).add<ecs::PredictedDespawn>();
	flecs::entity second = Client().entity().set(Shot{}).add<ecs::PredictedDespawn>();
	armed = true;
	Client().progress();
	armed = false;
	EXPECT_FALSE(first.is_alive());
	EXPECT_FALSE(second.is_alive());
}
