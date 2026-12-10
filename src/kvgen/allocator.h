#ifndef KVGEN_ALLOCATOR_H
#define KVGEN_ALLOCATOR_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>
#include "types.h"

namespace kvgen
{
	/* Where a block's LBA comes from -- the design under study, so a policy rather than a
	 * fixed allocator.
	 *
	 * All of these work in LOGICAL space. Physical placement (which erase block, die and
	 * plane a write lands on) is the device FTL's job and an OUTPUT of a run, never an
	 * input to it. A host expresses placement INTENT through the interface -- an FDP
	 * placement handle, or the zone it writes into -- which is what placement_hint
	 * carries. Emitting physical addresses would pre-empt the very mechanism under
	 * study. */
	enum class LayoutPolicy {
		LOG_ARENA,        //append-only cursor over the LHA range; evict by wrap
		HASH_PARTITION,   //block id hashed to a region: the null hypothesis
		SESSION_CLUSTER,  //one session's chain kept together
		DEPTH_CLUSTER,    //partition by prefix depth: hot shallow blocks away from cold deep ones
		/* MISNAMED. A chunk's layer slices are contiguous and co-evicted under EVERY
		 * policy, not this one: emitWrites calls Allocate once per BLOCK
		 * (src/workload.cpp:486) and carves the slices as logical offsets inside that
		 * single extent. tests/test_workload.cpp proves it by running the same checks
		 * under LOG_ARENA, which passes both.
		 *
		 * What this value actually does, given cohort = keyAt(req, d), is round-robin
		 * whole blocks across regions in first-write order. Kept because the schema slot
		 * is consumed by the analysis scripts and named in the README; renaming it is a
		 * separate change. */
		LAYER_COPLACE
	};

	/* Which block dies when the device is full. Orthogonal to LayoutPolicy: layout picks
	 * the address, eviction picks the victim. Kept separate because conflating them is
	 * what made the generator under-predict reuse against a filesystem-backed cache. */
	enum class EvictionPolicy {
		ARENA_WRAP,   //the log cursor overwrites whatever it reaches: FIFO by address
		LRU           //least recently used dies, as LMCache's cache_policy default does
	};

	const char* ToString(EvictionPolicy p);
	bool ParseEvictionPolicy(const std::string& s, EvictionPolicy& out);

	const char* ToString(LayoutPolicy p);
	bool ParseLayoutPolicy(const std::string& s, LayoutPolicy& out);

	/* When a written block becomes readable. See KvWorkload::Config. */
	enum class WriteVisibility {
		IMMEDIATE,      //readable the instant it is submitted: the pre-measurement model
		ON_COMPLETION   //readable only once the write has landed
	};

	const char* ToString(WriteVisibility v);
	bool ParseWriteVisibility(const std::string& s, WriteVisibility& out);

	/* Pre-existing occupancy of the arena; see BlockAllocator::Configure. */
	struct Occupancy
	{
		double fraction{ 0.0 };            //0 = the arena is ours alone
		uint32_t mean_free_run_blocks{ 4 };
		sectors_t block_sectors{ 0 };      //the run length unit; 0 = 1 MiB
		int seed{ 1 };
	};

	class BlockAllocator
	{
	public:
		struct Extent
		{
			lba_t start_lba{ 0 };
			sectors_t sectors{ 0 };
			uint16_t placement_hint{ 0 };
		};

		/* What a placement displaced, so the caller can drop those blocks from its own
		 * residency table. Without this the generator would keep reporting hits on data
		 * the device has already overwritten. */
		struct Eviction
		{
			lba_t start_lba{ 0 };
			sectors_t sectors{ 0 };
		};

		BlockAllocator() = default;

		/* `reuse_freed` makes Deallocate actually return space, so a caller's own
		 * eviction decision determines what dies. Without it Deallocate is statistics
		 * only: the cursor still advances and wraps, so eviction is arena-wrap no matter
		 * what the caller marked dead -- which silently defeats any LRU built on top.
		 *
		 * It is INDEPENDENT of EvictionPolicy. BlockAllocator is never told the eviction
		 * policy -- Configure() below takes no EvictionPolicy argument -- and Workload
		 * passes Config::reuse_freed_space through unchanged. The two were coupled once,
		 * LRU implying reuse, and that was wrong: a filesystem with room to spare
		 * allocates FORWARD and leaves the holes it just freed alone. See
		 * Config::reuse_freed_space in workload.h for the measurement that separated
		 * them. */
		/* Pre-existing occupancy: the arena is NOT exclusively ours.
		 *
		 * A deployed cache allocates from a filesystem it shares, so its free space is
		 * broken into runs separated by other tenants' data and the allocator must skip
		 * over them. Measured with FIEMAP against a live LMCache directory on xfs, 38%
		 * full of unrelated data: 73.4% of consecutive chunk writes were exactly
		 * adjacent, 17.0% skipped forward over occupied space, 9.7% jumped backward into
		 * a hole left by an evicted chunk. An exclusive contiguous arena gives 98.7%
		 * sequential and cannot produce that shape at all, so it overstates the deployed
		 * baseline's sequentiality by ~25 points.
		 *
		 * `occupancy` is the fraction of the arena already in use, and
		 * `mean_free_run_blocks` how many blocks a typical free run holds -- that is what
		 * sets sequentiality, since writes are adjacent WITHIN a run and skip at its end.
		 * occupancy 0 restores a single run spanning the arena, i.e. the exclusive-device
		 * model, so this changes nothing unless asked for. */

		void Configure(LayoutPolicy policy, lba_t arena_start, lba_t arena_end,
			uint32_t partitions, sectors_t sectors_per_zone, bool reuse_freed,
			const Occupancy& occ = Occupancy{}, bool stream_regions = false,
			double free_hold = 0.0, double reloc_p = 0.0, uint64_t reloc_seed = 1);

		/* Places one block. `cohort` is what the policy may want to keep together: a
		 * session id, a prefix depth, or a chunk id for layer co-placement. */
		Extent Allocate(sectors_t sectors, block_id_t block_id, uint64_t cohort,
			std::vector<Eviction>& evicted_out);

		/* Returns capacity explicitly instead of waiting for an overwrite.
		 *
		 * KV blocks are ephemeral -- P99 lifespan around 97 s in production API traffic --
		 * so without a deallocate the device keeps garbage-collecting data the host
		 * already knows is dead. */
		void Deallocate(lba_t start_lba, sectors_t sectors);

		/* How often a freed extent satisfied an allocation, and how often freed space
		 * EXISTED but none of it fit, so the cursor advanced anyway. The latter is
		 * fragmentation; an empty free list is not counted, since that is merely a cold
		 * start and counting it made the statistic meaningless. */
		uint64_t FreedExtentsReused() const { return stat_reused_; }
		uint64_t FreeListMisses() const { return stat_reuse_miss_; }
		/* How often the cursor had to step over occupied space, and how much of the arena
		 * is unavailable. Reported so a run says whether occupancy was modelled at all. */
		uint64_t OccupancySkips() const { return stat_occ_skips_; }
		double OccupancyFraction() const { return occ_.fraction; }
		uint64_t AllocatableSectors() const { return allocatable_sectors_; }

		uint64_t RequestedDeallocations() const { return stat_dealloc_requests_; }
		uint64_t RequestedDeallocatedSectors() const { return stat_dealloc_sectors_; }
		uint64_t Wraps() const { return stat_wraps_; }
		uint64_t AllocatedBlocks() const { return stat_allocated_; }
		uint64_t EvictedByOverwrite() const { return stat_evicted_; }
		double Utilisation() const;
		bool UsesPlacementHints() const;

	private:
		struct Region
		{
			lba_t start{ 0 };
			lba_t end{ 0 };
			lba_t cursor{ 0 };
			std::deque<Extent> live;
			uint64_t live_sectors{ 0 };
			/* Extents returned by Deallocate, available for reuse. First-fit, which is
			 * also what LMCache's own host allocator does (memory_management.py:1409) --
			 * and it fragments for the same reason, so a large block can fail to fit even
			 * with free sectors to spare. Modelling that rather than a perfect allocator
			 * is the point. */
			std::vector<Extent> free_list;
			/* Sum of free_list, so the reserve test below is O(1) rather than a scan. */
			uint64_t free_sectors{ 0 };
			/* Runs of allocatable space, in order. With no pre-existing occupancy this is
			 * one run covering the region. The cursor walks within a run and steps to the
			 * next when a block will not fit -- which is exactly the forward skip a real
			 * allocator makes when it meets someone else's data. */
			std::vector<std::pair<lba_t, lba_t>> free_runs;
			size_t run_index{ 0 };
		};

		Region& pickRegion(block_id_t block_id, uint64_t cohort);
		void reclaimAt(Region& r, lba_t start, sectors_t sectors,
			std::vector<Eviction>& evicted_out);

		LayoutPolicy policy_{ LayoutPolicy::LOG_ARENA };
		std::vector<Region> regions_;
		sectors_t sectors_per_zone_{ 0 };
		std::unordered_map<uint64_t, uint32_t> cohort_to_region_;
		uint32_t next_rr_region_{ 0 };
		std::unordered_map<lba_t, bool> freed_;
		bool reuse_freed_{ false };
		/* Fraction of the LIVE set held free before an evicted extent may be reused.
		 *
		 * With 0 the just-freed extent is taken immediately, so the address pool is
		 * exactly the live set and the stream almost never goes backward. A filesystem
		 * may not behave that way. analysis/fs_reuse_probe.py churns fixed-size files
		 * through a directory on the real volume and FIEMAPs each one; run twice with
		 * identical arguments it gave 1.22x the live set (8.56% backward, 77.41%
		 * adjacency) and then 1.00x (0.34% backward, 95.86% adjacency). NOT REPRODUCIBLE,
		 * so there is no measured default to adopt -- the discipline depends on the
		 * volume's free-space state at the time, which is a property of the environment
		 * rather than of the cache or the workload.
		 *
		 * Hence 0: immediate reuse, the behaviour that needs no unjustified constant.
		 * Set it explicitly to model a filesystem observed to hold a reserve, and say
		 * which observation. Only consulted when reuse_freed_ is on. */
		double free_hold_{ 0.0 };
		/* RELOCATING ALLOCATION WINDOW. Per allocation, the probability that the free-list
		 * search jumps to a random point instead of continuing where the last one landed.
		 *
		 * Measured, not fitted. A real filesystem allocates from ONE compact window that
		 * periodically moves: on the reference volume 32 consecutive writes land within
		 * ~75 chunk slots (p50), yet address order correlates with write order at Spearman
		 * rho only +0.13, and the window jumps >1% of the touched range 698-2,312 times
		 * per run. Neither existing arm is this. A single cursor relocates 3 times, so
		 * consecutive write episodes stay adjacent and a prefix coalesces into 2-3 extents
		 * against the reference's 13-21. --write-streams 32 relocates 16,377 times but at
		 * ONE fixed stride (jump p50 3,958 ~= p90 3,963, the cursor spacing) and touches
		 * 69 block groups where the reference touches 8: fragmentation by striping, which
		 * is the wrong kind.
		 *
		 * DO NOT TUNE THIS. It is not stable enough to have a best value: three repeats of
		 * the identical reference configuration give 0.0053, 0.0079 and 0.0176, a 3.3x
		 * spread, and no normalisation fixes it -- per-write, per-byte and per-second all
		 * disagree even on the direction of the coder-vs-conv difference. Measure it on
		 * the reference capture you are comparing against, run paired, and report the
		 * resulting spread as a range. Picking the value inside that range which best
		 * matches a predicted result -- rather than reporting the whole range -- is
		 * exactly the failure mode this comment warns against.
		 *
		 * REFUTED AS A PREDICTOR, and the refutation is the paired test. Given the rate
		 * measured off its OWN reference capture -- same >1%-of-range definition both sides
		 * -- this model reproduces 0.47x / 0.69x / 0.81x of the reference's extents p90 over
		 * three captures. It under-fragments per relocation by about 2x. The probe's rate is
		 * 3.5x arena-coder1's own rate, and that over-estimate cancels the deficit, which is
		 * why p = 0.01836 appeared to land in the band. Two compensating errors, not a
		 * mechanism. It also fails to generalise: traceA undershoots 3.3x with EXACT workload
		 * agreement. The structure here is still better than cursor-plus-free-list, and it
		 * still drops a parameter, but do not quote it as a validated placement model.
		 *
		 * KNOWN LIMITATION, measured. This only reaches the FREE-LIST path. The virgin
		 * cursor never relocates, so when free_hold_ is large enough that reuse is rare
		 * the flag is nearly inert: at the probe-calibrated free_hold 1.76 only 12,337 of
		 * 131,677 allocations came off the free list, and extents per restore stayed at
		 * p50 2 / p90 3 / max 10 -- identical to a single cursor -- against the
		 * reference's 2-3 / 13-21 / 56-162. Erase-block open span did move (mean 4.98 ->
		 * 9.97 s, p90 0.00 -> 52.70 s) but still falls short of the reference's 19-48 /
		 * 89-102 s. Closing this needs relocation on the PRIMARY allocation path, and an
		 * arena that spreads over ~2.76x the live set instead of packing -- which is what
		 * POOL/CAP measures. Not a parameter problem; a model problem.
		 *
		 * The jump TARGET is uniform over the free list and takes no parameter, which is
		 * deliberate: a region count would be one, and it is ill-determined -- clustering
		 * the reference's addresses gives 49 regions at a tight gap threshold and 14 at a
		 * loose one. Relocating within freed space also never overwrites live data, so
		 * the workload-level figures are untouched; that is the falsification test. */
		double reloc_p_{ 0.0 };
		size_t free_search_{ 0 };
		std::mt19937_64 reloc_rng_{ 1 };

		/* FREE-SPACE BITMAP, live only when reloc_p_ > 0.
		 *
		 * The cursor-plus-free-list design has a split a filesystem does not have: virgin
		 * space is reached by advancing a cursor, recycled space by searching a list, and
		 * relocation could only ever touch the second. At the probe-measured free_hold
		 * 1.76 that is 12,337 of 131,677 allocations, so the flag was inert and extents
		 * stayed at a single cursor's p50 2 / p90 3.
		 *
		 * A real allocator has ONE structure -- a block bitmap -- in which never-used and
		 * just-freed blocks are indistinguishable, and it searches from wherever it last
		 * allocated. That is what this is. One bit per allocation-grid slot (4 KiB, so
		 * ~3 MB for a 100 GB arena), searched forward from the last allocation, and with
		 * probability reloc_p_ from a uniformly random slot instead.
		 *
		 * It only ever allocates into space the bitmap says is free, so it never overwrites
		 * live data and the workload-level figures cannot move -- the falsification test.
		 * Capacity is the caller's job: KvWorkload::evictLruFor runs before Allocate under
		 * LRU, so room exists. If a full sweep finds nothing this counts a wrap and falls
		 * back to the cursor path. */
		static constexpr sectors_t kGridSectors = 8;      //4 KiB, the fs block on ext4/xfs
		std::vector<uint64_t> bitmap_;
		lba_t bm_base_{ 0 };
		uint64_t bm_slots_{ 0 };
		uint64_t bm_search_{ 0 };
		bool bmOn() const { return !bitmap_.empty(); }
		bool bmFree(uint64_t slot) const
		{
			return !(bitmap_[slot >> 6] >> (slot & 63) & 1ull);
		}
		void bmMark(uint64_t slot, uint64_t n, bool set)
		{
			for (uint64_t i = slot; i < slot + n && i < bm_slots_; ++i) {
				if (set) bitmap_[i >> 6] |= 1ull << (i & 63);
				else     bitmap_[i >> 6] &= ~(1ull << (i & 63));
			}
		}
		/* First slot at or after `from` with `n` consecutive free slots, wrapping once.
		 * Returns bm_slots_ when the arena has no such run. */
		uint64_t bmFind(uint64_t from, uint64_t n) const;
		/* Regions are CONCURRENT WRITER STREAMS rather than a layout choice: the caller
		 * passes the stream index as the cohort and each stream appends into its own
		 * region. This is how a bounded worker pool actually lays data out -- N threads
		 * allocating at once produce N dense clusters visited in an interleaved order. */
		bool stream_regions_{ false };
		Occupancy occ_;
		uint64_t allocatable_sectors_{ 0 };
		uint64_t stat_occ_skips_{ 0 };
		void buildFreeRuns(Region& r);
		uint64_t stat_reused_{ 0 };
		uint64_t stat_reuse_miss_{ 0 };

		uint64_t stat_wraps_{ 0 };
		uint64_t stat_allocated_{ 0 };
		uint64_t stat_evicted_{ 0 };
		uint64_t stat_dealloc_requests_{ 0 };
		uint64_t stat_dealloc_sectors_{ 0 };
		uint64_t freed_sectors_{ 0 };
	};
}

#endif // !KVGEN_ALLOCATOR_H
