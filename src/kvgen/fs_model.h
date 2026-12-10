#ifndef KVGEN_FS_MODEL_H
#define KVGEN_FS_MODEL_H

#include <cstdint>
#include <list>
#include <map>
#include <vector>
#include "types.h"

namespace kvgen
{
	/* WHERE A FILESYSTEM PUTS A CHUNK FILE. A model of ext4's mballoc as it behaves on a
	 * 6.x kernel with mb_optimize_scan on a non-rotational device, which is what the
	 * reference (LMCache's local_disk backend on a loop-backed ext4 arena) runs on.
	 *
	 * Every rule below was established by experiment on the arena before it was written
	 * down (analysis/fs_alloc_probe.py-style probes, 2026-09-08), then checked as an
	 * offline replica against the reference's own address capture. None of the constants
	 * is fitted: each is either filesystem geometry or a kernel rule.
	 *
	 *   groups        blocks are managed in block groups of 8 x blocksize blocks (32,768
	 *                 for 4 KiB). An allocation never crosses a group. With flex_bg 16 the
	 *                 inode tables and bitmaps of 16 groups are packed into the first group
	 *                 of each flex group -- 8,224 blocks -- so those groups hold 125 chunk
	 *                 files of 194 blocks where the others hold 167. Both stay lengths are
	 *                 exactly what the capture shows.
	 *   goal          a regular file's goal is the first block of the group after its
	 *                 inode's flex group start. Inodes are recycled from evicted files in
	 *                 the cache directory's group (probe: 3,000 of 3,000 reused), so the
	 *                 goal group is one fixed group for the whole run, and every allocation
	 *                 tries it FIRST.
	 *   group choice  otherwise CR_GOAL_LEN_FAST: groups are kept in lists by the order of
	 *                 their average free-fragment size (fls(free/fragments) - 2), and the
	 *                 allocator takes the FIRST group in the smallest list whose order can
	 *                 hold the request and whose average fragment is >= the request. A group
	 *                 moves to the tail of its new list when its order changes. Groups are
	 *                 therefore visited in a history-dependent, non-address order; the
	 *                 replica shows the placement METRIC does not depend on that order.
	 *   within group  ext4_mb_complex_scan_group: free runs in address order, runs shorter
	 *                 than the request skipped, each candidate measured as mb_find_extent
	 *                 reports it -- a SUM OF ALIGNED POWER-OF-TWO BUDDIES, extended only
	 *                 until it reaches the request size. An exact fit is taken at once;
	 *                 otherwise the smallest adequate candidate, decided after
	 *                 mb_min_to_scan (10) candidates, abandoned after mb_max_to_scan (200).
	 *                 This is the rule that scatters a request: a free run that begins just
	 *                 below an 8,192-block boundary is reported as ~8,236 while the next
	 *                 aligned quarter is reported as exactly 8,192, so best-fit jumps to the
	 *                 quarter and leaves the remainder for a later request. It is the
	 *                 mechanism behind 4.4 of the reference's 10.9 run breaks per request.
	 *   frees         blocks freed by unlink return to the allocator only when the journal
	 *                 COMMITS (data=ordered), every 5 s by default. Probe: 0 of 30 new files
	 *                 reuse a just-freed slot, 30 of 30 six seconds later. Without this
	 *                 rule the replica produces 61 runs per request against the reference's
	 *                 11, so it is load-bearing.
	 *   large files   the kernel maps a file's dirty pages in pieces of at most 2,048 blocks
	 *                 (MAX_WRITEPAGES_EXTENT_LEN). A piece that is not the file's end is
	 *                 stream-allocated: its goal is where the previous stream allocation
	 *                 ended, and it takes that spot if free. The final piece's goal is the
	 *                 end of its own body; by the time it is allocated the next file's body
	 *                 has usually taken that block, and it falls to best-fit in the same
	 *                 group. So a 6,192-block (24 MiB) chunk lands as 6,144 contiguous
	 *                 blocks plus a 48-block tail lower in the same group. Validated on the
	 *                 2026-09-08 evening capture: every split file is exactly 6,144 + 48 and
	 *                 87.5% of tails are in their body's group (the "98%" written here before
	 *                 2026-09-09 was the probe's 37/37, not the capture). The tail takes its
	 *                 goal only when its group offers nowhere else, and then the file does not
	 *                 split -- which is where the capture's unsplit 21% comes from, so the
	 *                 split FREQUENCY is a consequence of the arena's free space rather than a
	 *                 forced rule. Corrected 2026-09-09: the first port REJECTED a candidate at
	 *                 the goal and fell through to the whole-filesystem path, which sent 75% of
	 *                 tails OUT of the group -- the opposite of the rule it implemented.
	 *
	 * Where the replica stands against the reference's capture, scored by the project's own
	 * placement tool (extents per restore, p50 / p90 / max):
	 *
	 *   coder    reference 2 / 13 / 53    this model 2 / 12 / 66    single cursor 2 / 3 / 10
	 *   traceA   reference 2 /  5 / 13    this model 2 /  4 / 10    single cursor 1 / 2 /  7
	 *   conv     reference 1 /  1 / 22    this model 2 /  2 / 23    single cursor 1 / 1 /  2
	 *   tool     reference 4 /  7 /  9    this model 4 /  7 /  9    single cursor 1 / 1 /  2
	 *   ServeGen reference 2 /  7 / 64    this model 2 /  7 / 60    single cursor 2 / 4 / 16
	 *
	 * (2026-09-09, figures/2026-09-09-placement-per-run/. The 24 MiB rows moved when the tail
	 * rule was corrected -- tool from 2 / 2 / 4 -- and coder's p90 from 11.)
	 *
	 * Inside the reference's own run-to-run band (p90 13-21 over three coder captures), and
	 * with the same four break classes in the same proportions. Known residuals: allocation
	 * here happens at submit time, where the reference allocates at write completion under a
	 * 4-worker executor (~1 extent at p90 on coder in the offline replica); and the bodies
	 * march at the stream cursor, where the reference's are spread uniformly through their
	 * group and 17.1% go backwards into freed space -- see the tail rule in fs_model.cpp for
	 * that measurement and what it costs (three-extent chunks 24% against 0.5%). */
	struct Ext4Params
	{
		uint64_t total_blocks{ 0 };        //device size in blocks; 0 = the engine's arena
		uint32_t block_bytes{ 4096 };
		uint32_t group_blocks{ 32768 };    //8 x block_bytes for ext4
		uint32_t flex_size{ 16 };
		uint32_t flex_meta_blocks{ 8224 }; //inode tables + bitmaps of one flex group
		uint64_t journal_blocks{ 262144 }; //mke2fs default 1 GiB journal, placed mid-device
		uint32_t goal_group{ 161 };        //the cache directory's flex group + 1 (any fixed group)
		/* ext4_mb_choose_next_group: at the fast criterion the allocator tries the goal
		 * group and then this many groups LINEARLY after it (ac_groups_linear_remaining,
		 * MB_DEFAULT_LINEAR_LIMIT) before it consults the fragment-size lists, which pick
		 * the most fragmented adequate group anywhere on the filesystem.
		 *
		 * Measured on the 2026-09-09 re-read of the all-extents capture: of 22,461 split
		 * 24 MiB files, the 48-block tail is in its body's group 87.5% of the time and in
		 * the NEXT group 12.5%, and never anywhere else -- conv and tool agreeing to a
		 * tenth of a point. So the search is linear from the goal and never reaches the
		 * lists; the capture cannot separate a width of 2 from the kernel's 4, because
		 * nothing ever needed the second neighbour. Without this the lists scatter every
		 * tail across the filesystem: 9.2% same-group against the measured 87.5%. */
		uint32_t linear_groups{ 4 };
		uint32_t mb_min_to_scan{ 10 };
		uint32_t mb_max_to_scan{ 200 };
		uint32_t max_order{ 13 };          //MB_NUM_ORDERS(4 KiB) - 1: the largest buddy is 8,192 blocks
		uint32_t writeback_piece_blocks{ 2048 };   //MAX_WRITEPAGES_EXTENT_LEN
		/* NOT a parameter, and probed on 2026-09-10: ext4's mb_stream_req (16) does NOT make a
		 * new 776 KiB file continue from the previous allocation on this filesystem. On the
		 * fragmented arena 300 fresh files landed 26.1% adjacent over 73 groups, and after 30
		 * early files were freed with the cursor far ahead, all 30 new files went back into
		 * exactly those slots (analysis/fs_stream_probe.py). A stream rule for small files was
		 * tried and broke seven probed assertions (the 167-file fill, the buddy jump, freed-slot
		 * reuse); the fixed goal group with exact-fit lowest-first reuse below is what the
		 * filesystem does. Only the pieces of files above writeback_piece_blocks stream. */
		time_ns_t commit_interval{ 5'000'000'000 }; //ext4 default commit=5
		/* Extents of OTHER files on the volume when the run starts, (first block, blocks),
		 * held out of the free space permanently. Class B: the deployed filesystem's free-space
		 * GEOMETRY, read with FIEMAP (analysis/fs_occupied_extents.py). Empty = an empty
		 * volume, which the 2026-09-08/09 captures had and a shared arena does not: on
		 * 2026-09-10 a workload with 14.2 GB free between 62 GB of other caches placed its worst
		 * restore over 515 extents where this model, given one clean 14.2 GB span, gave 43. */
		std::vector<std::pair<uint64_t, uint32_t>> occupied;
	};

	class Ext4Allocator
	{
	public:
		using Piece = std::pair<uint64_t, uint32_t>;   //(first block, blocks)

		struct Stats
		{
			uint64_t files{ 0 };
			uint64_t pieces{ 0 };            //extents handed out (>= files)
			uint64_t multi_extent_files{ 0 };
			uint64_t group_changes{ 0 };     //consecutive allocations in different groups
			uint64_t goal_hits{ 0 };         //served from the goal group
			uint64_t near_hits{ 0 };         //served from the goal group's linear neighbourhood
			uint64_t list_hits{ 0 };         //served from a fragment-size list group
			uint64_t slow_hits{ 0 };         //served by the linear fallback
			uint64_t any_free_pieces{ 0 };   //pieces handed out by the last-resort splitter
			uint64_t stream_goal_hits{ 0 };  //large-file pieces placed at the stream cursor
			uint64_t tails{ 0 };             //large-file tails allocated (one per large file)
			uint64_t tail_pieces{ 0 };       //...pieces they took (>1 only from the last-resort path)
			uint64_t tail_same_group{ 0 };   //24 MiB tails placed in their body's group (probe rule)
			uint64_t tail_below_body{ 0 };   //...in a hole below the body: the capture's 87.5% case
			uint64_t tail_unsplit{ 0 };      //...contiguous with their body: the file did NOT split
			uint64_t frees_deferred{ 0 };    //frees that waited for a commit
			uint64_t commits{ 0 };
			/* Commits FORCED by an allocation that found nothing free while frees were still
			 * waiting for the periodic commit -- ext4_should_retry_alloc ->
			 * jbd2_journal_force_commit_nested, then the allocation retries. Zero on any
			 * arena with room to spare; nonzero means the workload ran under space pressure. */
			uint64_t forced_commits{ 0 };
			uint64_t occupied_extents{ 0 };  //Ext4Params::occupied entries applied at Configure
			uint64_t occupied_blocks{ 0 };   //...blocks they took out of the free space
		};

		void Configure(const Ext4Params& p);

		/* Place one chunk file of `blocks` blocks at time `now`. Returns its extents in
		 * allocation order. Throws std::runtime_error if the filesystem is full. */
		std::vector<Piece> AllocateFile(uint32_t blocks, time_ns_t now);

		/* Unlink: the blocks return to the free space at the next journal commit. */
		void FreeFile(const std::vector<Piece>& pieces, time_ns_t now);

		const Stats& GetStats() const { return stats_; }
		uint32_t Groups() const { return ngroups_; }
		uint64_t UsableBlocks() const { return usable_; }
		uint64_t FreeBlocks() const;

	private:
		struct Group
		{
			std::map<uint64_t, uint32_t> runs;   //start -> length, free runs in address order
			uint64_t free{ 0 };
			int order{ -1 };                     //-1: no free space, not on any list
			std::list<uint32_t>::iterator where; //position in lists_[order]
		};
		static int fragOrder(uint64_t avg);
		uint32_t composed(uint64_t start, uint64_t run_end, uint32_t need) const;
		/* `skip_run` names a free run (by its first block) that this scan may not use: the
		 * run at a large file's stream goal belongs to the NEXT file's body, which
		 * writeback allocates before this file's tail. UINT64_MAX skips nothing. */
		bool scan(uint32_t g, uint32_t need, uint64_t& start, std::map<uint64_t, uint32_t>::iterator& run,
			uint64_t skip_run = UINT64_MAX);
		uint64_t take(uint32_t g, std::map<uint64_t, uint32_t>::iterator run, uint64_t start, uint32_t len);
		void reorder(uint32_t g);
		bool good(uint32_t g, uint32_t need) const;
		/* Hold blocks out of the free space without counting them as an allocation, for
		 * space writeback has already used but this model has not reached; freeNow() gives
		 * them back. Returns how many it could hold. */
		uint32_t hold(uint32_t g, uint64_t start, uint32_t len);
		void commit(time_ns_t now);
		/* ENOSPC with frees pending: commit the running transaction NOW, as the kernel does
		 * (ext4_should_retry_alloc -> jbd2_journal_force_commit_nested), so the caller can
		 * retry. Added 2026-09-10: the reference ran a 6 GiB cache on 14.2 GB of free space
		 * where resident + the 5 s hold exceeds the space, and did not fail; this model threw
		 * "filesystem full" because it treated the hold as inviolable. Kernel rule, no
		 * parameter. */
		void forceCommit();
		/* Carve [start, start+len) out of whatever free runs it overlaps, across group
		 * boundaries, with no allocation statistics: another file already owns it. */
		void occupy(uint64_t start, uint32_t len);
		void freeNow(uint64_t start, uint32_t len);
		/* `goal_group` is where ext4_mb_new_blocks starts: the write cursor's group for a
		 * body, but the BODY's group for that body's tail, whose goal block is its own end. */
		std::vector<Piece> allocRegular(uint32_t need, uint32_t goal_group);
		std::vector<Piece> allocRegular(uint32_t need) { return allocRegular(need, p_.goal_group); }
		bool allocAtGoal(uint64_t goal_block, uint32_t need, Piece& out);

		Ext4Params p_;
		uint32_t ngroups_{ 0 };
		uint64_t usable_{ 0 };
		std::vector<Group> groups_;
		std::list<uint32_t> lists_[14];
		struct Pending { time_ns_t t; uint64_t start; uint32_t len; };
		std::vector<Pending> pending_;
		time_ns_t last_commit_{ INT64_MIN };
		time_ns_t now_{ INT64_MIN };          //the clock of the allocation in progress, for forceCommit
		uint64_t stream_cursor_{ 0 };        //s_mb_last_group/start: end of the last stream allocation
		bool stream_valid_{ false };
		int64_t last_group_{ -1 };
		Stats stats_;
	};
}

#endif // !KVGEN_FS_MODEL_H
