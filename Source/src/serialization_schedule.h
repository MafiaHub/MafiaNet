// Copyright (c) 2026, MafiaHub. MIT license.
#pragma once
#include "mafianet/types.h"
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MafiaNet
{
class Replica3;

// One scheduled connection's serialization schedule: which candidates are due on a pass, ranked, in the order
// OrderByDescendingRank would give the full candidate list, without visiting the candidates that are not due.
//
// The rule it reproduces: a candidate first seen on pass s starts unserved with age s; a served one has the pass it
// was last served. Its rank on pass p is (p - age) / period + (served ? 0 : 1). Rank 0 is not due. The due candidates
// are served by descending rank, ties in candidate order: ascending (group, key).
//
// A served candidate with a period above 1 waits in a bucket for the pass it next becomes due (age + period) and
// joins the due pool then; an unserved one, or one with period 1, stays due. The pool is kept in candidate order, so a
// pass merges in the newly due entries (sorting only those), ranks the pool and sorts by rank only when ranks differ,
// as OrderByDescendingRank does. Its cost follows the due candidates, not all of them. Candidates that are due but
// deferred (a byte budget) stay in the pool with a growing rank. An entity that is due but not a candidate (not dirty,
// say) waits outside the pool until it joins. Passes are 64-bit and never wrap in practice.
class SerializationSchedule
{
public:
	struct Ranked
	{
		uint64_t rank;
		Replica3 *replica;
	};
	// Starts the next pass. Returns it.
	uint64_t BeginPass() { return ++pass; }
	uint64_t Pass() const { return pass; }
	bool Has(NetworkID id) const { return Find(id) != nullptr; }
	size_t Candidates() const { return candidates; }
	// Makes id a candidate, ordered by (group, key) among equal ranks. A new entry takes periodOf() and starts
	// unserved; its age is the first pass that lists it, as the old list's first sight of it.
	template <class PeriodOf>
	void Join(NetworkID id, Replica3 *replica, uint8_t group, uint64_t key, PeriodOf &&periodOf)
	{
		Slot &slot = Get(id, periodOf);
		slot.replica = replica;
		const bool moved = slot.group != group || slot.key != key;
		slot.group = group;
		slot.key = key;
		// An entry left in the pool vector sits at the old order: it must not be revived.
		if (moved)
			slot.placed = false;
		if (slot.candidate)
		{
			// The pool is in candidate order: an entry whose order changed is placed again.
			if (moved && slot.pooled)
				Pool(slot);
			return;
		}
		slot.candidate = true;
		++candidates;
		if (slot.due)
			Pool(slot);
	}
	// No longer a candidate; its age is kept.
	void Leave(NetworkID id)
	{
		if (Slot *slot = Find(id))
			Leave(*slot);
	}
	// Forgets id and its age. The slot is reclaimed at the next pass, once nothing refers to it.
	void Forget(NetworkID id)
	{
		Slot *slot = Find(id);
		if (!slot)
			return;
		Leave(*slot);
		slot->forgotten = true;
		forgotten.push_back(id);
	}
	// Drops every candidate (ages are kept), for a rebuild of the candidate set.
	void LeaveAll()
	{
		for (auto &entry : slots)
		{
			entry.second.candidate = false;
			entry.second.pooled = false;
			entry.second.placed = false;
		}
		candidates = 0;
		pool.clear();
		incoming.clear();
		Reclaim();
	}
	unsigned PeriodOf(NetworkID id) const
	{
		const Slot *slot = Find(id);
		return slot ? slot->period : 1;
	}
	// The period changed (0 is 1). A served entry waiting for its turn is rebucketed; one that is due now and
	// becomes due later leaves the pool when it is next ranked.
	void SetPeriod(NetworkID id, unsigned period)
	{
		if (Slot *slot = Find(id))
			SetPeriod(*slot, period);
	}
	template <class PeriodOf>
	void RefreshPeriods(PeriodOf &&periodOf)
	{
		for (auto &entry : slots)
			if (!entry.second.forgotten)
				SetPeriod(entry.second, periodOf(entry.first));
	}
	// The rank the full-list rule gives an entry of a caller-supplied list on this pass: one seen for the first time
	// gets this pass as its age.
	template <class PeriodOf>
	uint64_t RankListed(NetworkID id, PeriodOf &&periodOf)
	{
		Slot &slot = Get(id, periodOf);
		See(slot);
		return Rank(slot);
	}
	// The rank the full-list rule gives id on this pass, without changing anything (an entry not seen yet would
	// start unserved here, rank 1).
	uint64_t RankOf(NetworkID id) const
	{
		const Slot *slot = Find(id);
		return slot && slot->seen ? Rank(*slot) : 1;
	}
	// The due candidates of this pass, by descending rank then ascending (group, key). Candidates found not due
	// (a period that grew) go back to their bucket.
	void Due(std::vector<Ranked> &out)
	{
		out.clear();
		Drain();
		auto stale = [](const Entry &entry)
		{ return !entry.slot->pooled || entry.slot->poolGeneration != entry.generation; };
		pool.erase(std::remove_if(pool.begin(), pool.end(), [&](const Entry &entry)
		                          {
			if (!stale(entry))
				return false;
			// The slot's own entry is leaving the pool vector: it can no longer be revived in place.
			if (entry.slot->poolGeneration == entry.generation)
				entry.slot->placed = false;
			return true; }),
		           pool.end());
		incoming.erase(std::remove_if(incoming.begin(), incoming.end(), stale), incoming.end());
		Reclaim();
		if (!incoming.empty())
		{
			std::sort(incoming.begin(), incoming.end(), Before);
			merged.clear();
			std::merge(pool.begin(), pool.end(), incoming.begin(), incoming.end(), std::back_inserter(merged), Before);
			pool.swap(merged);
			for (const auto &entry : incoming)
				entry.slot->placed = true;
			incoming.clear();
		}
		bool uniform = true;
		for (const auto &entry : pool)
		{
			Slot &slot = *entry.slot;
			See(slot);
			const uint64_t rank = Rank(slot);
			if (!rank)
			{
				// Due no longer (its period grew): back to its bucket; the entry is dropped at the next pass.
				slot.due = false;
				slot.pooled = false;
				Bucket(slot.id, slot.age + slot.period);
				continue;
			}
			if (!out.empty() && out.front().rank != rank)
				uniform = false;
			out.push_back({rank, slot.replica});
		}
		if (!uniform)
			std::stable_sort(out.begin(), out.end(), [](const Ranked &a, const Ranked &b)
			                 { return a.rank > b.rank; });
	}
	// id was served on this pass. An entry not seen before takes periodOf().
	template <class PeriodOf>
	void Served(NetworkID id, PeriodOf &&periodOf)
	{
		Slot &slot = Get(id, periodOf);
		slot.age = pass;
		slot.served = true;
		slot.seen = true;
		// With period 1 it is due again on the next pass: it stays in the pool, in place.
		if (slot.period == 1)
		{
			slot.due = true;
			if (slot.candidate && !slot.pooled)
				Pool(slot);
			return;
		}
		slot.due = false;
		slot.pooled = false;
		Bucket(id, pass + slot.period);
	}

private:
	struct Slot
	{
		NetworkID id = UNASSIGNED_NETWORK_ID;
		Replica3 *replica = nullptr;
		uint64_t key = 0, age = 0;
		unsigned period = 1;
		uint32_t poolGeneration = 0;
		uint8_t group = 0;
		// seen: age is set (listed once). due: rank > 0 is possible now (unserved, period 1, or its bucket came up).
		// placed: the entry of the current generation is in the pool vector, in order, so pooling again revives it.
		bool candidate = false, served = false, seen = false, due = true, pooled = false, forgotten = false, placed = false;
	};
	// A pool entry; stale once the slot left the pool or was pooled again (another generation).
	struct Entry
	{
		Slot *slot;
		uint32_t generation;
	};
	static bool Before(const Entry &a, const Entry &b) { return a.slot->group != b.slot->group ? a.slot->group < b.slot->group : a.slot->key < b.slot->key; }
	uint64_t Rank(const Slot &slot) const { return (pass - slot.age) / slot.period + (slot.served ? 0u : 1u); }
	void See(Slot &slot)
	{
		if (slot.seen)
			return;
		slot.age = pass;
		slot.seen = true;
	}
	const Slot *Find(NetworkID id) const
	{
		auto found = slots.find(id);
		return found == slots.end() || found->second.forgotten ? nullptr : &found->second;
	}
	Slot *Find(NetworkID id)
	{
		auto found = slots.find(id);
		return found == slots.end() || found->second.forgotten ? nullptr : &found->second;
	}
	// The slot of id, new (or reused after Forget) with periodOf() when there is none.
	template <class PeriodOf>
	Slot &Get(NetworkID id, PeriodOf &periodOf)
	{
		auto inserted = slots.try_emplace(id);
		Slot &slot = inserted.first->second;
		if (inserted.second || slot.forgotten)
		{
			const uint32_t generation = slot.poolGeneration + 1;
			slot = Slot{};
			slot.id = id;
			slot.poolGeneration = generation;
			slot.period = (std::max)(static_cast<unsigned>(periodOf()), 1u);
		}
		return slot;
	}
	void Leave(Slot &slot)
	{
		if (!slot.candidate)
			return;
		slot.candidate = false;
		--candidates;
		slot.pooled = false;
	}
	void SetPeriod(Slot &slot, unsigned period)
	{
		period = (std::max)(period, 1u);
		if (slot.period == period)
			return;
		slot.period = period;
		if (slot.served && !slot.due)
			Bucket(slot.id, slot.age + period);
	}
	// Places the slot in the pool. A slot that left it and comes back before its entry was compacted away (a dirty
	// entry served and marked again) revives that entry in place; one whose order changed is not placed any more.
	void Pool(Slot &slot)
	{
		slot.due = true;
		slot.pooled = true;
		if (slot.placed)
			return;
		slot.placed = false;
		incoming.push_back({&slot, ++slot.poolGeneration});
	}
	void Bucket(NetworkID id, uint64_t dueAt)
	{
		auto inserted = buckets.try_emplace(dueAt);
		if (inserted.second && !spare.empty())
		{
			inserted.first->second.swap(spare.back());
			spare.pop_back();
		}
		inserted.first->second.push_back(id);
	}
	// Moves the entries whose bucket came up into the due state (and the pool, for candidates). Stale entries (the
	// entry was served, rebucketed or forgotten since) fail the check and are dropped.
	void Drain()
	{
		while (!buckets.empty() && buckets.begin()->first <= pass)
		{
			auto &ids = buckets.begin()->second;
			for (const NetworkID id : ids)
			{
				Slot *slot = Find(id);
				if (!slot || slot->due || !slot->served || slot->age + slot->period > pass)
					continue;
				slot->due = true;
				if (slot->candidate)
					Pool(*slot);
			}
			ids.clear();
			spare.push_back(std::move(ids));
			buckets.erase(buckets.begin());
		}
	}
	// Erases forgotten slots; only once no pool entry can refer to them.
	void Reclaim()
	{
		for (const NetworkID id : forgotten)
		{
			auto found = slots.find(id);
			if (found != slots.end() && found->second.forgotten)
				slots.erase(found);
		}
		forgotten.clear();
	}
	uint64_t pass = 0;
	size_t candidates = 0;
	std::unordered_map<NetworkID, Slot> slots;
	std::vector<Entry> pool, incoming, merged;
	std::vector<NetworkID> forgotten;
	std::map<uint64_t, std::vector<NetworkID>> buckets;
	std::vector<std::vector<NetworkID>> spare;
};
} // namespace MafiaNet
