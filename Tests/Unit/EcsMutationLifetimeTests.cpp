/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  ECS replication: a mutation message lives two server passes in the send queue: a congested
 *  connection drops the old ones unsent (the next pass carries their values) instead of
 *  delivering them a second late.
 */

#include "EcsFixture.h"

#include "SimulatedBottleneck.h"

using namespace MafiaNet;
using namespace MafiaNet::ecstest;

namespace mutation_lifetime_test
{
struct Noise
{
	uint32_t frame = 0;
	uint32_t padding[7] = {};
};

struct Protocol
{
	Protocol(flecs::world &world)
	{
		world.module<Protocol>();
		world.import <ecs::Replication>();
		world.component<Noise>().member<uint32_t>("frame").member<uint32_t>("padding", 7).add<ecs::Replicate>();
	}
};
} // namespace mutation_lifetime_test

using namespace mutation_lifetime_test;

namespace ecs_mutation_lifetime_tests_detail
{
class EcsMutationLifetime : public EcsNet
{
protected:
	void Register(flecs::world &world) override { world.import <Protocol>(); }

	uint32_t frame = 0;
	std::vector<flecs::entity> crowd;
	uint64_t expiredBefore = 0; // when the measured frames began

	// 100 entities whose every value changes each frame (about 3.6 kB a pass, 360 kB/s), sent
	// down \a fifo (none: an open path).
	// \return the most frames the client's view of the first entity was behind, over the last
	// \a measured of \a frames.
	uint32_t Congest(SimulatedBottleneck *fifo, int frames, int measured)
	{
		StartServer();
		for (int i = 0; i < 100; ++i)
		{
			crowd.push_back(server.entity().add<ecs::Replicated>().set(Noise{}));
		}
		flecs::world &client = AddClient();
		EXPECT_TRUE(RunUntil([&]
		                     { return AllAuthorized() && Spawned(client, crowd.front()) && Spawned(client, crowd.back()); }));
		SimulatedNetwork::LinkRule slow;
		slow.delayMs = 20;
		slow.bottleneck = fifo;
		net.SetLink(serverPeer, clients[0].peer, slow);
		uint32_t worst = 0;
		for (int f = 0; f < frames; ++f)
		{
			++frame;
			uint32_t x = frame * 2'654'435'761u;
			for (flecs::entity e : crowd)
			{
				Noise noise;
				noise.frame = frame;
				for (uint32_t &p : noise.padding)
				{
					p = (x = x * 1'664'525u + 1'013'904'223u);
				}
				e.set(noise);
			}
			Frame();
			if (f == frames - measured)
			{
				expiredBefore = Expired();
			}
			if (f >= frames - measured)
			{
				worst = std::max(worst, frame - Mirror(client, crowd.front()).get<Noise>().frame);
			}
		}
		return worst;
	}

	uint64_t Expired()
	{
		RakNetStatistics stats;
		return serverPeer->GetStatistics(net.AddressOf(clients[0].peer), &stats) ? stats.expiredUnreliableMessages : 0;
	}
};
} // namespace ecs_mutation_lifetime_tests_detail

using namespace ecs_mutation_lifetime_tests_detail;

// What a congested client shows stays within the path's own delay (20 ms and 125 ms of buffer) and
// a few passes, not a second behind: old mutations are dropped unsent and the newest values go.
TEST_F(EcsMutationLifetime, ACongestedClientIsNotShownValuesASecondOld)
{
	SimulatedBottleneck fifo(4 * 1024, {{0, 32 * 1024}}); // 125 ms of router buffer
	const uint32_t behind = Congest(&fifo, 600, 200);
	EXPECT_GT(Expired(), 0u);
	EXPECT_LE(behind, 60u) << "frames of 10 ms"; // about 170 when mutations waited out the peer's 1 s timeout
}

// On a path that carries everything, no mutation waits long enough to be dropped.
TEST_F(EcsMutationLifetime, AnOpenPathDropsNoMutation)
{
	const uint32_t behind = Congest(nullptr, 300, 100);
	EXPECT_EQ(expiredBefore, Expired()) << expiredBefore << " while the crowd spawned";
	EXPECT_LE(behind, 5u);
}
