#include "kvgen/allocator.h"

#include <algorithm>
#include <stdexcept>

namespace kvgen
{
	namespace
	{
		//splitmix64: cheap, well-mixed, and stable across runs so placement is reproducible.
		uint64_t mix64(uint64_t x)
		{
			x += 0x9E3779B97F4A7C15ull;
			x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
			x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
			return x ^ (x >> 31);
		}
	}

	/* Lay out the allocatable runs of one region.
	 *
	 * With no pre-existing occupancy this is a single run spanning the region, so the
	 * cursor never skips and the exclusive-device model is preserved exactly.
	 *
	 * Otherwise: alternate free and occupied runs across the region until the requested
	 * fraction is occupied. Free-run lengths are geometric about the configured mean,
	 * because that is what sets sequentiality -- writes are adjacent inside a run and skip
	 * at its end, so a mean of L blocks yields roughly (L-1)/L adjacent. Seeded, so a run
	 * is reproducible and Reset() replays the same arena. */
	void BlockAllocator::buildFreeRuns(Region& r)
	{
		r.free_runs.clear();
		r.run_index = 0;
		const lba_t span = r.end - r.start;

		if (occ_.fraction <= 0.0 || span == 0) {
			r.free_runs.emplace_back(r.start, r.end);
			r.cursor = r.start;
			allocatable_sectors_ += span;
			return;
		}
		const double f = occ_.fraction > 0.99 ? 0.99 : occ_.fraction;
		const sectors_t unit = occ_.block_sectors ? occ_.block_sectors
			: (sectors_t)(1024 * 1024 / kSectorBytes);
		const double mean_free = (double)std::max<uint32_t>(1, occ_.mean_free_run_blocks)
			* (double)unit;
		//Occupied runs are sized so the long-run occupied fraction comes out at f.
		const double mean_occ = mean_free * f / (1.0 - f);

		std::mt19937_64 rng((uint64_t)occ_.seed ^ (uint64_t)r.start);
		std::geometric_distribution<uint64_t> gfree(1.0 / std::max(2.0, mean_free));
		std::geometric_distribution<uint64_t> gocc(1.0 / std::max(2.0, mean_occ));

		lba_t at = r.start;
		while (at < r.end) {
			lba_t flen = (lba_t)gfree(rng) + 1;
			if (at + flen > r.end) flen = r.end - at;
			if (flen > 0) {
				r.free_runs.emplace_back(at, at + flen);
				allocatable_sectors_ += flen;
				at += flen;
			}
			if (at >= r.end) break;
			lba_t olen = (lba_t)gocc(rng) + 1;      //someone else's data: skipped over
			at = (at + olen > r.end) ? r.end : at + olen;
		}
		if (r.free_runs.empty()) {                  //degenerate: keep the region usable
			r.free_runs.emplace_back(r.start, r.end);
			allocatable_sectors_ += span;
		}
		r.cursor = r.free_runs.front().first;
	}

	void BlockAllocator::Configure(LayoutPolicy policy, lba_t arena_start,
		lba_t arena_end, uint32_t partitions, uint32_t sectors_per_zone, bool reuse_freed,
		const Occupancy& occ, bool stream_regions, double free_hold, double reloc_p,
		uint64_t reloc_seed)
	{
		reuse_freed_ = reuse_freed;
		free_hold_ = free_hold;
		reloc_p_ = reloc_p;
		reloc_rng_.seed(reloc_seed);
		free_search_ = 0;
		/* Bitmap mode only when relocation is asked for, so the default path is the old
		 * cursor exactly and no existing result can move. */
		bitmap_.clear();
		bm_base_ = arena_start;
		bm_slots_ = 0;
		bm_search_ = 0;
		if (reloc_p_ > 0.0 && arena_end > arena_start) {
			bm_slots_ = (uint64_t)(arena_end - arena_start) / kGridSectors;
			bitmap_.assign((size_t)((bm_slots_ + 63) / 64), 0ull);
		}
		stream_regions_ = stream_regions;
		occ_ = occ;
		allocatable_sectors_ = 0;
		stat_occ_skips_ = 0;
		stat_reused_ = 0;
		stat_reuse_miss_ = 0;
		if (arena_end <= arena_start) {
			throw std::runtime_error("BlockAllocator: empty arena");
		}
		policy_ = policy;
		sectors_per_zone_ = sectors_per_zone;
		freed_.clear();

		//LOG_ARENA is a single cursor. Every other policy splits the range into regions
		//and differs only in how a block is mapped to one.
		//In stream mode every region is a writer stream, so LOG_ARENA still splits.
		uint32_t n = (policy == LayoutPolicy::LOG_ARENA && !stream_regions_)
			? 1u : std::max(1u, partitions);
		const lba_t total = arena_end - arena_start;
		if ((lba_t)n > total) {
			n = 1u;
		}
		const lba_t per = total / n;

		regions_.clear();
		regions_.resize(n);
		for (uint32_t i = 0; i < n; ++i) {
			regions_[i].start = arena_start + (lba_t)i * per;
			regions_[i].end = (i + 1 == n) ? arena_end : regions_[i].start + per;
			regions_[i].cursor = regions_[i].start;
			buildFreeRuns(regions_[i]);
		}
		cohort_to_region_.clear();
		next_rr_region_ = 0;
		stat_wraps_ = stat_allocated_ = stat_evicted_ = 0;
		stat_dealloc_requests_ = stat_dealloc_sectors_ = 0;
		freed_sectors_ = 0;
	}

	bool BlockAllocator::UsesPlacementHints() const
	{
		return policy_ != LayoutPolicy::LOG_ARENA;
	}

	BlockAllocator::Region& BlockAllocator::pickRegion(uint64_t block_id, uint64_t cohort)
	{
		const uint32_t n = (uint32_t)regions_.size();
		if (n == 1) {
			return regions_[0];
		}
		if (stream_regions_) {
			return regions_[cohort % n];      //cohort IS the writer stream index
		}
		switch (policy_) {
		case LayoutPolicy::HASH_PARTITION:
			//Spreads blocks evenly with no regard for relatedness: the null hypothesis
			//against which clustering policies are measured.
			return regions_[mix64(block_id) % n];

		case LayoutPolicy::DEPTH_CLUSTER:
			//`cohort` is prefix depth. Shallow blocks are the hot ones -- the single root
			//block appears in every request of the Mooncake conversation trace -- so
			//separating them by depth keeps hot and cold data apart.
			return regions_[std::min<uint64_t>(cohort, n - 1)];

		case LayoutPolicy::SESSION_CLUSTER:
		case LayoutPolicy::LAYER_COPLACE: {
			//Both keep a cohort together: a session's chain, or one chunk's layer slices.
			//Layer co-placement matters because a chunk counts as a hit only when ALL of
			//its layer slices survive, so scattering them wastes the whole chunk.
			auto it = cohort_to_region_.find(cohort);
			if (it == cohort_to_region_.end()) {
				const uint32_t r = next_rr_region_;
				next_rr_region_ = (next_rr_region_ + 1) % n;
				it = cohort_to_region_.emplace(cohort, r).first;
			}
			return regions_[it->second];
		}
		default:
			return regions_[0];
		}
	}

	void BlockAllocator::reclaimAt(Region& r, lba_t start, uint32_t sectors,
		std::vector<Eviction>& evicted_out)
	{
		//Allocation within a region is append-with-wrap, so `live` is in the same cyclic
		//order the cursor visits addresses: whatever the cursor is about to overwrite is
		//always at the front.
		const lba_t end = start + sectors;
		while (!r.live.empty()) {
			const Extent& front = r.live.front();
			const lba_t f_end = front.start_lba + front.sectors;
			if (front.start_lba >= end || f_end <= start) {
				break;      //no overlap with the range being claimed
			}
			auto freed = freed_.find(front.start_lba);
			if (freed != freed_.end()) {
				freed_.erase(freed);      //already returned by an explicit deallocate
			} else {
				evicted_out.push_back(Eviction{ front.start_lba, front.sectors });
				stat_evicted_++;
			}
			r.live_sectors -= std::min<uint64_t>(r.live_sectors, front.sectors);
			r.live.pop_front();
		}
	}

	uint64_t BlockAllocator::bmFind(uint64_t from, uint64_t n) const
	{
		if (n == 0 || n > bm_slots_) {
			return bm_slots_;
		}
		//One wrapping sweep. `run` is the free slots seen so far ending at i.
		const uint64_t limit = bm_slots_ + n;      //allow the wrap to re-scan a short head
		uint64_t run = 0;
		for (uint64_t k = 0; k < limit; ++k) {
			const uint64_t i = (from + k) % bm_slots_;
			//A run may not straddle the wrap point, or the extent would not be contiguous.
			if (i == 0) {
				run = 0;
			}
			run = bmFree(i) ? run + 1 : 0;
			if (run >= n) {
				return i + 1 - n;
			}
		}
		return bm_slots_;
	}

	BlockAllocator::Extent BlockAllocator::Allocate(uint32_t sectors, uint64_t block_id,
		uint64_t cohort, std::vector<Eviction>& evicted_out)
	{
		if (regions_.empty()) {
			throw std::runtime_error("BlockAllocator: Configure() not called");
		}
		if (sectors == 0) {
			sectors = 1;
		}
		Region& r = pickRegion(block_id, cohort);
		const lba_t capacity = r.end - r.start;
		if ((lba_t)sectors > capacity) {
			throw std::runtime_error("BlockAllocator: block larger than its region; "
				"raise Working_Set_Percentage or lower Partition_Count");
		}

		/* BITMAP MODE. One structure for virgin and recycled space alike, searched from
		 * the last allocation, or from a random slot with probability reloc_p_. */
		if (bmOn()) {
			const uint64_t need = ((uint64_t)sectors + kGridSectors - 1) / kGridSectors;
			if (reloc_p_ > 0.0
				&& std::generate_canonical<double, 53>(reloc_rng_) < reloc_p_) {
				bm_search_ = reloc_rng_() % bm_slots_;
			}
			uint64_t slot = bmFind(bm_search_, need);
			if (slot >= bm_slots_) {
				//Nothing anywhere: a genuine wrap. Fall through to the cursor path, which
				//reclaims by overwrite, so the caller still gets an address.
				stat_wraps_++;
			} else {
				bmMark(slot, need, true);
				bm_search_ = (slot + need) % bm_slots_;
				Extent e;
				e.start_lba = bm_base_ + (lba_t)(slot * kGridSectors);
				e.sectors = sectors;
				e.placement_hint = UsesPlacementHints()
					? (uint16_t)(sectors_per_zone_
						? (e.start_lba / sectors_per_zone_) : 0)
					: 0;
				r.live.push_back(e);
				r.live_sectors += sectors;
				stat_allocated_++;
				return e;
			}
		}

		/* Reuse freed space first when the caller owns eviction. First-fit, and the
		 * remainder of an oversized extent goes back on the list. */
		/* Hold a reserve free before recycling. A filesystem does not hand back the
		 * extent it just released: measured on this volume the steady-state pool is
		 * 1.22x the live set, so writes keep moving forward while freed space
		 * accumulates and only then start reusing it. With free_hold_ 0 this is the old
		 * immediate-reuse behaviour exactly. */
		const bool reserve_met =
			r.free_sectors >= (uint64_t)(free_hold_ * (double)r.live_sectors);
		if (reuse_freed_ && reserve_met) {
			/* Where the search starts. First-fit from 0 is one compact window that never
			 * moves -- the freed extents come off in eviction order, which under LRU in an
			 * append arena is very nearly address order, so successive allocations are
			 * adjacent and a restored prefix coalesces. reloc_p_ is the chance that the
			 * window relocates instead: the search restarts at a uniformly random point in
			 * the free list, and then CONTINUES from wherever it landed, so the window is
			 * compact between relocations and unrelated across them. See the long note at
			 * reloc_p_ in allocator.h. */
			const size_t nfree = r.free_list.size();
			if (nfree) {
				if (reloc_p_ > 0.0
					&& std::generate_canonical<double, 53>(reloc_rng_) < reloc_p_) {
					free_search_ = (size_t)(reloc_rng_() % nfree);
				}
				if (free_search_ >= nfree) {
					free_search_ %= nfree;
				}
			} else {
				free_search_ = 0;
			}
			for (size_t k = 0; k < nfree; ++k) {
				const size_t i = (free_search_ + k) % nfree;
				if (r.free_list[i].sectors < sectors) continue;
				free_search_ = i;               //next allocation continues from here
				Extent hit = r.free_list[i];
				if (hit.sectors > sectors) {
					Extent rest;
					rest.start_lba = hit.start_lba + sectors;
					rest.sectors = hit.sectors - sectors;
					rest.placement_hint = hit.placement_hint;
					r.free_list[i] = rest;
				} else {
					r.free_list.erase(r.free_list.begin() + (long)i);
					//The extent is gone; the window stays where it was pointing.
					if (free_search_ > i) --free_search_;
				}
				r.free_sectors -= std::min<uint64_t>(r.free_sectors, sectors);
				Extent e;
				e.start_lba = hit.start_lba;
				e.sectors = sectors;
				e.placement_hint = UsesPlacementHints()
					? (uint16_t)(sectors_per_zone_
						? (e.start_lba / sectors_per_zone_) : (&r - &regions_[0]))
					: 0;
				r.live.push_back(e);
				r.live_sectors += sectors;
				stat_allocated_++;
				stat_reused_++;
				return e;
			}
			/* Only count a miss when there WAS freed space and none of it fit: that is
			 * fragmentation. An empty free list is not a fragmentation event, and
			 * counting it as one made the statistic meaningless early in a run. */
			if (!r.free_list.empty()) {
				stat_reuse_miss_++;
			}
		}

		/* Advance to a run with room. Stepping to the next run IS the forward skip a real
		 * allocator makes on meeting someone else's data; running out of runs is the
		 * wrap. With one run this reduces to the old cursor-and-wrap exactly. */
		if (r.free_runs.empty()) {
			r.free_runs.emplace_back(r.start, r.end);
			r.run_index = 0;
			r.cursor = r.start;
		}
		size_t tried = 0;
		while (tried <= r.free_runs.size()) {
			const auto& run = r.free_runs[r.run_index];
			if (r.cursor < run.first || r.cursor > run.second) {
				r.cursor = run.first;
			}
			if (r.cursor + sectors <= run.second) {
				break;                                   //fits in the current run
			}
			//Does not fit: step to the next run, wrapping to the first when past the end.
			r.run_index = (r.run_index + 1) % r.free_runs.size();
			r.cursor = r.free_runs[r.run_index].first;
			if (r.run_index == 0) {
				stat_wraps_++;
			} else {
				stat_occ_skips_++;
			}
			++tried;
		}
		reclaimAt(r, r.cursor, sectors, evicted_out);

		Extent e;
		e.start_lba = r.cursor;
		e.sectors = sectors;
		//A zone/reclaim-unit index, so the host can express co-placement intent without
		//ever naming a physical address.
		e.placement_hint = UsesPlacementHints()
			? (uint16_t)(sectors_per_zone_ ? (e.start_lba / sectors_per_zone_) : (&r - &regions_[0]))
			: 0;

		r.cursor += sectors;
		r.live.push_back(e);
		r.live_sectors += sectors;
		stat_allocated_++;
		return e;
	}

	void BlockAllocator::Deallocate(lba_t start_lba, uint32_t sectors)
	{
		stat_dealloc_requests_++;
		stat_dealloc_sectors_ += sectors;
		freed_sectors_ += sectors;
		freed_[start_lba] = true;

		/* In bitmap mode the BITMAP owns free space, so this returns the slots and does
		 * the live bookkeeping itself. It deliberately does not touch free_list: two
		 * structures describing the same free space would double-count it, and free_hold
		 * -- a reserve held back from a list that is no longer consulted -- stops meaning
		 * anything. That is a feature: bitmap mode has exactly ONE parameter, reloc_p. */
		if (bmOn()) {
			if (start_lba >= bm_base_) {
				const uint64_t slot = (uint64_t)(start_lba - bm_base_) / kGridSectors;
				const uint64_t n = ((uint64_t)sectors + kGridSectors - 1) / kGridSectors;
				if (slot < bm_slots_) {
					bmMark(slot, n, false);
				}
			}
			for (Region& r : regions_) {
				if (start_lba < r.start || start_lba >= r.end) continue;
				for (size_t i = 0; i < r.live.size(); ++i) {
					if (r.live[i].start_lba == start_lba) {
						r.live.erase(r.live.begin() + (long)i);
						break;
					}
				}
				r.live_sectors -= std::min<uint64_t>(r.live_sectors, sectors);
				break;
			}
			stat_reused_++;      //every bitmap allocation may land in returned space
			return;
		}

		if (!reuse_freed_) {
			return;      //statistics only: the cursor still owns placement
		}
		//Return the space to the region that owns this LBA, and drop it from `live` so a
		//later wrap does not report it as evicted a second time.
		for (Region& r : regions_) {
			if (start_lba < r.start || start_lba >= r.end) continue;
			for (size_t i = 0; i < r.live.size(); ++i) {
				if (r.live[i].start_lba == start_lba) {
					r.live.erase(r.live.begin() + (long)i);
					break;
				}
			}
			Extent e;
			e.start_lba = start_lba;
			e.sectors = sectors;
			/* Keep the free list ORDERED BY ADDRESS, so first-fit scans ascending
			 * addresses rather than free order.
			 *
			 * This is not cosmetic. Appended in free order, a log plus LRU reuses space in
			 * roughly ascending address order -- the oldest block is both the
			 * lowest-address and the least recently used -- so reuse walks forward and the
			 * LBA stream shows almost no backward jumps (0.8% against 9.7% measured on
			 * xfs). A real first-fit allocator scans by address: LMCache's own host
			 * allocator does exactly this (memory_management.py:1409, `for block in
			 * self._explicit_list`), and so does a filesystem looking for the first free
			 * extent that fits. */
			r.free_list.insert(
				std::lower_bound(r.free_list.begin(), r.free_list.end(), e,
					[](const Extent& x, const Extent& y) { return x.start_lba < y.start_lba; }),
				e);
			r.free_sectors += sectors;
			r.live_sectors -= std::min<uint64_t>(r.live_sectors, sectors);
			break;
		}
	}

	double BlockAllocator::Utilisation() const
	{
		uint64_t live = 0, cap = 0;
		for (const Region& r : regions_) {
			live += r.live_sectors;
			cap += (uint64_t)(r.end - r.start);
		}
		if (cap == 0) return 0.0;
		const uint64_t net = (live > freed_sectors_) ? (live - freed_sectors_) : 0;
		return (double)net / (double)cap;
	}
}

namespace kvgen
{
	const char* ToString(WriteVisibility v)
	{
		return v == WriteVisibility::ON_COMPLETION ? "ON_COMPLETION" : "IMMEDIATE";
	}

	bool ParseWriteVisibility(const std::string& s, WriteVisibility& out)
	{
		if (s == "IMMEDIATE")     { out = WriteVisibility::IMMEDIATE;     return true; }
		if (s == "ON_COMPLETION") { out = WriteVisibility::ON_COMPLETION; return true; }
		return false;
	}

	const char* ToString(EvictionPolicy p)
	{
		return p == EvictionPolicy::LRU ? "LRU" : "ARENA_WRAP";
	}

	bool ParseEvictionPolicy(const std::string& s, EvictionPolicy& out)
	{
		if (s == "ARENA_WRAP") { out = EvictionPolicy::ARENA_WRAP; return true; }
		if (s == "LRU")        { out = EvictionPolicy::LRU;        return true; }
		return false;
	}

	const char* ToString(LayoutPolicy p)
	{
		switch (p) {
		case LayoutPolicy::LOG_ARENA: return "LOG_ARENA";
		case LayoutPolicy::HASH_PARTITION: return "HASH_PARTITION";
		case LayoutPolicy::SESSION_CLUSTER: return "SESSION_CLUSTER";
		case LayoutPolicy::DEPTH_CLUSTER: return "DEPTH_CLUSTER";
		default: return "LAYER_COPLACE";
		}
	}

	bool ParseLayoutPolicy(const std::string& s, LayoutPolicy& out)
	{
		std::string v = s;
		for (char& c : v) c = (char)::toupper((unsigned char)c);
		if (v == "LOG_ARENA") { out = LayoutPolicy::LOG_ARENA; return true; }
		if (v == "HASH_PARTITION") { out = LayoutPolicy::HASH_PARTITION; return true; }
		if (v == "SESSION_CLUSTER") { out = LayoutPolicy::SESSION_CLUSTER; return true; }
		if (v == "DEPTH_CLUSTER") { out = LayoutPolicy::DEPTH_CLUSTER; return true; }
		if (v == "LAYER_COPLACE") { out = LayoutPolicy::LAYER_COPLACE; return true; }
		return false;
	}
}
