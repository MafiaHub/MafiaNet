// Copyright (c) 2026, MafiaHub. MIT license.
#include <gtest/gtest.h>
#include "../../Source/src/serialization_order.h"
#include "../../Source/src/serialization_schedule.h"
#include <algorithm>
#include <map>
#include <set>
#include <tuple>
#include <vector>

using namespace MafiaNet;
namespace
{
// The rule the schedule replaces, as ManagedReplication applied it: every pass ranks the whole candidate list (in
// (group, key) order), an entry first listed gets that pass as its unserved age, and OrderByDescendingRank drops rank 0.
struct ReferenceSchedule
{
	struct Age
	{
		uint64_t since;
		bool served;
	};
	uint64_t pass = 0;
	std::map<NetworkID, Age> ages;
	std::map<NetworkID, unsigned> periods;
	std::map<NetworkID, std::pair<uint8_t, uint64_t>> order;
	std::set<NetworkID> candidates;
	unsigned Period(NetworkID id) const
	{
		auto found = periods.find(id);
		return found == periods.end() ? 1 : found->second;
	}
	uint64_t Rank(NetworkID id)
	{
		const auto &age = ages.try_emplace(id, Age{pass, false}).first->second;
		return (pass - age.since) / Period(id) + (age.served ? 0u : 1u);
	}
	// The ranked list of one pass over \a list, and how many were not due.
	std::vector<NetworkID> Rank(std::vector<NetworkID> list, uint64_t &notDue)
	{
		std::vector<NetworkID *> pointers;
		for (auto &id : list)
			pointers.push_back(&id);
		std::vector<std::pair<uint64_t, NetworkID *>> scratch;
		notDue = 0;
		OrderByDescendingRank(pointers, scratch, [&](NetworkID *id) -> uint64_t
		                      {
			const uint64_t rank = Rank(*id);
			if (!rank)
				++notDue;
			return rank; });
		std::vector<NetworkID> out;
		for (auto *id : pointers)
			out.push_back(*id);
		return out;
	}
	std::vector<NetworkID> Due(uint64_t &notDue)
	{
		std::vector<std::tuple<uint8_t, uint64_t, NetworkID>> sorted;
		for (auto id : candidates)
			sorted.emplace_back(order.at(id).first, order.at(id).second, id);
		std::sort(sorted.begin(), sorted.end());
		std::vector<NetworkID> list;
		for (const auto &entry : sorted)
			list.push_back(std::get<2>(entry));
		return Rank(list, notDue);
	}
	void Served(NetworkID id) { ages[id] = {pass, true}; }
};

// Replica3 pointers are only carried through; the tests read ids back from these fake addresses.
Replica3 *Fake(NetworkID id)
{
	return reinterpret_cast<Replica3 *>(static_cast<uintptr_t>(id) * 16);
}
NetworkID IdOf(Replica3 *replica)
{
	return static_cast<NetworkID>(reinterpret_cast<uintptr_t>(replica) / 16);
}

std::vector<NetworkID> Due(SerializationSchedule &schedule, uint64_t &notDue)
{
	std::vector<SerializationSchedule::Ranked> ranked;
	schedule.Due(ranked);
	std::vector<NetworkID> out;
	for (const auto &entry : ranked)
		out.push_back(IdOf(entry.replica));
	notDue = schedule.Candidates() - ranked.size();
	return out;
}
}

TEST(SerializationSchedule, ServesAnEntryOnceEveryPeriodAndANewOneAtOnce)
{
	SerializationSchedule schedule;
	schedule.BeginPass();
	schedule.Join(1, Fake(1), 0, 1, []
	              { return 3u; });
	uint64_t notDue = 0;
	std::vector<unsigned> served;
	for (unsigned pass = 1; pass <= 9; ++pass)
	{
		if (pass > 1)
			schedule.BeginPass();
		const auto due = Due(schedule, notDue);
		if (!due.empty())
		{
			served.push_back(pass);
			schedule.Served(1, []
			                { return 3u; });
		}
	}
	EXPECT_EQ(served, (std::vector<unsigned>{1, 4, 7}));
}

TEST(SerializationSchedule, ADeferredEntryStaysDueAndOutranksAFreshOne)
{
	SerializationSchedule schedule;
	auto one = []
	{ return 1u; };
	schedule.BeginPass();
	schedule.Join(1, Fake(1), 0, 1, one);
	uint64_t notDue = 0;
	EXPECT_EQ(Due(schedule, notDue), (std::vector<NetworkID>{1}));
	// Not served (a budget): due again, now with rank 2, ahead of a newcomer at rank 1 despite its larger key.
	schedule.BeginPass();
	schedule.Join(0, Fake(0), 0, 0, one);
	EXPECT_EQ(Due(schedule, notDue), (std::vector<NetworkID>{1, 0}));
	EXPECT_EQ(notDue, 0u);
}

TEST(SerializationSchedule, PeriodChangesMoveTheNextTurn)
{
	SerializationSchedule schedule;
	auto four = []
	{ return 4u; };
	schedule.BeginPass();
	schedule.Join(1, Fake(1), 0, 1, four);
	uint64_t notDue = 0;
	ASSERT_EQ(Due(schedule, notDue).size(), 1u);
	schedule.Served(1, four);
	// Pass 2: not due with period 4; shortened to 1, due at pass 3 instead of 5.
	schedule.BeginPass();
	EXPECT_TRUE(Due(schedule, notDue).empty());
	EXPECT_EQ(notDue, 1u);
	schedule.SetPeriod(1, 1);
	schedule.BeginPass();
	EXPECT_EQ(Due(schedule, notDue), (std::vector<NetworkID>{1}));
	// Due but not served, then lengthened past its age: no longer due.
	schedule.SetPeriod(1, 8);
	schedule.BeginPass();
	EXPECT_TRUE(Due(schedule, notDue).empty());
}

TEST(SerializationSchedule, ALeavingEntryKeepsItsAgeAndAForgottenOneStartsOver)
{
	SerializationSchedule schedule;
	auto three = []
	{ return 3u; };
	schedule.BeginPass();
	schedule.Join(1, Fake(1), 1, 1, three);
	uint64_t notDue = 0;
	ASSERT_EQ(Due(schedule, notDue).size(), 1u);
	schedule.Served(1, three);
	schedule.Leave(1);
	// Rejoined at pass 2: its age is pass 1, so it waits until pass 4.
	schedule.BeginPass();
	schedule.Join(1, Fake(1), 1, 1, three);
	EXPECT_TRUE(Due(schedule, notDue).empty());
	schedule.BeginPass();
	EXPECT_TRUE(Due(schedule, notDue).empty());
	schedule.BeginPass();
	EXPECT_EQ(Due(schedule, notDue), (std::vector<NetworkID>{1}));
	// Forgotten and rejoined: new, so due at once.
	schedule.Forget(1);
	schedule.BeginPass();
	schedule.Join(1, Fake(1), 1, 1, three);
	EXPECT_EQ(Due(schedule, notDue), (std::vector<NetworkID>{1}));
}

// The same seeded sequence of joins, leaves, forgets, explicit period changes, band refreshes, game-supplied lists
// and partial serving (a budget, records not held) drives the schedule and the reference; every pass must list the
// same entries in the same order and count the same not-due candidates.
TEST(SerializationSchedule, MatchesTheFullListRuleOnRandomizedPasses)
{
	for (uint32_t seed : {1u, 5u, 77u, 4242u, 90001u})
	{
		uint32_t state = seed;
		auto next = [&]
		{
			state = 1664525u * state + 1013904223u;
			return state >> 8;
		};
		SerializationSchedule schedule;
		ReferenceSchedule reference;
		constexpr NetworkID kIds = 160;
		// Each id has a fixed group (polled 0, dirty 1) and a unique order key, as a replica has a fixed type and index.
		for (NetworkID id = 1; id <= kIds; ++id)
			reference.order[id] = {static_cast<uint8_t>(next() % 2), (next() % 1000) * 100 + id};
		auto periodOf = [&](NetworkID id)
		{ return reference.Period(id); };
		auto join = [&](NetworkID id)
		{
			reference.candidates.insert(id);
			const auto &key = reference.order.at(id);
			schedule.Join(id, Fake(id), key.first, key.second, [&]
			              { return periodOf(id); });
		};
		uint64_t compared = 0, listed = 0;
		for (unsigned pass = 1; pass <= 600; ++pass)
		{
			// Changes between passes.
			const unsigned changes = next() % 16;
			for (unsigned c = 0; c < changes; ++c)
			{
				const NetworkID id = 1 + next() % kIds;
				const unsigned roll = next() % 100;
				if (roll < 40)
				{
					join(id);
				}
				else if (roll < 55)
				{
					reference.candidates.erase(id);
					schedule.Leave(id);
				}
				else if (roll < 62)
				{
					reference.candidates.erase(id);
					reference.ages.erase(id);
					schedule.Forget(id);
				}
				else if (roll < 65)
				{
					// The order key changes (a joined candidate is told so).
					reference.order[id].second = (next() % 1000) * 1000 + id;
					if (reference.candidates.count(id))
						join(id);
				}
				else if (roll < 80)
				{
					// An explicit interval.
					const unsigned period = 1 + next() % 6;
					reference.periods[id] = period;
					schedule.SetPeriod(id, period);
				}
				else
				{
					// A band table refresh: many periods at once.
					for (NetworkID other = 1; other <= kIds; ++other)
						if (next() % 3 == 0)
							reference.periods[other] = 1 + next() % 4;
					schedule.RefreshPeriods(periodOf);
				}
			}
			reference.pass = schedule.BeginPass();
			ASSERT_EQ(reference.pass, pass);
			uint64_t notDue = 0, referenceNotDue = 0;
			std::vector<NetworkID> due;
			std::vector<NetworkID> expected;
			if (next() % 10 == 0)
			{
				// A game-supplied list: an arbitrary subset in an arbitrary order, ranked whole by both.
				std::vector<NetworkID> list;
				for (NetworkID id = 1; id <= kIds; ++id)
					if (next() % 3 == 0)
						list.push_back(id);
				for (size_t i = list.size(); i > 1; --i)
					std::swap(list[i - 1], list[next() % i]);
				expected = reference.Rank(list, referenceNotDue);
				std::vector<NetworkID *> pointers;
				for (auto &id : list)
					pointers.push_back(&id);
				std::vector<std::pair<uint64_t, NetworkID *>> scratch;
				OrderByDescendingRank(pointers, scratch, [&](NetworkID *id) -> uint64_t
				                      {
					const uint64_t rank = schedule.RankListed(*id, [&]
					                                          { return periodOf(*id); });
					if (!rank)
						++notDue;
					return rank; });
				for (auto *id : pointers)
					due.push_back(*id);
			}
			else
			{
				expected = reference.Due(referenceNotDue);
				due = Due(schedule, notDue);
			}
			ASSERT_EQ(due, expected) << "seed " << seed << " pass " << pass;
			ASSERT_EQ(notDue, referenceNotDue) << "seed " << seed << " pass " << pass;
			++compared;
			listed += due.size();
			// Serving: a budget stops partway, and a record not held is skipped.
			const size_t budget = next() % 4 == 0 ? next() % (due.size() + 1) : due.size();
			for (size_t i = 0; i < budget; ++i)
			{
				const NetworkID id = due[i];
				if (next() % 12 == 0)
					continue;
				reference.Served(id);
				schedule.Served(id, [&]
				                { return periodOf(id); });
				// A served dirty entry is no longer a candidate.
				if (reference.order.at(id).first == 1 && reference.candidates.erase(id))
					schedule.Leave(id);
			}
		}
		EXPECT_EQ(compared, 600u);
		EXPECT_GT(listed, 10000u);
	}
}
