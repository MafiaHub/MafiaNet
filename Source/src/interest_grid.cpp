// Copyright (c) 2026, MafiaHub. MIT license.
#include "mafianet/interest_grid.h"
#include "mafianet/point_grid_sectorizer.h"
#include "mafianet/parallel_executor.h"
#include "mafianet/vector_util.h"
#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <stdexcept>

namespace MafiaNet
{
namespace interest_grid_detail
{
// The grid whose audience predicate this thread is running while the grid is read concurrently (see
// InterestGrid::SetConcurrent): those calls cannot share the grid's own flag.
thread_local const void *concurrentAudience = nullptr;
} // namespace interest_grid_detail

using namespace interest_grid_detail;

class InterestGrid::Impl
{
public:
	struct Record
	{
		NetworkID id;
		SpatialScope scope;
		int cell;
		// Dense over the tracked objects, and free again once the object goes: its bit in Scratch::considered.
		unsigned slot = 0;
		PeerGuid required = UNASSIGNED_PEER_GUID;
		// The rebuild that last considered this record, so a record reached by several paths is inspected once.
		uint64_t considered = 0;
		// A ranged record's cell in rangedCells is not stored (a smaller record keeps the rebuild's cache footprint down):
		// RangedCell(scope.position) recomputes it, since the position only changes while unfiled and every cell size change refiles all.
	};

	// Inclusive cell rectangles, one per focus.
	struct CellSpan
	{
		int left = 0, right = -1, low = 0, high = -1;

		bool operator==(const CellSpan &other) const { return std::tie(left, right, low, high) == std::tie(other.left, other.right, other.low, other.high); }
	};

	struct CellSpans
	{
		CellSpan spans[3];
		int count = 0;

		bool operator==(const CellSpans &other) const { return count == other.count && std::equal(spans, spans + count, other.spans); }
	};

	// The update interval of an object an observer sees.
	struct Interval
	{
		NetworkID id;
		unsigned ticks;

		bool operator<(const Interval &other) const { return id < other.id; }
	};

	struct Observer
	{
		bool radius = false, dirty = true;
		SpatialPoint position, velocity;
		// A second place the observer sees from (a free or offset camera), while hasCamera.
		SpatialPoint camera;
		bool hasCamera = false;
		float enter = 0, leave = 0;
		uint8_t world = 0;
		VirtualWorldId dimension = VIRTUAL_WORLD_DEFAULT;
		unsigned limit = 0, budget = 0;
		std::set<int> cells;
		// The rectangles cells was built from for a radius observer (count 0 for explicit cells), so an update can tell
		// that the cell set is unchanged without building it.
		CellSpans spans;
		std::vector<NetworkID> visible; // membership only, sorted (the order is in ordered)
		std::vector<NetworkID> ordered;
		std::set<NetworkID> required;
		// The cell holding a radius observer's position, filed in observersAt; -1 when not filed.
		int at = -1;
		// A stale observer's own small moves wait for its refresh slot (see SetObserverRefresh); dirty overrides it.
		bool stale = false;
		// GetVisible calls for this observer, which place its refresh slots.
		uint64_t calls = 0;
		// The foci of the last rebuild, which the move fraction is measured from.
		SpatialPoint evaluated[3];
		int evaluatedCount = 0;
		// What the distance bands gave the visible set in the same rebuild, sorted by id; empty when no band applies.
		std::vector<Interval> intervals;
		// The last rebuild reached the visible limit or a category limit, so its selection depended on distance order.
		bool capped = false;
		// Filed as deferring every object move (see Defers()): its cells' subscriber lists do not count it, and a move
		// in them only stamps the cell, which Due() reads back for it. movesSeen is the last stamp it has accounted for.
		bool deferring = false;
		uint64_t movesSeen = 0;
	};

	InterestGridConfig config{};
	int width = 0, height = 0;
	PointGridSectorizer index;
	std::map<NetworkID, Record> objects;
	std::vector<unsigned> freeSlots;
	std::map<PeerGuid, Observer> observers;

	struct CategoryLimit
	{
		unsigned limit = 0;
		// Where a rebuild counts the category's objects: its index into Scratch::categoryUsed.
		unsigned slot = 0;
	};

	std::map<uint16_t, CategoryLimit> categoryLimits;

	void NumberCategoryLimits()
	{
		unsigned slot = 0;
		for (auto &entry : categoryLimits)
		{
			entry.second.slot = slot++;
		}
	}

	float lookaheadSeconds = 0;
	// GetVisible's order (see SetOrdered); without it, a rebuild that no limit selects from skips the sort.
	bool ordered = true;
	ObserverRefresh refresh;
	std::vector<DistanceInterval> bands;
	static constexpr double kMinLookaheadDist = 5;
	std::set<NetworkID> alwaysVisible;
	std::map<NetworkID, NetworkID> parents;
	std::map<NetworkID, std::set<NetworkID>> children;
	std::set<uint16_t> entityRangeCategories;
	// Objects with range > 0 are also filed here, in cells sized to the longest range, so a radius observer finds them beyond its own cells.
	std::map<std::pair<int64_t, int64_t>, std::set<Record *>> rangedCells;
	std::multiset<float> rangedLengths;
	float rangedCellSize = 0;

	struct Subscribers
	{
		// The observers themselves (map nodes, which stay put until RemoveObserver() unsubscribes them first).
		std::vector<Observer *> observers;
		// How many of them do not defer every object move: while none, a move has nobody to visit here.
		unsigned eager = 0;
	};

	std::map<int, Subscribers> subscriptions;
	// The stamp (moveStamp at the time) of the last object move into or out of each cell, row-major.
	std::vector<uint64_t> cellMoves;
	uint64_t moveStamp = 0;
	// Off only in unit tests (VisitEveryMove), which compare the stamps with a visit per move per subscriber.
	bool stampMoves = true;
	// ManagedReplication's notice that an object entered (true) or left (false) the grid.
	std::function<void(NetworkID, bool)> tracking;
	// Radius observers and their positions by the row-major cell of their position, so delegation finds the clients
	// near a replica by walking ordered key ranges, one per row, without a scan.
	std::map<int, std::map<PeerGuid, SpatialPoint>> observersAt;
	std::function<bool(PeerGuid, NetworkID)> audience;
	// Advances on every change Eligible() can see other than the audience predicate's own answers: tracking, an
	// object's world or dimension, an observer's world, dimension or removal, the predicate being set.
	uint64_t eligibilityRevision = 0;
	InterestStatistics stats;
	uint64_t rebuildStamp = 0;

	// A rebuild's candidates, sorted uncounted first, then by descending priority, distance and id.
	struct Ranked
	{
		// Uncounted entries take -priority, counted ones kCounted - priority: the two groups stay apart and ordered for any int priority.
		static constexpr int64_t kCounted = int64_t(1) << 33;
		int64_t key;
		double distance;
		NetworkID id;
		Record *record;

		bool Counted() const { return key >= kCounted / 2; }

		bool operator<(const Ranked &other) const { return std::tie(key, distance, id) < std::tie(other.key, other.distance, other.id); }
	};

	// Buffers reused by every rebuild (a rebuild cannot nest: the audience predicate must not reevaluate the grid).
	// The calling thread's rebuilds use serial; RefreshObservers gives each chunk of observers it rebuilds on an
	// executor its own.
	struct Scratch
	{
		std::vector<Ranked> ranked;
		std::vector<void *> hits;
		// The membership a rebuild is building, published into the observer only once it is complete.
		std::vector<NetworkID> stagedVisible;
		std::vector<NetworkID> stagedOrdered;
		std::vector<Interval> stagedIntervals;
		// Where pulled children are merged into stagedVisible or stagedIntervals.
		std::vector<NetworkID> mergedVisible;
		std::vector<Interval> mergedIntervals;
		// Objects of each limited category counted so far, by CategoryLimit::slot.
		std::vector<unsigned> categoryUsed;
		// The records a concurrent rebuild has considered, by Record::slot: Record::considered is shared by every observer.
		std::vector<bool> considered;
		// What the chunk's rebuilds add to the grid's statistics, and the first exception one of them threw.
		InterestStatistics stats;
		std::exception_ptr error;
	};

	Scratch serial;
	std::vector<std::unique_ptr<Scratch>> chunks;
	// While set, the grid is read from several threads at once (see InterestGrid::SetConcurrent): nothing changes it.
	bool concurrent = false;
	mutable bool queryingAudience = false;

	void CheckWritable() const
	{
		if (queryingAudience || concurrentAudience == this)
		{
			throw std::logic_error("InterestGrid audience predicates must not modify or reevaluate the grid");
		}
	}

	bool AudienceAllows(PeerGuid guid, NetworkID id) const
	{
		if (!audience)
		{
			return true;
		}
		CheckWritable();
		if (concurrent)
		{
			struct ConcurrentScope
			{
				const void *previous;

				~ConcurrentScope() { concurrentAudience = previous; }
			} scope{concurrentAudience};

			concurrentAudience = this;
			return audience(guid, id);
		}
		queryingAudience = true;

		struct Scope
		{
			bool &active;

			~Scope() { active = false; }
		} scope{queryingAudience};

		return audience(guid, id);
	}

	bool Valid(SpatialPoint p) const
	{
		return width && p.x >= config.minimum.x && p.x <= config.maximum.x && p.y >= config.minimum.y && p.y <= config.maximum.y;
	}

	int Axis(double value, double origin, int count) const
	{
		return static_cast<int>(std::clamp(std::floor((value - origin) / config.cellSize), 0.0, static_cast<double>(count - 1)));
	}

	int Cell(SpatialPoint p) const
	{
		return Axis(p.y, config.minimum.y, height) * width + Axis(p.x, config.minimum.x, width);
	}

	// Takes doubles so query bounds are never narrowed to float before the clamp.
	std::pair<int64_t, int64_t> RangedCell(double x, double y) const
	{
		// Clamped so a focus or reach far outside the grid (a huge look-ahead or range) cannot overflow the integer conversion.
		auto cellOf = [this](double value, double origin)
		{
			return static_cast<int64_t>(std::clamp(std::floor((value - origin) / rangedCellSize), -1e15, 1e15));
		};
		return {cellOf(x, config.minimum.x), cellOf(y, config.minimum.y)};
	}

	std::pair<int64_t, int64_t> RangedCell(SpatialPoint p) const
	{
		return RangedCell(static_cast<double>(p.x), static_cast<double>(p.y));
	}

	float LongestRange() const
	{
		return rangedLengths.empty() ? 0.0f : *rangedLengths.rbegin();
	}

	// The points an observer looks at: its position, plus one ahead of it when look-ahead moves it far enough.
	struct Foci
	{
		SpatialPoint points[3];
		int count = 1;
	};

	Foci FociOf(const Observer &observer) const
	{
		Foci foci;
		foci.points[0] = observer.position;
		if (observer.radius && lookaheadSeconds > 0)
		{
			const double dx = static_cast<double>(observer.velocity.x) * lookaheadSeconds;
			const double dy = static_cast<double>(observer.velocity.y) * lookaheadSeconds;
			if (dx * dx + dy * dy >= kMinLookaheadDist * kMinLookaheadDist)
			{
				// Clamped so a huge velocity cannot overflow the float conversion.
				constexpr double kLimit = std::numeric_limits<float>::max();
				foci.points[foci.count++] = {static_cast<float>(std::clamp(observer.position.x + dx, -kLimit, kLimit)), static_cast<float>(std::clamp(observer.position.y + dy, -kLimit, kLimit))};
			}
		}
		if (observer.radius && observer.hasCamera)
		{
			foci.points[foci.count++] = observer.camera;
		}
		return foci;
	}

	static double NearestDistSq(const Foci &foci, SpatialPoint p)
	{
		double best = std::numeric_limits<double>::infinity();
		for (int i = 0; i < foci.count; ++i)
		{
			const double dx = static_cast<double>(p.x) - foci.points[i].x;
			const double dy = static_cast<double>(p.y) - foci.points[i].y;
			best = (std::min)(best, dx * dx + dy * dy);
		}
		return best;
	}

	// The cell rectangles within the leave radius of each focus.
	CellSpans SpansOf(const Observer &observer) const
	{
		const Foci foci = FociOf(observer);
		const double radius = observer.leave;
		CellSpans spans;
		spans.count = foci.count;
		for (int i = 0; i < foci.count; ++i)
		{
			const SpatialPoint p = foci.points[i];
			spans.spans[i] = {Axis(p.x - radius, config.minimum.x, width), Axis(p.x + radius, config.minimum.x, width), Axis(p.y - radius, config.minimum.y, height), Axis(p.y + radius, config.minimum.y, height)};
		}
		return spans;
	}

	std::set<int> CellsOf(const CellSpans &spans) const
	{
		std::set<int> cells;
		for (int i = 0; i < spans.count; ++i)
		{
			const CellSpan &span = spans.spans[i];
			for (int y = span.low; y <= span.high; ++y)
			{
				for (int x = span.left; x <= span.right; ++x)
				{
					cells.insert(y * width + x);
				}
			}
		}
		return cells;
	}

	// The distance from which an observer (holding the object or not) sees it; negative when the object is not a spatial candidate.
	double Reach(const Observer &observer, const SpatialScope &scope, bool held) const
	{
		const double margin = static_cast<double>(observer.leave) - observer.enter;
		double base = observer.enter;
		if (scope.range > 0)
		{
			base = entityRangeCategories.count(scope.category) ? static_cast<double>(scope.range) : (std::max)(static_cast<double>(scope.range), base);
		}
		return held ? base + margin : base;
	}

	// Dirties the radius observers that could see (or have seen) a ranged object at this position.
	void DirtyRanged(const SpatialScope &scope)
	{
		for (auto &entry : observers)
		{
			auto &observer = entry.second;
			if (!observer.radius || observer.dirty)
			{
				continue;
			}
			const double reach = Reach(observer, scope, true);
			if (NearestDistSq(FociOf(observer), scope.position) <= reach * reach)
			{
				observer.dirty = true;
			}
		}
	}

	// The ranged cell size steps up by powers of two of the grid cell size, so a run of ever longer ranges refiles the index O(log) times.
	// Queries scan every cell within the exact reach of LongestRange(), so any cell size is correct; a larger one only holds more objects per cell.
	float RangedCellSizeFor(float longest) const
	{
		double size = config.cellSize;
		while (size < static_cast<double>(longest))
		{
			size *= 2;
		}
		return static_cast<float>((std::min)(size, static_cast<double>(std::numeric_limits<float>::max())));
	}

	void RebuildRangedCells(float cellSize)
	{
		rangedCells.clear();
		rangedCellSize = cellSize;
		for (auto &entry : objects)
		{
			if (entry.second.scope.range > 0)
			{
				rangedCells[RangedCell(entry.second.scope.position)].insert(&entry.second);
			}
		}
	}

	void FileRanged(Record &record)
	{
		if (record.scope.range <= 0)
		{
			return;
		}
		rangedLengths.insert(record.scope.range);
		// Grow when the longest range outgrows the cells; shrink only once they are four times too large (hysteresis against thrashing).
		const float wanted = RangedCellSizeFor(LongestRange());
		if (wanted > rangedCellSize || wanted * 4 <= rangedCellSize)
		{
			RebuildRangedCells(wanted);
			return;
		}
		rangedCells[RangedCell(record.scope.position)].insert(&record);
	}

	void UnfileRanged(Record &record)
	{
		if (record.scope.range <= 0)
		{
			return;
		}
		auto cell = rangedCells.find(RangedCell(record.scope.position));
		if (cell != rangedCells.end())
		{
			cell->second.erase(&record);
			if (cell->second.empty())
			{
				rangedCells.erase(cell);
			}
		}
		rangedLengths.erase(rangedLengths.find(record.scope.range));
		// The cell size is only revisited while filing (see FileRanged).
	}

	void DirtyViewersOf(NetworkID id)
	{
		for (auto &entry : observers)
		{
			if (Holds(entry.second, id))
			{
				entry.second.dirty = true;
			}
		}
	}

	// A move of an unranged object whose other scope fields are unchanged. Only the subscribers of the old and new cells
	// are visited, and of those only the ones whose result can change are dirtied: radius observers holding the object
	// (its distance, so their order, changed; a radius observer holds a spatial object only within its leave radius, so
	// it subscribes to the old cell), radius observers within the enter radius of the new position (it may now enter or
	// outrank an incumbent), and, when the cell changes, explicit-cell observers of either cell (they rank every object
	// of their cells at distance 0, so a move within a cell changes nothing for them). A radius observer that neither
	// held the object nor can see it now is unaffected: dropping or moving a candidate that was not selected leaves the
	// selection unchanged. Other holders do not depend on the position: a dependency child is pulled in wherever it is,
	// an always-visible object dirties everyone and SetScope() invalidates the holder of a required object.
	// With a refresh policy (maxStaleEvaluations > 1), a radius observer whose last rebuild bound no cap is only marked
	// stale, whatever the move: entering, leaving and reordering all wait for its next slot, at most
	// maxStaleEvaluations - 1 calls. A capped observer keeps the rules above, since a move can change who wins the cap.
	void DirtyMove(NetworkID id, int from, int to, SpatialPoint position)
	{
		// With a refresh policy, an uncapped radius observer takes any move it is visited for at its next slot: no lookup
		// and no distance. It is not even visited: the move stamps its cells, and Due() marks it stale from the stamps.
		const bool deferring = refresh.maxStaleEvaluations > 1;
		const uint64_t stamp = ++moveStamp;
		auto visit = [&](int cell, bool reaching)
		{
			if (static_cast<size_t>(cell) < cellMoves.size())
			{
				cellMoves[static_cast<size_t>(cell)] = stamp;
			}
			auto it = subscriptions.find(cell);
			if (it == subscriptions.end() || it->second.eager == 0)
			{
				return;
			}
			for (auto *subscriber : it->second.observers)
			{
				auto &observer = *subscriber;
				if (observer.dirty || observer.deferring)
				{
					continue;
				}
				if (!observer.radius)
				{
					observer.dirty = from != to;
				}
				else if (deferring && !observer.capped)
				{
					observer.stale = true;
				}
				else if (Holds(observer, id))
				{
					// A capped holder: the move can change which objects win the cap.
					observer.dirty = true;
				}
				else if (reaching && NearestDistSq(FociOf(observer), position) <= static_cast<double>(observer.enter) * observer.enter)
				{
					observer.dirty = true;
				}
			}
		};
		visit(to, true);
		if (from != to)
		{
			visit(from, false);
		}
	}

	// An observer that takes every object move near it at its next refresh slot (an uncapped radius observer under a
	// refresh policy) is told of the moves by their cells' stamps instead of a visit per move.
	bool Defers(const Observer &observer) const
	{
		return stampMoves && observer.radius && refresh.maxStaleEvaluations > 1 && !observer.capped;
	}

	// Whether an object moved into or out of one of the deferring observer's cells since it last accounted for moves.
	bool MovedNear(const Observer &observer) const
	{
		if (cellMoves.empty())
		{
			return false;
		}
		if (observer.spans.count == 0)
		{
			for (int cell : observer.cells)
			{
				if (static_cast<size_t>(cell) < cellMoves.size() && cellMoves[static_cast<size_t>(cell)] > observer.movesSeen)
				{
					return true;
				}
			}
			return false;
		}
		for (int i = 0; i < observer.spans.count; ++i)
		{
			const CellSpan &span = observer.spans.spans[i];
			for (int y = span.low; y <= span.high; ++y)
			{
				const uint64_t *row = cellMoves.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
				for (int x = span.left; x <= span.right; ++x)
				{
					if (row[x] > observer.movesSeen)
					{
						return true;
					}
				}
			}
		}
		return false;
	}

	// What the moves since the observer last accounted for them would have done to it: marked it stale unless dirty.
	void TakeMoves(Observer &observer)
	{
		if (observer.deferring && !observer.dirty && !observer.stale && MovedNear(observer))
		{
			observer.stale = true;
		}
		observer.movesSeen = moveStamp;
	}

	// Files the observer as deferring or not, after anything Defers() reads may have changed.
	void Refile(Observer &observer)
	{
		const bool next = Defers(observer);
		if (next == observer.deferring)
		{
			return;
		}
		// Moves so far were either visited or stamped while it was filed the old way: account for them that way.
		TakeMoves(observer);
		observer.deferring = next;
		for (int cell : observer.cells)
		{
			auto &subscribers = subscriptions.at(cell);
			if (next)
			{
				--subscribers.eager;
			}
			else
			{
				++subscribers.eager;
			}
		}
	}

	void Unlink(NetworkID child)
	{
		auto found = parents.find(child);
		if (found == parents.end())
		{
			return;
		}
		DirtyViewersOf(found->second);
		auto siblings = children.find(found->second);
		siblings->second.erase(child);
		if (siblings->second.empty())
		{
			children.erase(siblings);
		}
		parents.erase(found);
	}

	void DirtyAll()
	{
		for (auto &entry : observers)
		{
			entry.second.dirty = true;
		}
	}

	void Dirty(int cell)
	{
		auto it = subscriptions.find(cell);
		if (it != subscriptions.end())
		{
			for (auto *observer : it->second.observers)
			{
				observer->dirty = true;
			}
		}
	}

	void Unfile(PeerGuid guid, Observer &observer)
	{
		if (observer.at < 0)
		{
			return;
		}
		auto it = observersAt.find(observer.at);
		it->second.erase(guid);
		if (it->second.empty())
		{
			observersAt.erase(it);
		}
		observer.at = -1;
	}

	void File(PeerGuid guid, Observer &observer)
	{
		const int cell = Cell(observer.position);
		if (cell == observer.at)
		{
			observersAt.find(cell)->second.find(guid)->second = observer.position;
			return;
		}
		Unfile(guid, observer);
		observer.at = cell;
		observersAt[observer.at][guid] = observer.position;
	}

	// True when every focus is less than the refresh fraction of the leave margin from where it was at the last rebuild.
	bool MovedWithinRefresh(const Observer &observer, const Foci &foci) const
	{
		if (refresh.maxStaleEvaluations <= 1 || foci.count != observer.evaluatedCount)
		{
			return false;
		}
		const double limit = static_cast<double>(refresh.moveFraction) * (static_cast<double>(observer.leave) - observer.enter);
		for (int i = 0; i < foci.count; ++i)
		{
			const double dx = static_cast<double>(foci.points[i].x) - observer.evaluated[i].x;
			const double dy = static_cast<double>(foci.points[i].y) - observer.evaluated[i].y;
			if (!(dx * dx + dy * dy < limit * limit))
			{
				return false;
			}
		}
		return true;
	}

	// Subscribes a radius observer to the cells around its foci and dirties it. The cell sets are diffed only when
	// the rectangles changed, so a move that keeps them costs no set walk and no allocation. A deferrable update (the
	// observer's own move, radii unchanged) that keeps the rectangles and stays within the refresh fraction only
	// marks a clean observer stale.
	void SubscribeRadius(Observer &observer, bool deferrable)
	{
		const CellSpans next = SpansOf(observer);
		if (observer.spans.count == 0 || !(next == observer.spans))
		{
			Subscribe(observer, CellsOf(next));
			observer.spans = next;
			return;
		}
		if (deferrable && !observer.dirty && MovedWithinRefresh(observer, FociOf(observer)))
		{
			observer.stale = true;
			return;
		}
		observer.dirty = true;
	}

	// The observer's refresh slot offset in [0, maxStaleEvaluations), from a stable hash (splitmix64) of its guid.
	uint64_t RefreshOffset(PeerGuid guid) const
	{
		uint64_t z = static_cast<uint64_t>(guid) + 0x9e3779b97f4a7c15ull;
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
		return (z ^ (z >> 31)) % refresh.maxStaleEvaluations;
	}

	// The ticks of the last band within reach of a squared distance from a radius observer with this enter radius.
	unsigned IntervalAt(double distSq, float enter) const
	{
		unsigned ticks = 1;
		for (const auto &band : bands)
		{
			const double reach = static_cast<double>(band.fraction) * enter;
			if (reach * reach > distSq)
			{
				break;
			}
			ticks = band.ticks;
		}
		return ticks;
	}

	// GetVisible's rebuild decision: a dirty observer is rebuilt; a stale one only on its slot, once every
	// maxStaleEvaluations calls, so it is never more than maxStaleEvaluations - 1 calls behind its own moves. The slot
	// follows the call count, not the last rebuild, so observers rebuilt together by some change keep their spread.
	// Counts the call and returns whether it rebuilds the observer.
	bool Due(PeerGuid guid, Observer &observer)
	{
		++observer.calls;
		if (!observer.dirty)
		{
			if (!observer.stale && observer.deferring && MovedNear(observer))
			{
				observer.stale = true;
			}
			if (!observer.stale)
			{
				return false;
			}
			if (refresh.maxStaleEvaluations > 1 && (observer.calls + RefreshOffset(guid)) % refresh.maxStaleEvaluations != 0)
			{
				++stats.observersDeferred;
				return false;
			}
		}
		return true;
	}

	void Refresh(PeerGuid guid, Observer &observer)
	{
		if (Due(guid, observer))
		{
			Evaluate(guid, observer, serial, stats);
			Refile(observer);
		}
	}

	// Does for each of guids what GetVisible does before it copies the visible set out, with the rebuilds spread over
	// executor: the same calls counted, the same observers rebuilt, from the same state, as one GetVisible each in
	// that order would. guids are distinct. An exception a rebuild threw is rethrown, the first in guids order (chunks
	// are consecutive runs of it), once every chunk is done.
	void RefreshObservers(const std::vector<PeerGuid> &guids, ParallelExecutor &executor)
	{
		std::vector<std::pair<PeerGuid, Observer *>> due;
		for (const auto guid : guids)
		{
			auto it = observers.find(guid);
			if (it != observers.end() && Due(guid, it->second))
			{
				due.emplace_back(guid, &it->second);
			}
		}
		if (due.size() < 2)
		{
			for (const auto &[guid, observer] : due)
			{
				Evaluate(guid, *observer, serial, stats);
				Refile(*observer);
			}
			return;
		}
		// Enough chunks for an executor to balance; each keeps its scratch between calls.
		constexpr size_t kMaxChunks = 64;
		const size_t count = (std::min)(due.size(), kMaxChunks);
		while (chunks.size() < count)
		{
			chunks.push_back(std::make_unique<Scratch>());
		}

		struct Pass
		{
			Impl &grid;
			std::vector<std::pair<PeerGuid, Observer *>> &due;
			size_t count;
		} pass{*this, due, count};

		concurrent = true;
		executor.ParallelFor(static_cast<unsigned int>(count), [](void *context, unsigned int index)
		                     {
			auto &p = *static_cast<Pass *>(context);
			auto &scratch = *p.grid.chunks[index];
			scratch.stats = {};
			scratch.error = nullptr;
			const size_t first = p.due.size() * index / p.count, last = p.due.size() * (index + 1) / p.count;
			for (size_t i = first; i < last; ++i)
			{
				try
				{
					p.grid.Evaluate(p.due[i].first, *p.due[i].second, scratch, scratch.stats);
				}
				catch (...)
				{
					if (!scratch.error){
						scratch.error = std::current_exception();
}
				}
			} }, &pass);
		concurrent = false;
		// A rebuild can change whether the observer is capped, so how it is filed; one that threw changed nothing.
		for (const auto &entry : due)
		{
			Refile(*entry.second);
		}
		std::exception_ptr error;
		for (size_t i = 0; i < count; ++i)
		{
			auto &scratch = *chunks[i];
			stats.observersRebuilt += scratch.stats.observersRebuilt;
			stats.cellsVisited += scratch.stats.cellsVisited;
			stats.candidatesInspected += scratch.stats.candidatesInspected;
			stats.alwaysVisiblePulls += scratch.stats.alwaysVisiblePulls;
			stats.categoryCapped += scratch.stats.categoryCapped;
			stats.dependencyPulls += scratch.stats.dependencyPulls;
			if (scratch.error && !error)
			{
				error = scratch.error;
			}
			scratch.error = nullptr;
		}
		if (error)
		{
			std::rethrow_exception(error);
		}
	}

	// Subscribes an observer to exactly next and dirties it; forgets any radius rectangles.
	void Subscribe(Observer &observer, std::set<int> next)
	{
		observer.spans.count = 0;
		observer.dirty = true;
		if (next == observer.cells)
		{
			return;
		}
		for (int cell : observer.cells)
		{
			if (!next.count(cell))
			{
				auto it = subscriptions.find(cell);
				auto &list = it->second.observers;
				SwapRemove(list, static_cast<size_t>(std::find(list.begin(), list.end(), &observer) - list.begin()));
				if (!observer.deferring)
				{
					--it->second.eager;
				}
				if (list.empty())
				{
					subscriptions.erase(it);
				}
			}
		}
		for (int cell : next)
		{
			if (!observer.cells.count(cell))
			{
				auto &subscribers = subscriptions[cell];
				subscribers.observers.push_back(&observer);
				if (!observer.deferring)
				{
					++subscribers.eager;
				}
			}
		}
		observer.cells = std::move(next);
	}

	static bool Holds(const Observer &observer, NetworkID id)
	{
		return std::binary_search(observer.visible.begin(), observer.visible.end(), id);
	}

	bool Eligible(PeerGuid guid, const Observer &observer, const Record &record) const
	{
		return observer.world == record.scope.world && VirtualWorldsCanSee(observer.dimension, record.scope.dimension) && AudienceAllows(guid, record.id);
	}

	// Gathers a rebuild's candidates into ranked. kPlain is the path without ranged objects, entity-range categories, always-visible objects or a look-ahead
	// focus: every candidate is reached once (a required record is skipped in the cells), so no stamp, one focus and the observer radius alone.
	template <bool kPlain>
	void Collect(PeerGuid guid, Observer &observer, const Foci &foci, [[maybe_unused]] uint64_t stamp, Scratch &scratch, InterestStatistics &counters)
	{
		auto &ranked = scratch.ranked;
		auto &hits = scratch.hits;
		auto consider = [&](Record &record, bool uncounted)
		{
			if constexpr (!kPlain)
			{
				if (concurrent)
				{
					if (scratch.considered[record.slot])
					{
						return;
					}
					scratch.considered[record.slot] = true;
				}
				else
				{
					if (record.considered == stamp)
					{
						return;
					}
					record.considered = stamp;
				}
			}
			++counters.candidatesInspected;
			if (!Eligible(guid, observer, record))
			{
				return;
			}
			double d = 0;
			double r = 0;
			const bool held = Holds(observer, record.id);
			if constexpr (kPlain)
			{
				const double dx = static_cast<double>(record.scope.position.x) - foci.points[0].x;
				const double dy = static_cast<double>(record.scope.position.y) - foci.points[0].y;
				d = observer.radius ? dx * dx + dy * dy : 0;
				r = held ? observer.leave : observer.enter;
			}
			else
			{
				d = observer.radius ? NearestDistSq(foci, record.scope.position) : 0;
				r = (record.scope.range > 0 || !entityRangeCategories.empty()) ? Reach(observer, record.scope, held) : (held ? observer.leave : observer.enter);
			}
			if (!uncounted && observer.radius && d > r * r)
			{
				return;
			}
			// Retain an incumbent within 5% of a challenger's distance at the cap.
			ranked.push_back({(uncounted ? 0 : Ranked::kCounted) - static_cast<int64_t>(record.scope.priority), held ? d * 0.9025 : d, record.id, &record});
		};
		for (auto id : observer.required)
		{
			consider(objects.at(id), true);
		}
		for (auto id : alwaysVisible)
		{
			++counters.alwaysVisiblePulls;
			consider(objects.at(id), true);
		}
		for (int cell : observer.cells)
		{
			++counters.cellsVisited;
			const float x = static_cast<float>(cell % width), y = static_cast<float>(cell / width);
			index.GetEntries(hits, x, y, x, y);
			for (auto *entry : hits)
			{
				auto &record = *static_cast<Record *>(entry);
				if (record.required != guid)
				{
					consider(record, false);
				}
			}
		}
		if (observer.radius && !rangedCells.empty())
		{
			const double margin = static_cast<double>(observer.leave) - observer.enter;
			const double reach = (std::max)(static_cast<double>(LongestRange()), static_cast<double>(observer.enter)) + margin;
			for (int i = 0; i < foci.count; ++i)
			{
				const SpatialPoint focus = foci.points[i];
				const auto low = RangedCell(static_cast<double>(focus.x) - reach, static_cast<double>(focus.y) - reach);
				const auto high = RangedCell(static_cast<double>(focus.x) + reach, static_cast<double>(focus.y) + reach);
				const double span = (static_cast<double>(high.first) - low.first + 1) * (static_cast<double>(high.second) - low.second + 1);
				auto scanCell = [&](const std::set<Record *> &cell)
				{
					++counters.cellsVisited;
					for (auto *record : cell)
					{
						if (record->required != guid)
						{
							consider(*record, false);
						}
					}
				};
				if (span > static_cast<double>(rangedCells.size()))
				{
					// A full scan covers every focus.
					for (const auto &cell : rangedCells)
					{
						scanCell(cell.second);
					}
					break;
				}
				else
				{
					for (int64_t y = low.second; y <= high.second; ++y)
					{
						for (int64_t x = low.first; x <= high.first; ++x)
						{
							auto cell = rangedCells.find({x, y});
							if (cell != rangedCells.end())
							{
								scanCell(cell->second);
							}
						}
					}
				}
			}
		}
	}

	// Rebuilds one observer with scratch's buffers, counting into counters. Reads the grid and writes only the observer
	// (and, on the calling thread, the records' considered stamps), so different observers can be rebuilt at once.
	void Evaluate(PeerGuid guid, Observer &observer, Scratch &scratch, InterestStatistics &counters)
	{
		++counters.observersRebuilt;
		// Entries are ranked uncounted first (required by an authority holder, always visible), then spatial candidates.
		// Uncounted entries bypass the distance test, the category limits and the observer limit.
		auto &ranked = scratch.ranked;
		auto &stagedVisible = scratch.stagedVisible;
		auto &stagedOrdered = scratch.stagedOrdered;
		auto &stagedIntervals = scratch.stagedIntervals;
		auto &categoryUsed = scratch.categoryUsed;
		ranked.clear();
		const uint64_t stamp = concurrent ? 0 : ++rebuildStamp;
		const Foci foci = FociOf(observer);
		// Any new candidate source or Reach input must also disable the plain path here.
		const bool plain = rangedCells.empty() && entityRangeCategories.empty() && alwaysVisible.empty() && foci.count == 1;
		if (plain)
		{
			Collect<true>(guid, observer, foci, stamp, scratch, counters);
		}
		else
		{
			if (concurrent)
			{
				scratch.considered.assign(objects.size() + freeSlots.size(), false);
			}
			Collect<false>(guid, observer, foci, stamp, scratch, counters);
		}
		// Sorted when the caller wants the order, or a limit selects from it; otherwise the entries
		// required or always visible (uncounted) only need to come first.
		if (ordered || observer.limit || !categoryLimits.empty())
		{
			std::sort(ranked.begin(), ranked.end());
		}
		else
		{
			std::partition(ranked.begin(), ranked.end(), [](const Ranked &item)
			               { return !item.Counted(); });
		}
		stagedVisible.clear();
		stagedOrdered.clear();
		stagedIntervals.clear();
		const bool banded = observer.radius && !bands.empty();
		categoryUsed.assign(categoryLimits.size(), 0);
		unsigned counted = 0;
		for (const auto &item : ranked)
		{
			unsigned ticks = 1;
			if (item.Counted())
			{
				if (observer.limit && counted >= observer.limit)
				{
					break;
				}
				if (!categoryLimits.empty())
				{
					auto limit = categoryLimits.find(item.record->scope.category);
					if (limit != categoryLimits.end())
					{
						auto &used = categoryUsed[limit->second.slot];
						if (used >= limit->second.limit)
						{
							++counters.categoryCapped;
							continue;
						}
						++used;
					}
				}
				++counted;
				if (banded)
				{
					ticks = IntervalAt(NearestDistSq(foci, item.record->scope.position), observer.enter);
				}
			}
			stagedVisible.push_back(item.id);
			stagedOrdered.push_back(item.id);
			if (banded)
			{
				stagedIntervals.push_back({item.id, ticks});
			}
		}
		// With intervals only those are sorted: the visible set is their ids.
		auto visibleFromIntervals = [&]
		{
			std::transform(stagedIntervals.begin(), stagedIntervals.end(), stagedVisible.begin(), [](const Interval &interval)
			               { return interval.id; });
		};
		if (banded)
		{
			std::sort(stagedIntervals.begin(), stagedIntervals.end());
			visibleFromIntervals();
		}
		else
		{
			std::sort(stagedVisible.begin(), stagedVisible.end());
		}
		bool capped = observer.limit && counted >= observer.limit;
		for (const auto &entry : categoryLimits)
		{
			capped = capped || categoryUsed[entry.second.slot] >= entry.second.limit;
		}
		// Dependency children of every visible object follow it, uncounted, while eligible.
		if (!children.empty())
		{
			// A child has one parent, so it is reached at most once here: only the picks above can already hold it.
			const auto picked = static_cast<std::ptrdiff_t>(stagedVisible.size());
			auto intervalOfPick = [&](NetworkID id) -> unsigned &
			{
				return std::lower_bound(stagedIntervals.begin(), stagedIntervals.begin() + picked, Interval{id, 1})->ticks;
			};
			for (size_t i = 0; i < stagedOrdered.size(); ++i)
			{
				auto found = children.find(stagedOrdered[i]);
				if (found == children.end())
				{
					continue;
				}
				// Children follow their parent's interval (a child is itself expanded later, from its own entry).
				unsigned ticks = 1;
				if (banded)
				{
					ticks = i < static_cast<size_t>(picked) ? intervalOfPick(stagedOrdered[i]) : stagedIntervals[i].ticks;
				}
				for (auto child : found->second)
				{
					if (std::binary_search(stagedVisible.begin(), stagedVisible.begin() + picked, child))
					{
						// Already visible on its own: a spatial pick still follows its parent's interval; a required or always-visible one keeps 1.
						if (banded && !observer.required.count(child) && !alwaysVisible.count(child))
						{
							intervalOfPick(child) = ticks;
						}
						continue;
					}
					if (!Eligible(guid, observer, objects.at(child)))
					{
						continue;
					}
					++counters.dependencyPulls;
					stagedVisible.push_back(child);
					stagedOrdered.push_back(child);
					if (banded)
					{
						stagedIntervals.push_back({child, ticks});
					}
				}
			}
			// Not std::inplace_merge, which may allocate a buffer of its own.
			auto mergePulled = [&](auto &staged, auto &merged)
			{
				const auto pulled = staged.begin() + picked;
				std::sort(pulled, staged.end());
				merged.resize(staged.size());
				std::merge(staged.begin(), pulled, pulled, staged.end(), merged.begin());
				staged.swap(merged);
			};
			const bool anyPulled = stagedVisible.size() > static_cast<size_t>(picked);
			if (anyPulled && banded)
			{
				mergePulled(stagedIntervals, scratch.mergedIntervals);
				visibleFromIntervals();
			}
			else if (anyPulled)
			{
				mergePulled(stagedVisible, scratch.mergedVisible);
			}
		}
		// Publish only now: an audience predicate that threw above leaves the previous membership (and dirty) intact.
		observer.visible.swap(stagedVisible);
		observer.ordered.swap(stagedOrdered);
		observer.intervals.swap(stagedIntervals);
		observer.capped = capped;
		observer.dirty = false;
		observer.stale = false;
		// Read, never written, while rebuilds run at once: no move happens during them.
		observer.movesSeen = moveStamp;
		std::copy(foci.points, foci.points + foci.count, observer.evaluated);
		observer.evaluatedCount = foci.count;
	}
};

InterestGrid::InterestGrid()
    : impl(std::make_unique<Impl>()) {}

InterestGrid::~InterestGrid() = default;

bool InterestGrid::Configure(InterestGridConfig config)
{
	impl->CheckWritable();
	const double w = std::ceil((static_cast<double>(config.maximum.x) - config.minimum.x) / config.cellSize);
	const double h = std::ceil((static_cast<double>(config.maximum.y) - config.minimum.y) / config.cellSize);
	if (!(std::isfinite(config.cellSize) && config.cellSize > 0 && w >= 1 && h >= 1 && w * h <= 1'048'576))
	{
		return false;
	}
	InterestGrid replacement;
	auto &next = *replacement.impl;
	next.config = config;
	next.width = static_cast<int>(w);
	next.height = static_cast<int>(h);
	next.cellMoves.assign(static_cast<size_t>(next.width) * static_cast<size_t>(next.height), 0);
	next.stampMoves = impl->stampMoves;
	next.lookaheadSeconds = impl->lookaheadSeconds;
	next.ordered = impl->ordered;
	next.refresh = impl->refresh;
	next.bands = impl->bands;
	if (!next.index.Init(1, 1, 0, 0, static_cast<float>(w), static_cast<float>(h)))
	{
		return false;
	}
	for (const auto &[id, record] : impl->objects)
	{
		if (!replacement.Track(id, record.scope))
		{
			return false;
		}
	}
	for (const auto &[guid, observer] : impl->observers)
	{
		if (observer.radius)
		{
			if (!replacement.SetObserverRadius(guid, observer.position, observer.enter, observer.leave) || !replacement.SetObserverVelocity(guid, observer.velocity) ||
			    (observer.hasCamera && !replacement.SetObserverCamera(guid, observer.camera)))
			{
				return false;
			}
		}
		else
		{
			std::vector<GridCell> cells;
			for (int cell : observer.cells)
			{
				cells.push_back({cell % impl->width, cell / impl->width});
			}
			if (!replacement.SetObserverCells(guid, cells))
			{
				return false;
			}
		}
		auto &copy = next.observers.at(guid);
		copy.world = observer.world;
		copy.dimension = observer.dimension;
		copy.limit = observer.limit;
		copy.budget = observer.budget;
		copy.visible = observer.visible;
		copy.intervals = observer.intervals;
	}
	for (const auto &[id, record] : impl->objects)
	{
		if (record.required != UNASSIGNED_PEER_GUID)
		{
			replacement.Require(id, record.required);
		}
	}
	next.parents = impl->parents;
	next.children = impl->children;
	next.categoryLimits = impl->categoryLimits;
	next.alwaysVisible = impl->alwaysVisible;
	next.entityRangeCategories = impl->entityRangeCategories;
	next.stats = impl->stats;
	next.audience = std::move(impl->audience);
	next.tracking = std::move(impl->tracking);
	next.eligibilityRevision = impl->eligibilityRevision + 1;
	impl.swap(replacement.impl);
	return true;
}

bool InterestGrid::Track(NetworkID id, SpatialScope scope)
{
	impl->CheckWritable();
	if (!impl->Valid(scope.position) || id == UNASSIGNED_NETWORK_ID || !(scope.range >= 0 && std::isfinite(scope.range)))
	{
		return false;
	}
	const int cell = impl->Cell(scope.position);
	auto inserted = impl->objects.emplace(id, Impl::Record{id, scope, cell});
	if (!inserted.second)
	{
		return false;
	}
	if (impl->freeSlots.empty())
	{
		inserted.first->second.slot = static_cast<unsigned>(impl->objects.size() - 1);
	}
	else
	{
		inserted.first->second.slot = impl->freeSlots.back();
		impl->freeSlots.pop_back();
	}
	impl->index.AddEntry(&inserted.first->second, static_cast<float>(cell % impl->width), static_cast<float>(cell / impl->width));
	++impl->eligibilityRevision;
	impl->Dirty(cell);
	impl->FileRanged(inserted.first->second);
	if (scope.range > 0)
	{
		impl->DirtyRanged(scope);
	}
	if (impl->tracking)
	{
		impl->tracking(id, true);
	}
	return true;
}

bool InterestGrid::SetScope(NetworkID id, SpatialScope scope)
{
	impl->CheckWritable();
	auto it = impl->objects.find(id);
	if (it == impl->objects.end() || !impl->Valid(scope.position) || !(scope.range >= 0 && std::isfinite(scope.range)))
	{
		return false;
	}
	auto &r = it->second;
	const int cell = impl->Cell(scope.position);
	const auto &old = r.scope;
	// Only world and dimension decide whether a linked child is eligible; the audience predicate is the caller's to invalidate.
	const bool eligibilityChanged = old.world != scope.world || old.dimension != scope.dimension;
	if (eligibilityChanged)
	{
		++impl->eligibilityRevision;
	}
	const bool moveOnly = !eligibilityChanged && old.priority == scope.priority && old.category == scope.category && old.range == 0 && scope.range == 0;
	if (moveOnly)
	{
		impl->DirtyMove(id, r.cell, cell, scope.position);
		r.scope = scope;
	}
	else
	{
		impl->Dirty(r.cell);
		if (r.scope.range > 0)
		{
			impl->DirtyRanged(r.scope);
		}
		impl->UnfileRanged(r);
		r.scope = scope;
		impl->FileRanged(r);
		if (r.scope.range > 0)
		{
			impl->DirtyRanged(r.scope);
		}
		impl->Dirty(cell);
	}
	if (cell != r.cell)
	{
		r.cell = cell;
		impl->index.MoveEntry(&r, static_cast<float>(r.cell % impl->width), static_cast<float>(r.cell / impl->width));
	}
	if (impl->alwaysVisible.count(id))
	{
		impl->DirtyAll();
	}
	if (auto parent = impl->parents.find(id); parent != impl->parents.end() && eligibilityChanged)
	{
		// Whoever sees this child through its link sees the parent, and the child's eligibility may have changed.
		// Its position alone does not matter to them: a linked child is pulled in wherever it is.
		impl->DirtyViewersOf(parent->second);
	}
	if (r.required != UNASSIGNED_PEER_GUID)
	{
		InvalidateObserver(r.required);
	}
	return true;
}

bool InterestGrid::SetPosition(NetworkID id, SpatialPoint p)
{
	auto it = impl->objects.find(id);
	if (it == impl->objects.end())
	{
		return false;
	}
	auto scope = it->second.scope;
	scope.position = p;
	return SetScope(id, scope);
}

void InterestGrid::Remove(NetworkID id)
{
	impl->CheckWritable();
	auto it = impl->objects.find(id);
	if (it == impl->objects.end())
	{
		return;
	}
	for (auto &[guid, observer] : impl->observers)
	{
		if (auto held = std::lower_bound(observer.visible.begin(), observer.visible.end(), id); held != observer.visible.end() && *held == id)
		{
			if (!observer.intervals.empty())
			{
				observer.intervals.erase(observer.intervals.begin() + (held - observer.visible.begin()));
			}
			observer.visible.erase(held);
			observer.dirty = true;
		}
	}
	Require(id, UNASSIGNED_PEER_GUID);
	impl->Unlink(id);
	if (auto kids = impl->children.find(id); kids != impl->children.end())
	{
		for (auto child : std::set<NetworkID>(kids->second))
		{
			impl->Unlink(child);
		}
	}
	if (impl->alwaysVisible.erase(id))
	{
		impl->DirtyAll();
	}
	impl->Dirty(it->second.cell);
	if (it->second.scope.range > 0)
	{
		impl->DirtyRanged(it->second.scope);
	}
	impl->UnfileRanged(it->second);
	impl->index.RemoveEntry(&it->second);
	impl->freeSlots.push_back(it->second.slot);
	impl->objects.erase(it);
	++impl->eligibilityRevision;
	if (impl->tracking)
	{
		impl->tracking(id, false);
	}
}

bool InterestGrid::Contains(NetworkID id) const
{
	return impl->objects.count(id) != 0;
}

bool InterestGrid::SetObserverRadius(PeerGuid guid, SpatialPoint p, float enter, float leave)
{
	impl->CheckWritable();
	if (guid == UNASSIGNED_PEER_GUID || !impl->Valid(p) || !(enter >= 0 && leave >= enter && std::isfinite(leave)))
	{
		return false;
	}
	auto &o = impl->observers[guid];
	// Only a move of a radius observer whose radii are unchanged may wait for its refresh slot.
	const bool deferrable = o.radius && o.enter == enter && o.leave == leave;
	o.radius = true;
	o.position = p;
	o.enter = enter;
	o.leave = leave;
	impl->File(guid, o);
	impl->SubscribeRadius(o, deferrable);
	impl->Refile(o);
	return true;
}

bool InterestGrid::SetObserverPosition(PeerGuid guid, SpatialPoint p)
{
	auto it = impl->observers.find(guid);
	return it != impl->observers.end() && it->second.radius && SetObserverRadius(guid, p, it->second.enter, it->second.leave);
}

void InterestGrid::SetOrdered(bool ordered)
{
	impl->CheckWritable();
	if (ordered && !impl->ordered)
	{
		impl->DirtyAll();
	}
	impl->ordered = ordered;
}

bool InterestGrid::SetObserverCamera(PeerGuid guid, SpatialPoint camera)
{
	impl->CheckWritable();
	auto it = impl->observers.find(guid);
	if (it == impl->observers.end() || !it->second.radius || !impl->Valid(camera))
	{
		return false;
	}
	const bool moved = !it->second.hasCamera || it->second.camera.x != camera.x || it->second.camera.y != camera.y;
	it->second.camera = camera;
	it->second.hasCamera = true;
	if (moved)
	{
		impl->SubscribeRadius(it->second, true);
	}
	return true;
}

bool InterestGrid::ClearObserverCamera(PeerGuid guid)
{
	impl->CheckWritable();
	auto it = impl->observers.find(guid);
	if (it == impl->observers.end())
	{
		return false;
	}
	if (it->second.hasCamera)
	{
		it->second.hasCamera = false;
		if (it->second.radius)
		{
			impl->SubscribeRadius(it->second, false);
		}
	}
	return true;
}

bool InterestGrid::SetObserverVelocity(PeerGuid guid, SpatialPoint velocity)
{
	impl->CheckWritable();
	auto it = impl->observers.find(guid);
	if (it == impl->observers.end() || !it->second.radius || !std::isfinite(velocity.x) || !std::isfinite(velocity.y))
	{
		return false;
	}
	it->second.velocity = velocity;
	// Without look-ahead the velocity does not reach the foci, so nothing the observer sees can change;
	// SetLookaheadSeconds resubscribes every radius observer with its stored velocity when it turns look-ahead on.
	if (impl->lookaheadSeconds > 0)
	{
		impl->SubscribeRadius(it->second, true);
	}
	return true;
}

void InterestGrid::SetLookaheadSeconds(float seconds)
{
	impl->CheckWritable();
	const float next = seconds > 0 && std::isfinite(seconds) ? seconds : 0;
	if (next == impl->lookaheadSeconds)
	{
		return;
	}
	impl->lookaheadSeconds = next;
	for (auto &entry : impl->observers)
	{
		if (entry.second.radius)
		{
			impl->SubscribeRadius(entry.second, false);
		}
	}
}

bool InterestGrid::SetObserverCells(PeerGuid guid, const std::vector<GridCell> &cells)
{
	impl->CheckWritable();
	if (!impl->width || guid == UNASSIGNED_PEER_GUID)
	{
		return false;
	}
	std::set<int> next;
	for (auto cell : cells)
	{
		if (cell.x < 0 || cell.y < 0 || cell.x >= impl->width || cell.y >= impl->height)
		{
			return false;
		}
		next.insert(cell.y * impl->width + cell.x);
	}
	auto &o = impl->observers[guid];
	o.radius = false;
	impl->Unfile(guid, o);
	impl->Subscribe(o, std::move(next));
	impl->Refile(o);
	return true;
}

void InterestGrid::SetObserverDimension(PeerGuid guid, VirtualWorldId dimension)
{
	impl->CheckWritable();
	auto &observer = impl->observers[guid];
	observer.dimension = dimension;
	observer.dirty = true;
	++impl->eligibilityRevision;
}

void InterestGrid::SetObserverWorld(PeerGuid guid, uint8_t world, VirtualWorldId dimension)
{
	impl->CheckWritable();
	auto &o = impl->observers[guid];
	o.world = world;
	o.dimension = dimension;
	o.dirty = true;
	++impl->eligibilityRevision;
}

void InterestGrid::SetObserverLimits(PeerGuid guid, unsigned limit, unsigned budget)
{
	impl->CheckWritable();
	auto &o = impl->observers[guid];
	o.limit = limit;
	o.budget = budget;
	o.dirty = true;
}

void InterestGrid::SetObserverRefresh(unsigned maxStaleEvaluations, float moveFraction)
{
	impl->CheckWritable();
	// The moves so far count under the old setting.
	for (auto &entry : impl->observers)
	{
		impl->TakeMoves(entry.second);
	}
	impl->refresh.maxStaleEvaluations = (std::max)(maxStaleEvaluations, 1u);
	impl->refresh.moveFraction = moveFraction > 0 ? (std::min)(moveFraction, 1.0f) : 0.0f;
	// A stale observer is rebuilt at its next call, so the new setting applies from a fresh rebuild.
	for (auto &entry : impl->observers)
	{
		if (entry.second.stale)
		{
			entry.second.dirty = true;
		}
		impl->Refile(entry.second);
	}
}

ObserverRefresh InterestGrid::GetObserverRefresh() const
{
	return impl->refresh;
}

bool InterestGrid::SetDistanceIntervals(std::vector<DistanceInterval> bands)
{
	impl->CheckWritable();
	for (size_t i = 0; i < bands.size(); ++i)
	{
		const auto &band = bands[i];
		if (!(std::isfinite(band.fraction) && band.fraction > 0 && band.ticks >= 1) || (i && !(bands[i - 1].fraction < band.fraction)))
		{
			return false;
		}
	}
	const bool same = std::equal(bands.begin(), bands.end(), impl->bands.begin(), impl->bands.end(), [](const DistanceInterval &a, const DistanceInterval &b)
	                             { return a.fraction == b.fraction && a.ticks == b.ticks; });
	if (!same)
	{
		impl->bands = std::move(bands);
		impl->DirtyAll();
	}
	return true;
}

const std::vector<DistanceInterval> &InterestGrid::GetDistanceIntervals() const
{
	return impl->bands;
}

unsigned InterestGrid::GetUpdateInterval(PeerGuid observer, NetworkID id) const
{
	const auto it = impl->observers.find(observer);
	if (it == impl->observers.end())
	{
		return 1;
	}
	const auto &intervals = it->second.intervals;
	const auto found = std::lower_bound(intervals.begin(), intervals.end(), Impl::Interval{id, 1});
	return found != intervals.end() && found->id == id ? found->ticks : 1;
}

bool InterestGrid::SetCategoryLimit(uint16_t category, unsigned maxCount)
{
	impl->CheckWritable();
	if (category == 0)
	{
		return false;
	}
	if (maxCount)
	{
		impl->categoryLimits[category].limit = maxCount;
	}
	else
	{
		impl->categoryLimits.erase(category);
	}
	impl->NumberCategoryLimits();
	impl->DirtyAll();
	return true;
}

bool InterestGrid::SetCategoryUsesEntityRange(uint16_t category, bool enabled)
{
	impl->CheckWritable();
	if (category == 0)
	{
		return false;
	}
	if (enabled ? impl->entityRangeCategories.insert(category).second : impl->entityRangeCategories.erase(category) != 0)
	{
		impl->DirtyAll();
	}
	return true;
}

bool InterestGrid::SetAlwaysVisible(NetworkID id, bool enabled)
{
	impl->CheckWritable();
	if (!impl->objects.count(id))
	{
		return false;
	}
	if (enabled ? impl->alwaysVisible.insert(id).second : impl->alwaysVisible.erase(id) != 0)
	{
		impl->DirtyAll();
	}
	return true;
}

bool InterestGrid::SetDependency(NetworkID child, NetworkID parent)
{
	impl->CheckWritable();
	if (!impl->objects.count(child) || (parent != UNASSIGNED_NETWORK_ID && (!impl->objects.count(parent) || child == parent)))
	{
		return false;
	}
	if (parent == UNASSIGNED_NETWORK_ID)
	{
		impl->Unlink(child);
		return true;
	}
	if (auto current = impl->parents.find(child); current != impl->parents.end() && current->second == parent)
	{
		// Relinking to the same parent changes nothing.
		return true;
	}
	for (auto up = impl->parents.find(parent); up != impl->parents.end(); up = impl->parents.find(up->second))
	{
		if (up->second == child)
		{
			return false;
		}
	}
	impl->Unlink(child);
	impl->parents[child] = parent;
	impl->children[parent].insert(child);
	impl->DirtyViewersOf(parent);
	return true;
}

NetworkID InterestGrid::GetDependency(NetworkID child) const
{
	auto found = impl->parents.find(child);
	return found == impl->parents.end() ? UNASSIGNED_NETWORK_ID : found->second;
}

void InterestGrid::SetAudience(std::function<bool(PeerGuid, NetworkID)> audience)
{
	impl->CheckWritable();
	impl->audience = std::move(audience);
	++impl->eligibilityRevision;
	impl->DirtyAll();
}

void InterestGrid::InvalidateObserver(PeerGuid guid)
{
	impl->CheckWritable();
	auto it = impl->observers.find(guid);
	if (it != impl->observers.end())
	{
		it->second.dirty = true;
	}
}

void InterestGrid::RemoveObserver(PeerGuid guid)
{
	impl->CheckWritable();
	auto it = impl->observers.find(guid);
	if (it == impl->observers.end())
	{
		return;
	}
	for (auto id : it->second.required)
	{
		impl->objects.at(id).required = UNASSIGNED_PEER_GUID;
	}
	impl->Unfile(guid, it->second);
	impl->Subscribe(it->second, {});
	impl->observers.erase(it);
	++impl->eligibilityRevision;
}

void InterestGrid::Clear()
{
	impl->CheckWritable();
	if (impl->tracking)
	{
		for (const auto &entry : impl->objects)
		{
			impl->tracking(entry.first, false);
		}
	}
	impl->index.Clear();
	impl->subscriptions.clear();
	impl->observersAt.clear();
	impl->observers.clear();
	impl->objects.clear();
	impl->freeSlots.clear();
	impl->alwaysVisible.clear();
	impl->parents.clear();
	impl->children.clear();
	impl->entityRangeCategories.clear();
	impl->rangedCells.clear();
	impl->rangedLengths.clear();
	impl->rangedCellSize = 0;
	impl->categoryLimits.clear();
	impl->stats = {};
	++impl->eligibilityRevision;
}

void InterestGrid::GetVisible(PeerGuid guid, std::vector<NetworkID> &out)
{
	impl->CheckWritable();
	out.clear();
	auto it = impl->observers.find(guid);
	if (it == impl->observers.end())
	{
		return;
	}
	impl->Refresh(guid, it->second);
	out = it->second.ordered;
}

InterestStatistics InterestGrid::GetStatistics() const
{
	return impl->stats;
}

void InterestGrid::RefreshObservers(const std::vector<PeerGuid> &guids, ParallelExecutor &executor)
{
	impl->CheckWritable();
	impl->RefreshObservers(guids, executor);
}

const std::vector<NetworkID> *InterestGrid::VisibleOf(PeerGuid guid) const
{
	const auto it = impl->observers.find(guid);
	return it == impl->observers.end() ? nullptr : &it->second.ordered;
}

void InterestGrid::SetConcurrent(bool concurrent)
{
	impl->concurrent = concurrent;
}

void InterestGrid::VisitEveryMove()
{
	impl->stampMoves = false;
	for (auto &entry : impl->observers)
	{
		impl->Refile(entry.second);
	}
}

uint64_t InterestGrid::EligibilityRevision() const
{
	return impl->eligibilityRevision;
}

bool InterestGrid::HasAudience() const
{
	return static_cast<bool>(impl->audience);
}

bool InterestGrid::Eligible(PeerGuid guid, NetworkID id) const
{
	auto it = impl->objects.find(id);
	if (it == impl->objects.end())
	{
		return impl->AudienceAllows(guid, id);
	}
	static const Impl::Observer empty{};
	auto obs = impl->observers.find(guid);
	return impl->Eligible(guid, obs == impl->observers.end() ? empty : obs->second, it->second);
}

void InterestGrid::Require(NetworkID id, PeerGuid guid)
{
	impl->CheckWritable();
	auto it = impl->objects.find(id);
	if (it == impl->objects.end())
	{
		return;
	}
	auto &current = it->second.required;
	if (current != UNASSIGNED_PEER_GUID)
	{
		auto &o = impl->observers.at(current);
		o.required.erase(id);
		o.dirty = true;
	}
	current = guid;
	if (guid != UNASSIGNED_PEER_GUID)
	{
		auto &o = impl->observers[guid];
		o.required.insert(id);
		o.dirty = true;
	}
}

unsigned InterestGrid::GetBudget(PeerGuid guid) const
{
	auto it = impl->observers.find(guid);
	return it == impl->observers.end() ? 0 : it->second.budget;
}

bool InterestGrid::ScopeOf(NetworkID id, SpatialScope &out) const
{
	auto it = impl->objects.find(id);
	if (it == impl->objects.end())
	{
		return false;
	}
	out = it->second.scope;
	return true;
}

void InterestGrid::SetTrackingListener(std::function<void(NetworkID, bool)> listener)
{
	impl->tracking = std::move(listener);
}

void InterestGrid::RadiusObserversNear(SpatialPoint center, float range, std::vector<std::pair<PeerGuid, SpatialPoint>> &out) const
{
	out.clear();
	if (!impl->width || !(range >= 0) || impl->observersAt.empty())
	{
		return;
	}
	const double reach = range;
	const double reachSq = reach * reach;
	const int left = impl->Axis(center.x - reach, impl->config.minimum.x, impl->width);
	const int right = impl->Axis(center.x + reach, impl->config.minimum.x, impl->width);
	const int low = impl->Axis(center.y - reach, impl->config.minimum.y, impl->height);
	const int high = impl->Axis(center.y + reach, impl->config.minimum.y, impl->height);
	// Keys are row-major, so each row's cells in range are one ordered key range: O(rows * log + occupied cells in range).
	for (int y = low; y <= high; ++y)
	{
		const auto first = impl->observersAt.lower_bound(y * impl->width + left);
		const auto last = impl->observersAt.upper_bound(y * impl->width + right);
		for (auto cell = first; cell != last; ++cell)
		{
			for (const auto &[guid, position] : cell->second)
			{
				const double dx = static_cast<double>(position.x) - center.x;
				const double dy = static_cast<double>(position.y) - center.y;
				if (dx * dx + dy * dy <= reachSq)
				{
					out.emplace_back(guid, position);
				}
			}
		}
	}
}
} // namespace MafiaNet
